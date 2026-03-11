WinIsoForge 💿

WinIsoForge is a tiny, extremely hardcore Windows utility for creating and verifying UDF ISO images. Written entirely in pure C++ using native Win32 APIs and COM (IMAPIv2), it completely bypasses the need for bloated frameworks like .NET, Qt, or MFC.

It is specifically engineered to handle massive datasets (10,000+ files) and huge individual files (>4GB) without choking your RAM.

✨ Key Features

Zero Dependencies: Just a single standalone executable (~150KB). Runs out of the box on Windows. No runtime installations required.

True UDF Support: Overcomes the archaic limits of ISO9660. Fully supports ultra-long filenames, deep folder hierarchies, and individual files larger than 4GB.

Low Memory Footprint: Uses Windows SHCreateStreamOnFileEx for streaming large files directly to the ISO. It can pack a 50GB file using almost zero RAM.

Automated Mounting & Verification: Once generated, it silently mounts the ISO using PowerShell, recursively compares the directory tree and file sizes against the source, and then dismounts it automatically.

Native & Responsive GUI: Multi-threaded architecture ensures the UI never freezes during heavy I/O operations. Supports Drag & Drop.

🛠️ How to Build

Open the .cpp file in Visual Studio 2022/2025.

Create an empty C++ "Windows Desktop Application" project.

Replace the main file with IsoMaster.cpp.

Crucial Step: In Project Properties -> Linker -> Manifest File -> UAC Execution Level, set it to requireAdministrator. (Mounting ISOs via PowerShell requires admin rights).

Build and run (Release mode recommended for a tiny executable).

🚀 Usage

Run WinIsoForge.exe as Administrator.

Drag and drop files/folders directly into the window.

Customize the Volume Label if needed.

Click Generate ISO.

Wait for the generation and the automatic post-generation mounting verification to finish.

<h2 id="中文说明">中文说明</h2>

WinIsoForge 是一个极其轻量、硬核的 Windows ISO 镜像打包与验证工具。它完全使用纯 C++ (原生 Win32 API + COM/IMAPIv2) 编写，彻底抛弃了 .NET、Qt 或 MFC 等臃肿的框架。

本工具专为处理 海量数据（上万个文件） 和 超大文件（单文件>4GB） 而生，整个打包过程极其省内存。

✨ 核心特色 (Why is this special?)

绝对零依赖 (Zero Dependency)：编译后的单可执行文件仅约 120KB。真正的绿色软件，直接运行，无需安装任何运行库。

原生 UDF 格式：打破传统 ISO9660 格式的种种限制，完美支持单文件大于 4GB、超长文件名以及极深的目录层级。

低内存流式处理：底层采用 SHCreateStreamOnFileEx 对大文件进行流式传输，即使打包 50GB 的文件，内存占用也几乎为零，且不会锁死系统。

全自动挂载校验：这是本工具最独特的亮点。ISO 生成后，程序会在后台调用 PowerShell 将其自动挂载到系统虚拟光驱，递归比对原始文件树与光盘内的文件存在性及大小，确保数据 100% 安全写入，最后自动卸载。

原生多线程极简 UI：极简的 Win32 界面，支持文件/文件夹拖拽。复杂 I/O 操作均在后台线程运行，界面实时反馈进度，拒绝卡顿。

🛠️ 编译指南

使用 Visual Studio 2022/2025 创建一个空的 C++ "Windows 桌面应用程序" 项目。

将 IsoMaster.cpp 放入项目中。

关键设置：在项目属性 -> 链接器 -> 清单文件 -> UAC 执行级别 中，将其设置为 requireAdministrator (/level='requireAdministrator')。（注意：挂载 ISO 进行验证的底层逻辑需要管理员权限）。

编译并运行（推荐使用 Release 模式，以获得极致的体积控制）。

🚀 使用方法

以管理员身份运行 WinIsoForge.exe。

将你需要打包的零散文件或包含海量数据的文件夹直接拖入主界面。

（可选）在卷标输入框修改你想要的 ISO 盘符名称。

点击 “生成 ISO” 并选择保存路径。

喝杯咖啡，等待程序完成打包并自动进行挂载校验，全程无需人工干预。

📜 License

MIT License. Feel free to use, modify, and distribute.
