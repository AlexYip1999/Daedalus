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
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/window/glfw_window.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

// 探针（M2 / M3 前置验证）。实现在 runtime/function/ 下对应的 probe 目录里 ——
// 它们用了 D3D12 类型，所以刻意不放在 rhi/ 公共层里。
namespace Daedalus::Shader
{
int RunShaderProbe(const char* shader_output_dir);  // function/shader/
}

namespace Daedalus::Render
{
int RunSwapChainProbe(uint32_t frames_to_render,
                      Daedalus::RHI::BackendApi api);  // function/render/probe/
int RunTriangleProbe(const char* shader_output_dir,
                     uint32_t frames,
                     Daedalus::RHI::BackendApi api,
                     const char* shader_extension,
                     const char* vs_entry,
                     const char* ps_entry);  // function/render/probe/
int RunCubeProbe(const char* shader_output_dir,
                 uint32_t frames,
                 Daedalus::RHI::BackendApi api,
                 const char* shader_extension,
                 const char* vs_entry,
                 const char* ps_entry);  // function/render/probe/
int RunScene(const char* shader_output_dir,
             uint32_t grid,
             bool unbounded,
             Daedalus::RHI::BackendApi api,
             const char* shader_extension,
             const char* vs_entry,
             const char* ps_entry);  // probe/scene.cpp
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
// M1 主验收：设备创建 + 能力 + 空帧循环 + 负向测试
// ─────────────────────────────────────────────────────────────────────
int RunMilestoneCheck()
{
    // ② 枚举适配器。这一步对排查「选错显卡」非常有用 ——
    //    本机有多个虚拟/集成显示适配器，必须先看清楚有哪些。
    Daedalus::RHI::Backend::EnumerateD3D12Adapters();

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
            std::fprintf(stderr,
                         "[probe] UNEXPECTED: an unregistered backend returned a device\n");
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
    PrintHeader("self test: command list misuse detection");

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

#undef SELFTEST_FRAME

    Daedalus::RHI::Device::Destroy(device);
    std::printf("\n[selftest] self test finished (see stderr for the expected diagnostics)\n");
    return 0;
}

}  // namespace

int main(int argc, char* argv[])
{
    bool self_test = false;
    bool shader_probe = false;
    bool swapchain_probe = false;
    bool triangle_probe = false;
    bool cube_probe = false;
    bool scene_mode = false;
    bool contract_mode = false;
    bool render_pass_probe = false;
    bool format_probe = false;
    bool texture_probe = false;
    bool backend_probe = false;

    // 探针用哪个后端。默认 D3D12 —— 它是主线，而**默认值必须是
    // "当前该通过的东西"**（这条纪律在 swapchain 探针的注释里写过）。
    Daedalus::RHI::BackendApi probe_backend = Daedalus::RHI::BackendApi::D3D12;
    uint32_t scene_grid = 4;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--selftest") == 0)
        {
            self_test = true;
        }
        else if (std::strcmp(argv[i], "--shader-probe") == 0)
        {
            shader_probe = true;
        }
        else if (std::strcmp(argv[i], "--swapchain-probe") == 0)
        {
            swapchain_probe = true;
        }
        else if (std::strcmp(argv[i], "--triangle-probe") == 0)
        {
            triangle_probe = true;
        }
        else if (std::strcmp(argv[i], "--cube-probe") == 0)
        {
            cube_probe = true;
        }
        else if (std::strcmp(argv[i], "--contract") == 0)
        {
            contract_mode = true;
        }
        else if (std::strcmp(argv[i], "--render-pass-probe") == 0)
        {
            render_pass_probe = true;
        }
        else if (std::strcmp(argv[i], "--format-probe") == 0)
        {
            format_probe = true;
        }
        else if (std::strcmp(argv[i], "--texture-probe") == 0)
        {
            texture_probe = true;
        }
        else if (std::strcmp(argv[i], "--backend-probe") == 0)
        {
            backend_probe = true;
        }
        else if (std::strcmp(argv[i], "--backend") == 0)
        {
            // 后跟一个后端名：d3d12 / vulkan
            if (i + 1 < argc)
            {
                const char* name = argv[i + 1];
                if (std::strcmp(name, "vulkan") == 0)
                {
                    probe_backend = Daedalus::RHI::BackendApi::Vulkan;
                    ++i;
                }
                else if (std::strcmp(name, "d3d12") == 0)
                {
                    probe_backend = Daedalus::RHI::BackendApi::D3D12;
                    ++i;
                }
                else
                {
                    std::fprintf(
                        stderr, "[probe] unknown backend: %s (expected d3d12 or vulkan)\n", name);
                    return 2;
                }
            }
            else
            {
                std::fprintf(stderr, "[probe] --backend needs a value (d3d12 / vulkan)\n");
                return 2;
            }
        }
        else if (std::strcmp(argv[i], "--scene") == 0)
        {
            scene_mode = true;
            // 可选：--scene <grid> 后跟一个数字
            if (i + 1 < argc && argv[i + 1][0] != '-')
            {
                const int g = std::atoi(argv[i + 1]);
                if (g >= 1 && g <= 32)
                {
                    scene_grid = static_cast<uint32_t>(g);
                    ++i;
                }
            }
        }
        else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
        {
            std::printf(
                "usage: rhi_probe [--selftest] [--shader-probe] [--swapchain-probe] [--help]\n"
                "\n"
                "  (no args)          run the M1 milestone check + shader probe\n"
                "  --selftest         deliberately trigger command-list misuse, report on stderr\n"
                "  --shader-probe     verify the HLSL -> DXIL pipeline and that the driver\n"
                "                     accepts the resulting (UNSIGNED) bytecode\n"
                "  --cube-probe       M4: vertex+index+constant buffer+bind group\n"
                "  --render-pass-probe  load/store semantics and render-pass constraints\n"
                "  --format-probe       bytes-per-pixel round-trip for non-4-byte formats\n"
                "  --scene [grid]      render a grid of cubes and report stats\n"
                "  --contract         abstract-interface checks (no GPU needed)\n"
                "  --swapchain-probe  M2 check on a HIDDEN window: create swapchain ->\n"
                "                     transition -> clear -> present -> resize -> destroy\n");
            return 0;
        }
        else
        {
            std::fprintf(stderr, "[probe] unknown argument: %s (try --help)\n", argv[i]);
            return 2;
        }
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
    if (probe_backend == Daedalus::RHI::BackendApi::Vulkan)
    {
        // shader-probe 走的是**裸 D3D12**（它验证 DXIL 管线本身），
        // 与后端无关，所以在下面的分派里不走这条路。
        const bool backend_aware = triangle_probe || swapchain_probe || backend_probe ||
                                   cube_probe || texture_probe || scene_mode || render_pass_probe ||
                                   format_probe;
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

    if (shader_probe)
    {
        return Daedalus::Shader::RunShaderProbe(Daedalus_SHADER_OUTPUT_DIR);
    }

    if (contract_mode)
    {
        // 抽象契约：不需要 GPU，纯接口性质检查。
        return Daedalus::Render::RunContractTest();
    }

    if (render_pass_probe)
    {
        // render pass 语义：load/store 是否真的生效、pass 约束是否真的被拦，
        // 以及 pass 外的独立清屏是否真的清了。
        //
        // 【它此前是最后一个 D3D12 专属探针，本轮上了双后端】
        // 而它是最该上的一个：全程不用着色器，验的是**抽象层的性质**
        // （load/store 语义、pass 边界约束），不是某个后端的性质。
        return Daedalus::Render::RunRenderPassProbe(probe_backend);
    }

    if (format_probe)
    {
        // 每像素字节数：用三个**非 4 字节**的格式做上传 + 回读往返。
        //
        // 【为什么必须是非 4 字节】全项目其余探针都用 4 字节格式，
        // 于是"恒为 4 字节"的那张错表在它们面前恰好是对的。
        // 详见 probe/format_probe.cpp 的文件头。
        return Daedalus::Render::RunFormatProbe(probe_backend);
    }

    if (texture_probe)
    {
        // 纹理上传与采样：CPU 内存是否真的走到了着色器里。
        //
        // 【它现在是 Vulkan 上"描述符模型完整"的证明】
        // 同一份探针代码，两边各跑一遍 —— 而它用到的是纹理 + 采样器 +
        // BindGroup 里 SampledTexture/Sampler 的组合，也就是
        // set = 2（每材质）那组绑定的全部内容。
        const bool use_vulkan = (probe_backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunTextureProbe(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                            : Daedalus_SHADER_OUTPUT_DIR,
                                                 1,
                                                 probe_backend,
                                                 use_vulkan ? "spv" : "dxil",
                                                 use_vulkan ? "VSMain" : "main",
                                                 use_vulkan ? "PSMain" : "main");
    }

    if (backend_probe)
    {
        // 双后端对照：同一段上层代码，只换 BackendApi。
        // 这是整套抽象设计的证伪点 —— 只有一个后端时它无从检验。
        return Daedalus::Render::RunBackendProbe();
    }

    if (scene_mode)
    {
        // 人看的：多物体场景，真实负载。
        const bool use_vulkan = (probe_backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunScene(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                     : Daedalus_SHADER_OUTPUT_DIR,
                                          scene_grid,
                                          false,
                                          probe_backend,
                                          use_vulkan ? "spv" : "dxil",
                                          use_vulkan ? "VSMain" : "main",
                                          use_vulkan ? "PSMain" : "main");
    }

    if (cube_probe)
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
        const bool use_vulkan = (probe_backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunCubeProbe(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                         : Daedalus_SHADER_OUTPUT_DIR,
                                              8,
                                              probe_backend,
                                              use_vulkan ? "spv" : "dxil",
                                              use_vulkan ? "VSMain" : "main",
                                              use_vulkan ? "PSMain" : "main");
    }

    if (triangle_probe)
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
        const bool use_vulkan = (probe_backend == Daedalus::RHI::BackendApi::Vulkan);
        return Daedalus::Render::RunTriangleProbe(use_vulkan ? Daedalus_SPIRV_OUTPUT_DIR
                                                             : Daedalus_SHADER_OUTPUT_DIR,
                                                  8,
                                                  probe_backend,
                                                  use_vulkan ? "spv" : "dxil",
                                                  use_vulkan ? "VSMain" : "main",
                                                  use_vulkan ? "PSMain" : "main");
    }

    if (swapchain_probe)
    {
        // 8 帧足够走完两个 frame slot 的第二次复用，又不至于浪费时间。
        // 真正需要长时间跑的是 rhi_clear（1000 帧）。
        //
        // 【后端由 --backend 决定，默认 D3D12】
        // 同一个探针体在两个后端上各跑一遍 —— 这是 M5 证伪点的手法。
        return Daedalus::Render::RunSwapChainProbe(8, probe_backend);
    }

    if (self_test)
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
    return Daedalus::Shader::RunShaderProbe(Daedalus_SHADER_OUTPUT_DIR);
}
