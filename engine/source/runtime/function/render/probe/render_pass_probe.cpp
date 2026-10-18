// render pass 语义探针
//
// 【这个文件存在的理由：证明 load/store 语义不是一句空话】
//
// 本轮给 RenderTargets 加了 LoadOp / StoreOp。加一个枚举很简单，
// 难的是回答"它到底有没有生效"。如果我只是把字段塞进结构体、
// 后端里读都不读，那么：
//   * LoadOp::Clear 看起来能用（因为以前就是靠独立的 Clear* 命令清的）
//   * LoadOp::Load  很可能是**静默错误的** —— 它意味着"保留附着点里
//     已有的内容"，而一个不读 load 字段的后端不会去清屏，于是
//     Load 与 Clear 的表现恰好相同，"看起来也能用"
//
// 所以必须构造一个**只有 LoadOp::Clear 真正生效才能通过**的场景：
//   一次 pass：LoadOp::Clear 清成全屏颜色 A，不画任何东西
//   读回：每个采样点都必须是 A
//
// 如果后端没有把描述里的 clear_value 用起来（比如忘了在 pass 开始处
// 发清屏命令），读回就是纹理的初始内容（未定义/全零），断言立刻失败。
// 这是唯一能把"实现了 LoadOp::Clear"与"只是加了个字段"区分开的判据。
//
// 【关于 LoadOp::Load 的检验强度 —— 一句实话】
// 本探针只覆盖了 Clear（"值真的写进去了"），没有覆盖 Load
// （"旧内容真的被保留"）。原因是 Load 需要"先写一部分、再 Load 一次
// 并确认其余部分没变"，而"写一部分"需要 scissor 或 viewport 控制 ——
// 那两个都由 SetRenderTargets 内部按目标尺寸设置，当前接口不暴露给
// 调用方。加一个"只写子区域"的接口是 M6（贴花、UI、阴影）的事，
// 到那时 Load 才有真实的用例，也才值得为它设计测试。
//
// 现在把这件事写清楚，而不是写一个"看起来覆盖了 Load"的假测试：
// 一个测不出问题的测试比没有测试更危险，因为它让人以为覆盖到了。
//
// 【为什么不需要着色器】
// 我们需要的是"往某个区域写一个已知颜色"。清屏正好是这个操作，
// 而且是 RHI 自己的接口，不引入 PSO / 顶点缓冲 / 着色器这些与本次检验
// 无关的变量。测试要尽量少依赖被测对象之外的东西。
//
#include "runtime/function/render/probe/probe_common.hpp"

#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/window/glfw_window.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace Daedalus::Render
{

namespace
{

using namespace Daedalus::RHI;

// B8G8R8A8_UNORM 的内存布局：byte0=B, byte1=G, byte2=R, byte3=A
struct Bgra8
{
    uint8_t b{0}, g{0}, r{0}, a{0};

    // 允许 ±1 的容差：清屏值是精确目标值，但"清屏 -> 拷贝 -> 读回"
    // 这条路径上的格式转换在不同驱动上可能有舍入差异。
    // 容差 1 足以吃掉舍入、又远小于 A(64,0,0) 与 B(0,0,191) 的间距，
    // 所以不会让"清错了颜色"这种情况蒙混过关。
    bool Near(const Bgra8& other, int tolerance = 1) const
    {
        const auto diff = [](uint8_t x, uint8_t y)
        {
            const int d = static_cast<int>(x) - static_cast<int>(y);
            return d < 0 ? -d : d;
        };
        return diff(b, other.b) <= tolerance && diff(g, other.g) <= tolerance &&
               diff(r, other.r) <= tolerance && diff(a, other.a) <= tolerance;
    }
};

inline Bgra8 FromFloat4(float r, float g, float b, float a)
{
    const auto q = [](float v)
    {
        if (v < 0.0f)
        {
            v = 0.0f;
        }
        if (v > 1.0f)
        {
            v = 1.0f;
        }
        return static_cast<uint8_t>(v * 255.0f + 0.5f);
    };
    Bgra8 out;
    out.r = q(r);
    out.g = q(g);
    out.b = q(b);
    out.a = q(a);
    return out;
}

// 3x3 分散采样的结果。
struct SampleResult
{
    uint32_t matched{0};
    uint32_t sampled{0};
    Bgra8 first_bad{};
    bool have_bad{false};
};

// 在回读图上取 3x3 个分散的点，数出有多少个等于预期颜色。
//
// 【为什么提成一个函数，而不是两处各写一遍循环】
//
// 本探针现在有**两处**要做同一件事：
//   * 验证 LoadOp::Clear 真的写了 clear_value
//   * 验证 pass 外的独立清屏真的清了（本轮新增）
//
// 两处的判据必须是**同一把尺子**。分开写的版本会在某一次修改里
// 只改一处 —— 然后两处的结论不再可比，而"不可比的两个数"
// 比一个明显的错数更危险（见 triangle_probe 里 IsGeometryPixel
// 的由来，那里就是踩过这个坑）。
//
// 【取 3x3 而不是一个点】单点可能是巧合：整张图恰好被清成同一个
// 颜色，而那个颜色又碰巧对。三个坐标分别在图的左上、中间、右下。
SampleResult Sample3x3(const uint8_t* base, uint32_t row_pitch, const Bgra8& expect)
{
    const uint32_t coords[3] = {4, 63, 123};
    SampleResult out;
    for (uint32_t yi = 0; yi < 3; ++yi)
    {
        for (uint32_t xi = 0; xi < 3; ++xi)
        {
            const uint8_t* pixel = base + static_cast<size_t>(coords[yi]) * row_pitch +
                                   static_cast<size_t>(coords[xi]) * 4u;
            Bgra8 got;
            std::memcpy(&got, pixel, 4);
            ++out.sampled;
            if (got.Near(expect))
            {
                ++out.matched;
            }
            else if (!out.have_bad)
            {
                out.first_bad = got;
                out.have_bad = true;
            }
        }
    }
    return out;
}

// 【本地 Step，而不是复用 probe_common.hpp 的】
// 那个在 Daedalus::Probe 命名空间里、签名是三参数。这里沿用本目录其他探针
// （triangle/cube/scene）的做法：各自定义两参数的局部版本。
// 看起来有点重复，但好处是每个探针的输出前缀自带文件名，
// 同时跑多个探针时能分清哪一行是谁打的。
//
// ─────────────────────────────────────────────────────────────────────
// 【退出码不看 ok，看 g_step_failures —— 这一层为什么要分开】
//
// 原来这里十六处全是 `ok = Step(...)` —— **覆盖**式赋值。
// 后果是：一个靠后的断言只要通过，就会把前面失败的记录**擦掉**。
//
// 它不是理论问题。做注入验证时出现了这样的输出：
//
//     live_*_count is non-zero while resources exist          FAILED
//     live_*_count decreases by exactly one per Destroy        FAILED
//     exactly the swap chain's 3 back buffers remain           FAILED
//
// 三行 FAILED，而**进程退出码是 0**。任何按退出码判断的脚本
// （包括验收脚本）都会把它当成通过。
//
// 【第一版修法只治了症：把那些 `ok = Step(...)` 改成 `&= Step(...)`】
// 为什么用 `&=` 而不是与 cube_probe 一致的 `ok = ok && Step(...)`：
// 后者是**短路**求值，一旦 ok 变假后面的 Step 整个不执行，而 Step 的条件
// 里可能有副作用（`Step(device->CreateTexture(...).IsValid(), ...)`）——
// 那时"一个断言失败"会级联成"后面什么都没做"。
// `&=` 无条件求值，所以它是一次纯粹的累加修复。
//
// 【但那只修好了当前这份代码，没让这类错误不可能再发生】
// 下一个人新写一行 `ok = Step(...)` 就复发。而且"失败没进 ok"
// 其实有**两个**机制，改 `&=` 只堵住了其中一个：
//   ① `ok = Step(...)`         覆盖掉之前的失败
//   ② `Step(...)` 丢掉返回值    失败根本没进 ok
// （② 在本仓库的 scene.cpp 里就存在，只是那三处恰好被 scene_ok 覆盖了。）
//
// 【所以现在把记账从 ok 里搬出来】
// `Step` 自己累计失败次数，退出码由**计数**决定。
// 于是上面两个机制同时失效：不管 ok 怎么写，失败都进过计数器。
//
// 【判据】一个"报告了 FAILED 却退出 0"的检查，与一个从不失败的检查
// 在脚本眼里完全一样。这一条与本项目的元教训第 10 条同源：
// **检查的结论必须真的能到达做决定的那一处。**
//
// 【同族的第三个机制，以及本仓库已有的正确答案】
// `contract_test.cpp` 从一开始就用 `g_failures` 计数，从来没这个毛病 ——
// 现在六个探针都是那个形状了。
// ─────────────────────────────────────────────────────────────────────
// The exit code is derived from this counter, not from ok -- see the note above.
int g_step_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_step_failures;
    }
    // stderr 无缓冲：崩溃时不会丢进度（见 docs/known-issue-dxgi-teardown.md）
    std::fprintf(stderr, "[render-pass-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

}  // namespace

// 【本探针的签名在本轮改过：加了 BackendApi】
//
// 它是**最后一个** D3D12 专属的探针，而它是最容易跨后端的一个 ——
// 全程不用着色器，只用 CreateTexture / 清屏 / 拷贝 / 回读。
// 也就是说它验证的东西（load/store 语义、pass 约束）本来就是
// **抽象层的性质**，而不是某个后端的性质，那就该在两个后端上都验。
//
// 在此之前它只跑 D3D12，于是 Vulkan 侧的 pass 语义**从来没有被
// 独立验证过** —— 只被 cube/scene 间接用到（它们靠 LoadOp::Clear
// 清屏，画面对了就说明清了）。
int RunRenderPassProbe(BackendApi api)
{
    std::fprintf(stderr, "\n=== render pass semantics probe ===\n");

    DeviceDesc desc;
    desc.api = api;
    desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    desc.frames_in_flight = 2;
    desc.debug_name = "DaedalusRenderPassProbe";

    Device* device = Device::Create(desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[render-pass-probe] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = 128;
    window_info.height = 128;
    window_info.title = "Daedalus render pass probe";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = 128;
    swap_desc.height = 128;
    swap_desc.vsync = false;

    const SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!Step(swap_chain.IsValid(), "CreateSwapChain"))
    {
        Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    bool ok = true;

    // ── 干净地收一帧 ─────────────────────────────────────────────
    //
    // 【为什么需要它：一条此前没被写下来的契约】
    //
    // `BeginFrame()` 获取了一张后备缓冲，而 `EndFrame()` 会**呈现**它。
    // 契约要求呈现之前那张图处于 `Present` 状态。
    //
    // 本探针从头到尾只画**离屏**纹理，一次都没碰过后备缓冲 ——
    // 于是它在 D3D12 上跑得很好（那边容忍），在 Vulkan 上报 7 条：
    //     VUID-VkPresentInfoKHR-pImageIndices-01430
    //     images passed to present must be in layout PRESENT_SRC_KHR
    //
    // 【所以这是探针的错，不是后端的错】"获取了就必须让它可呈现"
    // 这条契约对**每一帧**都成立，与有没有往上画东西无关。
    // 其他每个探针都写了这个往返，只有这个漏了 —— 因为它是唯一
    // 一个不需要后备缓冲的探针。
    //
    // 【为什么不干脆去掉交换链】那样确实能绕开，但会丢掉
    // "present 路径仍然被走到"这一点。而且绕开一个契约
    // 不会让下一个写探针的人知道它存在。
    //
    // 【为什么不做成后端自动处理】那会削弱本项目最重要的那条原则：
    // **同步由调用方显式声明**。后端替调用方猜"这张图你想不想呈现"，
    // 就会回到 UE 那种"写错了也被自动纠正、于是永远学不会"的状态。
    const auto end_frame_cleanly = [&](CommandList* cmd)
    {
        const TextureHandle bb = device->GetCurrentBackBuffer(swap_chain);
        if (cmd != nullptr && bb.IsValid())
        {
            cmd->Transition(bb, ResourceState::Present, ResourceState::RenderTarget);
            cmd->Transition(bb, ResourceState::RenderTarget, ResourceState::Present);
        }
        if (cmd != nullptr)
        {
            cmd->End();
        }
        device->EndFrame();
    };

    // ── 离屏渲染目标 ──────────────────────────────────────────────
    //
    // 【initial_state 直接给 RenderTarget】
    // 这样第一次使用不需要 Transition。SetRenderTargets 会校验状态并报错，
    // 所以这里的状态必须是真的 —— 这正是缺陷 6 补齐后得到的那层保护：
    // 以前写错了要等画面花掉才发现，现在第一次 SetRenderTargets 就报。
    TextureDesc tex_desc;
    tex_desc.width = 128;
    tex_desc.height = 128;
    tex_desc.depth = 1;
    tex_desc.mip_levels = 1;
    tex_desc.array_size = 1;
    tex_desc.format = TextureFormat::B8G8R8A8_UNORM;
    // 【is_render_target 而不是 usage 位标志】
    // 纹理的用途在 TextureDesc 里是三个 bool，不是位掩码 ——
    // 与 BufferUsage 的风格不同。这是有意的：缓冲的用途可以叠加
    // （同一块内存既做顶点又做索引并不罕见），而纹理的用途在创建时
    // 就决定了驱动侧的布局与描述符类型，叠加没有意义。
    tex_desc.is_render_target = true;
    tex_desc.initial_state = ResourceState::RenderTarget;
    tex_desc.debug_name = "RenderPassProbeTarget";

    const TextureHandle target = device->CreateTexture(tex_desc);
    ok &= Step(target.IsValid(), "CreateTexture(offscreen render target)");

    // ── 回读缓冲（大小由后端决定）─────────────────────────────────
    TextureCopy region;
    region.texture = target;
    region.mip_level = 0;
    region.array_slice = 0;
    region.x = 0;
    region.y = 0;
    region.z = 0;
    region.width = 128;
    region.height = 128;
    region.depth = 1;
    region.dst_offset = 0;

    const TextureCopyRequirements req = device->QueryTextureCopyRequirements(region);
    ok &= Step(req.row_pitch >= 128u * 4u && req.total_bytes > 0,
               "QueryTextureCopyRequirements for the offscreen target");

    BufferDesc rb_desc;
    rb_desc.usage = BufferUsage::CpuWritable | BufferUsage::CopyDst;
    rb_desc.size = req.total_bytes;
    rb_desc.debug_name = "RenderPassProbeReadback";
    const BufferHandle readback = device->CreateBuffer(rb_desc);
    ok &= Step(readback.IsValid(), "CreateBuffer(readback)");

    region.dst_buffer = readback;

    // 颜色 A —— pass 的清屏值。选一个"三通道都不同"的颜色，
    // 这样把 R/B 弄反（B8G8R8A8 与 R8G8B8A8 的经典错位）也会被检出。
    const float color_a[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const Bgra8 expect_a = FromFloat4(color_a[0], color_a[1], color_a[2], color_a[3]);

    // ── pass：LoadOp::Clear 清成全屏 A，不画任何东西 ───────────────
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        CommandList::RenderTargets targets;
        targets.color[0] = target;
        targets.color_count = 1;
        targets.SetColorClear(0, color_a[0], color_a[1], color_a[2], color_a[3]);
        // 显式写出来：本次 pass 结束后内容要保留，因为下面要读回。
        targets.color_store[0] = StoreOp::Store;
        cmd->SetRenderTargets(targets);
        cmd->EndRenderPass();

        cmd->Transition(target, ResourceState::RenderTarget, ResourceState::CopySrc);
        cmd->CopyTextureToBuffer(region);
        cmd->Transition(target, ResourceState::CopySrc, ResourceState::RenderTarget);

        end_frame_cleanly(cmd);
    }

    device->WaitIdle();

    {
        // 【MappedBuffer 是 Device 的嵌套类型，必须写全限定名】
        // 它和 TextureCopy 不同 —— 后者是命名空间级类型，
        // 靠 using namespace Daedalus::RHI 就能直接用。
        const Device::MappedBuffer mapped = device->MapBuffer(readback);
        ok &= Step(mapped.is_valid && mapped.row_pitch > 0,
                   "MapBuffer returned a valid pointer and a real row pitch");

        if (mapped.is_valid && mapped.row_pitch > 0)
        {
            const uint8_t* base = static_cast<const uint8_t*>(mapped.data);
            const SampleResult r = Sample3x3(base, mapped.row_pitch, expect_a);

            std::fprintf(stderr,
                         "[render-pass-probe] clear color A = (r=%u g=%u b=%u a=%u); "
                         "readback %u/%u samples match\n",
                         expect_a.r,
                         expect_a.g,
                         expect_a.b,
                         expect_a.a,
                         r.matched,
                         r.sampled);
            if (r.have_bad)
            {
                std::fprintf(stderr,
                             "[render-pass-probe] first mismatching sample: "
                             "(r=%u g=%u b=%u a=%u)\n",
                             r.first_bad.r,
                             r.first_bad.g,
                             r.first_bad.b,
                             r.first_bad.a);
            }

            // ── 本探针的核心断言 ──────────────────────────────────
            // 全部采样点都必须等于描述里给的 clear_value。
            // 后端若没把 LoadOp::Clear 真的实现出来（只是加了个字段），
            // 读回的就是纹理创建时的内容，这里会失败。
            ok &= Step(r.matched == r.sampled,
                       "LoadOp::Clear actually wrote clear_value to every sample "
                       "(a backend that only stores the field would fail this)");
        }

        device->UnmapBuffer(readback);
    }

    // ── pass 外的独立清屏：**这一节此前两个后端都没有测试** ────────
    //
    // 【它填的是一个真实缺口，而不是补个形式】
    //
    // 本探针在下面那一节用 ClearRenderTarget 做过一件事：在 **pass 内**
    // 调用它，验证它被拒绝。而"它在 pass 外真的工作吗"**从来没有被
    // 验证过** —— 两个后端都没有。
    //
    // 也就是说：一个什么都不做、直接 `return` 的 ClearRenderTarget
    // 能让此前每一处断言都通过。这正是本项目反复出现的那类缺口
    // （"检查看起来在检查"）。
    //
    // 本轮补 Vulkan 侧实现时发现的正是这件事：D3D12 有实现、Vulkan 是
    // NotImplemented，而**没有任何东西会发现这个差别**。
    //
    // 【判据】清一个与 A **明显不同**的颜色 B，回读必须全部是 B。
    // 若清屏没执行，读回的是上一阶段的 A —— 两个颜色互相钉住，
    // 所以"什么都没做"和"清成了另一个颜色"都会失败。
    //
    // 【顺带验证一条契约：状态不变】
    // D3D12 侧的前置条件是"必须是 RenderTarget 状态"，而注释里写着
    // "之后它还是渲染目标"。清屏后必须仍然是 RenderTarget ——
    // 否则下一次 Transition 的 before 校验会拒绝合法调用。
    // Vulkan 用空 pass 实现时这条尤其值得验：万一实现里顺手改了记账，
    // 症状会是"清完屏之后所有转换都被拒"。
    if (ok)
    {
        const float color_b[4] = {0.9f, 0.1f, 0.4f, 1.0f};
        const Bgra8 expect_b = FromFloat4(color_b[0], color_b[1], color_b[2], color_b[3]);

        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();
        cmd->ClearRenderTarget(target, color_b);
        // 【先看一眼状态，再拷贝】
        // 顺序很重要：拷贝要把 target 转到 CopySrc，那之后再查就不是
        // "清屏之后的状态"了。
        const ResourceState state_after_clear = device->GetTextureInfo(target).current_state;
        cmd->Transition(target, ResourceState::RenderTarget, ResourceState::CopySrc);
        cmd->CopyTextureToBuffer(region);
        cmd->Transition(target, ResourceState::CopySrc, ResourceState::RenderTarget);
        end_frame_cleanly(cmd);

        ok &= Step(state_after_clear == ResourceState::RenderTarget,
                   "a standalone clear leaves the target in RenderTarget state "
                   "(the contract D3D12's implementation documents)");

        device->WaitIdle();
        const Device::MappedBuffer mapped = device->MapBuffer(readback);
        if (!mapped.is_valid || mapped.row_pitch == 0)
        {
            std::fprintf(stderr, "[render-pass-probe] standalone clear: MapBuffer failed\n");
            ok = false;
        }
        else
        {
            const uint8_t* base = static_cast<const uint8_t*>(mapped.data);
            const SampleResult r = Sample3x3(base, mapped.row_pitch, expect_b);

            std::fprintf(stderr,
                         "[render-pass-probe] standalone clear color B = (r=%u g=%u b=%u a=%u); "
                         "readback %u/%u samples match\n",
                         expect_b.r,
                         expect_b.g,
                         expect_b.b,
                         expect_b.a,
                         r.matched,
                         r.sampled);
            if (r.have_bad)
            {
                std::fprintf(stderr,
                             "[render-pass-probe] first mismatching sample: "
                             "(r=%u g=%u b=%u a=%u) -- color A was (r=%u g=%u b=%u); "
                             "A means the clear did nothing\n",
                             r.first_bad.r,
                             r.first_bad.g,
                             r.first_bad.b,
                             r.first_bad.a,
                             expect_a.r,
                             expect_a.g,
                             expect_a.b);
            }

            ok &= Step(r.matched == r.sampled,
                       "ClearRenderTarget outside a pass actually clears "
                       "(a stub that returns immediately would fail this)");
            device->UnmapBuffer(readback);
        }
    }

    // ── 在 pass 内调用 ClearRenderTarget / 拷贝 必须被拒绝 ────────
    //
    // 【为什么"被拒绝"是要观察的正经行为】
    // 这条限制来自 Vulkan（pass 内无法清整张纹理、也不允许拷贝），
    // 不是我们挑剔。如果后端不拒绝，代码会在 D3D12 上跑得很好，
    // 直到写 Vulkan 后端时才发现整个调用模式要重写。
    //
    // 【为什么不写成断言】
    // 从 CPU 侧观察不到"那条命令没有发出" —— 没有返回值、没有可查的
    // 计数器。硬要断言就得去抓 stderr，那是脆弱且间接的。
    // 所以这三条留作人工观察项：输出里必须出现三段 REJECTED。
    // 验收脚本会检查这些字符串（见 run_m2_acceptance.ps1），
    // 所以它们不是"希望你看一眼"，而是被机械检查的。
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        CommandList::RenderTargets targets;
        targets.color[0] = target;
        targets.color_count = 1;
        targets.color_load[0] = LoadOp::Load;
        cmd->SetRenderTargets(targets);

        std::fprintf(stderr,
                     "[render-pass-probe] the next three messages MUST be rejections "
                     "(expected, NOT a failure):\n");
        const float rgba[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        cmd->ClearRenderTarget(target, rgba);  // 拒绝：pass 内独立清屏
        cmd->ClearDepth(target, 1.0f, 0);  // 拒绝：同上（非深度图，先报 pass 内）
        cmd->CopyTextureToBuffer(region);  // 拒绝：pass 内拷贝

        cmd->EndRenderPass();
        end_frame_cleanly(cmd);
    }

    // ── 调试标记：能验证的那一半，以及它的两个后端不对称 ──────────
    //
    // 【先说清楚这段验不了什么】
    // "抓帧里能不能按名字看到分组"在 CPU 侧**无法断言**：标记不改变任何
    // 像素，也没有任何 API 能把"当前有哪些标记区"读回来。所以这一段
    // 不假装它验证了标记的产出。
    //
    // 【它验证的是什么】
    // 标记的**配对纪律**，而且是通过主动破坏来验证的 ——
    // 因为一条从不失败的检查与一条不存在的检查后果完全相同
    // （这条教训已经在本项目里出现过一次，见 cmake/README.md 第 9 条）。
    //
    // 两个方向都要打一次：
    //   ① 配对正确时，**不得**有任何报错
    //   ② EndEvent 多一个  -> 后端必须自己报出来
    //   ③ BeginEvent 不配对 -> 命令列表结束时必须报出来
    // ①与②合起来才能说明问题：如果记账写错了（比如漏了自减），
    // ①也会跟着报，于是那句报错会从 1 条变成 2 条。
    // 验收脚本因此检查的是**条数**，而不是"有没有出现"。
    //
    // 【两个后端在这里的产出不同，这是真实的，不能抹平】
    //   Vulkan：真的发出 vkCmdBeginDebugUtilsLabelEXT，抓帧里有分组
    //   D3D12 ：只记账、不发标记 —— ID3D12GraphicsCommandList::BeginEvent
    //           的 blob 格式在文档里标为 Internal 且不属于公开 ABI
    //           （理由与出处写在 d3d12_command_list.cpp 里）
    // 所以本段在两个后端上验证的是**同一套记账纪律**，
    // 而不是"两个后端都产生了分组"。
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        // ① 正确配对，含一层嵌套 —— 嵌套是标记真正的用处
        //    （"第 3 个 pass 里的后处理那一小段"）
        cmd->BeginEvent("probe/outer-pass");
        cmd->BeginEvent("probe/inner-section");
        cmd->EndEvent();
        cmd->EndEvent();

        // ② 主动破坏：多一个 End
        std::fprintf(stderr,
                     "[render-pass-probe] the next message MUST be a misuse report "
                     "(expected, NOT a failure): EndEvent without BeginEvent\n");
        cmd->EndEvent();

        // ③ 另一个方向：开了不关。报错发生在下面 end_frame_cleanly 的 End() 里。
        cmd->BeginEvent("probe/never-closed");

        end_frame_cleanly(cmd);
    }

    // ── Transition 的 before 写错：两个后端的动作**不同，而且都是刻意的** ──
    //
    // 【这一段此前只描述了 D3D12 的行为，而它跑上 Vulkan 之后就不成立了】
    //
    //   D3D12 ：**拒绝** —— 不发屏障，状态不变
    //   Vulkan：**报告但仍然发屏障**，用的是后端记录的真实 layout
    //
    // 两者都对，理由各写在两边的 `Transition` 里。而它们的**后果不同**：
    // 同一次误用之后，D3D12 的资源仍在原状态，Vulkan 的已经变成目标状态。
    //
    // 【所以这里的断言不能钉死一个具体状态】
    // 它只能断言"状态是这两者之一" —— 那仍然能抓到"状态变成垃圾"，
    // 又不会让探针只在一个后端上成立。这是一个真实的取舍：
    // 断言越具体，能覆盖的后端越少。
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        std::fprintf(stderr,
                     "[render-pass-probe] the next message MUST be a rejection "
                     "(expected, NOT a failure):\n");
        // target 在上一个 pass 之后是 RenderTarget，
        // 这里故意声称它是 CopyDst —— 必须被发现。
        cmd->Transition(target, ResourceState::CopyDst, ResourceState::ShaderResource);

        end_frame_cleanly(cmd);
    }

    // ── 查询回来的状态必须与后端内部记账一致 ─────────────────────
    {
        const Device::TextureInfo info = device->GetTextureInfo(target);
        ok &= Step(info.is_valid, "GetTextureInfo(target)");

        // 【为什么是"两者之一"而不是一个具体值】见上一段的说明 ——
        // 上面那次**故意的**误用在两个后端上的后果不同：
        //   D3D12 拒绝了它      -> 仍是 RenderTarget
        //   Vulkan 执行了它     -> 变成了 ShaderResource
        // 断言某一个具体值等于断言某一个后端。
        const bool plausible = (info.current_state == ResourceState::RenderTarget ||
                                info.current_state == ResourceState::ShaderResource);
        ok &= Step(plausible,
                   "GetTextureInfo::current_state is one of the two states the backends' "
                   "different before-mismatch policies can leave it in");
        std::fprintf(stderr,
                     "[render-pass-probe] target current_state = %s (size %ux%u)\n"
                     "[render-pass-probe]   (D3D12 rejects a wrong before and keeps RenderTarget; "
                     "Vulkan reports it and applies the transition -> ShaderResource)\n",
                     ToString(info.current_state),
                     info.width,
                     info.height);
    }

    // ── 销毁是否真的生效 ─────────────────────────────────────────
    //
    // 【这一节是本轮最重要的验证，因为它抓的是"看起来成功"的 API】
    //
    // 在此之前，八个 D3D12Device::Destroy 全是 `{ (void)handle; }` ——
    // 调用后什么都没发生，也不报错。而本探针与 texture_probe 都在调用它们，
    // **于是"资源已释放"这个断言从来没有任何东西在检验**。
    //
    // 现在 ResourcePool 让它可以被检验了，所以这里检验三件事：
    //   ① 销毁后句柄**立刻失效**（再查询拿不到东西）
    //   ② 存活计数下降（不是恒为 0 的占位，是真的在数）
    //   ③ 跑够帧数后退役队列清空（GPU 用完才真释放）
    device->WaitIdle();

    // ── 事后改名：唯一一处"名字真的落到对象上"能被自动检验的地方 ──
    //
    // 【这一段的断言在验收脚本里，不在这个文件里 —— 为什么】
    // 探针无法把名字从对象上读回来：那需要 ID3D12Object::GetPrivateData，
    // 而探针层不允许碰后端原生 API。所以真正的核对写在 D3D12 后端的
    // SetObjectName 里（写完立刻读回比对，不一致就打印 mismatch），
    // 而**验收脚本要求那句 mismatch 不出现**。
    //
    // 这条链是完整的：探针提供输入 -> 后端自己核对 -> 脚本断言核对结果。
    // 中间没有"我说它对它就对"的环节。
    //
    // 【为什么名字要用转义字节写，而不是直接写中文】
    // 这是一个真实的、值得记下来的坑：
    //
    //   WidenDebugName 用 MultiByteToWideChar(CP_UTF8, ...)，也就是
    //   **它假定输入是 UTF-8**。而本项目没有开 /utf-8 编译选项，
    //   于是窄字符串字面量会被转成**系统 ANSI 代码页**（中文机器上是
    //   GBK），不是 UTF-8。直接写中文的话，进到 entry.name 里的是 GBK
    //   字节，再拿 CP_UTF8 去转就会失败 —— 结果是**这个测试自己
    //   造出一个 mismatch**，而不是发现一个 bug。
    //
    //   所以这里用显式的 UTF-8 字节转义：它与源文件编码、与编译器
    //   的执行字符集都无关，测的才是转换本身。
    //   "\xE5\x9B\x9E\xE8\xAF\xBB\xE7\xBC\x93\xE5\x86\xB2" = "回读缓冲"
    //   "\xE7\xA6\xBB\xE5\xB1\x8F\xE7\x9B\xAE\xE6\xA0\x87" = "离屏目标"
    //
    // 【为什么非要非 ASCII】
    // 因为旧写法 `std::wstring(name.begin(), name.end())`（逐字节提升）
    // **对纯 ASCII 恰好是正确的**。只用 ASCII 测试，那个 bug 永远不出现 ——
    // 这正是一个"所有测试都通过但它就是错的"的典型。
    const char* const kBufferName = "\xE5\x9B\x9E\xE8\xAF\xBB\xE7\xBC\x93\xE5\x86\xB2";
    const char* const kTextureName = "\xE7\xA6\xBB\xE5\xB1\x8F\xE7\x9B\xAE\xE6\xA0\x87";

    device->SetObjectName(readback, kBufferName);
    device->SetObjectName(target, kTextureName);

    // 【这里刻意不写 Step(true, ...)】
    // 一句永远为真的断言与一句不存在的断言后果完全一样。
    // 这一段的结论由验收脚本读后端的失败 token 得出，
    // 所以这里只打印一行"这一段跑了"，供脚本确认它没被跳过。
    //
    // 【这句话里刻意不写出那个 token】
    // 第一版这里写着"后端会在转换出错时打印 XXX"，而验收脚本正是拿
    // 那句话去匹配的 —— 于是**脚本匹配到了这段说明本身**，
    // 在转换完全正确的情况下也报失败。
    // 一条按自然语言匹配的检查，迟早会匹配到"关于这句话的说明"。
    // 所以：失败 token 只出现在失败路径上，任何描述它的地方都不写它。
    std::fprintf(stderr,
                 "[render-pass-probe] SetObjectName round-trip: non-ASCII (UTF-8) names set on a "
                 "buffer and a texture. The D3D12 backend reads each name straight back and emits "
                 "a failure token (see NameAndVerify in d3d12_resources.cpp) when the UTF-8 -> "
                 "UTF-16 conversion is wrong; the acceptance script requires that token to be "
                 "absent from this log.\n");

    const Device::MemoryStats before = device->GetMemoryStats();
    std::fprintf(stderr,
                 "[render-pass-probe] before destroy: live_buffers=%llu live_textures=%llu "
                 "pending_retire=%llu\n",
                 static_cast<unsigned long long>(before.live_buffer_count),
                 static_cast<unsigned long long>(before.live_texture_count),
                 static_cast<unsigned long long>(before.pending_retire_count));

    ok &= Step(before.live_buffer_count > 0 && before.live_texture_count > 0,
               "live_*_count is non-zero while resources exist "
               "(before the pool it was a hard-coded 0)");

    device->Destroy(readback);
    device->Destroy(target);

    // ① 句柄必须立刻失效。
    //
    // 【为什么这一条特别值得断言】它是"先失效后释放"这个顺序的核心：
    // 句柄一旦 Destroy 就不该再可用，哪怕底层资源因为 GPU 还在用而
    // 还没真释放。如果实现成"退役时才让句柄失效"，那么在这两者之间的
    // 窗口里，上层仍然能拿旧句柄查到资源并继续使用 —— 那正是
    // "释放后再用"这类 bug 的温床。
    const Device::TextureInfo after_destroy = device->GetTextureInfo(target);
    ok &= Step(!after_destroy.is_valid,
               "a destroyed handle stops resolving IMMEDIATELY (before the GPU-side release)");

    // ② 存活计数必须下降
    const Device::MemoryStats mid = device->GetMemoryStats();
    ok &= Step(mid.live_buffer_count == before.live_buffer_count - 1 &&
                   mid.live_texture_count == before.live_texture_count - 1,
               "live_*_count decreases by exactly one per Destroy");

    // ── 【这一条断言的是机制，不是性质 —— 而它只在 D3D12 上成立】──
    //
    // 原文是：
    //     Step(mid.pending_retire_count >= 2,
    //          "destroyed GPU resources are queued for deferred release");
    //
    // 契约是"**销毁的资源不会在 GPU 还可能用到它时被释放**"。
    // 两个后端用不同手段达成它：
    //     D3D12  交给按 frame slot 分槽的退役队列  -> pending_retire > 0
    //     Vulkan 直接 WaitIdle 之后立即释放        -> pending_retire == 0
    //
    // 两者都对，而**断言"被排队"等于断言"用退役队列实现"** ——
    // 那是把一个实现手段当成了契约。它一跑上 Vulkan 就失败，
    // 而失败的是断言，不是代码（与本文件里"后备缓冲计数"那次是同一类）。
    //
    // 【那还能断言什么】契约的两个可观测后果这里都已经有了：
    //   * 句柄立刻失效（上面 ①）—— 与删不删底层资源无关
    //   * 跑够帧数后一切归位（下面 ③ 的 after 计数）
    // 剩下的"资源何时真正释放"在单队列 + 无退役队列的后端上
    // **没有跨后端的可观测量** —— 写成断言就只能写成
    // `pending_retire >= 0`，那是一个恒真的检查。
    //
    // 所以这里**降级成打印**，并把两个后端的实际策略写清楚。
    // 这不是"懒得断言"，而是承认：一条只能在一个后端上成立的断言，
    // 会让这个探针在那一边永远红着，直到有人把它改成恒真。
    std::fprintf(stderr,
                 "[render-pass-probe] pending_retire=%llu after destroying 2 resources "
                 "(D3D12 queues them on a frame-slot retire list; Vulkan has no retire list "
                 "and instead WaitIdle()s before releasing -- both are safe, and there is no "
                 "cross-backend observable for \"when exactly was it freed\")\n",
                 static_cast<unsigned long long>(mid.pending_retire_count));

    // ── 【后备缓冲归交换链所有，不该被这里的销毁影响】──────────────
    //
    // 这一节来自一次**断言过时**的发现，值得记下来：
    //
    // 后备缓冲并进纹理池之后，before 的 live_textures 从 1 变成了 4 ——
    // 因为交换链的 3 张后备缓冲现在也被计数了。第一版断言写的是
    // "销毁后 live_textures 必须归零"，于是它失败了。
    //
    // 但失败的是**断言，不是代码**：后备缓冲本来就该活着（交换链还持有它们），
    // 而在此之前它们**根本没被计数** —— 那才是问题。
    //
    // 所以正确的断言是"后备缓冲仍在"，而不是"归零"。这比原来那条更强：
    // 它验证了"销毁离屏资源不会误伤交换链的资源"，而那条性质
    // 在旧的并行数组模型下**无法被表达**（后备缓冲不在池里，问不到）。
    {
        // 取当前后备缓冲并确认它仍然可解析 —— 它归交换链所有，
        // 而上面的两次 Destroy 只应影响我们自己创建的资源。
        const TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
        const Device::TextureInfo bb_info = device->GetTextureInfo(back_buffer);
        ok &= Step(bb_info.is_valid && bb_info.width == 128 && bb_info.height == 128,
                   "the swap chain's back buffers survive destroying unrelated textures "
                   "(they are owned by the chain, not by the pool's caller)");
    }

    // ③ 跑够 frames_in_flight 帧，让退役队列真正收割
    for (uint32_t i = 0; i < 3; ++i)
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();
        end_frame_cleanly(cmd);
    }
    device->WaitIdle();

    const Device::MemoryStats after = device->GetMemoryStats();
    std::fprintf(stderr,
                 "[render-pass-probe] after  destroy: live_buffers=%llu live_textures=%llu "
                 "pending_retire=%llu\n",
                 static_cast<unsigned long long>(after.live_buffer_count),
                 static_cast<unsigned long long>(after.live_texture_count),
                 static_cast<unsigned long long>(after.pending_retire_count));

    // 【判据说明】texture 的目标值不是 0 而是"交换链的后备缓冲数"。
    // 断言写成"等于 3"是刻意具体的：它同时验证了
    //   * 我们创建的两个资源真的释放了（否则会是 5）
    //   * 交换链的 3 张还在（否则会更少）
    ok &= Step(after.live_buffer_count == 0 && after.live_texture_count == 3,
               "exactly the swap chain's 3 back buffers remain (our 2 resources are released)");
    ok &= Step(after.pending_retire_count == 0,
               "the retire queue drains once the frame-slot fences pass");

    Device::Destroy(device);
    window->ShutdownSystem();

    const bool all_passed = ok && g_step_failures == 0;
    std::fprintf(stderr, "\n=== render pass probe %s ===\n", all_passed ? "DONE" : "FAILED");
    return all_passed ? 0 : 1;
}

}  // namespace Daedalus::Render
