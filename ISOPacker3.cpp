// WinIsoForge —— 纯 Win32 + IMAPIv2 的 UDF ISO 打包与校验工具
//
// 处理流程：
//   1. 拖入 / 添加文件与文件夹（UI 线程统计数量和大小）
//   2. 工作线程使用 IMAPIv2 (IFileSystemImage) 构建 UDF 文件系统树
//   3. “IMAPI 读取 + 后台线程写盘”双缓冲，把镜像流写入磁盘
//   4. 通过原生 Virtual Disk API 只读挂载 ISO，逐项校验后自动卸载
//
// 线程模型：工作线程从不直接操作控件。日志写入带锁缓冲区后由 PostMessage 通知
// UI 线程批量刷新；进度通过原子变量 + 定时器刷新。这样既不会因跨线程 SendMessage
// 拖慢工作线程，也不会因为大量 PostMessage 撑爆消息队列。

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602 // Windows 8：原生 ISO 挂载 (VIRTUAL_STORAGE_TYPE_DEVICE_ISO) 的最低版本
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <commctrl.h>
#include <winioctl.h>
#include <process.h>
#include <strsafe.h>
#include <imapi2.h>
#include <imapi2fs.h>
#include <initguid.h> // 让 virtdisk.h 中的 VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT 在本编译单元内定义
#include <virtdisk.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "virtdisk.lib")
// 未使用 app.rc 嵌入清单时（例如手动建 VS 工程），至少保证启用 Common Controls 6 视觉样式
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

namespace {

// ============================================================================
// 常量
// ============================================================================

enum : int {
    IDC_LISTVIEW = 1001,
    IDC_BTN_GENERATE,
    IDC_PROGRESS,
    IDC_LOGBOX,
    IDC_STATUS,
    IDC_EDIT_LABEL,
    IDC_LBL_LABEL,
    IDC_BTN_CLEAR,
    IDC_BTN_ADD_FILES,
    IDC_BTN_ADD_FOLDER,
    IDC_BTN_REMOVE,
    IDC_CHK_CONTENT,
};

enum : UINT {
    WM_APP_LOG = WM_APP + 1, // 有新的日志待刷新
    WM_APP_DONE,             // 工作线程结束，wParam = JobResult
};

constexpr UINT_PTR IDT_PROGRESS = 1;
constexpr UINT kProgressIntervalMs = 200;
constexpr int kProgressRange = 1000;                 // 进度条精度 0.1%
constexpr DWORD kIoChunk = 4 * 1024 * 1024;          // 写入 / 比对的块大小
constexpr size_t kMaxLoggedProblems = 200;           // 单阶段最多逐条记录的问题数
constexpr DWORD kMountTimeoutMs = 30 * 1000;         // 等待挂载卷就绪的超时
constexpr unsigned kWorkerStackSize = 8 * 1024 * 1024; // 深层目录递归需要更大的栈
constexpr wchar_t kDefaultLabel[] = L"MyDataBackup";
constexpr wchar_t kWindowClass[] = L"WinIsoForgeWindow";

// ============================================================================
// RAII 小工具（不依赖 ATL / WRL）
// ============================================================================

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T* operator->() const { return ptr_; }
    T* Get() const { return ptr_; }
    T** Put() { Reset(); return &ptr_; }
    void Reset() {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_ = nullptr;
};

class Bstr {
public:
    explicit Bstr(const wchar_t* s) : str_(SysAllocString(s)) {}
    ~Bstr() { SysFreeString(str_); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    operator BSTR() const { return str_; }

private:
    BSTR str_;
};

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE h) : h_(h) {}
    ~Handle() { Close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    HANDLE Get() const { return h_; }
    bool Valid() const { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
    void Close() {
        if (Valid()) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

class ComInit {
public:
    ComInit() : hr_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ComInit() {
        if (SUCCEEDED(hr_)) CoUninitialize();
    }
    ComInit(const ComInit&) = delete;
    ComInit& operator=(const ComInit&) = delete;
    HRESULT Result() const { return hr_; }

private:
    HRESULT hr_;
};

// ============================================================================
// 全局状态
// ============================================================================

// 列表中的一个源项目
struct SourceItem {
    std::wstring path;    // 用户添加的绝对路径（显示用，不带 \\?\ 前缀）
    std::wstring isoName; // 在 ISO 根目录中的名称（重名时自动追加序号）
    bool isDir = false;
    size_t fileCount = 0;
    unsigned long long bytes = 0;
};

// 传给工作线程的任务（完整拷贝，工作线程不访问 UI 线程的数据）
struct JobParams {
    std::wstring isoPath;
    std::wstring volumeLabel;
    std::vector<SourceItem> items;
    bool verifyContent = false;
    size_t totalFiles = 0;
    unsigned long long totalBytes = 0;
};

enum class JobResult : int {
    Success,      // 生成并校验通过
    VerifyFailed, // 校验发现问题
    NotVerified,  // ISO 已生成，但无法挂载校验
    Failed,       // 生成失败
    Cancelled,    // 用户取消
};

enum class Phase : int {
    Idle,
    Building,      // 构建文件系统树（单位：文件数）
    Preparing,     // IMAPI 生成镜像布局（不确定进度）
    Writing,       // 写入 ISO（单位：字节）
    Mounting,      // 挂载 ISO（不确定进度）
    Verifying,     // 校验存在性 + 大小（单位：文件数）
    VerifyContent, // 逐字节比对（单位：字节）
};

HINSTANCE g_hInst;
HWND g_hWnd, hList, hBtnAddFiles, hBtnAddFolder, hBtnRemove, hBtnClear;
HWND hLblLabel, hEditLabel, hChkContent, hBtnGen, hStatus, hProg, hLog;
HFONT g_font;
UINT g_dpi = 96;

// 以下仅由 UI 线程访问
std::vector<SourceItem> g_items;
size_t g_totalFiles = 0;
unsigned long long g_totalBytes = 0;
bool g_busy = false;
bool g_closeAfterJob = false;
bool g_marquee = false;
HANDLE g_hWorker = nullptr;

// 跨线程共享
std::atomic<bool> g_cancel{false};
std::atomic<int> g_phase{static_cast<int>(Phase::Idle)};
std::atomic<unsigned long long> g_progDone{0};
std::atomic<unsigned long long> g_progTotal{0};
std::atomic<ULONGLONG> g_phaseStartTick{0};

std::mutex g_logMutex;
std::wstring g_logPending;
bool g_logFlushPosted = false;

int S(int value) { return MulDiv(value, static_cast<int>(g_dpi), 96); }

// ============================================================================
// 字符串 / 路径工具
// ============================================================================

bool StartsWith(const std::wstring& s, const wchar_t* prefix) {
    return s.compare(0, wcslen(prefix), prefix) == 0;
}

bool EqualsNoCase(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// child 是否位于目录 parent 之内（不区分大小写）
bool IsPathInside(const std::wstring& child, const std::wstring& parent) {
    if (child.size() <= parent.size()) return false;
    if (!EqualsNoCase(child.substr(0, parent.size()), parent)) return false;
    return parent.back() == L'\\' || child[parent.size()] == L'\\';
}

// 转换为 \\?\ 扩展长度路径，突破 MAX_PATH (260) 限制。输入必须是规范化的绝对路径。
std::wstring ToExtendedPath(const std::wstring& path) {
    if (StartsWith(path, L"\\\\?\\")) return path;
    if (StartsWith(path, L"\\\\")) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}

std::wstring JoinPath(const std::wstring& dir, const wchar_t* name) {
    std::wstring result;
    result.reserve(dir.size() + wcslen(name) + 1);
    result = dir;
    if (!result.empty() && result.back() != L'\\') result += L'\\';
    result += name;
    return result;
}

bool IsDriveRoot(const std::wstring& path) {
    return path.size() == 3 && path[1] == L':' && path[2] == L'\\';
}

std::wstring FormatSize(unsigned long long bytes) {
    static const wchar_t* const units[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    wchar_t buf[64];
    if (unit == 0)
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"%llu B", bytes);
    else
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"%.2f %ls", value, units[unit]);
    return buf;
}

std::wstring FormatDuration(ULONGLONG ms) {
    wchar_t buf[64];
    ULONGLONG sec = ms / 1000;
    if (sec >= 3600)
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"%llu 小时 %llu 分 %llu 秒", sec / 3600, sec % 3600 / 60, sec % 60);
    else if (sec >= 60)
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"%llu 分 %llu 秒", sec / 60, sec % 60);
    else
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"%.1f 秒", ms / 1000.0);
    return buf;
}

std::wstring FormatRate(unsigned long long bytes, ULONGLONG ms) {
    if (ms < 500) return L"-"; // 刚开始时样本太少，速度没有参考意义
    return FormatSize(static_cast<unsigned long long>(bytes * 1000.0 / ms)) + L"/s";
}

// 把错误码翻译成可读文本。IMAPI 专有错误码的描述位于 imapi2fs.dll / imapi2.dll 的消息表中。
std::wstring ErrorText(DWORD messageId, const wchar_t* codeText) {
    wchar_t* msg = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(flags | FORMAT_MESSAGE_FROM_SYSTEM, nullptr, messageId, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    for (const wchar_t* dll : {L"imapi2fs.dll", L"imapi2.dll"}) {
        if (len) break;
        if (HMODULE mod = GetModuleHandleW(dll))
            len = FormatMessageW(flags | FORMAT_MESSAGE_FROM_HMODULE, mod, messageId, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    }
    std::wstring text = len ? msg : L"";
    if (msg) LocalFree(msg);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ' || text.back() == L'.' || text.back() == L'。'))
        text.pop_back();
    return text.empty() ? codeText : text + L" (" + codeText + L")";
}

std::wstring Win32ErrorText(DWORD err) {
    wchar_t code[32];
    StringCchPrintfW(code, ARRAYSIZE(code), L"错误 %lu", err);
    return ErrorText(err, code);
}

std::wstring HResultText(HRESULT hr) {
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) return Win32ErrorText(HRESULT_CODE(hr));
    wchar_t code[32];
    StringCchPrintfW(code, ARRAYSIZE(code), L"0x%08X", static_cast<unsigned>(hr));
    return ErrorText(static_cast<DWORD>(hr), code);
}

// ============================================================================
// 日志（任意线程可调用）
// ============================================================================

void LogV(const wchar_t* format, va_list args) {
    wchar_t buf[4096];
    SYSTEMTIME st;
    GetLocalTime(&st);
    StringCchPrintfW(buf, ARRAYSIZE(buf), L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    const size_t prefix = wcslen(buf);
    StringCchVPrintfW(buf + prefix, ARRAYSIZE(buf) - prefix, format, args); // 超长时截断即可

    bool needPost = false;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        g_logPending += buf;
        g_logPending += L"\r\n";
        if (!g_logFlushPosted) g_logFlushPosted = needPost = true;
    }
    if (needPost && !(g_hWnd && PostMessageW(g_hWnd, WM_APP_LOG, 0, 0))) {
        std::lock_guard<std::mutex> lock(g_logMutex);
        g_logFlushPosted = false; // 投递失败，下次再试（定时器也会刷新）
    }
}

void Log(const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    LogV(format, args);
    va_end(args);
}

// 记录一个“问题”，超过上限后只计数不再逐条输出，避免日志被刷屏
void LogProblem(size_t& counter, const wchar_t* format, ...) {
    ++counter;
    if (counter <= kMaxLoggedProblems) {
        va_list args;
        va_start(args, format);
        LogV(format, args);
        va_end(args);
    } else if (counter == kMaxLoggedProblems + 1) {
        Log(L"[提示] 问题过多，后续问题不再逐条显示（仍会计数）。");
    }
}

// UI 线程：把缓冲区中的日志一次性追加到日志框
void FlushLog() {
    std::wstring text;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        text.swap(g_logPending);
        g_logFlushPosted = false;
    }
    if (text.empty() || !hLog) return;
    const int len = GetWindowTextLengthW(hLog);
    SendMessageW(hLog, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
    SendMessageW(hLog, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
}

// ============================================================================
// 进度（工作线程写，UI 定时器读）
// ============================================================================

void SetPhase(Phase phase, unsigned long long total) {
    g_progDone = 0;
    g_progTotal = total;
    g_phaseStartTick = GetTickCount64();
    g_phase = static_cast<int>(phase);
}

bool Cancelled() { return g_cancel.load(std::memory_order_relaxed); }

// ============================================================================
// 目录遍历：统计、构建、校验三处共用同一套规则，保证结果一致
//   - 跳过 "." 和 ".."
//   - 跳过目录联接点 (junction) 与目录符号链接，防止循环引用导致无限递归
//   - 使用 FindExInfoBasic（不查询 8.3 短文件名）+ 大缓冲批量获取，加快海量文件的枚举
// ============================================================================

bool IsDotEntry(const wchar_t* name) {
    return name[0] == L'.' && (name[1] == 0 || (name[1] == L'.' && name[2] == 0));
}

bool IsDirectory(const WIN32_FIND_DATAW& f) { return (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }

bool IsLinkDirectory(const WIN32_FIND_DATAW& f) {
    return IsDirectory(f) && (f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           (f.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT || f.dwReserved0 == IO_REPARSE_TAG_SYMLINK);
}

unsigned long long EntrySize(const WIN32_FIND_DATAW& f) {
    return (static_cast<unsigned long long>(f.nFileSizeHigh) << 32) | f.nFileSizeLow;
}

// 枚举 dir 下的直接子项；回调返回 false 时停止。
// 目录无法打开、或枚举中途出错（如网络中断）时返回 false，此时 GetLastError 有效。
template <typename Fn>
bool EnumerateDirectory(const std::wstring& dir, Fn&& fn) {
    WIN32_FIND_DATAW ffd;
    HANDLE hFind = FindFirstFileExW(JoinPath(dir, L"*").c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch,
                                    nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND; // 空的驱动器根目录
    bool stopped = false;
    do {
        if (!IsDotEntry(ffd.cFileName) && !fn(ffd)) {
            stopped = true;
            break;
        }
    } while (FindNextFileW(hFind, &ffd));
    const DWORD err = stopped ? ERROR_NO_MORE_FILES : GetLastError();
    FindClose(hFind);
    SetLastError(err);
    return err == ERROR_NO_MORE_FILES;
}

// 用显式栈代替递归：UI 线程默认栈只有 1 MB，极深的目录树递归可能导致栈溢出
void ScanDirectory(const std::wstring& root, size_t& files, unsigned long long& bytes) {
    std::vector<std::wstring> pending{root};
    while (!pending.empty()) {
        const std::wstring dir = std::move(pending.back());
        pending.pop_back();
        EnumerateDirectory(dir, [&](const WIN32_FIND_DATAW& f) {
            if (IsDirectory(f)) {
                if (!IsLinkDirectory(f)) pending.push_back(JoinPath(dir, f.cFileName));
            } else {
                ++files;
                bytes += EntrySize(f);
            }
            return true;
        });
    }
}

// ============================================================================
// 构建 IMAPI 文件系统树
// ============================================================================

struct BuildStats {
    size_t added = 0;
    size_t problems = 0;
    size_t skippedLinks = 0;
    unsigned long long addedBytes = 0;
};

HRESULT CreateIsoDirectory(IFsiDirectoryItem* parent, const wchar_t* name, ComPtr<IFsiDirectoryItem>& out) {
    Bstr bstrName(name);
    HRESULT hr = parent->AddDirectory(bstrName);
    if (FAILED(hr)) return hr;
    ComPtr<IFsiItem> item;
    hr = parent->get_Item(bstrName, item.Put());
    if (FAILED(hr)) return hr;
    return item->QueryInterface(IID_PPV_ARGS(out.Put()));
}

void AddFileToIso(IFsiDirectoryItem* dir, const wchar_t* name, const std::wstring& src, const std::wstring& rel,
                  unsigned long long size, BuildStats& stats) {
    // SHCreateStreamOnFileEx 只打开文件句柄，数据在写 ISO 时才按需流式读取，几乎不占内存
    ComPtr<IStream> stream;
    HRESULT hr = SHCreateStreamOnFileEx(src.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL, FALSE,
                                        nullptr, stream.Put());
    if (FAILED(hr)) {
        LogProblem(stats.problems, L"[错误] 无法读取文件（可能被占用或无权限）: %ls — %ls", rel.c_str(), HResultText(hr).c_str());
    } else {
        Bstr bstrName(name);
        hr = dir->AddFile(bstrName, stream.Get());
        if (FAILED(hr)) {
            LogProblem(stats.problems, L"[错误] 添加文件失败: %ls — %ls", rel.c_str(), HResultText(hr).c_str());
        } else {
            ++stats.added;
            stats.addedBytes += size;
        }
    }
    ++g_progDone;
}

void AddDirectoryToIso(IFsiDirectoryItem* dir, const std::wstring& srcDir, const std::wstring& rel, BuildStats& stats) {
    const bool opened = EnumerateDirectory(srcDir, [&](const WIN32_FIND_DATAW& f) -> bool {
        if (Cancelled()) return false;
        const std::wstring childRel = rel + L'\\' + f.cFileName;
        const std::wstring childSrc = JoinPath(srcDir, f.cFileName);
        if (IsDirectory(f)) {
            if (IsLinkDirectory(f)) {
                LogProblem(stats.skippedLinks, L"[跳过] 链接目录（联接点 / 符号链接）: %ls", childRel.c_str());
                return true;
            }
            ComPtr<IFsiDirectoryItem> sub;
            HRESULT hr = CreateIsoDirectory(dir, f.cFileName, sub);
            if (FAILED(hr)) {
                LogProblem(stats.problems, L"[错误] 创建目录失败: %ls — %ls", childRel.c_str(), HResultText(hr).c_str());
                return true;
            }
            AddDirectoryToIso(sub.Get(), childSrc, childRel, stats);
        } else {
            AddFileToIso(dir, f.cFileName, childSrc, childRel, EntrySize(f), stats);
        }
        return true;
    });
    if (!opened)
        LogProblem(stats.problems, L"[警告] 无法（完整）读取目录: %ls — %ls", rel.c_str(), Win32ErrorText(GetLastError()).c_str());
}

// ============================================================================
// 写入 ISO：IMAPI 读取下一块的同时，后台线程把上一块写入磁盘
// ============================================================================

DWORD WriteAll(HANDLE file, const BYTE* data, DWORD size) {
    while (size > 0) {
        DWORD written = 0;
        if (!WriteFile(file, data, size, &written, nullptr)) return GetLastError();
        if (written == 0) return ERROR_WRITE_FAULT;
        data += written;
        size -= written;
    }
    return ERROR_SUCCESS;
}

class BackgroundWriter {
public:
    explicit BackgroundWriter(HANDLE file) : file_(file), thread_([this] { Run(); }) {}
    ~BackgroundWriter() { Finish(); }
    BackgroundWriter(const BackgroundWriter&) = delete;
    BackgroundWriter& operator=(const BackgroundWriter&) = delete;

    // 等待上一块写完（之后它的缓冲区可以复用）；返回 false 表示写入已出错
    bool WaitIdle() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return !pending_; });
        return error_ == ERROR_SUCCESS;
    }

    // 提交一块数据。调用前必须先 WaitIdle()，且写完之前不得修改 data。
    void Submit(const BYTE* data, DWORD size) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            data_ = data;
            size_ = size;
            pending_ = true;
        }
        cv_.notify_all();
    }

    // 写完剩余数据并结束线程，返回第一个写入错误
    DWORD Finish() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        return error_;
    }

private:
    void Run() {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            cv_.wait(lock, [this] { return pending_ || stop_; });
            if (!pending_) break;
            const BYTE* data = data_;
            const DWORD size = size_;
            const bool skip = error_ != ERROR_SUCCESS;
            lock.unlock();
            const DWORD err = skip ? ERROR_SUCCESS : WriteAll(file_, data, size);
            lock.lock();
            if (err != ERROR_SUCCESS && error_ == ERROR_SUCCESS) error_ = err;
            pending_ = false;
            cv_.notify_all();
        }
    }

    HANDLE file_;
    std::mutex mutex_;
    std::condition_variable cv_;
    const BYTE* data_ = nullptr;
    DWORD size_ = 0;
    bool pending_ = false;
    bool stop_ = false;
    DWORD error_ = ERROR_SUCCESS;
    std::thread thread_; // 必须最后声明：其余成员初始化完成后才启动线程
};

// IStream::Read 允许一次返回少于请求的字节数，这里尽量读满整块
HRESULT ReadFull(IStream* stream, BYTE* buffer, ULONG capacity, ULONG* got) {
    *got = 0;
    while (*got < capacity) {
        ULONG n = 0;
        HRESULT hr = stream->Read(buffer + *got, capacity - *got, &n);
        if (FAILED(hr)) return hr;
        *got += n;
        if (n == 0 || hr == S_FALSE) break;
    }
    return S_OK;
}

bool CheckTargetVolume(const std::wstring& isoPath, unsigned long long total) {
    wchar_t volume[MAX_PATH];
    if (!GetVolumePathNameW(isoPath.c_str(), volume, ARRAYSIZE(volume))) return true;

    wchar_t fsName[MAX_PATH + 1] = {};
    if (GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, nullptr, fsName, ARRAYSIZE(fsName)) &&
        (_wcsicmp(fsName, L"FAT32") == 0 || _wcsicmp(fsName, L"FAT") == 0) && total > 0xFFFFFFFFull) {
        Log(L"[错误] 目标分区为 %ls，无法保存 4 GB 及以上的文件（ISO 大小 %ls）。请改存到 NTFS / exFAT 分区。", fsName,
            FormatSize(total).c_str());
        return false;
    }

    ULARGE_INTEGER freeBytes = {};
    if (GetDiskFreeSpaceExW(volume, &freeBytes, nullptr, nullptr)) {
        unsigned long long available = freeBytes.QuadPart;
        WIN32_FILE_ATTRIBUTE_DATA fad; // 覆盖已有文件时，它占用的空间也可以复用
        if (GetFileAttributesExW(isoPath.c_str(), GetFileExInfoStandard, &fad))
            available += (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        if (available < total) {
            Log(L"[错误] 磁盘空间不足：需要 %ls，可用 %ls。", FormatSize(total).c_str(), FormatSize(available).c_str());
            return false;
        }
    }
    return true;
}

bool WriteImage(IStream* image, const std::wstring& isoPath, unsigned long long total) {
    if (Cancelled() || !CheckTargetVolume(isoPath, total)) return false; // 取消时不要先截断已有的同名文件

    Handle out(CreateFileW(isoPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!out.Valid()) {
        Log(L"[错误] 无法创建目标文件: %ls — %ls", isoPath.c_str(), Win32ErrorText(GetLastError()).c_str());
        return false;
    }

    bool ok = true;
    unsigned long long written = 0;

    // 预分配：减少碎片，并尽早发现空间不足
    LARGE_INTEGER size;
    size.QuadPart = static_cast<LONGLONG>(total);
    LARGE_INTEGER zero = {};
    if (!SetFilePointerEx(out.Get(), size, nullptr, FILE_BEGIN) || !SetEndOfFile(out.Get()) ||
        !SetFilePointerEx(out.Get(), zero, nullptr, FILE_BEGIN)) {
        Log(L"[错误] 无法分配 %ls 磁盘空间: %ls", FormatSize(total).c_str(), Win32ErrorText(GetLastError()).c_str());
        ok = false;
    }

    if (ok) {
        std::vector<BYTE> buffers[2] = {std::vector<BYTE>(kIoChunk), std::vector<BYTE>(kIoChunk)};
        BackgroundWriter writer(out.Get());
        int current = 0;
        SetPhase(Phase::Writing, total);

        for (;;) {
            if (Cancelled()) {
                ok = false;
                break;
            }
            ULONG got = 0;
            HRESULT hr = ReadFull(image, buffers[current].data(), kIoChunk, &got);
            if (FAILED(hr)) {
                Log(L"[错误] 读取镜像数据失败（源文件可能在打包过程中被修改或删除）: %ls", HResultText(hr).c_str());
                ok = false;
                break;
            }
            if (got == 0) break;
            if (!writer.WaitIdle()) { // 出错原因由 Finish() 返回
                ok = false;
                break;
            }
            writer.Submit(buffers[current].data(), got);
            written += got;
            g_progDone = written;
            current ^= 1;
        }

        const DWORD err = writer.Finish();
        if (err != ERROR_SUCCESS) {
            Log(L"[错误] 写入 ISO 文件失败: %ls", Win32ErrorText(err).c_str());
            ok = false;
        }
    }

    if (ok && written != total) {
        Log(L"[错误] 镜像数据长度异常：预期 %llu 字节，实际 %llu 字节。", total, written);
        ok = false;
    }

    out.Close();
    if (!ok) {
        if (DeleteFileW(isoPath.c_str())) Log(L"已删除不完整的 ISO 文件。");
    }
    return ok;
}

// ============================================================================
// 挂载 ISO：原生 Virtual Disk API（替代 PowerShell Mount-DiskImage）
//   - 无需启动外部进程，速度快，不受路径中特殊字符影响
//   - 不使用 PERMANENT_LIFETIME：句柄关闭（包括进程意外退出）时系统自动卸载，不会残留虚拟光驱
//   - 通过卷 GUID 路径访问，不依赖盘符
// ============================================================================

bool QueryDeviceNumber(const std::wstring& devicePath, STORAGE_DEVICE_NUMBER& out) {
    Handle dev(CreateFileW(devicePath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!dev.Valid()) return false;
    DWORD bytes = 0;
    return DeviceIoControl(dev.Get(), IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &out, sizeof(out), &bytes, nullptr) != FALSE;
}

class IsoMount {
public:
    IsoMount() = default;
    ~IsoMount() { Detach(); }
    IsoMount(const IsoMount&) = delete;
    IsoMount& operator=(const IsoMount&) = delete;

    DWORD Attach(const std::wstring& isoPath) {
        VIRTUAL_STORAGE_TYPE storageType = {VIRTUAL_STORAGE_TYPE_DEVICE_ISO, VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT};
        // 打开参数传 NULL 使用系统默认值（Rufus 等工具挂载 ISO 时也是这样做的）
        DWORD err = OpenVirtualDisk(&storageType, isoPath.c_str(), VIRTUAL_DISK_ACCESS_READ, OPEN_VIRTUAL_DISK_FLAG_NONE,
                                    nullptr, &vhd_);
        if (err != ERROR_SUCCESS) {
            vhd_ = INVALID_HANDLE_VALUE;
            return err;
        }

        ATTACH_VIRTUAL_DISK_PARAMETERS attachParams = {};
        attachParams.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
        // ISO 只能只读挂载。优先不分配盘符：既不占用盘符，也不会弹出资源管理器的自动播放窗口
        const auto flags = static_cast<ATTACH_VIRTUAL_DISK_FLAG>(ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY |
                                                                 ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER);
        err = AttachVirtualDisk(vhd_, nullptr, flags, 0, &attachParams, nullptr);
        if (err != ERROR_SUCCESS)
            err = AttachVirtualDisk(vhd_, nullptr, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY, 0, &attachParams, nullptr);
        if (err != ERROR_SUCCESS) {
            Detach();
            return err;
        }
        attached_ = true;

        wchar_t physical[MAX_PATH] = {};
        ULONG cb = sizeof(physical);
        err = GetVirtualDiskPhysicalPath(vhd_, &cb, physical); // 例如 \\.\CDROM1
        if (err != ERROR_SUCCESS) return err;
        physicalPath_ = physical;
        return ERROR_SUCCESS;
    }

    // 等待虚拟光驱的文件系统就绪，并确定访问它的根路径
    bool WaitForVolume(DWORD timeoutMs) {
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        bool haveDevice = false;
        do {
            // 设备符号链接可能在挂载后稍晚才出现，因此也放在重试循环中
            if (!haveDevice) haveDevice = QueryDeviceNumber(physicalPath_, device_);
            if (haveDevice && (FindVolumeRoot() || FindDeviceRoot())) return true;
            Sleep(200);
        } while (GetTickCount64() < deadline && !Cancelled());
        return false;
    }

    DWORD Detach() {
        DWORD err = ERROR_SUCCESS;
        if (vhd_ != INVALID_HANDLE_VALUE) {
            if (attached_) err = DetachVirtualDisk(vhd_, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
            CloseHandle(vhd_);
            vhd_ = INVALID_HANDLE_VALUE;
            attached_ = false;
        }
        return err;
    }

    const std::wstring& Root() const { return root_; }
    const std::wstring& FileSystem() const { return fileSystem_; }

    std::wstring DisplayName() const {
        wchar_t paths[MAX_PATH * 2] = {};
        DWORD len = 0;
        if (GetVolumePathNamesForVolumeNameW(root_.c_str(), paths, ARRAYSIZE(paths), &len) && paths[0]) return paths;
        return root_;
    }

private:
    // 文件系统已挂载时 GetVolumeInformation 才会成功
    bool TryRoot(const std::wstring& root) {
        wchar_t fsName[MAX_PATH + 1] = {};
        if (!GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fsName, ARRAYSIZE(fsName))) return false;
        root_ = root;
        fileSystem_ = fsName;
        return true;
    }

    // 首选：在系统卷列表中找到设备号匹配的卷（\\?\Volume{GUID}\）
    bool FindVolumeRoot() {
        wchar_t volume[MAX_PATH];
        HANDLE hFind = FindFirstVolumeW(volume, ARRAYSIZE(volume));
        if (hFind == INVALID_HANDLE_VALUE) return false;
        bool found = false;
        do {
            const std::wstring name(volume); // 末尾带反斜杠；打开设备时需去掉
            STORAGE_DEVICE_NUMBER n = {};
            found = name.size() > 1 && QueryDeviceNumber(name.substr(0, name.size() - 1), n) &&
                    n.DeviceType == device_.DeviceType && n.DeviceNumber == device_.DeviceNumber && TryRoot(name);
        } while (!found && FindNextVolumeW(hFind, volume, ARRAYSIZE(volume)));
        FindVolumeClose(hFind);
        return found;
    }

    // 备用：卷 GUID 尚未发布时，直接通过设备对象路径访问
    bool FindDeviceRoot() {
        if (device_.DeviceType != FILE_DEVICE_CD_ROM) return false;
        wchar_t root[64];
        StringCchPrintfW(root, ARRAYSIZE(root), L"\\\\?\\GLOBALROOT\\Device\\CdRom%lu\\", device_.DeviceNumber);
        return TryRoot(root);
    }

    HANDLE vhd_ = INVALID_HANDLE_VALUE;
    bool attached_ = false;
    std::wstring physicalPath_;
    STORAGE_DEVICE_NUMBER device_ = {};
    std::wstring root_;
    std::wstring fileSystem_;
};

// ============================================================================
// 校验
// ============================================================================

struct VerifyStats {
    bool content = false;
    size_t checked = 0;
    size_t problems = 0;
    std::vector<BYTE> srcBuf, isoBuf;
};

enum class CompareResult { Same, Different, ReadError, Cancelled };

// 逐块比对两个文件。ISO 端用重叠 I/O 读取，与源文件的读取并行进行。
CompareResult CompareContents(const std::wstring& src, const std::wstring& iso, VerifyStats& vs,
                              unsigned long long progressBase, unsigned long long& diffOffset, DWORD& error) {
    Handle a(CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!a.Valid()) {
        error = GetLastError();
        return CompareResult::ReadError;
    }
    Handle b(CreateFileW(iso.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OVERLAPPED, nullptr));
    if (!b.Valid()) {
        error = GetLastError();
        return CompareResult::ReadError;
    }
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.Valid()) {
        error = GetLastError();
        return CompareResult::ReadError;
    }

    unsigned long long offset = 0;
    for (;;) {
        if (Cancelled()) return CompareResult::Cancelled;

        OVERLAPPED ov = {};
        ov.Offset = static_cast<DWORD>(offset);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        ov.hEvent = event.Get();
        DWORD isoErr = ERROR_SUCCESS;
        bool isoIssued = true;
        if (!ReadFile(b.Get(), vs.isoBuf.data(), kIoChunk, nullptr, &ov)) {
            isoErr = GetLastError();
            if (isoErr == ERROR_IO_PENDING)
                isoErr = ERROR_SUCCESS;
            else
                isoIssued = false;
        }

        DWORD gotSrc = 0;
        const BOOL srcOk = ReadFile(a.Get(), vs.srcBuf.data(), kIoChunk, &gotSrc, nullptr);
        const DWORD srcErr = srcOk ? ERROR_SUCCESS : GetLastError();

        // 无论源文件是否读取成功，都要等 ISO 端完成，因为缓冲区和 OVERLAPPED 仍在使用中
        DWORD gotIso = 0;
        if (isoIssued && !GetOverlappedResult(b.Get(), &ov, &gotIso, TRUE)) isoErr = GetLastError();
        if (isoErr == ERROR_HANDLE_EOF) {
            isoErr = ERROR_SUCCESS;
            gotIso = 0;
        }

        if (!srcOk || isoErr != ERROR_SUCCESS) {
            error = srcOk ? isoErr : srcErr;
            return CompareResult::ReadError;
        }
        if (memcmp(vs.srcBuf.data(), vs.isoBuf.data(), std::min(gotSrc, gotIso)) != 0) {
            DWORD i = 0;
            while (vs.srcBuf[i] == vs.isoBuf[i]) ++i;
            diffOffset = offset + i;
            return CompareResult::Different;
        }
        if (gotSrc != gotIso) {
            diffOffset = offset + std::min(gotSrc, gotIso);
            return CompareResult::Different;
        }
        if (gotSrc == 0) return CompareResult::Same;
        offset += gotSrc;
        g_progDone = progressBase + offset;
    }
}

// 通过句柄获取文件当前的真实大小：会跟随符号链接（目录枚举给出的是链接本身的大小 0），
// 也不受 NTFS 目录项中缓存大小滞后的影响
bool QueryFileSize(const std::wstring& path, unsigned long long& size) {
    Handle file(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER li = {};
    if (!file.Valid() || !GetFileSizeEx(file.Get(), &li)) return false;
    size = static_cast<unsigned long long>(li.QuadPart);
    return true;
}

void VerifyFile(const std::wstring& src, const std::wstring& iso, const std::wstring& rel, unsigned long long srcSize,
                VerifyStats& vs) {
    ++vs.checked;
    const unsigned long long progressBase = g_progDone;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(iso.c_str(), GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        LogProblem(vs.problems, L"[校验失败] 文件缺失: %ls", rel.c_str());
    } else {
        const unsigned long long isoSize = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        unsigned long long actualSize = 0;
        if (isoSize != srcSize && QueryFileSize(src, actualSize)) srcSize = actualSize; // 只在不一致时复查，避免额外开销
        if (isoSize != srcSize) {
            LogProblem(vs.problems, L"[校验失败] 大小不符: %ls（源 %llu 字节，ISO %llu 字节）", rel.c_str(), srcSize, isoSize);
        } else if (vs.content) {
            unsigned long long diffOffset = 0;
            DWORD err = ERROR_SUCCESS;
            switch (CompareContents(src, iso, vs, progressBase, diffOffset, err)) {
            case CompareResult::Different:
                LogProblem(vs.problems, L"[校验失败] 内容不一致: %ls（首个差异位于偏移 %llu）", rel.c_str(), diffOffset);
                break;
            case CompareResult::ReadError:
                LogProblem(vs.problems, L"[校验失败] 读取失败: %ls — %ls", rel.c_str(), Win32ErrorText(err).c_str());
                break;
            case CompareResult::Same:
            case CompareResult::Cancelled:
                break;
            }
        }
    }
    g_progDone = progressBase + (vs.content ? srcSize : 1);
}

void VerifyDirectory(const std::wstring& srcDir, const std::wstring& isoDir, const std::wstring& rel, VerifyStats& vs) {
    const bool complete = EnumerateDirectory(srcDir, [&](const WIN32_FIND_DATAW& f) -> bool {
        if (Cancelled()) return false;
        const std::wstring childRel = rel + L'\\' + f.cFileName;
        const std::wstring childSrc = JoinPath(srcDir, f.cFileName);
        const std::wstring childIso = JoinPath(isoDir, f.cFileName);
        if (IsDirectory(f)) {
            if (IsLinkDirectory(f)) return true; // 构建时已跳过
            const DWORD attrs = GetFileAttributesW(childIso.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
                LogProblem(vs.problems, L"[校验失败] 目录缺失: %ls", childRel.c_str());
            else
                VerifyDirectory(childSrc, childIso, childRel, vs);
        } else {
            VerifyFile(childSrc, childIso, childRel, EntrySize(f), vs);
        }
        return true;
    });
    if (!complete) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) // 权限问题是确定性的，构建阶段已报告过，这里不重复计为校验失败
            Log(L"[警告] 无权访问源目录，其中内容未打包也未校验: %ls", rel.c_str());
        else // 例如网络中断：否则这部分内容会被悄悄跳过，误报“校验通过”
            LogProblem(vs.problems, L"[校验失败] 无法完整读取源目录，部分内容未能校验: %ls — %ls", rel.c_str(),
                       Win32ErrorText(err).c_str());
    }
}

JobResult VerifyIso(const JobParams& job) {
    Log(L"=== 开始挂载校验（%ls）===", job.verifyContent ? L"逐字节比对内容" : L"文件存在性 + 大小");
    SetPhase(Phase::Mounting, 0);

    IsoMount mount;
    const DWORD err = mount.Attach(job.isoPath);
    if (err != ERROR_SUCCESS) {
        Log(L"[错误] 无法挂载 ISO: %ls", Win32ErrorText(err).c_str());
        if (err == ERROR_ACCESS_DENIED || err == ERROR_PRIVILEGE_NOT_HELD)
            Log(L"提示：挂载 ISO 需要管理员权限，请以管理员身份运行本程序。");
        return JobResult::NotVerified;
    }
    if (!mount.WaitForVolume(kMountTimeoutMs)) {
        if (Cancelled()) return JobResult::Cancelled;
        Log(L"[错误] ISO 已挂载，但 %lu 秒内未能找到对应的卷。", kMountTimeoutMs / 1000);
        return JobResult::NotVerified;
    }
    Log(L"ISO 已挂载: %ls（文件系统: %ls）", mount.DisplayName().c_str(), mount.FileSystem().c_str());

    VerifyStats vs;
    vs.content = job.verifyContent;
    if (vs.content) {
        vs.srcBuf.resize(kIoChunk);
        vs.isoBuf.resize(kIoChunk);
    }
    SetPhase(vs.content ? Phase::VerifyContent : Phase::Verifying, vs.content ? job.totalBytes : job.totalFiles);

    for (const SourceItem& item : job.items) {
        if (Cancelled()) break;
        const std::wstring src = ToExtendedPath(item.path);
        const std::wstring iso = mount.Root() + item.isoName;
        if (item.isDir) {
            const DWORD attrs = GetFileAttributesW(iso.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
                LogProblem(vs.problems, L"[校验失败] 目录缺失: %ls", item.isoName.c_str());
            else
                VerifyDirectory(src, iso, item.isoName, vs);
        } else {
            unsigned long long size = item.bytes;
            WIN32_FILE_ATTRIBUTE_DATA fad;
            if (GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad))
                size = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            VerifyFile(src, iso, item.isoName, size, vs);
        }
    }

    const DWORD detachErr = mount.Detach();
    if (detachErr == ERROR_SUCCESS)
        Log(L"已卸载 ISO。");
    else
        Log(L"[警告] 卸载 ISO 失败: %ls", Win32ErrorText(detachErr).c_str());

    if (Cancelled()) return JobResult::Cancelled;
    if (vs.problems == 0) {
        Log(L"校验通过：共检查 %zu 个文件。", vs.checked);
        return JobResult::Success;
    }
    Log(L"校验完成：共检查 %zu 个文件，发现 %zu 个问题。", vs.checked, vs.problems);
    return JobResult::VerifyFailed;
}

// ============================================================================
// 工作线程
// ============================================================================

JobResult RunJob(const JobParams& job) {
    const ULONGLONG jobStart = GetTickCount64();
    Log(L"开始任务：%zu 个项目，%zu 个文件，预估 %ls → %ls", job.items.size(), job.totalFiles,
        FormatSize(job.totalBytes).c_str(), job.isoPath.c_str());

    ComInit com;
    if (FAILED(com.Result())) {
        Log(L"[错误] COM 初始化失败: %ls", HResultText(com.Result()).c_str());
        return JobResult::Failed;
    }

    unsigned long long imageSize = 0;
    {
        ComPtr<IFileSystemImage> fsi;
        HRESULT hr = CoCreateInstance(CLSID_MsftFileSystemImage, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(fsi.Put()));
        if (FAILED(hr)) {
            Log(L"[错误] 初始化 IMAPIv2 失败: %ls", HResultText(hr).c_str());
            return JobResult::Failed;
        }
        hr = fsi->put_FileSystemsToCreate(FsiFileSystemUDF);
        if (FAILED(hr)) {
            Log(L"[错误] 无法设置 UDF 文件系统: %ls", HResultText(hr).c_str());
            return JobResult::Failed;
        }
        fsi->put_FreeMediaBlocks(0); // 0 = 不限制介质容量

        {
            Bstr label(job.volumeLabel.c_str());
            hr = fsi->put_VolumeName(label);
        }
        if (SUCCEEDED(hr)) {
            Log(L"卷标: %ls", job.volumeLabel.c_str());
        } else {
            Log(L"[警告] 卷标 \"%ls\" 无效（%ls），改用默认卷标 %ls。", job.volumeLabel.c_str(), HResultText(hr).c_str(), kDefaultLabel);
            Bstr label(kDefaultLabel);
            fsi->put_VolumeName(label);
        }

        // ---------- 1. 构建文件系统树 ----------
        Log(L"正在构建文件系统树...");
        SetPhase(Phase::Building, job.totalFiles);
        BuildStats stats;
        {
            ComPtr<IFsiDirectoryItem> root;
            hr = fsi->get_Root(root.Put());
            if (FAILED(hr)) {
                Log(L"[错误] 无法获取 ISO 根目录: %ls", HResultText(hr).c_str());
                return JobResult::Failed;
            }
            for (const SourceItem& item : job.items) {
                if (Cancelled()) break;
                const std::wstring src = ToExtendedPath(item.path);
                if (item.isDir) {
                    ComPtr<IFsiDirectoryItem> dir;
                    hr = CreateIsoDirectory(root.Get(), item.isoName.c_str(), dir);
                    if (FAILED(hr)) {
                        LogProblem(stats.problems, L"[错误] 无法创建目录: %ls — %ls", item.isoName.c_str(), HResultText(hr).c_str());
                        continue;
                    }
                    AddDirectoryToIso(dir.Get(), src, item.isoName, stats);
                } else {
                    AddFileToIso(root.Get(), item.isoName.c_str(), src, item.isoName, item.bytes, stats);
                }
            }
        }
        if (Cancelled()) return JobResult::Cancelled;
        Log(L"文件系统树构建完成：已加入 %zu 个文件（%ls），%zu 个问题，跳过 %zu 个链接目录。", stats.added,
            FormatSize(stats.addedBytes).c_str(), stats.problems, stats.skippedLinks);
        if (stats.added == 0 && job.totalFiles > 0) {
            Log(L"[错误] 没有任何文件被成功加入，任务终止。");
            return JobResult::Failed;
        }

        // ---------- 2. 生成镜像布局 ----------
        Log(L"正在生成镜像结构...");
        SetPhase(Phase::Preparing, 0);
        ComPtr<IFileSystemImageResult> result;
        hr = fsi->CreateResultImage(result.Put());
        if (FAILED(hr)) {
            Log(L"[错误] 生成镜像结构失败: %ls", HResultText(hr).c_str());
            return JobResult::Failed;
        }
        ComPtr<IStream> image;
        hr = result->get_ImageStream(image.Put());
        if (FAILED(hr)) {
            Log(L"[错误] 无法获取镜像数据流: %ls", HResultText(hr).c_str());
            return JobResult::Failed;
        }
        STATSTG stat = {};
        hr = image->Stat(&stat, STATFLAG_NONAME);
        if (FAILED(hr) || stat.cbSize.QuadPart == 0) {
            Log(L"[错误] 无法获取镜像大小: %ls", HResultText(hr).c_str());
            return JobResult::Failed;
        }
        imageSize = stat.cbSize.QuadPart;
        if (stats.addedBytes > 100ull * 1024 * 1024 && imageSize < 10ull * 1024 * 1024) {
            Log(L"[错误] 生成的 ISO 大小异常（仅 %ls），已中止。", FormatSize(imageSize).c_str());
            return JobResult::Failed;
        }

        // ---------- 3. 写入磁盘 ----------
        Log(L"正在写入 ISO（%ls）...", FormatSize(imageSize).c_str());
        const ULONGLONG writeStart = GetTickCount64();
        if (!WriteImage(image.Get(), job.isoPath, imageSize))
            return Cancelled() ? JobResult::Cancelled : JobResult::Failed;
        const ULONGLONG writeMs = GetTickCount64() - writeStart;
        Log(L"ISO 写入完成：%ls，用时 %ls，平均 %ls。", FormatSize(imageSize).c_str(), FormatDuration(writeMs).c_str(),
            FormatRate(imageSize, writeMs).c_str());
        // 离开作用域时释放 IMAPI 对象，关闭它持有的全部源文件句柄
    }

    // ---------- 4. 挂载校验 ----------
    const JobResult result = VerifyIso(job);
    Log(L"任务结束，总用时 %ls。", FormatDuration(GetTickCount64() - jobStart).c_str());
    return result;
}

unsigned __stdcall WorkerThread(void* param) {
    std::unique_ptr<JobParams> job(static_cast<JobParams*>(param));
    JobResult result = JobResult::Failed;
    try {
        result = RunJob(*job);
    } catch (const std::exception&) {
        Log(L"[错误] 内存不足或发生未预期的异常，任务终止。");
    }
    if (result == JobResult::Cancelled) Log(L"任务已取消。");
    SetPhase(Phase::Idle, 0);
    // UI 线程依赖这条消息恢复界面，必须送达
    while (!PostMessageW(g_hWnd, WM_APP_DONE, static_cast<WPARAM>(result), 0) && IsWindow(g_hWnd)) Sleep(50);
    return 0;
}

// ============================================================================
// UI：源列表管理
// ============================================================================

void UpdateStatus() {
    wchar_t buf[256];
    if (g_items.empty())
        StringCchCopyW(buf, ARRAYSIZE(buf), L"请拖入文件 / 文件夹，或点击“添加文件”“添加文件夹”。");
    else
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"共 %zu 项 | 文件总数（含子文件）: %zu | 预估大小: %ls", g_items.size(),
                         g_totalFiles, FormatSize(g_totalBytes).c_str());
    SetWindowTextW(hStatus, buf);
}

std::wstring NormalizePath(const std::wstring& raw) {
    DWORD len = GetFullPathNameW(raw.c_str(), 0, nullptr, nullptr);
    if (len == 0) return std::wstring();
    std::vector<wchar_t> buf(len);
    len = GetFullPathNameW(raw.c_str(), len, buf.data(), nullptr);
    if (len == 0 || len >= buf.size()) return std::wstring();
    std::wstring path(buf.data(), len);
    while (path.size() > 3 && path.back() == L'\\') path.pop_back(); // 保留 "C:\"
    return path;
}

// 驱动器根目录（如 E:\）在 ISO 中以卷标或 "Drive_E" 作为文件夹名
std::wstring DriveRootName(const std::wstring& root) {
    wchar_t label[MAX_PATH + 1] = {};
    std::wstring name;
    if (GetVolumeInformationW(root.c_str(), label, ARRAYSIZE(label), nullptr, nullptr, nullptr, nullptr, 0)) name = label;
    for (wchar_t& c : name)
        if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    if (name.empty()) name = std::wstring(L"Drive_") + root[0];
    return name;
}

// ISO 根目录不允许重名：同名时追加 " (2)"、" (3)"……（文件插在扩展名之前）
std::wstring MakeUniqueIsoName(const std::wstring& base, bool isDir) {
    auto taken = [](const std::wstring& name) {
        return std::any_of(g_items.begin(), g_items.end(), [&](const SourceItem& it) { return EqualsNoCase(it.isoName, name); });
    };
    if (!taken(base)) return base;
    size_t dot = isDir ? std::wstring::npos : base.rfind(L'.');
    if (dot == 0) dot = std::wstring::npos;
    const std::wstring stem = base.substr(0, dot);
    const std::wstring ext = dot == std::wstring::npos ? L"" : base.substr(dot);
    for (int i = 2;; ++i) {
        std::wstring candidate = stem + L" (" + std::to_wstring(i) + L")" + ext;
        if (!taken(candidate)) return candidate;
    }
}

void InsertListItem(const SourceItem& item) {
    LVITEMW lvi = {};
    lvi.mask = LVIF_TEXT;
    lvi.iItem = ListView_GetItemCount(hList);
    lvi.pszText = const_cast<LPWSTR>(item.path.c_str());
    const int index = ListView_InsertItem(hList, &lvi);
    if (index < 0) return;
    const std::wstring count = item.isDir ? std::to_wstring(item.fileCount) : std::wstring(L"文件");
    const std::wstring size = FormatSize(item.bytes);
    ListView_SetItemText(hList, index, 1, const_cast<LPWSTR>(item.isoName.c_str()));
    ListView_SetItemText(hList, index, 2, const_cast<LPWSTR>(count.c_str()));
    ListView_SetItemText(hList, index, 3, const_cast<LPWSTR>(size.c_str()));
}

void AddPaths(const std::vector<std::wstring>& paths) {
    if (g_busy || paths.empty()) return;
    HCURSOR oldCursor = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    SendMessageW(hList, WM_SETREDRAW, FALSE, 0);

    for (const std::wstring& raw : paths) {
        const std::wstring path = NormalizePath(raw);
        if (path.empty()) continue;

        if (std::any_of(g_items.begin(), g_items.end(), [&](const SourceItem& it) { return EqualsNoCase(it.path, path); })) {
            Log(L"[跳过] 已在列表中: %ls", path.c_str());
            continue;
        }
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(ToExtendedPath(path).c_str(), GetFileExInfoStandard, &fad)) {
            Log(L"[跳过] 无法访问: %ls — %ls", path.c_str(), Win32ErrorText(GetLastError()).c_str());
            continue;
        }

        SourceItem item;
        item.path = path;
        item.isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (item.isDir) {
            ScanDirectory(ToExtendedPath(path), item.fileCount, item.bytes);
        } else {
            item.fileCount = 1;
            item.bytes = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }
        const std::wstring baseName = IsDriveRoot(path) ? DriveRootName(path) : std::wstring(PathFindFileNameW(path.c_str()));
        item.isoName = MakeUniqueIsoName(baseName, item.isDir);
        if (item.isoName != baseName)
            Log(L"[提示] ISO 根目录中已有同名项目，%ls 将以 \"%ls\" 写入。", path.c_str(), item.isoName.c_str());

        g_totalFiles += item.fileCount;
        g_totalBytes += item.bytes;
        g_items.push_back(std::move(item));
        InsertListItem(g_items.back());
    }

    SendMessageW(hList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(hList, nullptr, TRUE);
    SetCursor(oldCursor);
    UpdateStatus();
}

void RemoveSelected() {
    if (g_busy) return;
    for (int i = ListView_GetItemCount(hList) - 1; i >= 0; --i) {
        if (!(ListView_GetItemState(hList, i, LVIS_SELECTED) & LVIS_SELECTED)) continue;
        g_totalFiles -= g_items[i].fileCount;
        g_totalBytes -= g_items[i].bytes;
        g_items.erase(g_items.begin() + i);
        ListView_DeleteItem(hList, i);
    }
    UpdateStatus();
}

void ClearItems() {
    if (g_busy) return;
    g_items.clear();
    g_totalFiles = 0;
    g_totalBytes = 0;
    ListView_DeleteAllItems(hList);
    SetWindowTextW(hLog, L"");
    UpdateStatus();
}

// ============================================================================
// UI：文件对话框
// ============================================================================

std::vector<std::wstring> PickSources(HWND owner, bool folders) {
    std::vector<std::wstring> result;
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.Put())))) return result;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    opts |= FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST;
    if (folders) opts |= FOS_PICKFOLDERS;
    dlg->SetOptions(opts);
    dlg->SetTitle(folders ? L"选择要添加的文件夹（可多选）" : L"选择要添加的文件（可多选）");
    if (FAILED(dlg->Show(owner))) return result;

    ComPtr<IShellItemArray> items;
    if (FAILED(dlg->GetResults(items.Put()))) return result;
    DWORD count = 0;
    items->GetCount(&count);
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, item.Put())) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            result.emplace_back(path);
            CoTaskMemFree(path);
        }
    }
    return result;
}

bool PickIsoPath(HWND owner, const std::wstring& defaultName, std::wstring& out) {
    ComPtr<IFileSaveDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.Put())))) return false;
    const COMDLG_FILTERSPEC types[] = {{L"ISO 镜像 (*.iso)", L"*.iso"}, {L"所有文件 (*.*)", L"*.*"}};
    dlg->SetFileTypes(ARRAYSIZE(types), types);
    dlg->SetDefaultExtension(L"iso");
    dlg->SetFileName(defaultName.c_str());
    dlg->SetTitle(L"保存 ISO 镜像");
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (FAILED(dlg->Show(owner))) return false;

    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->GetResult(item.Put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return false;
    out = path;
    CoTaskMemFree(path);
    return true;
}

// ============================================================================
// UI：任务控制与进度显示
// ============================================================================

void SetMarquee(bool on) {
    if (on == g_marquee) return;
    g_marquee = on;
    const LONG_PTR style = GetWindowLongPtrW(hProg, GWL_STYLE);
    if (on) {
        SetWindowLongPtrW(hProg, GWL_STYLE, style | PBS_MARQUEE);
        SendMessageW(hProg, PBM_SETMARQUEE, TRUE, 30);
    } else {
        SendMessageW(hProg, PBM_SETMARQUEE, FALSE, 0);
        SetWindowLongPtrW(hProg, GWL_STYLE, style & ~static_cast<LONG_PTR>(PBS_MARQUEE));
        SendMessageW(hProg, PBM_SETRANGE32, 0, kProgressRange);
    }
}

void SetBusy(bool busy) {
    g_busy = busy;
    for (HWND h : {hBtnAddFiles, hBtnAddFolder, hBtnRemove, hBtnClear, hEditLabel, hChkContent}) EnableWindow(h, !busy);
    SetWindowTextW(hBtnGen, busy ? L"取消" : L"生成 ISO");
    EnableWindow(hBtnGen, TRUE);
    DragAcceptFiles(g_hWnd, !busy);
    if (busy) {
        SetTimer(g_hWnd, IDT_PROGRESS, kProgressIntervalMs, nullptr);
    } else {
        KillTimer(g_hWnd, IDT_PROGRESS);
        SetMarquee(false);
        SendMessageW(hProg, PBM_SETPOS, 0, 0);
    }
}

void RefreshProgress() {
    FlushLog();
    const Phase phase = static_cast<Phase>(g_phase.load());
    const unsigned long long total = g_progTotal;
    const unsigned long long done = std::min<unsigned long long>(g_progDone, total);
    const ULONGLONG elapsed = GetTickCount64() - g_phaseStartTick;

    SetMarquee(phase == Phase::Preparing || phase == Phase::Mounting || phase == Phase::Idle || total == 0);
    if (!g_marquee) SendMessageW(hProg, PBM_SETPOS, static_cast<WPARAM>(done * kProgressRange / total), 0);

    wchar_t buf[256] = {};
    switch (phase) {
    case Phase::Building:
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"正在构建文件系统: %llu / %llu 个文件", done, total);
        break;
    case Phase::Preparing:
        StringCchCopyW(buf, ARRAYSIZE(buf), L"正在生成镜像结构...");
        break;
    case Phase::Writing:
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"正在写入 ISO: %ls / %ls（%ls）", FormatSize(done).c_str(),
                         FormatSize(total).c_str(), FormatRate(done, elapsed).c_str());
        break;
    case Phase::Mounting:
        StringCchCopyW(buf, ARRAYSIZE(buf), L"正在挂载 ISO...");
        break;
    case Phase::Verifying:
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"正在校验: %llu / %llu 个文件", done, total);
        break;
    case Phase::VerifyContent:
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"正在比对内容: %ls / %ls（%ls）", FormatSize(done).c_str(),
                         FormatSize(total).c_str(), FormatRate(done, elapsed).c_str());
        break;
    case Phase::Idle:
        StringCchCopyW(buf, ARRAYSIZE(buf), L"正在准备...");
        break;
    }
    if (g_cancel) {
        std::wstring text = L"[正在取消] ";
        text += buf;
        SetWindowTextW(hStatus, text.c_str());
    } else {
        SetWindowTextW(hStatus, buf);
    }
}

std::wstring CurrentLabel() {
    wchar_t buf[64] = {};
    GetWindowTextW(hEditLabel, buf, ARRAYSIZE(buf));
    std::wstring label(buf);
    label.erase(0, label.find_first_not_of(L' '));
    label.erase(label.find_last_not_of(L' ') + 1);
    return label.empty() ? std::wstring(kDefaultLabel) : label;
}

void OnGenerateClicked() {
    if (g_busy) { // 任务进行中，按钮充当“取消”
        g_cancel = true;
        EnableWindow(hBtnGen, FALSE);
        SetWindowTextW(hBtnGen, L"正在取消...");
        Log(L"用户请求取消，正在停止...");
        return;
    }
    if (g_items.empty()) {
        MessageBoxW(g_hWnd, L"列表为空，请先拖入或添加文件。", L"提示", MB_OK | MB_ICONINFORMATION);
        return;
    }

    const std::wstring label = CurrentLabel();
    std::wstring isoPath;
    if (!PickIsoPath(g_hWnd, label + L".iso", isoPath)) return;

    for (const SourceItem& item : g_items) {
        if (EqualsNoCase(item.path, isoPath) || (item.isDir && IsPathInside(isoPath, item.path))) {
            MessageBoxW(g_hWnd, L"ISO 不能保存在待打包的文件夹内（也不能覆盖待打包的文件），请选择其他位置。", L"保存位置无效",
                        MB_OK | MB_ICONWARNING);
            return;
        }
    }

    auto job = std::make_unique<JobParams>();
    job->isoPath = isoPath;
    job->volumeLabel = label;
    job->items = g_items;
    job->verifyContent = SendMessageW(hChkContent, BM_GETCHECK, 0, 0) == BST_CHECKED;
    job->totalFiles = g_totalFiles;
    job->totalBytes = g_totalBytes;

    g_cancel = false;
    SetPhase(Phase::Idle, 0);
    SetBusy(true);
    RefreshProgress();

    const uintptr_t thread = _beginthreadex(nullptr, kWorkerStackSize, WorkerThread, job.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) {
        Log(L"[错误] 无法启动工作线程。");
        SetBusy(false);
        UpdateStatus();
        return;
    }
    job.release(); // 所有权已转交工作线程
    g_hWorker = reinterpret_cast<HANDLE>(thread);
}

void OnJobDone(JobResult result) {
    if (g_hWorker) {
        WaitForSingleObject(g_hWorker, INFINITE);
        CloseHandle(g_hWorker);
        g_hWorker = nullptr;
    }
    FlushLog();
    SetBusy(false);
    UpdateStatus();

    if (g_closeAfterJob) {
        DestroyWindow(g_hWnd);
        return;
    }
    switch (result) {
    case JobResult::Success:
        MessageBoxW(g_hWnd, L"ISO 生成并校验成功！", L"成功", MB_OK | MB_ICONINFORMATION);
        break;
    case JobResult::VerifyFailed:
        MessageBoxW(g_hWnd, L"ISO 已生成，但校验发现问题，请查看日志。", L"校验失败", MB_OK | MB_ICONERROR);
        break;
    case JobResult::NotVerified:
        MessageBoxW(g_hWnd, L"ISO 已生成，但未能挂载校验，请查看日志。", L"未校验", MB_OK | MB_ICONWARNING);
        break;
    case JobResult::Failed:
        MessageBoxW(g_hWnd, L"ISO 生成失败，请查看日志。", L"失败", MB_OK | MB_ICONERROR);
        break;
    case JobResult::Cancelled:
        break;
    }
}

// ============================================================================
// UI：窗口布局（随窗口大小与 DPI 自适应）
// ============================================================================

// 动态获取较新系统才有的 user32 函数（经 void(*)() 中转以避免函数指针类型转换告警）
using GenericProc = void (*)();
GenericProc GetUser32Proc(const char* name) {
    return reinterpret_cast<GenericProc>(GetProcAddress(GetModuleHandleW(L"user32.dll"), name));
}

UINT QueryWindowDpi(HWND hWnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const auto getDpiForWindow =
        reinterpret_cast<GetDpiForWindowFn>(GetUser32Proc("GetDpiForWindow"));
    if (getDpiForWindow && hWnd) {
        if (UINT dpi = getDpiForWindow(hWnd)) return dpi;
    }
    HDC dc = GetDC(nullptr);
    const UINT dpi = static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSY));
    ReleaseDC(nullptr, dc);
    return dpi ? dpi : 96;
}

BOOL CALLBACK SetFontProc(HWND hWnd, LPARAM font) {
    SendMessageW(hWnd, WM_SETFONT, static_cast<WPARAM>(font), TRUE);
    return TRUE;
}

void ApplyFont() {
    NONCLIENTMETRICSW ncm = {};
    ncm.cbSize = sizeof(ncm);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    LOGFONTW lf = ncm.lfMessageFont; // 系统界面字体（中文系统为微软雅黑 UI）
    lf.lfHeight = -MulDiv(9, static_cast<int>(g_dpi), 72);
    HFONT font = CreateFontIndirectW(&lf);
    if (!font) return;
    EnumChildWindows(g_hWnd, SetFontProc, reinterpret_cast<LPARAM>(font));
    if (g_font) DeleteObject(g_font);
    g_font = font;
}

void Layout() {
    RECT rc;
    GetClientRect(g_hWnd, &rc);
    const int W = rc.right, H = rc.bottom;
    const int margin = S(10), gap = S(8), btnH = S(28), textH = S(20), progH = S(16);
    const int innerW = std::max(0, W - 2 * margin);

    const int fixedH = margin + gap + btnH + gap + btnH + gap + textH + S(4) + progH + gap + margin;
    const int flexH = std::max(S(160), H - fixedH);
    const int listH = flexH * 55 / 100;

    int y = margin;
    MoveWindow(hList, margin, y, innerW, listH, TRUE);
    y += listH + gap;

    // 第一行按钮：列表操作
    const int btnW = S(110);
    int x = margin;
    for (HWND h : {hBtnAddFiles, hBtnAddFolder, hBtnRemove, hBtnClear}) {
        MoveWindow(h, x, y, btnW, btnH, TRUE);
        x += btnW + gap;
    }
    y += btnH + gap;

    // 第二行：卷标、选项、生成按钮
    const int lblW = S(52), editW = S(170), genW = S(130);
    x = margin;
    MoveWindow(hLblLabel, x, y + (btnH - textH) / 2 + S(2), lblW, textH, TRUE);
    x += lblW;
    MoveWindow(hEditLabel, x, y + S(2), editW, btnH - S(4), TRUE);
    x += editW + S(16);
    MoveWindow(hChkContent, x, y, std::max(0, W - margin - genW - gap - x), btnH, TRUE);
    MoveWindow(hBtnGen, W - margin - genW, y, genW, btnH, TRUE);
    y += btnH + gap;

    MoveWindow(hStatus, margin, y, innerW, textH, TRUE);
    y += textH + S(4);
    MoveWindow(hProg, margin, y, innerW, progH, TRUE);
    y += progH + gap;
    MoveWindow(hLog, margin, y, innerW, std::max(0, H - margin - y), TRUE);

    // 列宽：源路径列占满剩余宽度
    const int colName = S(150), colCount = S(70), colSize = S(90);
    const int colPath = std::max(S(150), innerW - colName - colCount - colSize - S(24));
    ListView_SetColumnWidth(hList, 0, colPath);
    ListView_SetColumnWidth(hList, 1, colName);
    ListView_SetColumnWidth(hList, 2, colCount);
    ListView_SetColumnWidth(hList, 3, colSize);
}

HWND CreateChild(const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD exStyle = 0) {
    return CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_hWnd,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_hInst, nullptr);
}

void CreateControls() {
    hList = CreateChild(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS, IDC_LISTVIEW, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(hList, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    const wchar_t* const columns[] = {L"源路径", L"ISO 中的名称", L"文件数", L"大小"};
    for (int i = 0; i < 4; ++i) {
        LVCOLUMNW col = {};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        col.fmt = i >= 2 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        col.cx = 100;
        col.pszText = const_cast<LPWSTR>(columns[i]);
        ListView_InsertColumn(hList, i, &col);
    }

    hBtnAddFiles = CreateChild(L"BUTTON", L"添加文件...", WS_TABSTOP | BS_PUSHBUTTON, IDC_BTN_ADD_FILES);
    hBtnAddFolder = CreateChild(L"BUTTON", L"添加文件夹...", WS_TABSTOP | BS_PUSHBUTTON, IDC_BTN_ADD_FOLDER);
    hBtnRemove = CreateChild(L"BUTTON", L"移除所选", WS_TABSTOP | BS_PUSHBUTTON, IDC_BTN_REMOVE);
    hBtnClear = CreateChild(L"BUTTON", L"清空列表", WS_TABSTOP | BS_PUSHBUTTON, IDC_BTN_CLEAR);

    hLblLabel = CreateChild(L"STATIC", L"卷标：", SS_LEFT, IDC_LBL_LABEL);
    hEditLabel = CreateChild(L"EDIT", kDefaultLabel, WS_TABSTOP | ES_AUTOHSCROLL, IDC_EDIT_LABEL, WS_EX_CLIENTEDGE);
    SendMessageW(hEditLabel, EM_LIMITTEXT, 32, 0);
    hChkContent = CreateChild(L"BUTTON", L"逐字节比对内容（更可靠，耗时约翻倍）", WS_TABSTOP | BS_AUTOCHECKBOX, IDC_CHK_CONTENT);
    hBtnGen = CreateChild(L"BUTTON", L"生成 ISO", WS_TABSTOP | BS_PUSHBUTTON, IDC_BTN_GENERATE);

    hStatus = CreateChild(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, IDC_STATUS);
    hProg = CreateChild(PROGRESS_CLASSW, L"", PBS_SMOOTH, IDC_PROGRESS);
    SendMessageW(hProg, PBM_SETRANGE32, 0, kProgressRange);
    hLog = CreateChild(L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, IDC_LOGBOX, WS_EX_CLIENTEDGE);
    SendMessageW(hLog, EM_SETLIMITTEXT, 0, 0); // 解除默认 32K 字符上限，避免长日志被截断
}

bool IsProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation = {};
    DWORD size = 0;
    const bool elevated = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) && elevation.TokenIsElevated;
    CloseHandle(token);
    return elevated;
}

// ============================================================================
// 窗口过程
// ============================================================================

LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        g_hWnd = hWnd;
        g_dpi = QueryWindowDpi(hWnd);
        CreateControls();
        ApplyFont();
        Layout();
        UpdateStatus();

        // 以管理员身份运行时，UIPI 默认会拦截来自普通权限资源管理器的拖放消息，需要显式放行
        ChangeWindowMessageFilterEx(hWnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hWnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hWnd, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
        DragAcceptFiles(hWnd, TRUE);

        if (!IsProcessElevated())
            Log(L"[警告] 当前未以管理员身份运行：可以生成 ISO，但挂载校验会失败。");
        return 0;
    }

    case WM_SIZE:
        Layout();
        return 0;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = S(680);
        mmi->ptMinTrackSize.y = S(480);
        return 0;
    }

    case WM_DPICHANGED: {
        g_dpi = HIWORD(wParam);
        ApplyFont();
        const RECT* r = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hWnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        return 0;
    }

    case WM_CTLCOLORSTATIC:
        // 只读编辑框默认是灰底，日志框改为白底更易阅读
        if (reinterpret_cast<HWND>(lParam) == hLog) {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        break;

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        std::vector<std::wstring> paths;
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0); // 不受 MAX_PATH 限制
            std::vector<wchar_t> buf(len + 1);
            if (DragQueryFileW(drop, i, buf.data(), len + 1)) paths.emplace_back(buf.data());
        }
        DragFinish(drop);
        AddPaths(paths);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_ADD_FILES:
            AddPaths(PickSources(hWnd, false));
            break;
        case IDC_BTN_ADD_FOLDER:
            AddPaths(PickSources(hWnd, true));
            break;
        case IDC_BTN_REMOVE:
            RemoveSelected();
            break;
        case IDC_BTN_CLEAR:
            ClearItems();
            break;
        case IDC_BTN_GENERATE:
            OnGenerateClicked();
            break;
        }
        return 0;

    case WM_NOTIFY: {
        const NMHDR* hdr = reinterpret_cast<const NMHDR*>(lParam);
        if (hdr->hwndFrom == hList && hdr->code == LVN_KEYDOWN) {
            const NMLVKEYDOWN* key = reinterpret_cast<const NMLVKEYDOWN*>(lParam);
            if (key->wVKey == VK_DELETE)
                RemoveSelected();
            else if (key->wVKey == 'A' && GetKeyState(VK_CONTROL) < 0)
                ListView_SetItemState(hList, -1, LVIS_SELECTED, LVIS_SELECTED);
        }
        break;
    }

    case WM_TIMER:
        if (wParam == IDT_PROGRESS) RefreshProgress();
        return 0;

    case WM_APP_LOG:
        FlushLog();
        return 0;

    case WM_APP_DONE:
        OnJobDone(static_cast<JobResult>(wParam));
        return 0;

    case WM_CLOSE:
        if (g_busy) {
            const int answer = MessageBoxW(hWnd, L"任务正在进行中，确定要取消并退出吗？", L"确认退出", MB_YESNO | MB_ICONQUESTION);
            if (answer != IDYES) return 0;
            if (g_busy) { // 消息框有自己的消息循环，任务可能已在此期间结束
                g_closeAfterJob = true;
                if (!g_cancel) OnGenerateClicked(); // 触发取消；工作线程结束后自动关闭窗口
                return 0;
            }
        }
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        if (g_font) DeleteObject(g_font);
        g_font = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, message, wParam, lParam);
}

// 未嵌入清单时的兜底：在运行时声明 DPI 感知
void EnableDpiAwareness() {
    using SetContextFn = BOOL(WINAPI*)(HANDLE);
    if (auto setContext = reinterpret_cast<SetContextFn>(GetUser32Proc("SetProcessDpiAwarenessContext"))) {
        if (setContext(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)))) return; // PER_MONITOR_AWARE_V2
        if (GetLastError() == ERROR_ACCESS_DENIED) return;                         // 清单已设置
    }
    SetProcessDPIAware();
}

} // namespace

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int nCmdShow) {
    g_hInst = hInstance;
    EnableDpiAwareness();
    ComInit com; // 文件对话框需要 STA

    INITCOMMONCONTROLSEX icex = {sizeof(icex), ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icex);

    WNDCLASSEXW wcex = {};
    wcex.cbSize = sizeof(wcex);
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = hInstance;
    wcex.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcex.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wcex.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wcex)) return 1;

    g_dpi = QueryWindowDpi(nullptr); // 用于计算初始窗口大小
    HWND hWnd = CreateWindowExW(0, kWindowClass, L"WinIsoForge — UDF ISO 生成与校验", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, S(780), S(620), nullptr, nullptr, hInstance, nullptr);
    if (!hWnd) return 1;
    ShowWindow(hWnd, nCmdShow);
    UpdateWindow(hWnd);

    // 支持命令行传入路径（例如把文件夹拖到 exe 图标上，或通过“发送到”菜单）
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        std::vector<std::wstring> paths;
        for (int i = 1; i < argc; ++i) paths.emplace_back(argv[i]);
        LocalFree(argv);
        AddPaths(paths);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hWnd, &msg)) { // 支持 Tab 键在控件间切换
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}
