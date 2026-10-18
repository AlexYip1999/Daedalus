cmake_minimum_required(VERSION 3.10.0)
project(DaedalusEngine)

# ─────────────────────────────────────────────────────────────────────
# 平台判定
#
# 原来这里只有两个默认 OFF 的 option，必须在命令行显式传 -DPLATFORM_WINDOWS=ON，
# 否则 engine/CMakeLists.txt 里的 PLATFORM_WINDOWS 定义不会生效（编译期拿不到宏）。
# 现在改成：显式传参优先，未传时按 CMAKE_SYSTEM_NAME 自动判定。
# ─────────────────────────────────────────────────────────────────────
option(PLATFORM_LINUX   "option for linux"   OFF)
option(PLATFORM_WINDOWS "option for windows" OFF)

if(NOT PLATFORM_LINUX AND NOT PLATFORM_WINDOWS)
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        set(PLATFORM_WINDOWS ON)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(PLATFORM_LINUX ON)
    else()
        message(FATAL_ERROR
            "Unsupported platform '${CMAKE_SYSTEM_NAME}'. "
            "Pass -DPLATFORM_WINDOWS=ON or -DPLATFORM_LINUX=ON explicitly.")
    endif()
endif()

message(STATUS "Daedalus platform: WINDOWS=${PLATFORM_WINDOWS} LINUX=${PLATFORM_LINUX}")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(BUILD_SHARED_LIBS OFF)

# MSVC: 源码以 UTF-8 保存（注释里有中文），且不要用本地代码页去猜
if(MSVC)
    add_compile_options("/utf-8")
endif()

include(CMakeDependentOption)

set(Daedalus_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(CMAKE_INSTALL_PREFIX "${Daedalus_ROOT_DIR}/bin")
set(BINARY_ROOT_DIR "${CMAKE_INSTALL_PREFIX}/")

add_subdirectory(engine)
