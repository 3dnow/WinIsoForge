WinIsoForge 💿

[English](#english) | [中文说明](#中文说明)

<h2 id="english">English</h2>

WinIsoForge is a tiny, hardcore Windows utility for creating and verifying UDF ISO images. It is written in pure C++ on top of native Win32 APIs and COM (IMAPIv2), with no .NET, Qt or MFC.

It is built for massive datasets (10,000+ files) and huge individual files (>4 GB) without eating your RAM.

✨ Key Features

Zero Dependencies: A single standalone executable with the C/C++ runtime statically linked. Nothing to install.

True UDF Support: No ISO9660 limits. Long file names, deep folder hierarchies and individual files larger than 4 GB all work. Source paths longer than 260 characters are supported too.

Low Memory Footprint: Files are streamed into the image with SHCreateStreamOnFileEx. Reading the image and writing it to disk overlap (double buffering), so a 50 GB file packs with almost no RAM.

Automated Mounting & Verification: After the ISO is written, it is mounted read-only through the native Virtual Disk API (no PowerShell, no drive letter, no AutoPlay pop-up). The tool walks the source tree, checks that every file exists in the image with the right size, and then unmounts the image. If the process exits unexpectedly, Windows unmounts the image automatically.

Optional Byte-by-Byte Verification: Tick "逐字节比对内容" to compare every byte of every file against the source. This takes roughly twice as long.

Native & Responsive GUI: All heavy I/O runs on a worker thread. The window is resizable and per-monitor DPI aware. You can add sources by drag & drop (this works even when the tool runs as Administrator), with the "Add files / Add folder" buttons, or on the command line. Any job can be cancelled.

Safety Checks: Before writing, the tool checks free disk space and refuses ISOs over 4 GB on FAT32 targets. It also refuses to save the ISO inside a source folder. Partially written ISOs are deleted automatically. Junctions and directory symlinks are skipped, so circular links can't cause infinite recursion.

📋 Requirements

Windows 8 or later (native ISO mounting was introduced in Windows 8).

Administrator rights (mounting an ISO requires them). The executable asks for elevation automatically.

🛠️ How to Build

Install Visual Studio 2022 or later with the "Desktop development with C++" workload (MSVC + Windows SDK). MinGW is not supported because it ships no IMAPIv2 headers.

Option A, Visual Studio: File → Open → Folder…, select the repository folder, choose the x64-Release configuration, and build. Visual Studio picks up CMakeLists.txt automatically.

Option B, command line (Developer PowerShell / Command Prompt):

```bash
cmake -S . -B build -A x64
```

```bash
cmake --build build --config Release
```

The output is build\Release\WinIsoForge.exe. The manifest in app.manifest (administrator rights, visual styles, DPI awareness, long paths) is embedded through app.rc.

Every push is also built by GitHub Actions. The compiled executables can be downloaded from the workflow run's artifacts.

🚀 Usage

Run WinIsoForge.exe (it requests Administrator rights).

Drag files/folders into the window, use "添加文件..." / "添加文件夹...", or pass paths on the command line. Press Delete to remove selected entries.

Customize the volume label if needed. Optionally enable byte-by-byte verification.

Click "生成 ISO" and choose where to save the image.

Wait for generation and verification to finish. Click "取消" at any time to stop.

<h2 id="中文说明">中文说明</h2>

WinIsoForge 是一个极其轻量、硬核的 Windows ISO 镜像打包与校验工具。它完全使用纯 C++（原生 Win32 API + COM/IMAPIv2）编写，彻底抛弃了 .NET、Qt 或 MFC 等臃肿的框架。

本工具专为处理海量数据（上万个文件）和超大文件（单文件 > 4GB）而生，整个打包过程极其省内存。

✨ 核心特色

绝对零依赖：单个独立 exe，C/C++ 运行库静态链接，无需安装任何运行库，直接运行。

原生 UDF 格式：打破 ISO9660 的种种限制，完美支持单文件大于 4GB、超长文件名以及极深的目录层级；源路径超过 260 字符也能正常处理。

低内存流式处理：底层采用 SHCreateStreamOnFileEx 流式读取文件。镜像数据的读取与写盘通过双缓冲并行进行，即使打包 50GB 的文件，内存占用也几乎为零。

全自动挂载校验：ISO 生成后，程序通过原生 Virtual Disk API 只读挂载镜像（不启动 PowerShell、不占用盘符、不弹出自动播放窗口），递归比对源文件树与光盘内文件的存在性及大小，完成后自动卸载；即使程序意外退出，系统也会自动卸载镜像，不会残留虚拟光驱。

可选逐字节校验：勾选“逐字节比对内容”后，会逐字节比对每个文件的内容与源文件是否一致（耗时约翻倍）。

原生多线程 UI：所有重度 I/O 都在后台线程运行，界面实时显示进度与速度，任务可随时取消。窗口可自由缩放，支持高 DPI 与多显示器。添加文件的方式包括：拖放（以管理员身份运行时也可用）、“添加文件 / 添加文件夹”按钮、命令行参数。

安全检查：写入前检查磁盘剩余空间，以及 FAT32 分区的 4GB 单文件限制；禁止把 ISO 保存到待打包的文件夹内；出错或取消时自动删除不完整的 ISO；自动跳过目录联接点与符号链接，避免循环引用导致无限递归。

📋 运行环境

Windows 8 及以上（原生 ISO 挂载 API 自 Windows 8 起提供）。

需要管理员权限（挂载 ISO 进行校验需要），程序启动时会自动请求提权。

🛠️ 编译指南

安装 Visual Studio 2022 或更新版本，并勾选“使用 C++ 的桌面开发”工作负载（包含 MSVC 与 Windows SDK）。MinGW 不提供 IMAPIv2 头文件，因此不受支持。

方式 A（Visual Studio）：文件 → 打开 → 文件夹…，选择本仓库目录，选择 x64-Release 配置后生成即可（VS 会自动识别 CMakeLists.txt）。

方式 B（命令行，在“Developer PowerShell / 开发者命令提示符”中执行）：

```bash
cmake -S . -B build -A x64
```

```bash
cmake --build build --config Release
```

生成的程序位于 build\Release\WinIsoForge.exe。app.manifest 中的清单（管理员权限、视觉样式、DPI 感知、长路径支持）会通过 app.rc 嵌入 exe。

每次推送代码，GitHub Actions 都会自动编译，可在对应工作流运行的 Artifacts 中下载编译好的 exe。

🚀 使用方法

运行 WinIsoForge.exe（会自动请求管理员权限）。

把需要打包的文件 / 文件夹拖入主界面，或点击“添加文件...”“添加文件夹...”，也可以通过命令行传入路径。选中条目后按 Delete 键可移除。

（可选）修改卷标；如需最高可靠性，勾选“逐字节比对内容”。

点击“生成 ISO”并选择保存路径。

喝杯咖啡，等待程序完成打包并自动挂载校验；期间可随时点击“取消”。

📜 License

MIT License. Feel free to use, modify, and distribute.
