#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS

#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <imapi2.h>
#include <imapi2fs.h>
#include <imapi2error.h>
#include <wincrypt.h>
#include <strsafe.h>
#include <vector>
#include <string>
#include <algorithm>
#include <process.h>
#include <iostream>

// 引入库
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")

// UI 控件 ID
#define IDC_LISTVIEW     1001
#define IDC_BTN_GENERATE 1002
#define IDC_PROGRESS     1003
#define IDC_LOGBOX       1004
#define IDC_STATUS       1005
#define IDC_EDIT_LABEL   1006 
#define IDC_LBL_LABEL    1007
#define IDC_BTN_CLEAR    1008 

// 传递给工作线程的参数结构
struct ThreadParams {
    wchar_t isoPath[MAX_PATH];
    wchar_t volumeLabel[64];
};

// 全局变量
HINSTANCE hInst;
HWND hList, hBtnGen, hBtnClear, hProg, hLog, hStatus, hEditLabel;
std::vector<std::wstring> g_fileList;
unsigned long long g_totalSize = 0;
size_t g_totalFileCount = 0; // 包含子文件的总数
size_t g_verifiedCount = 0;  // 已验证文件数
bool g_isProcessing = false;

// 日志输出
void Log(LPCWSTR format, ...) {
    WCHAR buffer[2048];
    va_list args;
    va_start(args, format);
    StringCchVPrintfW(buffer, 2048, format, args);
    va_end(args);

    int len = GetWindowTextLength(hLog);
    SendMessage(hLog, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessage(hLog, EM_REPLACESEL, 0, (LPARAM)buffer);
    SendMessage(hLog, EM_REPLACESEL, 0, (LPARAM)L"\r\n");
}

// 递归统计文件夹信息
void GetDirectoryStats(const std::wstring& path, size_t& fileCount, unsigned long long& totalSize) {
    WIN32_FIND_DATAW ffd;
    std::wstring searchPath = path + L"\\*";
    HANDLE hFind = FindFirstFileW(searchPath.c_str(), &ffd);

    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        if (wcscmp(ffd.cFileName, L".") != 0 && wcscmp(ffd.cFileName, L"..") != 0) {
            if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                GetDirectoryStats(path + L"\\" + ffd.cFileName, fileCount, totalSize);
            }
            else {
                fileCount++;
                LARGE_INTEGER filesize;
                filesize.LowPart = ffd.nFileSizeLow;
                filesize.HighPart = ffd.nFileSizeHigh;
                totalSize += filesize.QuadPart;
            }
        }
    } while (FindNextFileW(hFind, &ffd) != 0);

    FindClose(hFind);
}

// 获取单文件大小
unsigned long long GetFileSizePath(LPCWSTR path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
        return 0;
    LARGE_INTEGER size;
    size.HighPart = fad.nFileSizeHigh;
    size.LowPart = fad.nFileSizeLow;
    return size.QuadPart;
}

// 更新状态栏
void UpdateStatus() {
    WCHAR statusBuf[256];
    double sizeMB = (double)g_totalSize / 1024.0 / 1024.0;
    if (sizeMB > 1024.0) {
        swprintf_s(statusBuf, L"总文件数(含子文件): %zu | 预估大小: %.2f GB", g_totalFileCount, sizeMB / 1024.0);
    }
    else {
        swprintf_s(statusBuf, L"总文件数(含子文件): %zu | 预估大小: %.2f MB", g_totalFileCount, sizeMB);
    }
    SetWindowTextW(hStatus, statusBuf);
}

// SHA1 哈希计算
bool CalculateSHA1(LPCWSTR filepath, std::string& outHash) {
    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    HANDLE hFile = INVALID_HANDLE_VALUE;
    bool result = false;
    BYTE buffer[64 * 1024];
    DWORD bytesRead = 0;
    BYTE rgbHash[20];
    DWORD cbHash = 20;
    CHAR hexHash[41];

    // 允许共享读，防止文件被锁
    hFile = CreateFileW(filepath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    if (CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(hProv, CALG_SHA1, 0, 0, &hHash)) {
            while (ReadFile(hFile, buffer, sizeof(buffer), &bytesRead, NULL) && bytesRead > 0) {
                CryptHashData(hHash, buffer, bytesRead, 0);
            }
            if (CryptGetHashParam(hHash, HP_HASHVAL, rgbHash, &cbHash, 0)) {
                for (DWORD i = 0; i < cbHash; i++) {
                    sprintf(&hexHash[i * 2], "%02x", rgbHash[i]);
                }
                outHash = hexHash;
                result = true;
            }
            CryptDestroyHash(hHash);
        }
        CryptReleaseContext(hProv, 0);
    }
    CloseHandle(hFile);
    return result;
}

// 处理拖放
void HandleDrop(HDROP hDrop) {
    if (g_isProcessing) {
        MessageBox(NULL, L"正在处理任务，请稍候...", L"忙碌", MB_OK);
        return;
    }

    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, NULL, 0);
    WCHAR buffer[MAX_PATH];

    HCURSOR hOldCursor = SetCursor(LoadCursor(NULL, IDC_WAIT));

    for (UINT i = 0; i < count; i++) {
        if (DragQueryFileW(hDrop, i, buffer, MAX_PATH)) {
            bool exists = false;
            for (const auto& f : g_fileList) {
                if (f == buffer) { exists = true; break; }
            }

            if (!exists) {
                g_fileList.push_back(buffer);
                LVITEMW lvi = { 0 };
                lvi.mask = LVIF_TEXT;
                lvi.iItem = ListView_GetItemCount(hList);
                lvi.pszText = buffer;
                ListView_InsertItem(hList, &lvi);

                DWORD attrs = GetFileAttributesW(buffer);
                if (attrs != INVALID_FILE_ATTRIBUTES) {
                    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                        GetDirectoryStats(buffer, g_totalFileCount, g_totalSize);
                    }
                    else {
                        g_totalFileCount++;
                        g_totalSize += GetFileSizePath(buffer);
                    }
                }
            }
        }
    }

    SetCursor(hOldCursor);
    DragFinish(hDrop);
    UpdateStatus();
}

// PowerShell 挂载
wchar_t MountISO(LPCWSTR isoPath) {
    Log(L"正在挂载 ISO (PowerShell)...");

    std::wstring cmd = L"powershell.exe -Command \"Mount-DiskImage -ImagePath '";
    cmd += isoPath;
    cmd += L"' -StorageType ISO -PassThru | Get-Volume | Select-Object -ExpandProperty DriveLetter\"";

    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE hRead, hWrite;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return 0;

    STARTUPINFOW si = { sizeof(STARTUPINFOW) };
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, &cmd[0], NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(hRead);
        CloseHandle(hWrite);
        Log(L"无法启动 PowerShell");
        return 0;
    }

    CloseHandle(hWrite);

    char buffer[128];
    DWORD bytesRead;
    std::string output = "";
    while (ReadFile(hRead, buffer, sizeof(buffer) - 1, &bytesRead, NULL) && bytesRead > 0) {
        buffer[bytesRead] = 0;
        output += buffer;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hRead);

    for (char c : output) {
        if (c >= 'A' && c <= 'Z') return (wchar_t)c;
    }

    Log(L"挂载失败。PowerShell 输出: %S", output.c_str());
    return 0;
}

void DismountISO(LPCWSTR isoPath) {
    std::wstring cmd = L"powershell.exe -Command \"Dismount-DiskImage -ImagePath '";
    cmd += isoPath;
    cmd += L"'\"";

    STARTUPINFOW si = { sizeof(STARTUPINFOW) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;

    if (CreateProcessW(NULL, &cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        Log(L"已卸载 ISO。");
    }
}

// 辅助函数：手动递归添加文件和目录
HRESULT AddDirectoryToIso(IFsiDirectoryItem* pDirItem, const std::wstring& sourcePath) {
    WIN32_FIND_DATAW ffd;
    std::wstring searchPath = sourcePath + L"\\*";
    HANDLE hFind = FindFirstFileW(searchPath.c_str(), &ffd);

    if (hFind == INVALID_HANDLE_VALUE) {
        Log(L"[警告] 无法访问目录: %s", sourcePath.c_str());
        return S_OK;
    }

    HRESULT hr = S_OK;
    do {
        if (wcscmp(ffd.cFileName, L".") != 0 && wcscmp(ffd.cFileName, L"..") != 0) {
            BSTR bstrName = SysAllocString(ffd.cFileName);

            if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                // 是目录
                hr = pDirItem->AddDirectory(bstrName);
                if (SUCCEEDED(hr)) {
                    IFsiItem* pItem = NULL;
                    if (SUCCEEDED(pDirItem->get_Item(bstrName, &pItem))) {
                        IFsiDirectoryItem* pSubDir = NULL;
                        if (SUCCEEDED(pItem->QueryInterface(__uuidof(IFsiDirectoryItem), (void**)&pSubDir))) {
                            std::wstring nextSourcePath = sourcePath + L"\\" + ffd.cFileName;
                            AddDirectoryToIso(pSubDir, nextSourcePath);
                            pSubDir->Release();
                        }
                        pItem->Release();
                    }
                }
                else {
                    Log(L"[错误] 创建目录失败: %s (0x%x)", ffd.cFileName, hr);
                }
            }
            else {
                // 是文件
                std::wstring filePath = sourcePath + L"\\" + ffd.cFileName;
                IStream* dataStream = NULL;

                // 允许共享读取
                if (SUCCEEDED(SHCreateStreamOnFileEx(filePath.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, NULL, &dataStream))) {
                    hr = pDirItem->AddFile(bstrName, dataStream);
                    if (FAILED(hr)) {
                        Log(L"[错误] 添加文件失败: %s (0x%x)", ffd.cFileName, hr);
                    }
                    dataStream->Release();
                }
                else {
                    Log(L"[严重警告] 无法读取文件流: %s (可能被占用或无权限)", filePath.c_str());
                }
            }
            SysFreeString(bstrName);
        }
    } while (FindNextFileW(hFind, &ffd) != 0);

    FindClose(hFind);
    return S_OK;
}

// 新增：递归验证函数
void VerifyRecursive(const std::wstring& srcPath, const std::wstring& destRoot, int& errors, int& checked) {
    WIN32_FIND_DATAW ffd;
    std::wstring searchPath = srcPath + L"\\*";
    HANDLE hFind = FindFirstFileW(searchPath.c_str(), &ffd);

    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        if (wcscmp(ffd.cFileName, L".") != 0 && wcscmp(ffd.cFileName, L"..") != 0) {
            // 构建源路径和目标路径
            std::wstring currentSrc = srcPath + L"\\" + ffd.cFileName;
            std::wstring currentDest = destRoot + L"\\" + ffd.cFileName;

            if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                // 递归检查子目录
                if (GetFileAttributesW(currentDest.c_str()) == INVALID_FILE_ATTRIBUTES) {
                    Log(L"[校验失败] 目录缺失: %s", currentDest.c_str());
                    errors++;
                }
                else {
                    VerifyRecursive(currentSrc, currentDest, errors, checked);
                }
            }
            else {
                // 检查文件
                checked++;
                g_verifiedCount++;

                // 进度更新 (每50个文件更新一次UI，防止太卡)
                if (g_totalFileCount > 0 && (g_verifiedCount % 50 == 0)) {
                    int percent = (int)((g_verifiedCount * 100) / g_totalFileCount);
                    PostMessage(hProg, PBM_SETPOS, percent, 0);

                    // 状态栏闪烁更新
                    WCHAR statusBuf[128];
                    swprintf_s(statusBuf, L"正在验证: %zu / %zu", g_verifiedCount, g_totalFileCount);
                    SetWindowTextW(hStatus, statusBuf);
                }

                if (GetFileAttributesW(currentDest.c_str()) == INVALID_FILE_ATTRIBUTES) {
                    Log(L"[校验失败] 文件缺失: %s", ffd.cFileName);
                    errors++;
                    continue;
                }

                // 修复：使用 ULARGE_INTEGER 正确构建 64 位文件大小，防止大文件被截断
                ULARGE_INTEGER ulFileSize;
                ulFileSize.LowPart = ffd.nFileSizeLow;
                ulFileSize.HighPart = ffd.nFileSizeHigh;
                unsigned long long srcSize = ulFileSize.QuadPart;

                unsigned long long destSize = GetFileSizePath(currentDest.c_str());

                if (srcSize != destSize) {
                    Log(L"[校验失败] 大小不符: %s (Src:%llu, Dest:%llu)", ffd.cFileName, srcSize, destSize);
                    errors++;
                    continue;
                }
            }
        }
    } while (FindNextFileW(hFind, &ffd) != 0);

    FindClose(hFind);
}

// 核心工作线程
unsigned __stdcall WorkerThread(void* pParam) {
    ThreadParams* params = (ThreadParams*)pParam;
    std::wstring isoPath = params->isoPath;
    std::wstring volumeLabel = params->volumeLabel;
    delete params;

    // 提前声明所有变量以避免 goto 跳过初始化
    IFileSystemImage* pFsi = NULL;
    IFileSystemImageResult* pResult = NULL;
    IStream* pStream = NULL;
    IFsiDirectoryItem* pRoot = NULL;
    BSTR bstrVolName = NULL;
    HRESULT hr = S_OK;
    wchar_t driveLetter = 0;
    STATSTG stat;
    unsigned long long totalBytes = 0;
    unsigned long long copiedBytes = 0;
    HANDLE hIsoFile = INVALID_HANDLE_VALUE;
    BYTE* buffer = NULL;
    ULONG read = 0;
    DWORD written = 0;
    int errors = 0;
    int checked = 0;

    g_isProcessing = true;
    g_verifiedCount = 0; // 重置验证计数
    EnableWindow(hBtnGen, FALSE);
    EnableWindow(hBtnClear, FALSE);
    EnableWindow(hEditLabel, FALSE);

    CoInitialize(NULL);

    hr = CoCreateInstance(CLSID_MsftFileSystemImage, NULL, CLSCTX_ALL, __uuidof(IFileSystemImage), (void**)&pFsi);
    if (FAILED(hr)) { Log(L"初始化 IMAPI 失败: 0x%x", hr); goto Cleanup; }

    hr = pFsi->put_FileSystemsToCreate((FsiFileSystems)(FsiFileSystemUDF));
    if (FAILED(hr)) { Log(L"无法设置 UDF 格式"); goto Cleanup; }

    hr = pFsi->put_FreeMediaBlocks(0);

    if (volumeLabel.empty()) volumeLabel = L"MyDataBackup";
    Log(L"设置卷标: %s", volumeLabel.c_str());
    bstrVolName = SysAllocString(volumeLabel.c_str());
    hr = pFsi->put_VolumeName(bstrVolName);
    SysFreeString(bstrVolName);

    Log(L"正在构建文件系统树 (手动遍历模式)...");

    hr = pFsi->get_Root(&pRoot);
    if (FAILED(hr)) goto Cleanup;

    for (const auto& path : g_fileList) {
        DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) continue;

        WCHAR* pName = PathFindFileNameW(path.c_str());
        BSTR bstrName = SysAllocString(pName);

        if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            Log(L"处理根目录: %s", pName);
            hr = pRoot->AddDirectory(bstrName);
            if (SUCCEEDED(hr)) {
                IFsiItem* pItem = NULL;
                if (SUCCEEDED(pRoot->get_Item(bstrName, &pItem))) {
                    IFsiDirectoryItem* pSubDir = NULL;
                    if (SUCCEEDED(pItem->QueryInterface(__uuidof(IFsiDirectoryItem), (void**)&pSubDir))) {
                        AddDirectoryToIso(pSubDir, path);
                        pSubDir->Release();
                    }
                    pItem->Release();
                }
            }
            else {
                Log(L"无法创建根目录: %s", pName);
            }
        }
        else {
            Log(L"添加根文件: %s", pName);
            IStream* dataStream = NULL;
            if (SUCCEEDED(SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, NULL, &dataStream))) {
                hr = pRoot->AddFile(bstrName, dataStream);
                dataStream->Release();
            }
            else {
                Log(L"无法读取文件: %s", path.c_str());
            }
        }

        SysFreeString(bstrName);
    }
    pRoot->Release();
    pRoot = NULL;

    Log(L"正在生成 ISO 镜像 (这可能需要较长时间)...");
    SendMessage(hProg, PBM_SETMARQUEE, TRUE, 0);

    hr = pFsi->CreateResultImage(&pResult);
    if (FAILED(hr)) {
        Log(L"生成镜像结构失败: 0x%x", hr);
        goto Cleanup;
    }

    hr = pResult->get_ImageStream(&pStream);
    if (FAILED(hr)) goto Cleanup;

    // 预检大小
    pStream->Stat(&stat, STATFLAG_NONAME);
    totalBytes = stat.cbSize.QuadPart;

    if (g_totalSize > 100 * 1024 * 1024 && totalBytes < 10 * 1024 * 1024) {
        Log(L"[严重错误] 生成的 ISO 大小异常 (仅 %.2f MB)。", (double)totalBytes / 1024.0 / 1024.0);
        MessageBox(NULL, L"生成的 ISO 似乎是空的！请检查日志。", L"生成失败", MB_OK | MB_ICONERROR);
        goto Cleanup;
    }

    {
        Log(L"写入磁盘: %s", isoPath.c_str());
        hIsoFile = CreateFileW(isoPath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hIsoFile == INVALID_HANDLE_VALUE) { Log(L"无法创建目标文件"); goto Cleanup; }

        buffer = new BYTE[1024 * 1024]; // 1MB 写入缓冲

        SendMessage(hProg, PBM_SETMARQUEE, FALSE, 0);

        while (true) {
            hr = pStream->Read(buffer, 1024 * 1024, &read);
            if (FAILED(hr) || read == 0) break;

            WriteFile(hIsoFile, buffer, read, &written, NULL);
            copiedBytes += read;

            if (totalBytes > 0) {
                int percent = (int)((copiedBytes * 100) / totalBytes);
                SendMessage(hProg, PBM_SETPOS, percent, 0);
            }
        }

        delete[] buffer;
        buffer = NULL;
        CloseHandle(hIsoFile);
        Log(L"ISO 生成完成。大小: %.2f GB", (double)totalBytes / 1024.0 / 1024.0 / 1024.0);
    }

    // 验证阶段
    Log(L"=== 开始验证流程 (深度递归) ===");
    SendMessage(hProg, PBM_SETPOS, 0, 0); // 重置进度条

    driveLetter = MountISO(isoPath.c_str());
    if (driveLetter == 0) {
        Log(L"验证终止：无法挂载 ISO");
    }
    else {
        Log(L"ISO 已挂载为 %c:", driveLetter);

        for (const auto& srcPath : g_fileList) {
            WCHAR* pName = PathFindFileNameW(srcPath.c_str());
            WCHAR destPath[MAX_PATH];
            swprintf_s(destPath, L"%c:\\%s", driveLetter, pName);

            DWORD attrs = GetFileAttributesW(srcPath.c_str());
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                Log(L"正在验证目录内容: %s", pName);
                VerifyRecursive(srcPath, destPath, errors, checked);
            }
            else {
                checked++;
                g_verifiedCount++;

                // 根文件进度更新
                if (g_totalFileCount > 0) {
                    int percent = (int)((g_verifiedCount * 100) / g_totalFileCount);
                    SendMessage(hProg, PBM_SETPOS, percent, 0);
                }

                if (GetFileAttributesW(destPath) == INVALID_FILE_ATTRIBUTES) {
                    Log(L"[校验失败] 根文件缺失: %s", pName);
                    errors++;
                }
                else {
                    unsigned long long s1 = GetFileSizePath(srcPath.c_str());
                    unsigned long long s2 = GetFileSizePath(destPath);
                    if (s1 != s2) {
                        Log(L"[校验失败] 大小不符: %s", pName);
                        errors++;
                    }
                }
            }
        }

        // 关键修改：无论验证成功还是失败，先卸载 ISO，再弹窗，确保清理工作不被阻塞
        DismountISO(isoPath.c_str());

        if (errors == 0) {
            Log(L"验证成功！共检查了 %d 个文件/子文件。", checked);
            MessageBox(GetForegroundWindow(), L"ISO生成并验证成功！", L"成功", MB_OK | MB_ICONINFORMATION);
        }
        else {
            Log(L"验证完成，发现 %d 个错误。", errors);
            MessageBox(GetForegroundWindow(), L"验证有误，请查看日志。", L"失败", MB_OK | MB_ICONERROR);
        }
    }

Cleanup:
    if (buffer) delete[] buffer;
    if (pStream) pStream->Release();
    if (pResult) pResult->Release();
    if (pFsi) pFsi->Release();
    CoUninitialize();

    g_isProcessing = false;
    EnableWindow(hBtnGen, TRUE);
    EnableWindow(hBtnClear, TRUE);
    EnableWindow(hEditLabel, TRUE);
    SendMessage(hProg, PBM_SETPOS, 0, 0);
    UpdateStatus(); // 恢复显示总文件数
    return 0;
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
    {
        // 创建字体 (微软雅黑)
        HFONT hFont = CreateFontW(18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
            DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei");

        // 1. 文件列表 (Top)
        hList = CreateWindowW(WC_LISTVIEW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER | LVS_REPORT,
            10, 10, 560, 200, hWnd, (HMENU)IDC_LISTVIEW, hInst, NULL);
        ListView_SetExtendedListViewStyle(hList, LVS_EX_FULLROWSELECT);

        LVCOLUMNW lvc;
        lvc.mask = LVCF_TEXT | LVCF_WIDTH;
        lvc.pszText = (LPWSTR)L"文件路径";
        lvc.cx = 540;
        ListView_InsertColumn(hList, 0, &lvc);

        // 2. 卷标设置 (Middle)
        CreateWindowW(L"STATIC", L"卷标 (Label):", WS_CHILD | WS_VISIBLE,
            10, 225, 100, 20, hWnd, (HMENU)IDC_LBL_LABEL, hInst, NULL);

        hEditLabel = CreateWindowW(L"EDIT", L"MyDataBackup", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
            110, 222, 150, 24, hWnd, (HMENU)IDC_EDIT_LABEL, hInst, NULL);
        SendMessage(hEditLabel, EM_LIMITTEXT, 30, 0); // 限制长度

        // 3. 按钮区域 (Middle Right)
        hBtnClear = CreateWindowW(L"BUTTON", L"清空列表", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            300, 220, 100, 30, hWnd, (HMENU)IDC_BTN_CLEAR, hInst, NULL);

        hBtnGen = CreateWindowW(L"BUTTON", L"生成 ISO", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            420, 220, 150, 30, hWnd, (HMENU)IDC_BTN_GENERATE, hInst, NULL);

        // 4. 进度与状态 (Bottom)
        hStatus = CreateWindowW(L"STATIC", L"请拖入文件...", WS_CHILD | WS_VISIBLE,
            10, 260, 560, 20, hWnd, (HMENU)IDC_STATUS, hInst, NULL);

        hProg = CreateWindowW(PROGRESS_CLASS, L"", WS_CHILD | WS_VISIBLE,
            10, 285, 560, 20, hWnd, (HMENU)IDC_PROGRESS, hInst, NULL);

        hLog = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            10, 315, 560, 135, hWnd, (HMENU)IDC_LOGBOX, hInst, NULL);

        // 应用字体
        EnumChildWindows(hWnd, [](HWND hwnd, LPARAM lparam) -> BOOL {
            SendMessage(hwnd, WM_SETFONT, (WPARAM)lparam, TRUE);
            return TRUE;
            }, (LPARAM)hFont);

        DragAcceptFiles(hWnd, TRUE);
    }
    break;

    case WM_DROPFILES:
        HandleDrop((HDROP)wParam);
        break;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_CLEAR:
        {
            if (g_isProcessing) break;
            g_fileList.clear();
            ListView_DeleteAllItems(hList);
            g_totalSize = 0;
            g_totalFileCount = 0;
            SetWindowTextW(hStatus, L"列表已清空。");
            SetWindowTextW(hLog, L"");
        }
        break;

        case IDC_BTN_GENERATE:
        {
            if (g_fileList.empty()) {
                MessageBox(hWnd, L"列表为空，请先拖入文件。", L"提示", MB_OK);
                break;
            }

            WCHAR path[MAX_PATH] = { 0 };
            OPENFILENAMEW ofn = { 0 };
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = hWnd;
            ofn.lpstrFilter = L"ISO Image (*.iso)\0*.iso\0All Files (*.*)\0*.*\0";
            ofn.lpstrFile = path;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_OVERWRITEPROMPT;
            ofn.lpstrDefExt = L"iso";

            if (GetSaveFileNameW(&ofn)) {
                // 准备参数
                ThreadParams* params = new ThreadParams;
                wcscpy_s(params->isoPath, MAX_PATH, path);
                GetWindowTextW(hEditLabel, params->volumeLabel, 64);

                // 启动工作线程
                _beginthreadex(NULL, 0, WorkerThread, params, 0, NULL);
            }
        }
        break;
        }
        break;

    case WM_DESTROY:
        PostQuitMessage(0);
        break;

    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
    return 0;
}

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow) {
    hInst = hInstance;
    INITCOMMONCONTROLSEX icex;
    icex.dwSize = sizeof(INITCOMMONCONTROLSEX);
    icex.dwICC = ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS;
    InitCommonControlsEx(&icex);

    WNDCLASSEXW wcex = { 0 };
    wcex.cbSize = sizeof(WNDCLASSEX);
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = hInstance;
    wcex.hCursor = LoadCursor(NULL, IDC_ARROW);
    wcex.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wcex.lpszClassName = L"IsoMasterClass";

    RegisterClassExW(&wcex);

    HWND hWnd = CreateWindowW(L"IsoMasterClass", L"Win32 ISO Generator & Verifier (UDF)", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, 0, 600, 500, NULL, NULL, hInstance, NULL);

    if (!hWnd) return FALSE;

    ShowWindow(hWnd, nCmdShow);
    UpdateWindow(hWnd);

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    return (int)msg.wParam;
}