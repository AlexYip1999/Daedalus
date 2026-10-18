set(ENGINE_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(ENGINE_ASSET_DIR "${ENGINE_ROOT_DIR}/asset")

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
add_subdirectory(source/test)
