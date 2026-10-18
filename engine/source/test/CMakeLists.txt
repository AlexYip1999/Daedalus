
add_compile_definitions("ENGINE_ROOT_DIR=${ENGINE_ROOT_DIR}")

# ─────────────────────────────────────────────────────────────────────
# glfwTest —— 窗口系统 + 引擎主循环的最小验证
#
# 注意：这里原来还构造了 RenderPipeline("shader/glsl/...")。渲染管线已经
# 从 EngineRuntimeContext 上摘掉（见 context/engine_context.hpp 的说明），
# 所以这个测试现在只验证窗口系统与主循环。
# ─────────────────────────────────────────────────────────────────────
add_executable(glfwTest glfw.cpp)
target_include_directories(glfwTest PRIVATE ${ENGINE_ROOT_DIR}/source)
target_link_libraries(glfwTest DaedalusRuntime)

# ─────────────────────────────────────────────────────────────────────
# rhi_probe —— M1 验收程序
#
# 验收内容：后端注册表 / 适配器选择 / 调试层 / 帧 slot 轮转与 fence。
# 只依赖 RHI 公共接口 + 窗口系统，不接触任何 D3D12 类型 ——
# 这本身就是对「抽象边界」的一次实际检验：
# 如果这个文件需要 include <d3d12.h> 才能编译，说明抽象漏了。
# ─────────────────────────────────────────────────────────────────────
add_executable(rhi_probe rhi_probe.cpp)
target_include_directories(rhi_probe PRIVATE ${ENGINE_ROOT_DIR}/source)
target_link_libraries(rhi_probe DaedalusRuntime)
# 着色器产物目录（.dxil 所在）由运行时通过这个宏定位。
# 用绝对路径：工作目录在不同启动方式下会变，相对路径是"着色器加载失败"的常见原因。
target_compile_definitions(rhi_probe PRIVATE
    "Daedalus_SHADER_OUTPUT_DIR=\"${CMAKE_BINARY_DIR}/shader\"")
# SPIR-V 产物目录（给 Vulkan 后端）。
# 【为什么这里也要定义】它与 DXIL 目录是两个不同的目录，而探针需要
# 按后端选其中之一 —— 见 triangle_probe 的 shader_extension 参数。
# 只定义 DXIL 目录的话，Vulkan 那一路会去 DXIL 目录找 .spv，
# 报"文件不存在"，而那句报错不会说"你该用另一个目录"。
target_compile_definitions(rhi_probe PRIVATE
    "Daedalus_SPIRV_OUTPUT_DIR=\"${CMAKE_BINARY_DIR}/shader_spv\"")

# ─────────────────────────────────────────────────────────────────────
# rhi_clear —— M2 里程碑测试程序
#
# 脚手架（窗口 / 主循环 / 计时 / 清理）已写好，渲染部分留成 TODO(M2)。
# 验收标准：屏幕出现随时间变化的清屏颜色，拖窗口不崩，跑满 1000 帧无错误。
# 见 docs/M2-getting-started.md。
# ─────────────────────────────────────────────────────────────────────
add_executable(rhi_clear rhi_clear.cpp)
target_include_directories(rhi_clear PRIVATE ${ENGINE_ROOT_DIR}/source)
target_link_libraries(rhi_clear DaedalusRuntime)

# hwnd_probe —— 窗口句柄验证工具
#
# 它抓出过一个真实的、极难排查的 bug：glfw3native.h 只在
# GLFW_EXPOSE_NATIVE_WIN32 已定义时才声明 glfwGetWin32Window，
# 漏了那个定义会让 GetNativeWindowHandle() 把一个 GLFWwindow* 当成 HWND
# 交出去；DXGI 收到非法句柄后返回的是 E_ACCESSDENIED（而不是任何一句
# "无效 HWND"），排队查了很久。
#
# 留着它的理由：交换链接不上时，第一个该排除的就是"句柄到底是不是真的"。
add_executable(hwnd_probe ${CMAKE_SOURCE_DIR}/tools/hwnd_probe.cpp)
target_include_directories(hwnd_probe PRIVATE ${ENGINE_ROOT_DIR}/source)
target_link_libraries(hwnd_probe DaedalusRuntime)

if(PLATFORM_WINDOWS)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        add_compile_options("/MP")
        set_property(GLOBAL PROPERTY USE_FOLDERS ON)
    endif()

    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} /MDd")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /MD")

    add_executable(Win32Test WIN32 win32.cpp)
    target_include_directories(Win32Test PRIVATE ${ENGINE_ROOT_DIR}/source)
    target_link_libraries(Win32Test DaedalusRuntime)
endif()

