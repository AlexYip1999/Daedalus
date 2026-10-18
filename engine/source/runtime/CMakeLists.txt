set(TARGET_NAME DaedalusRuntime)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ─────────────────────────────────────────────────────────────────────
# 后端源码的**可选性**在这里决定，不由每个后端文件自己判断（D20）
#
# 【GLOB 在这里按平台/开关过滤，而不是让 9 个 .cpp 各自加 `#if`】
#
# 2026-10 实测（`-DPLATFORM_WINDOWS=OFF` 配出 `Daedalus_RHI_HAS_D3D12=0`
# 的构建）：**构建失败**，但错误不是"找不到 d3d12.h"，而是
#
#     d3d12_device.cpp(46):   'EnumerateD3D12Adapters': is not a member of
#                             'Daedalus::RHI::Backend'
#     d3d12_device.cpp(1609): 'RegisterD3D12': is not a member of ...
#
# 因果是**反的**：D11 把 `Backend::RegisterD3D12` / `EnumerateD3D12Adapters`
# 的**声明**用宏守卫了，而**定义**仍被 GLOB 无条件编进来 ——
# 于是定义找不到声明。
#
# 【两种修法，选了这一种】
#   甲：9 个后端 .cpp 各加一个 `#if Daedalus_RHI_HAS_D3D12`（还要 6 个头文件）
#   乙：在这里把整个后端目录从源文件列表里过滤掉   ← **选这个**
#
# 理由是审计自己指出的那条：甲的"记得加守卫"是一个**会腐坏的不变量** ——
# 将来新增一个 `d3d12_*.cpp` 而忘了加 `#if`，症状是构建失败，
# 报错点在那个新文件里，而根因是"GLOB 会无条件编它"。
# 乙把判断收敛到**一处**，且新增文件自动被覆盖 —— 没有需要记得的东西。
#
# 附带好处：后端文件不再需要那个 `#if` 包裹，读它们时看到的是
# "这个后端是什么样"，而不是"它在什么条件下存在"。
#
# 【两个维度要分开】
#   PLATFORM_WINDOWS        —— 这个平台**能不能**有 D3D12（Windows SDK）
#   Daedalus_RHI_BACKEND_*  —— 这次构建**要不要**它
# 分开之后平台只影响默认值，而开关可以否掉它。这与 `rhi/rhi.cpp` 的注册、
# `rhi/device.hpp` 的声明读的是同一个宏 —— 三处一个判据。
# ─────────────────────────────────────────────────────────────────────
option(Daedalus_RHI_BACKEND_D3D12
    "Build the D3D12 RHI backend (needs the Windows SDK; ignored on non-Windows)" ON)

set(Daedalus_D3D12_ENABLED OFF)
if(PLATFORM_WINDOWS AND Daedalus_RHI_BACKEND_D3D12)
    set(Daedalus_D3D12_ENABLED ON)
endif()

file(GLOB_RECURSE HEADER_FILES "*.hpp")
file(GLOB_RECURSE SOURCE_FILES "*.cpp")

# ─────────────────────────────────────────────────────────────────────
# 探针层不进产品库（P0-a）
#
# 【问题】`GLOB_RECURSE` 无条件收 `render/probe/` 下的 12 个 .cpp，于是
# **6299 行测试代码成了 `DaedalusRuntime` 的一部分**。实测：
#   * `DaedalusRuntime.vcxproj` 里有 12 个 `probe\*.cpp` 条目
#   * `DaedalusRuntime.lib` = 25.7 MB
#
# 【比体积更严重的是它是脆的】那些 .cpp 同时被 `engine/test/CMakeLists.txt`
# 的 `add_executable(rhi_probe ...)` 直接编译。同一个符号于是有**两份定义**
# （一份在 .lib 里、一份在 .obj 里），而链接能成功只是因为
# **链接器不会从静态库里拉取已被满足的成员** —— 一个碰巧成立的性质。
# 任何让那个成员被拉取的变化（新增引用、换链接顺序、LTO）都会变成
# "重复符号"错误，而报错点与根因（GLOB 收了测试代码）相隔很远。
#
# 【为什么用 FILTER 而不是把探针移到 engine/test/】两者都可以。选 FILTER 因为：
#   1. 探针**属于引擎**（它测的是引擎的 RHI 边界），放在 engine/test/ 会
#      丢掉 render/probe/ 这个目录语义，而边界脚本按它分层
#   2. 只改一处、只加 4 行，回退成本低
#
# 【依赖关系不变】探针要用引擎内部符号，靠 `target_link_libraries(rhi_probe
# DaedalusRuntime)` —— 那是它本来就有的，与本次改动无关。
# ─────────────────────────────────────────────────────────────────────
list(FILTER HEADER_FILES EXCLUDE REGEX "/render/probe/")
list(FILTER SOURCE_FILES EXCLUDE REGEX "/render/probe/")
message(STATUS
    "Daedalus: render/probe/ excluded from ${TARGET_NAME} "
    "(12 probe .cpp are built only into the rhi_probe test target)")

if(NOT Daedalus_D3D12_ENABLED)
    # `list(FILTER ... EXCLUDE REGEX)` 是就地过滤，正则匹配**完整路径**，
    # 所以用目录片段来锚定。
    list(FILTER HEADER_FILES EXCLUDE REGEX "/rhi/d3d12/")
    list(FILTER SOURCE_FILES EXCLUDE REGEX "/rhi/d3d12/")
    message(STATUS
        "Daedalus: D3D12 backend is NOT part of this build "
        "(PLATFORM_WINDOWS=${PLATFORM_WINDOWS}, "
        "Daedalus_RHI_BACKEND_D3D12=${Daedalus_RHI_BACKEND_D3D12}) -- "
        "rhi/d3d12/ is excluded from the source list, and Daedalus_RHI_HAS_D3D12=0.")
endif()

source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${HEADER_FILES} ${SOURCE_FILES})

add_library(${TARGET_NAME} ${HEADER_FILES} ${SOURCE_FILES})

target_include_directories(${TARGET_NAME} PUBLIC ${ENGINE_ROOT_DIR}/source)

# ── nlohmann/json（header-only）──────────────────────────────────────
# 【P4 之前它一直在 3rdparty 里但**没有接线**】蓝图 §7.3 的 D19 记着
# "json 子模块未接入"。glTF 的最小加载需要 JSON 解析，而蓝图明确
# "不自造 JSON" —— 所以这里把已有的 nlohmann 接进来（只加头文件路径，
# 不建 target、不编源文件）。
target_include_directories(${TARGET_NAME} PRIVATE
    ${ENGINE_ROOT_DIR}/source/3rdparty/json/include)

# glfw 必须是 PUBLIC 依赖：
# 公共头 window/glfw_window.hpp 里 include 了 GLFW/glfw3.h，
# 所以任何链接 DaedalusRuntime 的可执行文件都需要 glfw 的头文件路径与库符号。
# 原来写成 PRIVATE，导致所有测试可执行文件链接期报 glfwInit 等未解析符号。
target_link_libraries(${TARGET_NAME} PUBLIC glfw)

set_target_properties(${TARGET_NAME} PROPERTIES CXX_STANDARD 17)
set_target_properties(${TARGET_NAME} PROPERTIES FOLDER "Engine")

target_compile_options(${TARGET_NAME} PUBLIC "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/permissive->")
target_compile_options(${TARGET_NAME} PUBLIC "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/WX->")

# ─────────────────────────────────────────────────────────────────────
# 格式化字符串的警告升成**错误**
#
# 【为什么单挑这一族，而不是干脆开 /WX】
# /WX（所有警告即错误）在引入第三方头或新编译器版本时会把项目卡住，
# 代价大于收益。但下面这几个不是"风格"警告 —— 它们**没有误报**，
# 每一条都指向一个真实的、运行时会崩或会打印垃圾的 bug：
#
#   C4473 / C4474  实参与格式串的数量不符
#   C4477 / C4313  实参类型与转换说明符不符（把整数当 %s 用）
#
# 【它们的由来值得写在代码里，因为代价是一整轮调试】
# vulkan_texture.cpp 里有一行 fprintf 少写了一个 %s（10 个参数、9 个转换），
# 于是从缺失那一格起全体错位，最后一个 %s 把 desc.array_size（整数 1）
# 当成指针解引用 —— ucrtbased.dll 里访问违例，Vulkan 的 cube 探针
# 整个崩掉。为了定位它，我加了一轮又一圈的临时打印。
#
# 而**编译器早就精确报出来了**，四条，包括"variadic argument 7 has
# type 'const char *'"（第 7 个实参是 const char*，但转换说明符要 unsigned）。
# 之所以没看见，是因为每一条构建命令都写着 `| Select-String "error"`。
#
# 所以这里做的不是"更严格"，而是**把一条不该靠人记得去看的检查
# 变成不能忽略的**。一条被过滤掉的警告，与一条不存在的警告，
# 后果完全一样 —— 这是本项目元教训清单里"检查本身也需要被验证"
# 的一个新形态：检查在，输出被我关掉了。
# ─────────────────────────────────────────────────────────────────────
target_compile_options(${TARGET_NAME} PRIVATE
    "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/we4473;/we4474;/we4477;/we4313>")

# 让 std::vector / std::function 等标准库容器在 Debug 下做迭代器与越界检查，
# 这是早期发现句柄池/描述符表下标错误最便宜的手段。
target_compile_options(${TARGET_NAME} PRIVATE
    "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:$<$<CONFIG:Debug>:/D_ITERATOR_DEBUG_LEVEL=2>>")

# ─────────────────────────────────────────────────────────────────────
# D3D12 后端
#
# Windows SDK 自带 d3d12.h / dxgi1_6.h 与 d3d12.lib / dxgi.lib，
# 无需 Agility SDK（Enhanced Barriers 等新特性留到后续里程碑再评估）。
#
# 【2026-10-06 实测 + 修复（D11 的续篇，登记为 D20）】
#
# D11 修了"死宏"：宏现在真的被 C++ 读了（`rhi/rhi.cpp` 的注册、
# `rhi/device.hpp` 的声明、`d3d12/create_shader_test.cpp` 的整体守卫）。
# 但那时"关掉 D3D12"仍不可用，而当时只能**凭推理**说"大概会因为没有
# d3d12.h 而失败"。本轮把它实测了：用 `-DPLATFORM_WINDOWS=OFF` 配出
# `Daedalus_RHI_HAS_D3D12=0` 的构建，**失败了，但错误与推理的不一样**：
#
#     d3d12_device.cpp(46):   'EnumerateD3D12Adapters': is not a member of
#                             'Daedalus::RHI::Backend'
#     d3d12_device.cpp(1609): 'RegisterD3D12': is not a member of ...
#
# 因果是**反的**：D11 守卫了**声明**，而**定义**仍被 GLOB 无条件编入 ——
# 定义找不到声明。所以修法不是"给每个文件加 `#if`"，而是在本文件顶部
# 把整个 `rhi/d3d12/` 从源文件列表里过滤掉（见 `Daedalus_D3D12_ENABLED`）。
#
# 现在的状态：**开关是真的，且实测可用** —— 这正是 M5 那条实验要的配置
# （"Vulkan 唯一后端"）。
# ─────────────────────────────────────────────────────────────────────
# 【为什么这里是 PUBLIC 而不是 PRIVATE（D20 实测撞到）】
#
# 原来 `Daedalus_RHI_HAS_*` 是 **PRIVATE** —— 只定义在 `DaedalusRuntime`
# 这个 target 上。于是 `engine/test/rhi_probe.cpp`（另一个 target）
# **看不到它们**，那里的 `#if Daedalus_RHI_HAS_D3D12` 恒为假。
#
# 症状很有误导性：D3D12 明明编进来了（`--backend-probe` 报告注册了
# 两个后端），而 `--shader-probe` 却说"not built: D3D12 == 0"。
# 一个 `#if` 在"宏没定义"时取 0，而**没有定义**与**定义为 0** 在
# 预处理层面完全一样 —— 所以这个错误没有任何编译期提示。
#
# 【为什么改 PUBLIC 是对的，而不只是"能让它编过"】
# "这个二进制里有哪些后端"是**库的属性**，不是内部实现细节：
# 任何使用 RHI 的代码（app、探针、将来的工具）都需要知道"我能不能
# 请求 D3D12"，否则它只能在运行期失败之后才发现。
# 这与"公共层不得出现后端**类型**"不冲突 —— 这里的宏是**名字**，
# 不含 `ID3D12*`/`Vk*` 任何 token，边界脚本照旧通过（实测）。
if(Daedalus_D3D12_ENABLED)
    target_link_libraries(${TARGET_NAME} PRIVATE d3d12 dxgi)
    target_compile_definitions(${TARGET_NAME} PUBLIC "Daedalus_RHI_HAS_D3D12=1")
else()
    target_compile_definitions(${TARGET_NAME} PUBLIC "Daedalus_RHI_HAS_D3D12=0")
endif()

# ─────────────────────────────────────────────────────────────────────
# Vulkan 后端
#
# 【为什么用 find_package 而不是直接拼 VULKAN_SDK 路径】
# 直接拼路径能跑，但它把"这台机器的 SDK 装在哪"写进了构建文件 ——
# 换一台机器、或者用户用 vcpkg / 系统包管理器装 Vulkan，构建就断了。
# find_package(Vulkan) 会去问 SDK、注册表、以及 VULKAN_SDK 环境变量，
# 三种安装方式都能找到。找不到时不报错，只是不启用后端 ——
# 这让"没有 Vulkan 也能构建 D3D12 部分"成立。
#
# 【为什么找不到时不 FATAL_ERROR】
# D3D12 后端是主线，Vulkan 是验证手段。让整个工程因为缺少验证手段
# 而无法构建，是把手段当成了目的。但必须**明确说出来**（下面的 message），
# 否则表现是"后端莫名没注册上"，而那种排查很浪费时间。
# ─────────────────────────────────────────────────────────────────────
find_package(Vulkan QUIET)

if(Vulkan_FOUND)
    message(STATUS "Daedalus: Vulkan found at ${Vulkan_LIBRARIES} (header ${Vulkan_VERSION})")
    target_link_libraries(${TARGET_NAME} PRIVATE Vulkan::Vulkan)
    target_compile_definitions(${TARGET_NAME} PRIVATE "Daedalus_RHI_HAS_VULKAN=1")

    # SPIR-V 产物目录。编译命令在下面的 PLATFORM_WINDOWS 块里
    # （那里才有 Daedalus_SHADER_DIR），但路径在这里定下来，
    # 因为 C++ 侧要用它定位 .spv。
    set(Daedalus_SPIRV_DIR "${CMAKE_BINARY_DIR}/shader_spv")

    # ── 编译 SPIR-V 所需的函数定义 ────────────────────────────────
    #
    # 【函数定义放在这里，但调用点在下面 PLATFORM_WINDOWS 块里 —— 这是刻意的】
    #
    # 踩过的坑，值得完整记下来：第一版把函数定义**和调用**都放在这个
    # Vulkan 块里（第 61 行），而 Daedalus_SHADER_DIR 是在下面的
    # PLATFORM_WINDOWS 块（第 184 行）才 set 的。
    #
    # CMake 里**未定义的变量展开成空串而不报错**，于是
    #     Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/cube.frag.hlsl" ...)
    # 变成了
    #     Daedalus_compile_spirv("/cube.frag.hlsl" ...)
    # 而错误直到构建时才出现，形态是 dxc 抱怨一个不存在的
    # "E:/cube.frag.hlsl" —— **报错与根因（变量定义顺序）之间毫无提示**。
    #
    # 更值得注意的一点：这个错误 D3D12 侧完全不会触发。DXIL 的编译命令
    # 与调用点写在同一处（都在 PLATFORM_WINDOWS 块里），顺序天然正确。
    # 是"新增第二个后端"这个动作把顺序问题暴露出来的 ——
    # 这也是本次实验的价值所在：**第二个后端会暴露第一个后端里
    # 那些"碰巧成立"的东西。**
    #
    # 通用规则：CMake 里凡是要用某个变量，先问它"在哪一行被 set"。
    # 未定义变量不报错这件事，让顺序问题只在很远的地方显形。
    function(Daedalus_compile_spirv HLSL_PATH STAGE ENTRY)
        get_filename_component(_name "${HLSL_PATH}" NAME)
        set(_out "${Daedalus_SPIRV_DIR}/${_name}.spv")

        add_custom_command(
            OUTPUT  "${_out}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${Daedalus_SPIRV_DIR}"
            COMMAND "${Daedalus_DXC}" -T ${STAGE} -E ${ENTRY} -spirv
                    -fspv-target-env=vulkan1.3
                    -I "${Daedalus_SHADER_DIR}"
                    -Fo "${_out}"
                    "${HLSL_PATH}"
            DEPENDS "${HLSL_PATH}"
                    "${Daedalus_SHADER_DIR}/common.hlsli"
            COMMENT "dxc -spirv: ${_name} -> ${STAGE} (${ENTRY})"
            VERBATIM)

        set(Daedalus_SPIRV_OUTPUTS ${Daedalus_SPIRV_OUTPUTS} "${_out}" PARENT_SCOPE)
    endfunction()

    # 产物目录要传给 C++（运行时定位 .spv）
    target_compile_definitions(${TARGET_NAME} PRIVATE
        "Daedalus_SPIRV_OUTPUT_DIR=\"${Daedalus_SPIRV_DIR}\"")
else()
    message(STATUS "Daedalus: Vulkan not found -- the Vulkan backend will NOT be built "
                   "(build the D3D12 backend only). Set VULKAN_SDK or install the SDK.")
    target_compile_definitions(${TARGET_NAME} PRIVATE "Daedalus_RHI_HAS_VULKAN=0")
endif()

# 产物目录（.dxil 等）的路径要传给 C++，用于运行时定位着色器。
# **必须是绝对路径。**
#
# 【这一条的理由变了，而理由比结论重要】
# 原来这里写的是"因为工作目录由 EngineRuntimeContext 设成 ENGINE_ROOT_DIR，
# 相对路径在不同启动方式下会指向不同地方"。
#
# 那个 chdir **从来没有生效过**（详见 engine_context.hpp 里的完整记录：
# 先是循环依赖的相对路径，后是只对测试目标定义的宏），所以真正让绝对路径
# 成立的理由从来不是它，而是：**工作目录完全不可控。**
# 从终端、从 IDE、从资源管理器启动，cwd 各不相同；将来双击发布版更是如此。
#
# 所以"用绝对路径"这条结论不变，但它不再依赖一个不存在的保障。
# 这也解释了为什么那个 chdir 从没被发现有问题是**运气**：
# 绝对路径让它一直不是必需品。
target_compile_definitions(${TARGET_NAME} PRIVATE
    "Daedalus_SHADER_OUTPUT_DIR=\"${CMAKE_BINARY_DIR}/shader\"")

# ─────────────────────────────────────────────────────────────────────
# HLSL -> DXIL 构建期编译
#
# 【为什么离线编译而不是运行期编译】
#   1. 编译期就能发现语法错误。运行期编译意味着"着色器写错了要等跑起来才知道"。
#   2. 不需要在发行时附带 dxcompiler.dll（40MB+）。
#   3. 热重载不是现阶段的需求；真要加，再加运行期编译路径也不冲突
#      （Vulkan SDK 自带 dxcompiler.dll 与 dxcapi.h，接口已经留好）。
#
# 【dxil.dll 的问题（本机实测）】
#   Vulkan SDK 附带 dxc.exe 与 dxcompiler.dll，但**没有** dxil.dll（DXIL 签名库）。
#   表现是编译成功但打印一条警告：
#     "DXIL signing library (dxil.dll,libdxil.so) not found.
#      Resulting DXIL will not be signed for use in release environments."
#   未签名的 DXIL 在开发环境（调试层开启）可用，这已经实测确认。
#   要消除警告并保证发行可用，从 DirectXShaderCompiler 的 release 里取 dxil.dll
#   放到 dxc.exe 同目录即可。
#
# 【-Vd 的取舍】
#   默认的验证会在编译期做 DXIL 校验，是很好的一层保护，所以**不加 -Vd**。
#   实测加上 -Vd 产物大小完全相同，说明签名与验证是两件独立的事。
# ─────────────────────────────────────────────────────────────────────
function(Daedalus_compile_shader HLSL_PATH STAGE ENTRY)
    get_filename_component(_name "${HLSL_PATH}" NAME)
    set(_out "${CMAKE_BINARY_DIR}/shader/${_name}.dxil")

    add_custom_command(
        OUTPUT  "${_out}"
        COMMAND "${Daedalus_DXC}" -T ${STAGE} -E ${ENTRY}
                -I "${CMAKE_CURRENT_SOURCE_DIR}/../../shader/hlsl"
                -Fo "${_out}"
                "${HLSL_PATH}"
        DEPENDS "${HLSL_PATH}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../../shader/hlsl/common.hlsli"
        COMMENT "dxc: ${_name} -> ${STAGE} (${ENTRY})"
        VERBATIM)

    set(Daedalus_SHADER_OUTPUTS ${Daedalus_SHADER_OUTPUTS} "${_out}" PARENT_SCOPE)
endfunction()

if(PLATFORM_WINDOWS)
    find_program(Daedalus_DXC NAMES dxc dxc.exe
        HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{WindowsSdkDir}/bin")

    if(Daedalus_DXC)
        message(STATUS "Daedalus: dxc found at ${Daedalus_DXC}")

        set(Daedalus_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../shader/hlsl")
        set(Daedalus_SHADER_OUTPUTS "")

        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/triangle.vert.hlsl" vs_6_0 VSMain)
        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/triangle.frag.hlsl" ps_6_0 PSMain)
        # M4：读顶点缓冲 + 常量缓冲的着色器
        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/cube.vert.hlsl"     vs_6_0 VSMain)
        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/cube.frag.hlsl"     ps_6_0 PSMain)
        # R4c：读 set 2 材质常量的像素着色器（第二种材质）
        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/cube_tint.frag.hlsl" ps_6_0 PSMain)

        # M4 末：纹理采样（全屏四边形 + Texture2D.Sample）
        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/texture.vert.hlsl"  vs_6_0 VSMain)
        Daedalus_compile_shader("${Daedalus_SHADER_DIR}/texture.frag.hlsl"  ps_6_0 PSMain)

        # 产物目录必须存在，dxc 不会自己创建
        add_custom_target(DaedalusShaders ALL
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/shader"
            DEPENDS ${Daedalus_SHADER_OUTPUTS}
            SOURCES ${Daedalus_SHADER_DIR}/common.hlsli
            COMMENT "Compiling HLSL shaders to DXIL"
            VERBATIM)
        set_target_properties(DaedalusShaders PROPERTIES FOLDER "Engine/Shaders")
        add_dependencies(${TARGET_NAME} DaedalusShaders)

        # ── 同一份 HLSL 再编一遍 SPIR-V（给 Vulkan）────────────────
        #
        # 【为什么调用点在这里而不在 Vulkan 块里】
        # 因为 Daedalus_SHADER_DIR 是在本块里 set 的，而 CMake 的未定义变量
        # 展开成空串 —— 放在前面会得到 "/cube.frag.hlsl" 这种路径，
        # 而错误要等构建时 dxc 报"找不到文件"才出现，与根因毫无提示。
        # 详见 Daedalus_compile_spirv 函数定义处的完整说明。
        #
        # 【一份源码、两个后端 —— 这是本次设计的一个关键便利】
        # dxc 支持 -spirv，所以 texture.frag.hlsl 既能给 D3D12 用也能给
        # Vulkan 用，不需要维护两份源码。这一点对"证伪抽象边界"很重要：
        # 如果两个后端要两份着色器源码，"着色器接口是否中立"这个问题
        # 就被绕过去了 —— 而它恰恰是抽象层最容易出错的地方之一。
        #
        # 【register(space) 与 Vulkan 的 set 对应】
        # dxc 会把 spaceN 映射到 Vulkan 的 descriptor set N，binding 号不变。
        # 我们的约定（space2 = set 2 = 每材质）于是自动成立。
        # 这不是巧合：set/space 的分区本来就是照现代 API 的形状设计的。
        if(Vulkan_FOUND)
            set(Daedalus_SPIRV_OUTPUTS "")
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/triangle.vert.hlsl" vs_6_0 VSMain)
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/triangle.frag.hlsl" ps_6_0 PSMain)
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/cube.vert.hlsl"     vs_6_0 VSMain)
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/cube.frag.hlsl"     ps_6_0 PSMain)
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/cube_tint.frag.hlsl" ps_6_0 PSMain)
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/texture.vert.hlsl"  vs_6_0 VSMain)
            Daedalus_compile_spirv("${Daedalus_SHADER_DIR}/texture.frag.hlsl"  ps_6_0 PSMain)

            add_custom_target(DaedalusShadersSpirv ALL DEPENDS ${Daedalus_SPIRV_OUTPUTS})
            set_target_properties(DaedalusShadersSpirv PROPERTIES FOLDER "Engine/Shaders")
            add_dependencies(${TARGET_NAME} DaedalusShadersSpirv)
        endif()
    else()
        message(WARNING
            "Daedalus: dxc.exe not found -- shaders will NOT be compiled. "
            "Install the Vulkan SDK (which ships dxc) or the DirectX Shader Compiler, "
            "or set -DDaedalus_DXC=<path to dxc.exe>.")
    endif()
endif()

# ─────────────────────────────────────────────────────────────────────
# 渲染层依赖规则（可机械检验）
#
# rhi/ 公共头与 renderer/ 不得出现任何后端类型或后端头文件。
# 这里把它做成构建期检查，而不是靠自觉 —— 抽象泄漏一旦发生就立刻失败。
#
# 实现放在 engine/cmake/check_rhi_boundary.ps1（纯 PowerShell，零外部依赖）。
# 早期版本用 find_program 找 rg/grep，本机两个都没有，检查静默不生效；
# 一条不会失败的检查等于没有检查。
# ─────────────────────────────────────────────────────────────────────
set(Daedalus_RENDER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/render")
set(Daedalus_TEST_DIR "${ENGINE_ROOT_DIR}/test")
set(Daedalus_BOUNDARY_SCRIPT "${ENGINE_ROOT_DIR}/cmake/check_rhi_boundary.ps1")
set(Daedalus_LAYERING_SCRIPT "${CMAKE_SOURCE_DIR}/scripts/check_layering.ps1")

if(PLATFORM_WINDOWS AND EXISTS "${Daedalus_BOUNDARY_SCRIPT}")
    # 公共层：不得出现任何后端类型。
    # 计数基线（P1a boundary v2）：删文件/把文件移出扫描范围会让逐行规则
    # 静默通过，所以文件数也必须是断言。增删文件时同时更新这里、脚本和
    # engine/test/baseline.json。
    add_custom_target(DaedalusRHIBoundaryCheck ALL
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                -File "${Daedalus_BOUNDARY_SCRIPT}" -RenderDir "${Daedalus_RENDER_DIR}"
                -ExpectedPublicFiles 37
        WORKING_DIRECTORY "${ENGINE_ROOT_DIR}"
        COMMENT "Checking RHI abstraction boundary (public layer must not leak backend types)"
        VERBATIM)
    set_target_properties(DaedalusRHIBoundaryCheck PROPERTIES FOLDER "Engine/Checks")

    # 探针层：可以出现后端类型，但不得直接调用原始后端 API。
    # 规则比公共层弱，但仍然有意义 —— 一个直接调 D3D12 的探针
    # 测的是 D3D12 而不是 RHI，它会在 RHI 本身坏掉时依然通过。
    add_custom_target(DaedalusProbeBoundaryCheck ALL
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                -File "${Daedalus_BOUNDARY_SCRIPT}" -RenderDir "${Daedalus_RENDER_DIR}" -Layer probe
                -ExpectedProbeFiles 16
        WORKING_DIRECTORY "${ENGINE_ROOT_DIR}"
        COMMENT "Checking probe layer (no raw backend API calls)"
        VERBATIM)
    set_target_properties(DaedalusProbeBoundaryCheck PROPERTIES FOLDER "Engine/Checks")

    # 验收/自检代码（engine/test）：同一类规则 —— 不得直接调用原始后端 API。
    # 它们曾经完全在边界检查之外：rhi_clear / rhi_probe 是最终验收的执行体，
    # 如果它们绕过 RHI 直接调后端，"验收通过"说明的东西就少了一半。
    add_custom_target(DaedalusTestBoundaryCheck ALL
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                -File "${Daedalus_BOUNDARY_SCRIPT}" -RenderDir "${Daedalus_RENDER_DIR}"
                -Layer test -TestDir "${Daedalus_TEST_DIR}" -ExpectedTestFiles 6
        WORKING_DIRECTORY "${ENGINE_ROOT_DIR}"
        COMMENT "Checking test layer (no raw backend API calls)"
        VERBATIM)
    set_target_properties(DaedalusTestBoundaryCheck PROPERTIES FOLDER "Engine/Checks")

    add_dependencies(${TARGET_NAME} DaedalusRHIBoundaryCheck DaedalusProbeBoundaryCheck
                     DaedalusTestBoundaryCheck)
endif()

# ── 层依赖方向（P1a boundary v2）─────────────────────────────────────
# RHI 边界检查回答"公共层有没有写后端的名字"；它回答不了另一半：
# "一个层到底能不能依赖那个层"。方向规则写在
# docs/engine-architecture-blueprint.md §4.2，这里把它做成构建期断言。
# 已被允许的少数"待迁移边"（frame->renderer、scene->host）在脚本里带
# 缺陷号登记，并且**消失时也会失败** —— 防止豁免清单年久失修。
if(PLATFORM_WINDOWS AND EXISTS "${Daedalus_LAYERING_SCRIPT}")
    add_custom_target(DaedalusLayeringCheck ALL
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                -File "${Daedalus_LAYERING_SCRIPT}" -RuntimeDir "${CMAKE_CURRENT_SOURCE_DIR}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Checking layer dependency direction (blueprint §4.2)"
        VERBATIM)
    set_target_properties(DaedalusLayeringCheck PROPERTIES FOLDER "Engine/Checks")
    add_dependencies(${TARGET_NAME} DaedalusLayeringCheck)
endif()
