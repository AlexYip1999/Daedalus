
add_compile_definitions("ENGINE_ROOT_DIR=${ENGINE_ROOT_DIR}")

# ─────────────────────────────────────────────────────────────────────
# 本目录 = 测试与验收工具
#
# 2026-09 合并：原来 C++ 测试可执行在 engine/source/test/，而两个
# PowerShell 验收脚本在 engine/test/ —— 两个名字相近的目录指代不同的东西。
# 现在都在这里：C++ 测试可执行 + run_selftest.ps1 + run_m2_acceptance.ps1。
#
# 移动是安全的：本文件里没有任何相对路径（`add_executable` 的源文件写的是
# 同目录名，hwnd_probe 用的是 ${CMAKE_SOURCE_DIR} 绝对路径）。
# ─────────────────────────────────────────────────────────────────────

# ─────────────────────────────────────────────────────────────────────
# glfwTest —— 窗口系统 + 引擎主循环的最小验证
#
# 注意：这里原来还构造了 RenderPipeline("shader/glsl/...")。渲染管线已经
# 从 EngineRuntimeContext 上摘掉（见 context/engine_context.hpp 的说明），
# 所以这个测试现在只验证窗口系统与主循环。
# 那个 glsl/ 目录本身也已在 2026-09 删除（见 engine/shader/README.md）。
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
# 【	est_all.cpp 是 --test-all 的实现】它把全部检查跑成一次。
# 与 rhi_probe.cpp 编进同一个可执行 —— 因为它要做的事就是**再调用自己**
# （每个检查一个子进程，见该文件开头的说明），所以必须同在一个二进制里。
#
# ── 【P0-a：探针源码显式列在这里，不再从 DaedalusRuntime 里"顺手拿到"】──
#
# 原来 `runtime/CMakeLists.txt` 的 `GLOB_RECURSE` 无条件收了
# `render/probe/` 下的 12 个 .cpp，于是它们**同时**是产品库的成员和本目标的
# 源文件。链接能成功只因为"静态库里已被满足的成员不会被拉取" —— 一个碰巧
# 成立的性质（详见 runtime/CMakeLists.txt 里那段说明）。
#
# 现在产品库用 `list(FILTER ... EXCLUDE REGEX "/render/probe/")` 把它们排除，
# 于是**必须在这里显式列出**。这不是为了"更啰嗦"，而是为了让
# "测试代码属于谁"变成一个**写在构建文件里的事实**，而不是 GLOB 的副作用。
#
# 【为什么用 GLOB 而不是逐个列文件名】12 个文件、以后还会增减，
# 逐个列会让"新增探针忘了加"变成一个静默失败（未解析符号，报错点很远）。
# 这里的 GLOB 限定在一个专用目录里，所以它不会误收产品代码 ——
# 与产品库那个 `GLOB_RECURSE` 的风险不同（那个会递归进任何新目录）。
file(GLOB Daedalus_PROBE_SOURCES
    "${ENGINE_ROOT_DIR}/source/runtime/render/probe/*.cpp")
add_executable(rhi_probe rhi_probe.cpp test_all.cpp ${Daedalus_PROBE_SOURCES})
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
# 测试资产目录（P4 / D19）：`--content-probe` 的 glTF 夹具。与着色器目录
# 同理用绝对路径 —— 工作目录在「从 cmd 跑 / 从 VS 跑 / 从脚本跑」三种
# 启动方式下不同，相对路径是"文件找不到"的常见假失败源。
target_compile_definitions(rhi_probe PRIVATE
    "Daedalus_ASSET_DIR=\"${ENGINE_ROOT_DIR}/test/assets\"")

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
#
# 源文件原在仓库根 tools/hwnd_probe.cpp，而它是经由本文件构建的 ——
# 一个只有单个文件的顶层目录，只为一条跨目录引用而存在。2026-09 并入本目录。
add_executable(hwnd_probe hwnd_probe.cpp)
target_include_directories(hwnd_probe PRIVATE ${ENGINE_ROOT_DIR}/source)
target_link_libraries(hwnd_probe DaedalusRuntime)

if(PLATFORM_WINDOWS)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        add_compile_options("/MP")
        set_property(GLOBAL PROPERTY USE_FOLDERS ON)
    endif()

    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} /MDd")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /MD")

    # ─────────────────────────────────────────────────────────────────
    # 【WIN32 标志回来了，而它上一次被去掉是个错误 —— 记在这里免得再犯】
    #
    # 后端选择：`WIN32` + `wWinMain` 一起表达"这是个窗口程序"。
    # 而 GUI 子系统下进程**没有控制台**，所以 `win32.cpp` 里的
    # `printf` / `fprintf` 没有地方可去。
    #
    # 我曾经的反应是"去掉 `WIN32`、把入口换成 `main`"，让它变成控制台
    # 程序。日志确实能看见了，但**破坏了工具链的识别**：
    #
    #   Rider（以及任何从 .sln 打开工程的 IDE）按目标的
    #   `WIN32_EXECUTABLE` 属性挑运行配置。那个属性从 ON 翻成 OFF
    #   会让它原有的配置失效，点运行时报
    #       Error running 'Win32Test'
    #       No suitable project found for %s
    #   （`%s` 没填是 Rider 自己的字符串 bug，真实文案指的是框架名。）
    #
    # 【根因是把两件不相干的事绑在一起改了】
    #   * 子系统 —— 它就是个窗口程序，GUI 是诚实的描述
    #   * 日志   —— 由程序自己 `AllocConsole()` 解决（见 win32.cpp）
    #
    # 所以：**不要为了"能看见日志"去动 `WIN32_EXECUTABLE`。**
    # 想验证某个子系统改动的影响面，看 PE 头 offset 0x5C 的
    # subsystem 字段（2 = GUI，3 = CONSOLE）—— 那个字段如实反映结果。
    #
    # 其余四个可执行文件没有 `WIN32`，本来就是控制台程序，
    # 所以只有这一个会被这个属性影响。
    # ─────────────────────────────────────────────────────────────────
    add_executable(Win32Test WIN32 win32.cpp)
    target_include_directories(Win32Test PRIVATE ${ENGINE_ROOT_DIR}/source)
    target_link_libraries(Win32Test DaedalusRuntime)
endif()

