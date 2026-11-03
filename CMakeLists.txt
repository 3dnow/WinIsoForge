cmake_minimum_required(VERSION 3.15)
project(WinIsoForge LANGUAGES CXX RC)

if(NOT WIN32 OR NOT MSVC)
  # IMAPIv2 头文件 (imapi2.h / imapi2fs.h) 只随 Windows SDK 提供，MinGW-w64 中没有
  message(FATAL_ERROR "WinIsoForge 需要 Windows SDK + MSVC（或 clang-cl）编译。")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 静态链接 C/C++ 运行库：生成的 exe 无需安装 VC++ 运行库即可运行
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(WinIsoForge WIN32 ISOPacker3.cpp app.rc)

target_compile_definitions(WinIsoForge PRIVATE UNICODE _UNICODE)
target_compile_options(WinIsoForge PRIVATE /utf-8 /W4 /permissive-)
target_link_libraries(WinIsoForge PRIVATE
  comctl32 ole32 oleaut32 uuid shell32 shlwapi virtdisk advapi32 user32 gdi32)

# 清单由 app.rc 嵌入（管理员权限、Common Controls 6、Per-Monitor DPI、长路径），
# 关闭链接器自动生成的清单，避免重复的 RT_MANIFEST 资源
target_link_options(WinIsoForge PRIVATE /MANIFEST:NO)

# Release 版本体积优化
target_compile_options(WinIsoForge PRIVATE $<$<CONFIG:Release,MinSizeRel>:/Gy /Gw>)
target_link_options(WinIsoForge PRIVATE $<$<CONFIG:Release,MinSizeRel>:/OPT:REF /OPT:ICF>)
