set(ENGINE_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

# 这里原来还有一行：
#     set(ENGINE_ASSET_DIR "${ENGINE_ROOT_DIR}/asset")
# 已删除。它指向的 engine/asset/ 目录**从来不存在**，而且全仓库只有这一处
# 定义、零处使用 —— CMake 对不存在的路径不会报错，所以它一直静默着。
# 等 M6（材质）真的需要资产根目录时再加回来，那时它会有实际的消费者。
# 通用规则：指向路径的变量在没有消费者时是负债，不是预留。

# 统一的输出目录，避免每个 config 散落在各自子目录里
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
foreach(_cfg IN ITEMS DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${_cfg} "${CMAKE_BINARY_DIR}/bin")
endforeach()

if(PLATFORM_WINDOWS)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        add_compile_options("/MP")
        set_property(GLOBAL PROPERTY USE_FOLDERS ON)
    endif()

    set(CMAKE_CXX_FLAGS_DEBUG   "${CMAKE_CXX_FLAGS_DEBUG} /MDd")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /MD")
endif()

# PLATFORM_* 是编译期宏，供 few 数需要条件编译的后端目录使用。
# 注意：渲染层上层代码不应该依赖它来做能力判断，能力查询请走 RHI::DeviceCaps。
if(PLATFORM_WINDOWS)
    add_compile_definitions("PLATFORM_WINDOWS=1")
else()
    add_compile_definitions("PLATFORM_WINDOWS=0")
endif()
if(PLATFORM_LINUX)
    add_compile_definitions("PLATFORM_LINUX=1")
else()
    add_compile_definitions("PLATFORM_LINUX=0")
endif()

add_subdirectory(source/3rdparty)
add_subdirectory(source/runtime)

# 测试与验收工具。
#
# 原来 C++ 测试可执行在 source/test/，而 PowerShell 验收脚本在 test/ ——
# 两个名字相近的目录，指代的东西却不同（源码 vs 工具链）。现已合并到
# 一个 engine/test/：C++ 测试可执行 + 验收脚本都放在这里。
add_subdirectory(test)
