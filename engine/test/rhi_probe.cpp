//
// rhi_probe —— M1 验收程序
//
// 它要证明的五件事：
//   1. 后端注册表工作正常（D3D12 注册成功；未实现的 Vulkan 干净地返回 nullptr）
//   2. 适配器选择选对了卡（本机有多个"显示适配器"，必须选中 RTX 4080 SUPER）
//   3. D3D12 调试层真的开起来了（不是静默降级）
//   4. 帧循环的 BeginFrame/EndFrame + fence 能连续跑若干帧而不出错
//   5. 误用检测真的会触发（--selftest，见下）
//
// 注意：M1 阶段它能验证到「提交空命令列表」为止 —— 真正的绘制要等 M3。
// 这本身就是有意义的验收：如果 fence 逻辑和 frame slot 轮转有问题，
// 这里就会暴露（首次实测就是这样抓到了「命令列表未重置」的 bug）。
//
// ── 关于 --selftest ───────────────────────────────────────────────────
//
// 【为什么需要它】后端里那些"防御性报错"（Begin 两次、End 没配对、
// 帧内漏调 End）如果从来没有被触发过，就等于**未经验证的代码**。
// 它们的价值恰恰在于"错误发生时能被看见"，所以必须证明它们真的会报。
//
// 一条从未失败过的检查不能算检查 —— 这是本项目里反复出现的教训
// （RHI 边界检查也踩过同一个坑：因为找不到 rg/grep 而静默失效）。
//
// 「帧内漏调 End」这条测试同时验证了 D3D12Device::EndFrame 里的自动关闭路径，
// 它的存在价值是：不做的话，这条最重要的防御路径只会在用户忘记调 End 时
// 才被执行 —— 而那正是你最不希望它也有 bug 的时刻。
//
// 用例 5 把同一条纪律用到了 **Renderer 层**：`Renderer::EndFrame` 与
// `Renderer::Shutdown` 各有一条「pass 还开着」的检查，写完之后从来没有
// 被触发过。它们同样是纯防御代码 —— 只在调用方忘记 EndPass 时才第一次执行。
//
#include "runtime/core/thread/thread.hpp"
#include "runtime/core/thread/thread_affinity.hpp"
#include "runtime/render/renderer/engine_render_context.hpp"
#include "runtime/render/renderer/render_mode.hpp"
#include "runtime/render/renderer/renderer.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/command_list.hpp"
#include "runtime/window/glfw_window.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

// 探针（M2 / M3 前置验证）。实现在 runtime/ 下对应的 probe 目录里 ——
// 它们用了 D3D12 类型，所以刻意不放在 rhi/ 公共层里。
namespace Daedalus::Shader
{
int RunShaderProbe(const char* shader_output_dir);  // render/rhi/d3d12/create_shader_test.cpp
}

// ── 【`--test-all` 的实现在 test_all.cpp】────────────────────────────
//
// 它把全部检查跑成一次（每个检查一个**子进程**，所以一个崩了不会带走
// 其余）。声明在这里，是因为它需要 `argv[0]` —— 而 argv 只有 main 有。
//
// `expected_checks` 由 `kFlagDocs` 里 `is_check == true` 的条数**算出来**
// （见 `FlagCountsAsCheck()`），不是手工常量。理由见 `FlagDoc::is_check`：
// 一个手工维护的数字会与表分叉，而分叉的样子是全绿。
namespace Daedalus::Probe
{
int RunTestAll(const char* self_path, bool include_vulkan, size_t expected_checks);
}

// ── 【后端缺失时**不要**在这里另定义一个同名函数】（D20）──────────────
//
// 第一版的替身是 `#if !Daedalus_RHI_HAS_D3D12 int RunShaderProbe(...) {...} #endif`
// —— 完全互补的条件，看起来不可能冲突。**但它冲突了**，实测症状：
//
//     （D3D12 打开的构建里）--shader-probe 打出了"this probe was NOT built"
//
// 因为两个定义**同时存在**：`create_shader_test.cpp` 里的真实现在库里，
// 而 `rhi_probe.obj` 里有一个同名符号 —— 链接器在 obj 里找到了，
// **就没去库里取**。互补的 `#if` 保证了"源码层面只有一个定义"，
// 但保证不了"链接器会挑对那个"。
//
// 【正确的形状：缺失时不在这一层定义函数，只在**调用点**处理】
// 这样"谁提供 `RunShaderProbe`"永远只有一个答案：
//   D3D12 打开 → `create_shader_test.cpp`（在库里）
//   D3D12 关闭 → 没人提供，而两个调用点自己打印原因并返回 2
//
// 【替身曾经住过两个更糟的地方，一并记下】
//   ① `create_shader_test.cpp` 的 `#else` —— 那里在 D20 之后**整个文件不进
//      编译**，所以 `#else` 不存在（症状：LNK2019）
//   ② 这里，用互补 `#if` —— 症状：链接器挑了这个 obj 里的
// 两处的共同教训：**替身的位置要么由构建配置唯一决定，
// 要么就干脆不要有第二个定义。**

namespace Daedalus::Render
{
// 【D24 的判据】它只跑一次（不接 BackendApi）：那个缺陷完全住在
// `EngineRenderContext` 的线程原语里，一行 RHI 代码都不碰，
// 所以两个后端跑的是同一段代码。
int RunSuspendShutdownProbe();  // render/probe/suspend_shutdown_probe.cpp

int RunSwapChainProbe(uint32_t frames_to_render,
                      Daedalus::RHI::BackendApi api);  // render/probe/
int RunTriangleProbe(const char* shader_output_dir,
                     uint32_t frames,
                     Daedalus::RHI::BackendApi api,
                     const char* shader_extension,
                     const char* vs_entry,
                     const char* ps_entry);  // render/probe/
int RunCubeProbe(const char* shader_output_dir,
                 uint32_t frames,
                 Daedalus::RHI::BackendApi api,
                 const char* shader_extension,
                 const char* vs_entry,
                 const char* ps_entry);  // render/probe/
int RunScene(const char* shader_output_dir,
             uint32_t grid,
             bool unbounded,
             Daedalus::Renderer::RenderMode render_mode,
             Daedalus::RHI::BackendApi api,
             const char* shader_extension,
             const char* vs_entry,
             const char* ps_entry,
             // 0 表示"不主动改尺寸"（默认，与加这两个参数之前逐字节一致）
             uint32_t resize_at_frame,
             uint32_t resize_to_width,
             uint32_t resize_to_height,
             uint32_t frames,  // P6: fast tiers use a shorter budget; default 600
             // P4b：非空 = 从 glTF 实例列表创建场景；asset_probe=true 走资产判据
             const char* gltf_path,
             bool asset_probe);  // probe/scene.cpp
int RunContractTest();  // probe/contract_test.cpp
int RunRenderPassProbe(Daedalus::RHI::BackendApi api);  // probe/render_pass_probe.cpp
int RunFormatProbe(Daedalus::RHI::BackendApi api);  // probe/format_probe.cpp
int RunTextureProbe(const char* shader_output_dir,
                    uint32_t frames,
                    Daedalus::RHI::BackendApi api,
                    const char* shader_extension,
                    const char* vs_entry,
                    const char* ps_entry);  // probe/texture_probe.cpp
int RunBackendProbe();  // probe/backend_probe.cpp
int RunThreadProbe();  // probe/thread_probe.cpp
int RunAffinityProbe(Daedalus::RHI::BackendApi api);  // probe/affinity_probe.cpp
// P4 / D19：glTF 最小子集的 headless 解析判据（不需要 GPU）。
int RunContentProbe(const char* asset_dir);  // probe/content_probe.cpp
// P5a / D16：输入帧快照状态机的 headless 判据（不需要 GPU/窗口）。
int RunInputProbe();  // probe/input_probe.cpp
}

namespace
{

// 创建一个不接管图形 API 的窗口。DXGI 需要 HWND 来创建交换链；
// GLFW 已经处理好了窗口创建与消息循环，代价只是多一个依赖 ——
// 我们本来就在用它。
//
// 名字刻意不叫 CreateWindow —— 那会撞上 windows.h 的同名宏
// （glfw3native.h 会把 <windows.h> 拉进来，宏会污染所有包含它的翻译单元）。
std::unique_ptr<Daedalus::WindowSystem> MakeProbeWindow(uint32_t width, uint32_t height)
{
    auto window = std::make_unique<Daedalus::GlfwWindow>();

    Daedalus::WindowCreateInfo info;
    info.width = static_cast<uint16_t>(width);
    info.height = static_cast<uint16_t>(height);
    info.title = "Daedalus RHI Probe";
    window->Initialize(info);

    return window;
}

void PrintHeader(const char* title)
{
    std::printf("\n=== %s ===\n", title);
}

// ─────────────────────────────────────────────────────────────────────
// 16 个"会产生命令"的操作，各发一次
// ─────────────────────────────────────────────────────────────────────
//
// 【这份清单现在住在 probe/affinity_probe.cpp —— 这里不再是它的家】
//
// 它原来在这里，由 `--selftest` 用例 6 使用（D3D12 专属）。
// 但归属检查收在**两个后端**的录制守卫里，只验 D3D12 会留下一个真实的缺口：
// Vulkan 忘了记所有者的话，检查永远放行，而所有探针仍然全绿。
//
// 所以那份扫描搬去了 `--affinity-probe`，在那里对两个后端跑同一段代码。
// **删掉这里的副本，而不是留两份** —— 两份清单会在下一次加操作时分叉，
// 而这个项目已经为"两份真相"付过好几次代价了。

// ─────────────────────────────────────────────────────────────────────
// M1 主验收：设备创建 + 能力 + 空帧循环 + 负向测试
// ─────────────────────────────────────────────────────────────────────
int RunMilestoneCheck()
{
    // ② 枚举适配器。这一步对排查「选错显卡」非常有用 ——
    //    本机有多个虚拟/集成显示适配器，必须先看清楚有哪些。
    //
    // 【守卫的是"这个后端被编进来了吗"，不是"这是不是 Windows"】
    // `EnumerateD3D12Adapters` 的声明与定义都在 `rhi/d3d12/` 里，所以
    // `Daedalus_RHI_HAS_D3D12=0` 的构建里它不存在。以前这里的判据是平台
    // （在 `device.hpp` 里），与"宏关掉了这一个后端"是两件事
    // —— 那正是 D11 的形态。（2026-10 架构审计。）
    //
    // （`RunShaderProbe` 那两处调用点**需要**各自的守卫：本构建里它可能
    //   根本不存在 —— 替身已经取消，见声明上方那段说明。）
#if Daedalus_RHI_HAS_D3D12
    Daedalus::RHI::Backend::EnumerateD3D12Adapters();
#endif

    // ③ 创建 RHI 设备
    PrintHeader("creating D3D12 device");

    Daedalus::RHI::DeviceDesc desc;
    desc.api = Daedalus::RHI::BackendApi::D3D12;
    desc.enable_validation = true;
    desc.frames_in_flight = 2;
    desc.adapter_index = 0;  // 0 = 自动挑选（跳过软件/虚拟适配器，取显存最大者）
    desc.debug_name = "DaedalusProbe";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "\n[probe] FAILED: Device::Create returned null\n");
        return 1;
    }

    const Daedalus::RHI::DeviceCaps& caps = device->GetCaps();

    // ④ 打印能力。这就是 DeviceCaps 存在的意义 ——
    //    渲染层将来只读这里，而不是写 #if PLATFORM_WINDOWS。
    PrintHeader("device caps");
    Daedalus::RHI::LogDeviceCaps(caps);

    // ⑤ 窗口。M2 引入交换链时它会被用到；这里先建出来验证
    //    GetNativeWindowHandle 的链路是通的（HWND 能取到）。
    std::unique_ptr<Daedalus::WindowSystem> window = MakeProbeWindow(1280, 720);
    std::printf("\n[RHI] native window handle: %p\n", window->GetNativeWindowHandle());

    // ⑥ 跑几帧空帧循环，验证 frame slot 轮转与 fence 逻辑
    //
    //    循环次数刻意大于 frames_in_flight —— 这样才会走到
    //    「同一个 slot 被第二次复用」这条路径，而那里正是
    //    N-buffering 最容易出错的地方（分配器与命令列表的 Reset 时机）。
    PrintHeader("frame loop (empty frames)");
    constexpr uint32_t kFramesToRun = 5;
    for (uint32_t frame = 0; frame < kFramesToRun; ++frame)
    {
        device->BeginFrame();

        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        if (cmd == nullptr)
        {
            std::fprintf(stderr, "[probe] FAILED: GetCommandList returned null\n");
            Daedalus::RHI::Device::Destroy(device);
            return 1;
        }

        cmd->Begin();
        // M1 阶段这里还没有任何可录制的操作。
        // M3 之后这里会变成：设置 PSO -> 设置渲染目标 -> Draw(3)。
        cmd->End();

        device->EndFrame();

        std::printf("[probe] frame %u submitted\n", frame);
    }

    // ⑦ 验证内存统计接口通了（M1 全是 0，M4 之后才有内容）
    const Daedalus::RHI::Device::MemoryStats stats = device->GetMemoryStats();
    std::printf("\n[RHI] memory stats: live_buffers=%llu live_textures=%llu pending_retire=%llu\n",
                static_cast<unsigned long long>(stats.live_buffer_count),
                static_cast<unsigned long long>(stats.live_texture_count),
                static_cast<unsigned long long>(stats.pending_retire_count));

    // ⑧ 验证「请求未注册的后端」是干净失败而不是崩溃。
    //    这条测试看起来琐碎，但它是抽象层的边界测试：
    //    上层拿到 nullptr 就能明确报错，而不是链接期缺符号或运行期野指针。
    //
    // ─────────────────────────────────────────────────────────────────────
    // 【这一段曾经用 Vulkan 来测，那个选择过期了 —— 值得记下来】
    //
    // 原来它请求的是 `BackendApi::Vulkan`，期望拿到 nullptr，并打印
    // "Vulkan backend correctly reports unsupported"。
    // 那在 **M5 之前**成立：Vulkan 后端还没实现、没注册。
    //
    // Vulkan 一实装，`InitializeRHI()` 就把它注册上了（见 rhi.cpp），
    // 于是 `Device::Create(Vulkan)` 返回一个**合法设备**，这段立刻变成
    // 必然失败 —— 而且失败它会**提前 return，连后面的着色器探针都不跑**。
    //
    // 后果是一整条链断掉：`build_win.bat` 检查的两个字符串
    // （"milestone check done" 与 "shader-probe] OK"）都不会出现，
    // 于是那个"一键构建并验证"的脚本必然报 FAILED。
    //
    // 【为什么会一直没被发现】`build_win.bat` 本身没有被任何检查覆盖 ——
    // 它是**做检查的那个东西**，而"检查者的检查"这一层是空的。
    // 这正是本项目元教训的又一次复现。
    //
    // 【修法：不再点名任何一个后端，而是用一个无效的枚举值】
    // 这样这条测试就**独立于"当前实现了哪些后端"** ——
    // 将来再加第三个后端也不会让它过期。
    // 无效值会走 `ToString` 的兜底分支返回 "Unknown"，而后端查找失败 ——
    // 正是要验的那条路径。
    // ─────────────────────────────────────────────────────────────────────
    PrintHeader("negative test: requesting an unregistered backend");
    {
        const auto bogus_api = static_cast<Daedalus::RHI::BackendApi>(99);

        Daedalus::RHI::DeviceDesc bogus_desc;
        bogus_desc.api = bogus_api;
        Daedalus::RHI::Device* bogus = Daedalus::RHI::Device::Create(bogus_desc);
        if (bogus != nullptr)
        {
            std::fprintf(stderr, "[probe] UNEXPECTED: an unregistered backend returned a device\n");
            Daedalus::RHI::Device::Destroy(bogus);
            Daedalus::RHI::Device::Destroy(device);
            window->ShutdownSystem();
            return 1;
        }
        std::printf("[probe] OK: an unregistered backend correctly returns nullptr\n");
    }

    // ⑨ 清理。顺序：先销毁设备（内部 WaitIdle + 清空退役队列），再销毁窗口。
    //    反过来的话，设备析构时可能还在引用一个已经被销毁的窗口。
    PrintHeader("shutdown");
    Daedalus::RHI::Device::Destroy(device);

    window->ShutdownSystem();
    window.reset();

    std::printf("\n[probe] milestone check done\n");
    return 0;
}

// ─────────────────────────────────────────────────────────────────────
// 误用检测自检
//
// 刻意触发三条错误路径，把期望的报错文本打到 stderr。
// run_selftest.ps1 会逐条校验这些文本是否出现。
//
// 之所以不做成"内嵌断言 + 自动判定"：那些报错是 fprintf(stderr) 出去的，
// 程序内部看不到自己说过什么。让外部脚本校验文本，
// 顺带也就验证了"报错文本本身是可被检索的"——这对 CI 日志排查同样重要。
// ─────────────────────────────────────────────────────────────────────
int RunSelfTest()
{
    PrintHeader("self test: misuse detection (RHI command list + Renderer frame structure)");

    Daedalus::RHI::DeviceDesc desc;
    desc.api = Daedalus::RHI::BackendApi::D3D12;
    desc.frames_in_flight = 2;
    desc.adapter_index = 0;
    desc.debug_name = "DaedalusSelfTest";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[selftest] FAILED: Device::Create returned null\n");
        return 2;
    }

    // 帧标记打到 stderr 而不是 stdout：stdout 是块缓冲（重定向到文件时更明显），
    // stderr 无缓冲。调试时序问题时把标记放 stderr，才能和错误信息正确交错。
    uint32_t frame_no = 0;
#define SELFTEST_FRAME(tag) \
    std::fprintf(stderr, "[selftest] --- frame %u: %s ---\n", frame_no++, tag)

    // ── 断言失败计数 —— 与"误用被报出来"是**两件事** ─────────────
    //
    // 【为什么必须有它，而且是独立的一个计数器】
    // 用例 1–5 验的是"误用会被检测并**报告**"。报告是**期望的结果**，
    // 所以那些用例不该影响退出码 —— `run_selftest.ps1` 断言的正是
    // "probe exit code 0 (misuse is reported, not fatal)"。
    //
    // 但用例 6 验的是别的东西：**我们自己的一个断言对不对**。
    // 它 FAILED 的时候必须计入退出码，否则一条印着 FAILED 却退 0 的
    // 断言在自动化里等于不存在 —— 本项目在 `--scene` 那边已经踩过这条，
    // 这里差点重演（注入"`IsMeshValid` 恒为真"时：FAILED 打印了，
    // 退出码 0）。
    //
    // 两个计数器分开，是因为它们的**语义**不同：混成一个会让
    // "误用被报出来"把退出码顶成非 0，而那会直接违反本文件对外的契约。
    uint32_t assertion_failures = 0;

    // ─────────────────────────────────────────────────────────────
    // 用例顺序是刻意安排的：先跑**干净帧**，再跑误用帧。
    //
    // 原因：实测发现「分配器被 Reset→打开命令列表→Close，但从未
    // ExecuteCommandLists」之后，下一次 Reset 该分配器会返回 E_FAIL。
    // 把误用用例放到最后，就能验证「干净路径完全不受影响」，
    // 从而确认故障只来自那条特定序列，而不是帧生命周期本身有错。
    // ─────────────────────────────────────────────────────────────

    // 用例 0-1：基线 —— 连续两个干净帧
    for (uint32_t i = 0; i < 2; ++i)
    {
        std::printf("[selftest] case 0.%u: clean frame (baseline)\n", i);
        SELFTEST_FRAME("clean baseline frame");
        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        cmd->Begin();
        cmd->End();
        device->EndFrame();
    }

    // 用例 2：End() 没配对
    {
        std::printf("[selftest] case 2: End() without Begin() -> expect MISUSE\n");
        SELFTEST_FRAME("End() without Begin()");
        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        cmd->End();
        device->EndFrame();
    }

    // 用例 3：Begin() 两次
    {
        std::printf("[selftest] case 3: Begin() twice -> expect MISUSE\n");
        SELFTEST_FRAME("Begin() twice");
        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        cmd->Begin();
        cmd->Begin();
        cmd->End();
        device->EndFrame();
    }

    // 用例 4：帧内漏调 End()
    //
    // 这条最关键：它验证的是 D3D12Device::EndFrame 里的自动关闭路径。
    // 不做这个测试的话，那段防御代码只会在用户真的忘记调 End 时才第一次执行 ——
    // 而那正是最不希望它也有 bug 的时刻。
    {
        std::printf("[selftest] case 4: Begin() without End() at EndFrame -> expect auto-close\n");
        SELFTEST_FRAME("Begin() without End()");
        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        cmd->Begin();
        // 故意不调用 cmd->End()
        device->EndFrame();
    }

    // 用例 5：BeginPass() 没配对 EndPass()
    //
    // 【为什么这条必须做，而不是"代码写了就算"】
    // `Renderer::EndFrame` 与 `Renderer::Shutdown` 各有一条「pass 还开着」
    // 的检查，但**从来没有被触发过** —— 全是纯防御代码。一条从没失败过的
    // 检查不能算检查（本文件开头那段说明讲的就是这件事），所以这里主动
    // 把它踩响，并让 run_selftest.ps1 断言那两条文本真的出现。
    //
    // 【形状照抄 engine_render_context.cpp 的真实帧】
    // 录制由**调用方**开始（`cmd->Begin()`），不是 `Renderer::BeginFrame`
    // 做的 —— 第一次写这个用例时漏了它，于是顺带触发了 BeginPass 里
    // 另一条"no recording command list"告警。那会让这次注入的指纹变成
    // 两条不相干的报错，而**一次注入只该有一个指纹**。
    // 所以这里把 `cmd->Begin()/End()` 补齐，唯一的不平衡点就只剩 EndPass。
    //
    // 【为什么用 color_count = 0】
    // 这两条检查只依赖 `m_in_pass`，与附着点无关；而 selftest 没有交换链，
    // 本来就绑不了真的附着点。零附着点在 D3D12 上是合法的
    // （`OMSetRenderTargets(0, ...)`），viewport 退化到 1x1 且不报错 ——
    // 于是这个用例的 stderr 里只会有我们想验证的那两条。
    {
        std::printf("[selftest] case 5: BeginPass() without EndPass() -> expect a report\n");
        SELFTEST_FRAME("BeginPass() without EndPass()");

        Daedalus::Renderer::Renderer renderer;
        Daedalus::Renderer::RendererDesc renderer_desc;
        renderer_desc.device = device;
        renderer_desc.debug_name = "renderer-misuse";
        renderer.Initialize(renderer_desc);

        renderer.BeginFrame();

        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        Daedalus::Renderer::Renderer::PassDesc pass;
        pass.debug_name = "unclosed";
        renderer.BeginPass(pass);
        // 故意不调用 renderer.EndPass()

        cmd->End();
        renderer.EndFrame();  // -> EndFrame 报告「pass 还开着」

        // Shutdown 也有一条同样的检查，而且 `m_in_pass` 仍为 true
        // （EndFrame 刻意**不**自动收尾），所以这一条也应当报出来 ——
        // 同一个注入让两条检查各报一次，这正是"两条都活着"的指纹。
        renderer.Shutdown();
    }

    // 用例 6（线程归属的 16 操作扫描）**已经搬走**。
    //
    // 它曾在 751a574 里作为这里的用例 6 存在，只跑 D3D12。搬走的理由是
    // 归属检查收在**两个后端**的录制守卫里，而只验一边会留下一个真实缺口：
    // Vulkan 忘了记所有者的话检查永远放行，而所有探针仍然全绿。
    //
    // 新家：`--affinity-probe`（probe/affinity_probe.cpp），
    // 对两个后端跑同一段代码，并且多一条反向断言（所有者线程**不该**被拒）。

    // ── 用例 6：`IsMeshValid` 必须真的会变 false ─────────────────
    //
    // 【为什么这一条必须存在】
    // `Renderer::IsMeshValid` 取代了 `const Mesh* GetMesh(handle)` ——
    // 后者把 `Mesh`（带着两个 `RHI::BufferHandle`）递给了应用层，
    // 而那不该是应用层可达的 API。收窄之后应用层唯一能问的是
    // "这个句柄还有效吗"。
    //
    // 而一个**恒为 true** 的 `IsMeshValid` 与一个正确的实现看起来一样 ——
    // 本文件开头那段说明讲的就是这件事。所以这里让它**必须翻面**：
    // 建一个网格 → 有效；销毁它 → 必须无效。
    //
    // 【它顺带验的是什么】`ResourcePool` 的**世代计数**。槽位被回收后
    // `generation` 递增，于是旧句柄不再匹配 —— "悬垂句柄可检测"那条设计
    // 在**渲染器这一层**的可观测后果，就是这个 bool 从 true 变 false。
    // （池自身的行为在 `--contract` 里有 0 依赖的用例；这条验的是
    //   它经过 MeshPool -> Renderer 两层转发之后仍然成立。）
    {
        std::printf("[selftest] case 6: IsMeshValid must flip to false after DestroyMesh\n");
        SELFTEST_FRAME("IsMeshValid lifetime");

        Daedalus::Renderer::Renderer renderer;
        Daedalus::Renderer::RendererDesc renderer_desc;
        renderer_desc.device = device;
        renderer_desc.debug_name = "renderer-meshvalid";
        renderer.Initialize(renderer_desc);

        // 空句柄必须无效 —— 否则"从未创建"与"创建成功"无法区分。
        const bool empty_invalid = !renderer.IsMeshValid(Daedalus::Renderer::MeshHandle{});

        // 一份最小几何：一个三角形。用 `StandardVertex` 与 renderer 层
        // 那唯一的布局，本文件不手写 location/offset/format。
        const Daedalus::Renderer::StandardVertex verts[3] = {
            {{0.0f, 0.5f, 0.0f}, {1.0f, 0.0f, 0.0f}},
            {{0.5f, -0.5f, 0.0f}, {0.0f, 1.0f, 0.0f}},
            {{-0.5f, -0.5f, 0.0f}, {0.0f, 0.0f, 1.0f}},
        };
        const uint32_t indices[3] = {0, 1, 2};

        Daedalus::Renderer::MeshDesc mesh_desc;
        mesh_desc.vertices = verts;
        mesh_desc.vertex_bytes = sizeof(verts);
        mesh_desc.layout = Daedalus::Renderer::MakeStandardVertexLayout();
        mesh_desc.indices = indices;
        mesh_desc.index_count = 3;
        mesh_desc.debug_name = "LifetimeTri";

        const Daedalus::Renderer::MeshHandle h = renderer.CreateMesh(*device, mesh_desc);
        const bool valid_after_create = renderer.IsMeshValid(h);

        renderer.DestroyMesh(*device, h);
        const bool invalid_after_destroy = !renderer.IsMeshValid(h);

        renderer.Shutdown();

        // 【为什么打出这一行而不是只 printf 一段说明】
        // `run_selftest.ps1` 逐条校验的是**文本**。把三个结果打进一行，
        // 那条断言就只需要匹配这一行 —— 与用例 5 靠 stderr 文本断言
        // 是同一个手法（那里断的是两条报错，这里断的是一个结论）。
        //
        // 【但文本只是一个指纹，退出码才是判据】注入"`IsMeshValid` 恒为真"
        // 时这一行会变成 `empty=0 created=1 destroyed=0 -> FAILED` ——
        // 而一开始它**照样退 0**。所以下面把它计入 `assertion_failures`。
        const bool lifetime_ok = empty_invalid && valid_after_create && invalid_after_destroy;
        if (!lifetime_ok)
        {
            ++assertion_failures;
        }
        std::fprintf(stderr,
                     "[selftest] IsMeshValid: empty=%d created=%d destroyed=%d -> %s\n",
                     empty_invalid ? 1 : 0,
                     valid_after_create ? 1 : 0,
                     invalid_after_destroy ? 1 : 0,
                     lifetime_ok ? "OK" : "FAILED");
    }

    // ── 用例 7：`SetRenderMode` 必须接受"启动前"、拒绝"启动后" ──────
    //
    // 【为什么这一条必须存在】
    // 2026-10 的架构审计发现 `SetRenderMode` **允许运行期切换**，而
    // `docs/render-thread-design.md` §2.7 却声称它"明确拒绝" ——
    // 文档与代码相反，而两个方向都会坏：
    //
    //   I -> T：`Initialize` 只在 Threaded 时起线程，所以没有消费者 ——
    //           队列信用写满后主线程**永久阻塞**（Acquire 无超时）
    //   T -> I：渲染线程仍活着，主线程也去 `GetCommandList()` →
    //           归属断言拒绝返回 nullptr（Release 下是数据竞争）
    //
    // 修法是"只允许 `m_initialized == false` 的那一次"。而**一个
    // 从不拒绝的守卫与一个正确的守卫看起来完全一样** —— 所以这里必须
    // 让它两侧都被踩到：初始化前必须成功、初始化后必须被拒。
    //
    // 【为什么用 Immediate 而不是 Threaded】
    // 这条用例验的是**守卫**，与线程无关，而 Immediate 一行线程都不起 ——
    // 用例更快，也不会和用例 1-6 的帧生命周期纠缠。
    {
        std::printf("[selftest] case 7: SetRenderMode accepts pre-init, refuses post-init\n");
        SELFTEST_FRAME("SetRenderMode guard");

        bool accepted_pre_init = false;
        bool refused_post_init = false;
        bool rejected_without_window = false;

        {
            Daedalus::Renderer::EngineRenderContext context;

            // ① 初始化**之前**：必须接受，否则启动期设模式这条路就断了。
            const Daedalus::Renderer::RenderMode before = context.GetRenderMode();
            context.SetRenderMode(Daedalus::Renderer::RenderMode::Threaded);
            accepted_pre_init =
                (context.GetRenderMode() == Daedalus::Renderer::RenderMode::Threaded);
            context.SetRenderMode(before);  // 还原

            // ② 没有窗口时必须**干净失败**，而不是走到后端再报错。
            //    这条守卫是同一轮加的：`native_window` 原本只在后端内部
            //    被拒，调用方看到的报错没有调用点。
            Daedalus::Renderer::EngineRenderContext::Desc bad_desc;
            bad_desc.native_window = nullptr;
            bad_desc.debug_name = "no-window";
            rejected_without_window = !context.Initialize(bad_desc);

            // ③ 真初始化之后：必须拒绝。
            //    这里要一个真窗口 + 真设备 —— 用与用例 1-6 同一个隐藏窗口。
            auto window = std::make_unique<Daedalus::GlfwWindow>();
            Daedalus::WindowCreateInfo wci;
            // 【`is_visible`，不是 `hidden`】`WindowCreateInfo` 没有 hidden 字段。
            // 隐藏窗口仍会被真实创建（DXGI 要一个真 HWND），只是不显示 ——
            // 这正是其余探针用的手法。
            wci.width = 256;
            wci.height = 256;
            wci.title = "DaedalusRenderModeGuard";
            wci.is_visible = false;

            // 【`Initialize` 返回 void】`WindowSystem::Initialize` 没有失败返回 ——
            // 失败会让 `GetNativeWindowHandle()` 给出 nullptr，而下面那条
            // 交给 `EngineRenderContext` 之后正好会**被它新加的守卫拒绝**。
            window->Initialize(wci);

            {
                Daedalus::Renderer::EngineRenderContext::Desc desc;
                desc.native_window = window->GetNativeWindowHandle();
                desc.width = 256;
                desc.height = 256;
                desc.debug_name = "render-mode-guard";

                if (context.Initialize(desc))
                {
                    const Daedalus::Renderer::RenderMode mode_before = context.GetRenderMode();
                    context.SetRenderMode(Daedalus::Renderer::RenderMode::Threaded);
                    refused_post_init = (context.GetRenderMode() == mode_before);
                    context.Shutdown();
                }
            }
            window->ShutdownSystem();
        }

        const bool guard_ok = accepted_pre_init && rejected_without_window && refused_post_init;
        if (!guard_ok)
        {
            ++assertion_failures;
        }
        std::fprintf(stderr,
                     "[selftest] SetRenderMode guard: accepted_pre_init=%d "
                     "rejected_without_window=%d refused_post_init=%d -> %s\n",
                     accepted_pre_init ? 1 : 0,
                     rejected_without_window ? 1 : 0,
                     refused_post_init ? 1 : 0,
                     guard_ok ? "OK" : "FAILED");
    }

    // ── 用例 8：Threaded 下**不调 Shutdown()** 也不能终止进程 ────────
    //
    // 【为什么这一条必须存在】
    // `~EngineRenderContext` 原来只打印一句警告、**不停线程**。而
    // `Daedalus::Thread` 里的 `std::thread` 在 joinable 时析构 →
    // **`std::terminate`**（确定性 abort，不是竞态）。
    //
    // 触发路径是最常见的那种：Threaded 模式下 `Initialize` 成功之后，
    // 任何一条不调 `Shutdown()` 就离开作用域的路径 —— 例如资产加载失败
    // 就 `return 1`。现有两条退出路径（`probe/scene.cpp` 的两处）都调了
    // `Shutdown()`，所以这个缺陷在自动化里**从来没被走过**。
    //
    // 【它为什么能放进 --selftest】
    // 要证明的正是"不调 Shutdown 也不会死"，所以用例只需一个真窗口 +
    // 真设备让 Threaded 初始化成功，然后**故意不调 Shutdown()**。
    //
    // 【注入方式（本条的可证伪性）】
    // 把 `~EngineRenderContext` 里那次 `StopRenderThread()` 删掉，
    // 本条会以 `std::terminate` 收场（进程在 `~Thread` 处 abort，退出码非 0）
    // —— 所以它的"失败形态"是**进程级**的，而不是打印一行 FAILED。
    // 这正是它值得单独立案的原因：它不会给你一条可读的报错。
    {
        std::printf(
            "[selftest] case 8: Threaded init destroyed without Shutdown() must not terminate\n");
        SELFTEST_FRAME("destructor stops the render thread");

        bool threaded_init_ok = false;
        {
            auto window = std::make_unique<Daedalus::GlfwWindow>();
            Daedalus::WindowCreateInfo wci;
            wci.width = 256;
            wci.height = 256;
            wci.title = "DaedalusDtorThread";
            wci.is_visible = false;
            window->Initialize(wci);

            {
                Daedalus::Renderer::EngineRenderContext context;
                Daedalus::Renderer::EngineRenderContext::Desc desc;
                desc.native_window = window->GetNativeWindowHandle();
                desc.width = 256;
                desc.height = 256;
                desc.debug_name = "dtor-thread";
                desc.render_mode = Daedalus::Renderer::RenderMode::Threaded;

                threaded_init_ok = context.Initialize(desc);

                // 【故意不调 context.Shutdown()】
                // 这一句就是本条用例的全部内容 —— 析构体必须自己停掉线程。
                // 走出这个作用域而没有 abort，就说明 D06 的修复生效了。
            }
            window->ShutdownSystem();
        }

        // 【判据分两层，因为两层失败形态不同】
        //   `threaded_init_ok` —— 线程化初始化真的成功了。若它为 false，
        //      这条用例**什么都没验到**（根本没有线程可泄漏），必须报
        //      FAILED 而不是"没崩就算过"。
        //   执行到这一行      —— 进程没有在 `~Thread` 处 terminate。
        const bool dtor_ok = threaded_init_ok;
        if (!dtor_ok)
        {
            ++assertion_failures;
        }
        std::fprintf(stderr,
                     "[selftest] destructor stops the render thread: threaded_init=%d "
                     "no_terminate=1 -> %s\n",
                     threaded_init_ok ? 1 : 0,
                     dtor_ok ? "OK" : "FAILED");
    }

    // ── 用例 9：二次 `Initialize` 必须被**拒绝**（D12 + D13）─────────
    //
    // 【为什么这一条必须存在】
    // `Renderer::Initialize` 原来没有重入守卫，于是
    // `Initialize → Shutdown → Initialize → Shutdown` 的第二次收尾
    // 会在第一行返回（`m_shutdown_done` 仍是 true）→ `DestroyAll` 永不执行
    // → 静默泄漏；而 `EngineRenderContext::Initialize` 同样没有守卫，
    // 第二次会**覆盖** `m_device` → 整个第一代设备泄漏。
    //
    // 【判据为什么是"必须被拒"而不是"必须能重来"】
    // 因为一个 Widget 实例对应一次"拿到设备"的生命周期。与其猜一个
    // reset 语义（那需要论证"第一个设备的资源怎么办"），不如让调用方
    // 明确失败 —— 这就是 `Renderer::Initialize` 现在返回 false 的理由。
    //
    // 【它同时是一条"设备没泄漏"的间接证据】
    // 第二次 `Initialize` 被拒 = 没有第二个设备被创建 = 第一个没有被覆盖。
    // 直接数设备数量做不到（RHI 没有那个查询），所以判据落在这里。
    //
    // 【证伪时顺带发现的：二次初始化不只是泄漏，它还会当场失败】
    // 注入"守卫失效"之后，D3D12 侧立刻报：
    //
    //     [RHI][D3D12] CreateSwapChainForHwnd failed (hr=0x80070005)
    //
    // `0x80070005` = `E_ACCESSDENIED`。也就是说在同一窗口上建第二个
    // 交换链在 D3D12 上是**被拒绝**的 —— 所以这个守卫挡掉的不只是
    // 一次静默泄漏，还有一个具体的、每个后端表现不同的失败
    // （Vulkan 那边未必拒绝，那就成了跨后端分歧）。
    // 这条证据比"泄漏"更有说服力：它说明重入在**今天**就会坏。
    {
        std::printf("[selftest] case 9: a second Initialize must be refused, not leak\n");
        SELFTEST_FRAME("re-entrant Initialize is refused");

        bool renderer_refused = false;
        bool context_refused = false;

        {
            Daedalus::Renderer::Renderer renderer;
            Daedalus::Renderer::RendererDesc rd;
            rd.device = device;
            rd.debug_name = "reentrant-renderer";
            const bool first = renderer.Initialize(rd);

            // 【故意不调 Shutdown()】—— 那才是"还活着"的状态，
            // 也是重入守卫要挡的那一种。`m_shutdown_done` 为 false，
            // 所以拒绝的理由必须是 `m_initialized`，而不是已收尾。
            Daedalus::Renderer::RendererDesc rd2;
            rd2.device = device;
            rd2.debug_name = "reentrant-renderer-2";
            const bool second = renderer.Initialize(rd2);

            renderer_refused = first && !second;
            renderer.Shutdown();
        }

        {
            auto window = std::make_unique<Daedalus::GlfwWindow>();
            Daedalus::WindowCreateInfo wci;
            wci.width = 256;
            wci.height = 256;
            wci.title = "DaedalusReentrant";
            wci.is_visible = false;
            window->Initialize(wci);

            {
                Daedalus::Renderer::EngineRenderContext context;
                Daedalus::Renderer::EngineRenderContext::Desc desc;
                desc.native_window = window->GetNativeWindowHandle();
                desc.width = 256;
                desc.height = 256;
                desc.debug_name = "reentrant-context";

                const bool first = context.Initialize(desc);
                // 第二次必须被拒 —— 允许它就会覆盖 m_device 并泄漏第一代。
                const bool second = context.Initialize(desc);
                context_refused = first && !second;

                context.Shutdown();
            }
            window->ShutdownSystem();
        }

        const bool reentrant_ok = renderer_refused && context_refused;
        if (!reentrant_ok)
        {
            ++assertion_failures;
        }
        std::fprintf(stderr,
                     "[selftest] re-entrant Initialize refused: renderer=%d context=%d -> %s\n",
                     renderer_refused ? 1 : 0,
                     context_refused ? 1 : 0,
                     reentrant_ok ? "OK" : "FAILED");
    }

#undef SELFTEST_FRAME

    Daedalus::RHI::Device::Destroy(device);
    std::printf("\n[selftest] self test finished (see stderr for the expected diagnostics)\n");

    // 【两个不同的东西，两个不同的退出码】
    //   误用被如期报出来   → 那是**通过**，退 0（`run_selftest.ps1` 断言这一条）
    //   我们自己的断言失败 → 退 1（否则那条断言在自动化里不存在）
    if (assertion_failures != 0)
    {
        std::fprintf(stderr,
                     "[selftest] FAILED: %u of this probe's own assertion(s) failed\n",
                     assertion_failures);
        return 1;
    }
    return 0;
}

}  // namespace

// ═════════════════════════════════════════════════════════════════════
// 开关表：`--help` 与参数识别**唯一**的真源
// ═════════════════════════════════════════════════════════════════════
//
// 【为什么把这一段从 if-else 链改成表】
//
// 原来 `--help` 是一段手写字符串，与那条 if-else 链各自演化。结果是
// 四个开关**实现并测试了、却从未出现在帮助里**：
//
//     --triangle-probe   （M3 的验收项）
//     --texture-probe    （M4 的验收项）
//     --backend-probe    （M5 的验收项）
//     --backend <api>    （上面三条都要靠它跑双后端）
//
// 所以这不是一次笔误，是**两份真相**：能识别什么、写了什么文档，各记各的。
// 补字符串只修掉这一次；把两者收到一张表上，才让"漏写帮助"从一个
// 可以犯的错误变成**表达不出来的状态**。
//
// 这张表同时决定三件事：
//   ① 哪些开关被识别 —— 识别就是查表，没进表就是 unknown argument
//   ② 帮助文本印什么 —— 逐行由表生成
//   ③ `--help-probe` 拿什么自检 —— 遍历表，逐个喂回解析器
//
// 【为什么 15 个开关只需要一个 bool 成员指针就能驱动】
// 因为它们最终都只是"置一个标志位"。带值的两个（`--backend` / `--scene`）
// 在置位之外还要解析参数，那部分走 `FlagId` 分支 —— 于是 switch 只有
// 4 个 case + default，**不存在"加了开关忘了写分支"而静默失效的位置**。
// 置位这件事是数据驱动的，不是代码驱动的。
// ═════════════════════════════════════════════════════════════════════

// P6a falsifiability hook: skip one sub-check in --unit-probe (default off).
// With it on, `subchecks` is 2 instead of 3 and the count assertion fails -> exit 1.
constexpr bool kInjectUnitProbeSkipCheck = false;

struct ProbeOptions
{
    // 纯布尔开关
    bool selftest{false};

    // `--test-all`：把全部检查跑成一次。实现在 `test_all.cpp`。
    bool test_all{false};

    // 【D24 的判据】渲染线程停住时关停必须能返回。
    bool suspend_shutdown_probe{false};
    bool shader_probe{false};
    bool triangle_probe{false};
    bool cube_probe{false};
    bool texture_probe{false};
    bool render_pass_probe{false};
    bool format_probe{false};
    bool scene{false};
    bool content_probe{false};
    bool input_probe{false};
    bool scene_asset_probe{false};
    // P4b：`--scene-gltf <path>` 的取值（nullptr = 硬编码场景）。
    const char* scene_gltf_path{nullptr};
    bool scene_gltf_given{false};
    bool swapchain_probe{false};
    bool backend_probe{false};
    bool contract{false};
    bool unit_probe{false};
    bool thread_probe{false};
    bool affinity_probe{false};
    bool help_probe{false};
    bool backend_given{false};
    bool render_mode_given{false};
    bool help{false};

    // 带值的开关
    Daedalus::RHI::BackendApi backend{Daedalus::RHI::BackendApi::D3D12};
    uint32_t scene_grid{4};
    Daedalus::Renderer::RenderMode render_mode{Daedalus::Renderer::RenderMode::Immediate};

    // ── 主动改窗口尺寸（D15 的判据用）────────────────────────────
    //
    // 【默认全 0 = 不主动改】于是不带这些开关时 `--scene` 的行为与
    // 加它们之前**逐字节一致** —— 默认值必须是"现在就该通过的东西"。
    //
    // 【为什么要有它们】"拖动窗口"没法自动化，而 D15（resize 无主）
    // 的症状（Vulkan 画面冻结）恰恰只在尺寸变化之后才出现。
    // 让探针自己调一次 `SetWindowSize`，走的是与真实拖动**完全相同**
    // 的检测路径 —— 变的只是"谁触发了尺寸变化"。
    //
    // 【为什么 `--scene-resize-at` 默认 300 而不是"必填"】
    // 第一版要求三个开关一起给（只给宽高是"想改但没说何时"，听起来该报错）。
    // 那条校验与 `--help-probe` 的契约**直接冲突**：它逐行把开关喂回解析器，
    // 而"每行只有它自己"必然违反"必须一起给"。
    //
    // 两条规则都是对的，所以该改的是**让必填项少一个**：
    // 给一个在 600 帧里明显安全的默认值（300），于是用户只需说"改成多大"。
    // 这不是放宽正确性 —— "只给 at 不给尺寸"仍然被拒绝（那才真的没法执行）。
    uint32_t scene_resize_at{300};
    uint32_t scene_resize_width{0};
    uint32_t scene_resize_height{0};
    // P6: scene frame budget. Default 600 keeps the pixel baseline identical;
    // --scene-frames lets fast local/CI tiers run a shorter smoke.
    uint32_t scene_frames{600};
    bool scene_frames_given{false};

    // 【只留一个"给过没有"的标志】尺寸是这个开关的**必填参数**：
    // 只想改尺寸而不说改成多大，没有任何合理语义。
    bool scene_resize_at_given{false};
    bool scene_resize_width_given{false};
    bool scene_resize_height_given{false};

    // 【P1c / C6 的证伪开关】强制把某个扩展名交给场景。
    // 正常路径由后端决定（dxil/spv）；故意传错时，场景 setup 的设备格式
    // 校验必须失败 —— 这是"设备回答格式，不由上层手填"这条判据的注入。
    const char* scene_shader_extension{nullptr};
    bool scene_shader_extension_given{false};
};

// 需要"置位之外的额外动作"的开关。其余的默认 None。
enum class FlagId : uint8_t
{
    None = 0,
    Scene,  // 可选数值参数：--scene <grid>
    Backend,  // 必填后端名：--backend <d3d12|vulkan>
    RenderMode,  // 必填模式名：--render-mode <immediate|threaded>
    // 主动改窗口尺寸（D15）。三个可以任意组合，缺的那个保持默认。
    SceneResizeAt,  // 必填帧号
    SceneResizeWidth,  // 必填像素宽
    SceneResizeHeight,  // 必填像素高
    SceneFrames,  // P6：必填帧数（默认 600，fast tier 用）
    SceneShaderExtension,  // 必填扩展名（P1c/C6 注入用）
    SceneGltf,  // P4b：必填 .gltf 路径（实例列表代替硬编码场景）
};

struct FlagDoc
{
    const char* name;
    const char* alias;  // 第二个拼写；nullptr = 没有
    const char* value_hint;  // 参数提示；nullptr = 不带值
    const char* description;
    bool ProbeOptions::* flag;  // 命中时置起哪一个成员
    FlagId id{FlagId::None};

    // ── 【这个开关是不是"一个检查"】（`--test-all` 的覆盖度断言靠它）──
    //
    // 【为什么必须由**这张表**声明，而不是在别处维护一个数字】
    // `--test-all` 最大的风险是**漏掉一个检查** —— 而漏掉与通过看起来
    // 完全一样。它的守卫是"表里的检查数 == 这里的检查数"，所以后者的
    // 来源必须是可核对的。
    //
    // 第一版在 `rhi_probe.cpp` 里写了个 `constexpr size_t kProbeFlagCount = 13;`
    // —— **那是一份会过期的手工约定**：加一个探针时忘了改它，覆盖度
    // 断言就永远对得上，于是彻底失效（而失效的样子是全绿）。
    //
    // 现在它由**本表的每一条自己声明**：新增一个探针时要在它自己那一条
    // 上写 `true`，而那条正是你加开关时必然要动的地方。**两个数字不可能
    // 分叉，因为只有一处。**
    //
    // 【为什么不是所有开关都是检查】修饰符（`--backend` / `--render-mode` /
    // `--scene-resize-*`）改的是**别的检查怎么跑**，它们自己不返回
    // 判断结论；`--help` / `--help-probe` 是这张表自己的元数据。
    // 把它们算进去会让"检查数"变成一个没有含义的数字。
    bool is_check{false};
};

// 顺序 = 帮助里的顺序：先"不带 GPU 的检查"，再"要 GPU 的探针"，
// 最后是修饰符与帮助自己。
constexpr FlagDoc kFlagDocs[] = {    {"--contract",
     nullptr,
     nullptr,
     "abstract-interface checks (no GPU needed)",
     &ProbeOptions::contract,
     FlagId::None,
     true},
    {"--thread-probe",
     nullptr,
     nullptr,
     "core/thread: ids are stable within one thread and distinct across\nthreads (no GPU "
     "needed)",
     &ProbeOptions::thread_probe,
     FlagId::None,
     true},
    {"--affinity-probe",
     nullptr,
     nullptr,
     "T1: every recording op is refused when called from a non-owner\nthread (runs on both "
     "backends)",
     &ProbeOptions::affinity_probe,
     FlagId::None,
     true},
    {"--help-probe",
     nullptr,
     nullptr,
     "self-check this table: feed every flag back into the parser",
     &ProbeOptions::help_probe},

    {"--triangle-probe",
     nullptr,
     nullptr,
     "M3: full graphics pipeline -- clear, draw, read back, check pixels",
     &ProbeOptions::triangle_probe,
     FlagId::None,
     true},
    {"--cube-probe",
     nullptr,
     nullptr,
     "M4: vertex + index + constant buffer + bind group + depth",
     &ProbeOptions::cube_probe,
     FlagId::None,
     true},
    {"--texture-probe",
     nullptr,
     nullptr,
     "M4: upload a texture and sample it in the shader",
     &ProbeOptions::texture_probe,
     FlagId::None,
     true},
    {"--render-pass-probe",
     nullptr,
     nullptr,
     "load/store semantics and render-pass constraints",
     &ProbeOptions::render_pass_probe,
     FlagId::None,
     true},
    {"--format-probe",
     nullptr,
     nullptr,
     "bytes-per-pixel round-trip for non-4-byte formats",
     &ProbeOptions::format_probe,
     FlagId::None,
     true},
    {"--scene",
     nullptr,
     " [grid]",
     "render a grid of cubes and report stats",
     &ProbeOptions::scene,
     FlagId::Scene,
     true},
    // ── 【P4 / D19：glTF 最小子集的 headless 判据】────────────────
    // 纯 CPU（不创建设备）：合法文件被正确解析、坏文件被拒绝且错误非空。
    {"--content-probe",
     nullptr,
     nullptr,
     "P4/D19: parse the bundled minimal .gltf with a headless CPU-only probe\n"
     "(positive: counts/TRS/indices; negative: malformed + missing files are rejected)",
     &ProbeOptions::content_probe,
     FlagId::None,
     true},
    // ── 【P5a / D16：输入帧快照状态机（headless）】─────────────────
    {"--input-probe",
     nullptr,
     nullptr,
     "P5a/D16: headless input frame-snapshot state machine\n"
     "(edge semantics, immutable snapshots, focus-loss clearing, strict frame +1, queue overflow)",
     &ProbeOptions::input_probe,
     FlagId::None,
     true},
    // P6a: aggregate headless entry. Not a "check" itself (is_check=false):
    // test-all keeps its own table; this composes the pure-CPU checks into
    // one exit code for CI, in one process.
    {"--unit-probe",
     nullptr,
     nullptr,
     "P6a: aggregate headless checks (contract + input state machine + glTF content)\n"
     "(one process, one exit code; designed for CI without a GPU)",
     &ProbeOptions::unit_probe,
     FlagId::None,
     false},
    // ── 【P4b：场景从 glTF 实例列表生成（默认仍硬编码）】──────────
    {"--scene-gltf",
     nullptr,
     " <path>",
     "P4b/D19: build the scene from a .gltf instance list instead of the hardcoded grid\n"
     "(TRS + persistent_id; the default scene stays hardcoded)",
     &ProbeOptions::scene_gltf_given,
     FlagId::SceneGltf},
    // P6: shorter scene run for fast local/CI checks. Default is still 600
    // frames, so pixel baselines and the four-combo signature do not move.
    {"--scene-frames",
     nullptr,
     " <n>",
     "P6: frames to render for --scene / --scene-asset-probe (default 600; fast tier uses 120)",
     &ProbeOptions::scene_frames_given,
     FlagId::SceneFrames},
    {"--scene-asset-probe",
     nullptr,
     nullptr,
     "P4b: render the bundled minimal .gltf and assert the asset-driven scene\n"
     "(object count from nodes x primitives, draws == objects x passes, readback visible)",
     &ProbeOptions::scene_asset_probe,
     FlagId::None,
     true},
    // ── 主动改窗口尺寸（D15 的判据）──────────────────────────────
    //
    // 三个开关配合使用。缺一个时那个维度保持默认（0 = 不改）。
    // 默认全 0 时 `--scene` 与加它们之前逐字节一致。
    {"--scene-resize-at",
     nullptr,
     " <frame>",
     "resize the window at this frame (D15: resize must rebuild the swap chain)",
     &ProbeOptions::scene_resize_at_given,
     FlagId::SceneResizeAt},
    {"--scene-resize-width",
     nullptr,
     " <px>",
     "target width for --scene-resize-at",
     &ProbeOptions::scene_resize_width_given,
     FlagId::SceneResizeWidth},
    {"--scene-resize-height",
     nullptr,
     " <px>",
     "target height for --scene-resize-at",
     &ProbeOptions::scene_resize_height_given,
     FlagId::SceneResizeHeight},
    // ── 【P1c/C6 的注入】正常不需要它；故意传错以证明场景会拒绝 ────
    {"--scene-shader-extension",
     nullptr,
     " <dxil|spv>",
     "force the shader extension handed to the scene (injection: a value that\n"
     "does not match the backend bytecode format must fail scene setup)",
     &ProbeOptions::scene_shader_extension_given,
     FlagId::SceneShaderExtension},
    {"--swapchain-probe",
     nullptr,
     nullptr,
     "M2 check on a HIDDEN window: create swapchain -> transition ->\nclear -> present -> "
     "resize -> destroy",
     &ProbeOptions::swapchain_probe,
     FlagId::None,
     true},
    {"--backend-probe",
     nullptr,
     nullptr,
     "M5: the same upper-layer code on both backends, compared byte for byte",
     &ProbeOptions::backend_probe,
     FlagId::None,
     true},
    {"--shader-probe",
     nullptr,
     nullptr,
     "verify the HLSL -> DXIL pipeline and that the driver accepts the\nresulting (UNSIGNED) "
     "bytecode",
     &ProbeOptions::shader_probe,
     FlagId::None,
     true},
    {"--selftest",
     nullptr,
     nullptr,
     "deliberately trigger misuse (RHI command list + Renderer) and report\nit on stderr",
     &ProbeOptions::selftest,
     FlagId::None,
     true},

    // ── 把上面全部检查跑成一次（它自己**不是**一个检查，是运行器）────
    //
    // `is_check` 留 `false`：它是"跑所有检查"，不是"一个检查"。
    // 把它算进去会让覆盖度断言变成自己数自己。
    {"--test-all",
     nullptr,
     nullptr,
     "run EVERY check in one command, print one summary table, exit\nnon-zero if any "
     "failed (each check runs in a child process)",
     &ProbeOptions::test_all},

    {"--suspend-shutdown-probe",
     nullptr,
     nullptr,
     "D24: shutting down while the render thread is SUSPENDED must still\nreturn (it "
     "self-watches with a timeout, because a hang here is the defect)",
     &ProbeOptions::suspend_shutdown_probe,
     FlagId::None,
     true},

    {"--backend",
     nullptr,
     " <d3d12|vulkan>",
     "which backend the GPU probes run on (default: d3d12)",
     &ProbeOptions::backend_given,
     FlagId::Backend},
    {"--render-mode",
     nullptr,
     " <immediate|threaded>",
     "how a frame is executed: inline on the calling thread, or handed\nto the render thread",
     &ProbeOptions::render_mode_given,
     FlagId::RenderMode},
    {"--help", "-h", nullptr, "print this help", &ProbeOptions::help},
};

// 查表就是识别。**没有第二条判断路径** —— 这正是"漏写帮助"不可表达的
// 原因：一个开关要么在表里（于是同时被识别、被打印、被自检），
// 要么根本不是一个开关。
const FlagDoc* FindFlag(const char* arg)
{
    for (const FlagDoc& doc : kFlagDocs)
    {
        if (std::strcmp(arg, doc.name) == 0)
        {
            return &doc;
        }
        if (doc.alias != nullptr && std::strcmp(arg, doc.alias) == 0)
        {
            return &doc;
        }
    }
    return nullptr;
}

// ── 【`kFlagDocs` 里"是检查"的条数】──────────────────────────────────
//
// 由每一条自己的 `is_check` 数出来，**没有第二个数字**。
// `--test-all` 用它对自己那张表下覆盖度断言（见 `test_all.cpp`）。
//
// 【为什么是函数而不是 `constexpr size_t kCheckCount = 13;`】
// 手写的常量会与表分叉：加一个探针时忘了加一，断言就永远对得上、
// 于是彻底失效 —— 而失效的样子是全绿。数出来的值不可能分叉。
constexpr size_t CountCheckFlags()
{
    size_t n = 0;
    for (const FlagDoc& doc : kFlagDocs)
    {
        if (doc.is_check)
        {
            ++n;
        }
    }
    return n;
}

// 把一行的左列（开关名 + 别名 + 参数提示）拼出来。
void FormatFlagLeft(const FlagDoc& doc, char* out, size_t out_size)
{
    const char* hint = doc.value_hint != nullptr ? doc.value_hint : "";
    if (doc.alias != nullptr)
    {
        std::snprintf(out, out_size, "%s, %s%s", doc.name, doc.alias, hint);
    }
    else
    {
        std::snprintf(out, out_size, "%s%s", doc.name, hint);
    }
}

void PrintFlagLine(const char* left, const char* description)
{
    // 【为什么是 36】它要容得下最长的一行左列：
    // `--render-mode <immediate|threaded>` 是 34 个字符。
    // 定小了，`%-*s` **不会补空格** —— 描述会紧贴着开关名，
    // 读起来像开关名的一部分（第一版就是 26，`--render-mode` 那行糊成了一句）。
    constexpr int kLeftWidth = 36;

    const int written = std::printf("  %-*s", kLeftWidth, left);

    // 描述从哪一列开始。正常情况下是 kLeftWidth + 2；左列超宽时
    // `%-*s` 只输出实际长度，于是要自己补两个空格。
    int desc_column = written;
    if (written - 2 >= kLeftWidth)
    {
        std::printf("  ");
        desc_column += 2;
    }

    // 描述里的 '\n' 是**续行**：补上对齐到描述列的空格，而不是从头开始。
    for (const char* p = description; *p != '\0'; ++p)
    {
        std::putchar(*p);
        if (*p == '\n')
        {
            std::printf("%*s", desc_column, "");
        }
    }
    std::putchar('\n');
}

void PrintHelp()
{
    std::printf("usage: rhi_probe [options]\n\n");
    PrintFlagLine("(no args)", "run the M1 milestone check + shader probe");

    for (const FlagDoc& doc : kFlagDocs)
    {
        char left[96] = {};
        FormatFlagLeft(doc, left, sizeof(left));
        PrintFlagLine(left, doc.description);
    }
}

// 解析参数。**不自己打印、不自己退出** —— 因为 `--help-probe` 要拿它的
// 结果做断言，而一个会 `return 2` 的解析器没法被测试。
//
// 成功返回 true；失败返回 false 并把说明写进 err。
bool ParseProbeArgs(
    int argc, const char* const* argv, ProbeOptions& out, char* err, size_t err_size)
{
    for (int i = 1; i < argc; ++i)
    {
        const FlagDoc* doc = FindFlag(argv[i]);
        if (doc == nullptr)
        {
            std::snprintf(err, err_size, "unknown argument: %s (try --help)", argv[i]);
            return false;
        }

        // 所有开关的公共部分：置位。
        out.*(doc->flag) = true;

        switch (doc->id)
        {
            case FlagId::None: break;

            case FlagId::Scene:
                // 可选：--scene <grid>。后面不是数字就当作没给（保持默认）。
                if (i + 1 < argc && argv[i + 1][0] != '-')
                {
                    const int g = std::atoi(argv[i + 1]);
                    if (g >= 1 && g <= 32)
                    {
                        out.scene_grid = static_cast<uint32_t>(g);
                        ++i;
                    }
                }
                break;

            case FlagId::SceneResizeAt:
            case FlagId::SceneResizeWidth:
            case FlagId::SceneResizeHeight:
            {
                // 【这三个都是"必须带值"】没给值就是写错了调用方 ——
                // 与 `--backend` / `--render-mode` 同一处理方式：
                // 报出来并失败，而不是默默用一个默认值把判据变成恒真。
                if (i + 1 >= argc || argv[i + 1][0] == '-')
                {
                    std::fprintf(stderr, "[probe] %s requires a value\n", argv[i]);
                    return false;
                }
                const long v = std::atol(argv[i + 1]);
                if (v <= 0)
                {
                    std::fprintf(stderr, "[probe] %s needs a positive value (got '%s')\n",
                                 argv[i],
                                 argv[i + 1]);
                    return false;
                }
                if (doc->id == FlagId::SceneResizeAt)
                {
                    out.scene_resize_at = static_cast<uint32_t>(v);
                }
                else if (doc->id == FlagId::SceneResizeWidth)
                {
                    out.scene_resize_width = static_cast<uint32_t>(v);
                }
                else
                {
                    out.scene_resize_height = static_cast<uint32_t>(v);
                }
                ++i;
                break;
            }

            case FlagId::Backend:
                if (i + 1 >= argc)
                {
                    std::snprintf(err, err_size, "--backend needs a value (d3d12 / vulkan)");
                    return false;
                }
                if (std::strcmp(argv[i + 1], "vulkan") == 0)
                {
                    out.backend = Daedalus::RHI::BackendApi::Vulkan;
                }
                else if (std::strcmp(argv[i + 1], "d3d12") == 0)
                {
                    out.backend = Daedalus::RHI::BackendApi::D3D12;
                }
                else
                {
                    std::snprintf(err,
                                  err_size,
                                  "unknown backend: %s (expected d3d12 or vulkan)",
                                  argv[i + 1]);
                    return false;
                }
                ++i;
                break;

            case FlagId::RenderMode:
                if (i + 1 >= argc)
                {
                    std::snprintf(
                        err, err_size, "--render-mode needs a value (immediate / threaded)");
                    return false;
                }
                if (std::strcmp(argv[i + 1], "immediate") == 0)
                {
                    out.render_mode = Daedalus::Renderer::RenderMode::Immediate;
                }
                else if (std::strcmp(argv[i + 1], "threaded") == 0)
                {
                    out.render_mode = Daedalus::Renderer::RenderMode::Threaded;
                }
                else
                {
                    std::snprintf(err,
                                  err_size,
                                  "unknown render mode: %s (expected immediate or threaded)",
                                  argv[i + 1]);
                    return false;
                }
                ++i;
                break;

            case FlagId::SceneShaderExtension:
                if (i + 1 >= argc)
                {
                    std::snprintf(err, err_size, "--scene-shader-extension needs a value");
                    return false;
                }
                if (std::strcmp(argv[i + 1], "dxil") != 0 &&
                    std::strcmp(argv[i + 1], "spv") != 0)
                {
                    std::snprintf(err,
                                  err_size,
                                  "unknown shader extension: %s (expected dxil or spv)",
                                  argv[i + 1]);
                    return false;
                }
                out.scene_shader_extension = argv[i + 1];
                ++i;
                break;

            case FlagId::SceneFrames:
            {
                // P6: positive integer, parsed with a plain strtoul; malformed
                // values are an error rather than a silent default.
                if (i + 1 >= argc)
                {
                    std::snprintf(err, err_size, "--scene-frames needs a value");
                    return false;
                }
                char* end = nullptr;
                const unsigned long value = std::strtoul(argv[i + 1], &end, 10);
                if (end == argv[i + 1] || *end != '\0' || value == 0 || value > 100000)
                {
                    std::snprintf(err, err_size, "--scene-frames must be a positive integer");
                    return false;
                }
                out.scene_frames = static_cast<uint32_t>(value);
                ++i;
                break;
            }

            case FlagId::SceneGltf:
                // P4b：路径是必填值。**不在这里校验文件是否存在** ——
                // 那属于场景初始化的职责，而 `--scene` 的失败路径
                // （加载器返回 false + 错误文本）才是被验证的判据。
                if (i + 1 >= argc || argv[i + 1][0] == '-')
                {
                    std::snprintf(err, err_size, "--scene-gltf needs a path value");
                    return false;
                }
                out.scene_gltf_path = argv[i + 1];
                ++i;
                break;
        }
    }

    // ── 跨开关校验：尺寸是这个开关的必填参数 ─────────────────────
    //
    // 【为什么只留这一条，去掉了"三个必须一起给"】
    // 第一版要求三个 resize 开关一起给，理由是"只给宽高而不说何时，
    // 那次 resize 永远不会发生"。那条推理是对的，但它与 `--help-probe`
    // 的契约冲突：那个探针逐行把开关喂回解析器，而"每行只有它自己"
    // 必然违反"必须一起给"。
    //
    // 修法是**让必填项少一个**（`--scene-resize-at` 有了默认值 300），
    // 于是"何时"不再是必填，两条规则不再冲突。保留的这条校验针对的是
    // 真正无法执行的组合：说了要改尺寸却没说改成多大。
    if (out.scene_resize_at_given &&
        !(out.scene_resize_width_given && out.scene_resize_height_given))
    {
        std::snprintf(err,
                      err_size,
                      "--scene-resize-at needs BOTH --scene-resize-width and "
                      "--scene-resize-height (at=%u width=%d height=%d)",
                      out.scene_resize_at,
                      out.scene_resize_width_given ? 1 : 0,
                      out.scene_resize_height_given ? 1 : 0);
        return false;
    }

    return true;
}

// ─────────────────────────────────────────────────────────────────────
// `--help-probe`：把表逐行喂回解析器
// ─────────────────────────────────────────────────────────────────────
//
// 【它验的是"表与代码一致"，不是"帮助文本好看"】
//
// 对每一行（名字与别名各一次）：构造 argv，必要时补一个合法值，
// 然后断言
//   (1) 被接受 —— 不是 unknown argument
//   (2) **恰好**置起了它自己那个成员，别的一个都没动
//   (3) 带值的开关，值真的被吃进去了（--backend vulkan 真的选了 Vulkan）
//
// (2) 才是关键：复制粘贴写错成员指针是这类表最常见的 bug，而它对"能跑"
// 毫无症状 —— 帮助里那一行列对了、开关也在，只是**开错了门**。
// 逐行比对让这种错误必然暴露，而不是等到某天有人发现 --texture-probe
// 悄悄跑的是 cube。
int RunHelpProbe()
{
    PrintHeader("help probe: the flag table and the parser agree");

    uint32_t spellings_checked = 0;
    uint32_t failures = 0;

    // ── ① 名字与别名不能重复 ──────────────────────────────────────
    // 重复时 FindFlag 只返回第一条，后面那条**永远不可达** ——
    // 而帮助里会印出两行看起来都对的说明。
    for (size_t a = 0; a < std::size(kFlagDocs); ++a)
    {
        for (size_t b = a + 1; b < std::size(kFlagDocs); ++b)
        {
            const FlagDoc& x = kFlagDocs[a];
            const FlagDoc& y = kFlagDocs[b];
            const bool clash =
                std::strcmp(x.name, y.name) == 0 ||
                (y.alias != nullptr && std::strcmp(x.name, y.alias) == 0) ||
                (x.alias != nullptr && std::strcmp(x.alias, y.name) == 0) ||
                (x.alias != nullptr && y.alias != nullptr && std::strcmp(x.alias, y.alias) == 0);
            if (clash)
            {
                std::fprintf(stderr, "[help-probe] FAIL: '%s' and '%s' collide\n", x.name, y.name);
                ++failures;
            }
        }
    }

    // ── ② 逐个拼写喂回解析器 ──────────────────────────────────────
    for (const FlagDoc& doc : kFlagDocs)
    {
        const char* spellings[2] = {doc.name, doc.alias};
        for (const char* spelling : spellings)
        {
            if (spelling == nullptr)
            {
                continue;
            }

            // 带值的开关补一个合法值：否则测到的只是"它被识别"，
            // 而不是"它真的能用"。
            const char* value = nullptr;
            if (doc.id == FlagId::Backend)
            {
                value = "vulkan";
            }
            else if (doc.id == FlagId::Scene)
            {
                value = "3";
            }
            else if (doc.id == FlagId::RenderMode)
            {
                // 【为什么用 threaded 而不是 immediate】
                // immediate 是默认值 —— 喂它进去，**即使解析分支整个没写**
                // 结果也"对"。选一个与默认值不同的，才能证明值真的被吃进去了。
                value = "threaded";
            }
            else if (doc.id == FlagId::SceneShaderExtension)
            {
                // 两个合法值都对：这里只验解析器接受它。
                value = "spv";
            }
            else if (doc.id == FlagId::SceneGltf)
            {
                // 只验解析器接受一个路径值；文件是否存在不归解析器管。
                value = "x.gltf";
            }            else if (doc.id == FlagId::SceneFrames)
            {
                value = "120";
            }
            else if (doc.id == FlagId::SceneResizeAt || doc.id == FlagId::SceneResizeWidth ||
                     doc.id == FlagId::SceneResizeHeight)
            {
                value = "1";
            }

            // ── 跨开关依赖：本表的这三个必须一起给 ────────────────
            //
            // 【为什么这一节必须存在】解析器有一条校验：三个 resize 开关
            // 只能一起给，只给一个或两个是调用方写错了 —— 因为那样那次
            // resize 永远不会发生，而验收会读到旧尺寸并**通过**。
            //
            // 而本探针逐行喂回解析器，每行只有它自己 —— 于是那三个开关
            // 会被自己的校验拒绝。**两条好规则撞在一起**：一条说"必须一起给"，
            // 一条说"逐个验"。修法不是放宽任何一条，而是让这里**知道**
            // 那条依赖，把这条假命令行补全。
            //
            // 【为什么补的是其它两个而不是跳过它们】
            // 跳过就等于那三行不再被验证 —— 而它们恰恰是最新加的，
            // 最需要被"喂回解析器"验一遍。补全之后每一行仍然被单独验，
            // 只是命令行本身是合法的。
            const char* extra[6] = {};
            int extra_count = 0;
            if (doc.id == FlagId::SceneResizeAt || doc.id == FlagId::SceneResizeWidth ||
                doc.id == FlagId::SceneResizeHeight)
            {
                if (doc.id != FlagId::SceneResizeAt)
                {
                    extra[extra_count++] = "--scene-resize-at";
                    extra[extra_count++] = "1";
                }
                if (doc.id != FlagId::SceneResizeWidth)
                {
                    extra[extra_count++] = "--scene-resize-width";
                    extra[extra_count++] = "1";
                }
                if (doc.id != FlagId::SceneResizeHeight)
                {
                    extra[extra_count++] = "--scene-resize-height";
                    extra[extra_count++] = "1";
                }
            }

            const char* fake_argv[8] = {"rhi_probe", spelling, value};
            int fake_argc = (value != nullptr) ? 3 : 2;
            for (int e = 0; e < extra_count; ++e)
            {
                fake_argv[fake_argc++] = extra[e];
            }

            ProbeOptions opts;
            char err[256] = {};
            if (!ParseProbeArgs(fake_argc, fake_argv, opts, err, sizeof(err)))
            {
                std::fprintf(stderr, "[help-probe] FAIL: %s was rejected: %s\n", spelling, err);
                ++failures;
                continue;
            }

            // 【"恰好一个"这条契约需要一处例外：补进来的伴随开关】
            //
            // 本探针断言"只有它自己那个成员被置起"。而那三个 resize 开关
            // 之间有一条**真实依赖**：`--scene-resize-width/height` 必须成对
            // 出现（否则没有"改成多大"这个语义）。所以为了构造一条合法的
            // 假命令行，上面补了缺的那一个 —— 而补进来的那个当然会被置起。
            //
            // 于是这里的期望从"只有 doc 为真"变成"doc 与它的伴随为真，
            // 其余为假"。**这不是放宽**：伴随项是被**显式要求**为真的，
            // 而且如果解析器漏掉了它们，这条断言照样会失败。
            const auto is_resize_flag = [](FlagId id)
            {
                return id == FlagId::SceneResizeAt || id == FlagId::SceneResizeWidth ||
                       id == FlagId::SceneResizeHeight;
            };
            const bool doc_is_resize = is_resize_flag(doc.id);
            const bool resize_pair =
                (doc.id == FlagId::SceneResizeWidth || doc.id == FlagId::SceneResizeHeight);

            for (const FlagDoc& other : kFlagDocs)
            {
                const bool got = opts.*(other.flag);
                bool want = (&other == &doc);
                if (!want && doc_is_resize && is_resize_flag(other.id))
                {
                    // 【伴随项的期望 = 上面那段补全真的补了什么】
                    // 补全逻辑是：
                    //   doc 是 `at`        → 补 width + height
                    //   doc 是 width/height → 补**另外两个**（含 `at`）
                    // 所以三种情形下三个 resize 标志**全部为真**。
                    //
                    // 这里曾经分情况写成"width/height 时 `at` 应为 false"，
                    // 而那与补全块不一致 —— 于是那两条断言恒假。
                    // **两处必须表达同一件事**：这条断言验的是解析器是否
                    // 按表置位，不是补全策略；补全策略本身由"值真的被吃进去"
                    // 那几条单独覆盖。
                    want = true;
                }
                if (got != want)
                {
                    std::fprintf(stderr,
                                 "[help-probe] FAIL: %s set '%s' to %s (expected %s)\n",
                                 spelling,
                                 other.name,
                                 got ? "true" : "false",
                                 want ? "true" : "false");
                    ++failures;
                }
            }

            if (doc.id == FlagId::Backend && opts.backend != Daedalus::RHI::BackendApi::Vulkan)
            {
                std::fprintf(stderr, "[help-probe] FAIL: --backend vulkan did not select Vulkan\n");
                ++failures;
            }
            if (doc.id == FlagId::Scene && opts.scene_grid != 3)
            {
                std::fprintf(stderr, "[help-probe] FAIL: --scene 3 did not set grid to 3\n");
                ++failures;
            }
            if (doc.id == FlagId::RenderMode &&
                opts.render_mode != Daedalus::Renderer::RenderMode::Threaded)
            {
                std::fprintf(stderr,
                             "[help-probe] FAIL: --render-mode threaded did not select Threaded\n");
                ++failures;
            }

            ++spellings_checked;
        }
    }

    if (failures != 0)
    {
        std::fprintf(stderr, "[help-probe] FAILED: %u problem(s)\n", failures);
        return 2;
    }

    std::printf("[help-probe] OK: %u flag spelling(s) accepted, each sets exactly its own option\n",
                spellings_checked);
    return 0;
}

int main(int argc, char* argv[])
{
    // 探针用哪个后端。默认 D3D12 —— 它是主线，而**默认值必须是
    // "当前该通过的东西"**（这条纪律在 swapchain 探针的注释里写过）。
    // 开关的名字、含义与默认值都只有 kFlagDocs 一份，这里不再重复。
    ProbeOptions opts;
    {
        char parse_error[256] = {};
        if (!ParseProbeArgs(argc, argv, opts, parse_error, sizeof(parse_error)))
        {
            std::fprintf(stderr, "[probe] %s\n", parse_error);
            return 2;
        }
    }

    if (opts.help)
    {
        PrintHelp();
        return 0;
    }
    // ① 注册后端。幂等，Device::Create 内部也会保证它被执行过。
    Daedalus::RHI::InitializeRHI();

#ifndef Daedalus_SHADER_OUTPUT_DIR
#define Daedalus_SHADER_OUTPUT_DIR "shader"
#endif

    // ── ② `--backend` 不能被静默忽略 ──────────────────────────────
    //
    // 【这一节修的是一类"参数被接受但没被使用"的缺陷】
    //
    // 起初只有三角形 / 交换链 / 双后端三个探针接受 BackendApi 参数。
    // 其余四个（render-pass / texture / cube / scene）在实现时是
    // D3D12 专属的，却**默默跑了 D3D12**：
    //
    //     .\rhi_probe.exe --cube-probe --backend vulkan
    //     [RHI][D3D12] highest shader model: 6.0     <- 一眼看不出问题
    //     [cube-probe] CreateTexture(depth, ...)  ok
    //
    // 读日志的人会得出"Vulkan 的 cube 探针通过了"这个结论，
    // 而 **Vulkan 一次都没被碰过**。这比"不支持 --backend"危险得多：
    // 前者是能力缺失，后者是**错误的信心**。
    //
    // 所以这里明确拒绝。等 CreateTexture 落地、那些探针真能跑 Vulkan 时，
    // 把它们加进下面的白名单 —— 白名单比黑名单好，因为新增探针时
    // 默认是"必须显式声明支持"，而不是"默认假装支持"。
    //
    // 【判据用"这个探针收不收 BackendApi 参数"而不是别的】
    // 因为那正是"它能不能跑 Vulkan"的唯一事实来源。
    // 【白名单现在是空的 —— 每个"渲染类"探针都收 BackendApi 了】
    //
    // 这一节在这里保留着，而不是删掉：它的价值不在于当前拦住了谁，
    // 而在于**下一个新探针作者会看到它**。删掉之后，"新探针必须
    // 显式声明支持 --backend"这条规矩就没有地方写了 ——
    // 而那时候加回来的成本是把同一个错误再犯一次。
    //
    // > 一段暂时不生效的检查，只要它承载的规矩还成立，就该留着；
    // > 判断标准是"删掉它，下一个人还会不会知道这件事"。
    if (opts.backend == Daedalus::RHI::BackendApi::Vulkan)
    {
        // shader-probe 走的是**裸 D3D12**（它验证 DXIL 管线本身），
        // 与后端无关，所以在下面的分派里不走这条路。
        const bool backend_aware = opts.triangle_probe || opts.swapchain_probe ||
                                   opts.backend_probe || opts.cube_probe || opts.texture_probe ||
                                   opts.scene || opts.render_pass_probe || opts.format_probe ||
                                   opts.affinity_probe;
        const bool probe_selected = false;  // 暂时没有 D3D12 专属的渲染类探针
        if (probe_selected && !backend_aware)
        {
            std::fprintf(stderr,
                         "[probe] FATAL: this probe is D3D12-only and would silently ignore "
                         "--backend vulkan, reporting a Vulkan pass that never happened.\n"
                         "        Probes that DO accept --backend: --triangle-probe, "
                         "--cube-probe, --texture-probe, --scene, --render-pass-probe, "
                         "--format-probe, --swapchain-probe, --backend-probe\n");
            return 2;
        }
    }

    if (opts.shader_probe)
    {
        // 【后端缺失时在**调用点**处理，而不是在别处另定义一个同名函数】
        // 见 `RunShaderProbe` 声明上方那段：互补的 `#if` 会造出两个定义，
        // 而链接器挑的是 obj 里的那个。所以这里只有一条路：
#if Daedalus_RHI_HAS_D3D12
        return Daedalus::Shader::RunShaderProbe(Daedalus_SHADER_OUTPUT_DIR);
#else
        std::fprintf(stderr,
                     "[shader-probe] not built: Daedalus_RHI_HAS_D3D12 == 0. It needs the D3D12 "
                     "backend; use the Vulkan backend for shader-pipeline checks.\n");
        return 2;
#endif
    }

    // ── `--test-all` 必须排在**所有其它分派之前** ────────────────
    //
    // 因为它的实现是"再调用自己"（每个检查一个子进程）。排在后面的话，
    // 带上别的开关时（例如 `--test-all --scene`）会先跑那个探针、再跑全套
    // —— 而两件事的顺序与语义都不清楚。排最前面，它的语义就只有一个：
    // **跑全套，忽略其余**。
    //
    // 【`argv[0]` 作为子进程路径】`_spawnvp` 用它做 PATH 解析；探针都是
    // 通过绝对或相对路径启动的，两种都能解析。解析失败的返回码是 -1，
    // 而 `RunTestAll` 把它**单独算一类**（"起不来"是测试台的问题，
    // "跑起来但失败"是引擎的问题）。
    //
    // 【Vulkan 要不要跑】由 `--backend vulkan` 决定，与别的开关一致：
    // 不带只跑 D3D12；带上则每个支持双后端的检查各跑两次。
    if (opts.test_all)
    {
        const bool include_vulkan = (opts.backend == Daedalus::RHI::BackendApi::Vulkan);
        // 【第四个参数是**算出来的**，不是常量】见 `CountChecks()`。
        return Daedalus::Probe::RunTestAll(argv[0], include_vulkan, CountCheckFlags());
    }

    if (opts.unit_probe)
    {
        // P6a: one process, three pure-CPU checks, one exit code.
        // CI without a GPU should be able to run the whole headless layer with
        // one command; separate processes (like --test-all) would hide partial
        // failures behind a spawn layer.
        uint32_t ran = 0;
        uint32_t failed = 0;
        auto run = [&ran, &failed](int code)
        {
            ++ran;
            if (code != 0)
            {
                ++failed;
            }
        };

        if constexpr (!kInjectUnitProbeSkipCheck)
        {
            run(Daedalus::Render::RunContractTest());
        }
        run(Daedalus::Render::RunInputProbe());
        run(Daedalus::Render::RunContentProbe(Daedalus_ASSET_DIR));

        // The count itself is a check: a silently skipped sub-check must not
        // look like a pass (the project lesson: "a check that never fails").
        const bool count_ok = (ran == 3);
        const bool ok = (failed == 0) && count_ok;
        std::printf("DAEDALUS_RESULT schema=1 check=unit-probe ok=%d subchecks=%u failed=%u\n",
                    ok ? 1 : 0,
                    static_cast<unsigned>(ran),
                    static_cast<unsigned>(failed));
        return ok ? 0 : 1;
    }

    if (opts.contract)
    {
        // 抽象契约：不需要 GPU，纯接口性质检查。
        return Daedalus::Render::RunContractTest();
    }

    if (opts.help_probe)
    {
        // 开关表自检：不需要 GPU。
        //
        // 【为什么它属于"检查"而不是"测试"】它验的不是引擎的行为，而是
        // **这份 CLI 自己的两份真相有没有分叉** —— 而这个文件里恰好
        // 发生过一次：四个开关实现并测过，却从没进过帮助。见 kFlagDocs
        // 上面的说明。
        return RunHelpProbe();
    }

    if (opts.thread_probe)
    {
        // 线程原语：不需要 GPU。验的是 ThisThreadId() 的两条性质
        // （同线程稳定、跨线程唯一），而后者是线程归属断言的全部依据。
        return Daedalus::Render::RunThreadProbe();
    }

    if (opts.affinity_probe)
    {
        // 线程归属契约：**需要 GPU**（要一个设备才有"所有者"可言），
        // 而且必须在两个后端上都跑 —— 只验一边会留下"另一边静默不检查"。
        return Daedalus::Render::RunAffinityProbe(opts.backend);
    }

    if (opts.suspend_shutdown_probe)
    {
        // 【D24 的判据】把渲染线程**留在挂起状态**然后关停 ——
        // 正确实现应当能唤醒它并让 `Shutdown()` 返回；有缺陷的实现在
        // `Join()` 上永久等待，而探针自带的看门狗会把它变成一个
        // 有名字的 FAILED（否则一条会永久挂住的检查只是把问题换个人承受）。
        return Daedalus::Render::RunSuspendShutdownProbe();
    }

    if (opts.render_pass_probe)
    {
        // render pass 语义：load/store 是否真的生效、pass 约束是否真的被拦，
        // 以及 pass 外的独立清屏是否真的清了。
        //
        // 【它此前是最后一个 D3D12 专属探针，本轮上了双后端】
        // 而它是最该上的一个：全程不用着色器，验的是**抽象层的性质**
        // （load/store 语义、pass 边界约束），不是某个后端的性质。
        return Daedalus::Render::RunRenderPassProbe(opts.backend);
    }

    if (opts.format_probe)
    {
        // 每像素字节数：用三个**非 4 字节**的格式做上传 + 回读往返。
        //
        // 【为什么必须是非 4 字节】全项目其余探针都用 4 字节格式，
        // 于是"恒为 4 字节"的那张错表在它们面前恰好是对的。
        // 详见 probe/format_probe.cpp 的文件头。
        return Daedalus::Render::RunFormatProbe(opts.backend);
    }

    if (opts.texture_probe)
    {
        // 纹理上传与采样：CPU 内存是否真的走到了着色器里。
        //
        // 【它现在是 Vulkan 上"描述符模型完整"的证明】
        // 同一份探针代码，两边各跑一遍 —— 而它用到的是纹理 + 采样器 +
        // BindGroup 里 SampledTexture/Sampler 的组合，也就是
        // set = 2（每材质）那组绑定的全部内容。
        const bool use_vulkan = (opts.backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunTextureProbe(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                            : Daedalus_SHADER_OUTPUT_DIR,
                                                 1,
                                                 opts.backend,
                                                 use_vulkan ? "spv" : "dxil",
                                                 use_vulkan ? "VSMain" : "main",
                                                 use_vulkan ? "PSMain" : "main");
    }

    if (opts.backend_probe)
    {
        // 双后端对照：同一段上层代码，只换 BackendApi。
        // 这是整套抽象设计的证伪点 —— 只有一个后端时它无从检验。
        return Daedalus::Render::RunBackendProbe();
    }

    if (opts.input_probe)
    {
        // P5a / D16：纯 CPU 的输入状态机判据（不创建设备、不创建窗口）。
        return Daedalus::Render::RunInputProbe();
    }

    if (opts.content_probe)
    {
        // P4 / D19：纯 CPU 的 glTF 解析判据。资产目录由 CMake 定义，
        // 理由与着色器目录相同：运行工作目录不稳定，相对路径是
        // "文件找不到"这类假失败的常见来源。
        return Daedalus::Render::RunContentProbe(Daedalus_ASSET_DIR);
    }

    if (opts.scene)
    {
        // 【`--render-mode threaded` 在 T3 之后是**真的**了】
        //
        // T2 时这里拒绝过它 —— 那时队列还不存在，按 immediate 跑会让
        // "两种模式像素相同"恒真。现在两种模式都走 packet：
        // immediate 就地消费，threaded 经过双缓冲队列（生产者与消费者
        // 暂时还是同一条线程，渲染线程在 T5）。
        //
        // 人看的：多物体场景，真实负载。
        const bool use_vulkan = (opts.backend == Daedalus::RHI::BackendApi::Vulkan);
        // 【P1c / C6】正常由后端决定扩展名；`--scene-shader-extension`
        // 是注入开关（故意传错时必须让场景 setup 失败）。
        const char* scene_extension = use_vulkan ? "spv" : "dxil";
        if (opts.scene_shader_extension != nullptr)
        {
            scene_extension = opts.scene_shader_extension;
        }
        return Daedalus::Render::RunScene(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                     : Daedalus_SHADER_OUTPUT_DIR,
                                          opts.scene_grid,
                                          false,
                                          opts.render_mode,
                                          opts.backend,
                                          scene_extension,
                                          use_vulkan ? "VSMain" : "main",
                                          use_vulkan ? "PSMain" : "main",
                                          opts.scene_resize_at,
                                          opts.scene_resize_width,
                                          opts.scene_resize_height,
                                          opts.scene_frames,
                                          opts.scene_gltf_path,
                                          // 【P4b：给了资产路径就走资产判据】
                                          // `--scene --scene-gltf <path>` 是给人看的
                                          // 手动检查入口；套硬编码场景的 KPI（16 实例 /
                                          // 3 PSO / 排序压缩）只会得到一堆无意义的失败。
                                          // 资产路径的判据由 `--scene-asset-probe`
                                          // 与这条手动路径共用同一组断言。
                                          opts.scene_gltf_path != nullptr);
    }

    if (opts.scene_asset_probe)
    {
        // P4b / D19：资产场景的**独立探针**。默认 `--scene` 不受影响
        // （D19 的"默认仍硬编码"靠这一点成立）。
        const bool use_vulkan = (opts.backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunScene(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                     : Daedalus_SHADER_OUTPUT_DIR,
                                          1,
                                          false,
                                          Daedalus::Renderer::RenderMode::Immediate,
                                          opts.backend,
                                          use_vulkan ? "spv" : "dxil",
                                          use_vulkan ? "VSMain" : "main",
                                          use_vulkan ? "PSMain" : "main",
                                          0,
                                          0,
                                          opts.scene_frames,
                                          0,
                                          Daedalus_ASSET_DIR "/minimal.gltf",
                                          true);
    }

    if (opts.cube_probe)
    {
        // M4：顶点缓冲 + 索引缓冲 + 常量缓冲 + BindGroup + 深度缓冲。
        //
        // 【入口名的两种写法不是笔误】
        // D3D12 的 DXIL 用 HLSL 里的函数名（CubeVS/CubePS）编出来，
        // 而入口名**烘在字节码里**，所以 ShaderDesc::entry_point 传什么都行
        // （这里传 "main"，与 triangle 探针一致）。
        // Vulkan 的 SPIR-V 由 CMake 用 -E VSMain / -E PSMain 编出来
        // （见 runtime/CMakeLists.txt 的 Daedalus_compile_spirv 调用），
        // 所以那边**必须**传 VSMain/PSMain —— 传 CubeVS 会报
        // VUID-VkPipelineShaderStageCreateInfo-pName-00707。
        const bool use_vulkan = (opts.backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunCubeProbe(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                         : Daedalus_SHADER_OUTPUT_DIR,
                                              8,
                                              opts.backend,
                                              use_vulkan ? "spv" : "dxil",
                                              use_vulkan ? "VSMain" : "main",
                                              use_vulkan ? "PSMain" : "main");
    }

    if (opts.triangle_probe)
    {
        // M3：完整的图形管线。8 帧足够走完两个 frame slot 的复用。
        //
        // 【着色器目录、扩展名、入口点名 —— 三项都由后端决定，而那是**调用方**的事】
        //
        // DXIL 在 build/shader/*.dxil，SPIR-V 在 build/shader_spv/*.spv。
        // 入口点名更微妙：D3D12 **忽略** ShaderDesc::entry_point
        // （DXIL 的入口名烘在字节码里），而 Vulkan 必须靠它。
        // 而 dxc 编 SPIR-V 时用的入口名是 HLSL 函数名（VSMain/PSMain）。
        //
        // 三项都放在参数里而不是在探针体里写 if —— 见 triangle_probe
        // 函数头的说明："只换一个参数"这个手法要求探针体里没有后端判断。
        const bool use_vulkan = (opts.backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunTriangleProbe(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                             : Daedalus_SHADER_OUTPUT_DIR,
                                                  8,
                                                  opts.backend,
                                                  use_vulkan ? "spv" : "dxil",
                                                  use_vulkan ? "VSMain" : "main",
                                                  use_vulkan ? "PSMain" : "main");
    }

    if (opts.swapchain_probe)
    {
        // 8 帧足够走完两个 frame slot 的第二次复用，又不至于浪费时间。
        // 真正需要长时间跑的是 rhi_clear（1000 帧）。
        //
        // 【后端由 --backend 决定，默认 D3D12】
        // 同一个探针体在两个后端上各跑一遍 —— 这是 M5 证伪点的手法。
        return Daedalus::Render::RunSwapChainProbe(8, opts.backend);
    }

    if (opts.selftest)
    {
        return RunSelfTest();
    }

    const int milestone_result = RunMilestoneCheck();
    if (milestone_result != 0)
    {
        return milestone_result;
    }

    // 里程碑检查通过后顺带跑一遍着色器探针。
    // 它可以独立运行（--shader-probe），但默认一起跑，
    // 这样 build_win.bat 的自动验收会覆盖到 M3 的前置条件。
    //
    // 交换链探针**不**放进默认路径：它在 M2 完成前必然失败，
    // 而默认路径必须是"当前该通过的东西"。
#if Daedalus_RHI_HAS_D3D12
    return Daedalus::Shader::RunShaderProbe(Daedalus_SHADER_OUTPUT_DIR);
#else
    std::fprintf(stderr,
                 "[shader-probe] not built: Daedalus_RHI_HAS_D3D12 == 0. It needs the D3D12 "
                 "backend; use the Vulkan backend for shader-pipeline checks.\n");
    return 2;
#endif
}
