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
    uint8_t b { 0 }, g { 0 }, r { 0 }, a { 0 };

    // 允许 ±1 的容差：清屏值是精确目标值，但"清屏 -> 拷贝 -> 读回"
    // 这条路径上的格式转换在不同驱动上可能有舍入差异。
    // 容差 1 足以吃掉舍入、又远小于 A(64,0,0) 与 B(0,0,191) 的间距，
    // 所以不会让"清错了颜色"这种情况蒙混过关。
    bool Near(const Bgra8& other, int tolerance = 1) const
    {
        const auto diff = [](uint8_t x, uint8_t y) {
            const int d = static_cast<int>(x) - static_cast<int>(y);
            return d < 0 ? -d : d;
        };
        return diff(b, other.b) <= tolerance && diff(g, other.g) <= tolerance &&
               diff(r, other.r) <= tolerance && diff(a, other.a) <= tolerance;
    }
};

inline Bgra8 FromFloat4(float r, float g, float b, float a)
{
    const auto q = [](float v) {
        if (v < 0.0f) { v = 0.0f; }
        if (v > 1.0f) { v = 1.0f; }
        return static_cast<uint8_t>(v * 255.0f + 0.5f);
    };
    Bgra8 out;
    out.r = q(r);
    out.g = q(g);
    out.b = q(b);
    out.a = q(a);
    return out;
}

// 【本地 Step，而不是复用 probe_common.hpp 的】
// 那个在 Daedalus::Probe 命名空间里、签名是三参数。这里沿用本目录其他探针
// （triangle/cube/scene）的做法：各自定义两参数的局部版本。
// 看起来有点重复，但好处是每个探针的输出前缀自带文件名，
// 同时跑多个探针时能分清哪一行是谁打的。
bool Step(bool ok, const char* what)
{
    // stderr 无缓冲：崩溃时不会丢进度（见 docs/known-issue-dxgi-teardown.md）
    std::fprintf(stderr, "[render-pass-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

} // namespace

int RunRenderPassProbe()
{
    std::fprintf(stderr, "\n=== render pass semantics probe ===\n");

    DeviceDesc desc;
    desc.api               = BackendApi::D3D12;
    desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    desc.frames_in_flight  = 2;
    desc.debug_name        = "DaedalusRenderPassProbe";

    Device* device = Device::Create(desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[render-pass-probe] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width      = 128;
    window_info.height     = 128;
    window_info.title      = "Daedalus render pass probe";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width         = 128;
    swap_desc.height        = 128;
    swap_desc.vsync         = false;

    const SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!Step(swap_chain.IsValid(), "CreateSwapChain"))
    {
        Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    bool ok = true;

    // ── 离屏渲染目标 ──────────────────────────────────────────────
    //
    // 【initial_state 直接给 RenderTarget】
    // 这样第一次使用不需要 Transition。SetRenderTargets 会校验状态并报错，
    // 所以这里的状态必须是真的 —— 这正是缺陷 6 补齐后得到的那层保护：
    // 以前写错了要等画面花掉才发现，现在第一次 SetRenderTargets 就报。
    TextureDesc tex_desc;
    tex_desc.width         = 128;
    tex_desc.height        = 128;
    tex_desc.depth         = 1;
    tex_desc.mip_levels    = 1;
    tex_desc.array_size    = 1;
    tex_desc.format        = TextureFormat::B8G8R8A8_UNORM;
    // 【is_render_target 而不是 usage 位标志】
    // 纹理的用途在 TextureDesc 里是三个 bool，不是位掩码 ——
    // 与 BufferUsage 的风格不同。这是有意的：缓冲的用途可以叠加
    // （同一块内存既做顶点又做索引并不罕见），而纹理的用途在创建时
    // 就决定了驱动侧的布局与描述符类型，叠加没有意义。
    tex_desc.is_render_target = true;
    tex_desc.initial_state = ResourceState::RenderTarget;
    tex_desc.debug_name    = "RenderPassProbeTarget";

    const TextureHandle target = device->CreateTexture(tex_desc);
    ok = Step(target.IsValid(), "CreateTexture(offscreen render target)");

    // ── 回读缓冲（大小由后端决定）─────────────────────────────────
    TextureCopy region;
    region.texture     = target;
    region.mip_level   = 0;
    region.array_slice = 0;
    region.x           = 0;
    region.y           = 0;
    region.z           = 0;
    region.width       = 128;
    region.height      = 128;
    region.depth       = 1;
    region.dst_offset  = 0;

    const TextureCopyRequirements req = device->QueryTextureCopyRequirements(region);
    ok = Step(req.row_pitch >= 128u * 4u && req.total_bytes > 0,
              "QueryTextureCopyRequirements for the offscreen target");

    BufferDesc rb_desc;
    rb_desc.usage      = BufferUsage::CpuWritable | BufferUsage::CopyDst;
    rb_desc.size       = req.total_bytes;
    rb_desc.debug_name = "RenderPassProbeReadback";
    const BufferHandle readback = device->CreateBuffer(rb_desc);
    ok = Step(readback.IsValid(), "CreateBuffer(readback)");

    region.dst_buffer = readback;

    // 颜色 A —— pass 的清屏值。选一个"三通道都不同"的颜色，
    // 这样把 R/B 弄反（B8G8R8A8 与 R8G8B8A8 的经典错位）也会被检出。
    const float color_a[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    const Bgra8 expect_a = FromFloat4(color_a[0], color_a[1], color_a[2], color_a[3]);

    // ── pass：LoadOp::Clear 清成全屏 A，不画任何东西 ───────────────
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        CommandList::RenderTargets targets;
        targets.color[0]    = target;
        targets.color_count = 1;
        targets.SetColorClear(0, color_a[0], color_a[1], color_a[2], color_a[3]);
        // 显式写出来：本次 pass 结束后内容要保留，因为下面要读回。
        targets.color_store[0] = StoreOp::Store;
        cmd->SetRenderTargets(targets);
        cmd->EndRenderPass();

        cmd->Transition(target, ResourceState::RenderTarget, ResourceState::CopySrc);
        cmd->CopyTextureToBuffer(region);
        cmd->Transition(target, ResourceState::CopySrc, ResourceState::RenderTarget);

        cmd->End();
        device->EndFrame();
    }

    device->WaitIdle();

    {
        // 【MappedBuffer 是 Device 的嵌套类型，必须写全限定名】
        // 它和 TextureCopy 不同 —— 后者是命名空间级类型，
        // 靠 using namespace Daedalus::RHI 就能直接用。
        const Device::MappedBuffer mapped = device->MapBuffer(readback);
        ok = Step(mapped.is_valid && mapped.row_pitch > 0,
                  "MapBuffer returned a valid pointer and a real row pitch");

        if (mapped.is_valid && mapped.row_pitch > 0)
        {
            const uint8_t* base = static_cast<const uint8_t*>(mapped.data);

            // 取 3x3 个分散的点而不是一个：单点可能是巧合
            // （比如整张图恰好被清成了同一个颜色，而那个颜色又碰巧对）。
            const uint32_t coords[3] = { 4, 63, 123 };

            uint32_t sampled   = 0;
            uint32_t matched   = 0;
            Bgra8    first_bad { };
            bool     have_bad  = false;

            for (uint32_t yi = 0; yi < 3; ++yi)
            {
                for (uint32_t xi = 0; xi < 3; ++xi)
                {
                    const uint8_t* pixel = base +
                        static_cast<size_t>(coords[yi]) * mapped.row_pitch +
                        static_cast<size_t>(coords[xi]) * 4u;
                    Bgra8 got;
                    std::memcpy(&got, pixel, 4);
                    ++sampled;
                    if (got.Near(expect_a))
                    {
                        ++matched;
                    }
                    else if (!have_bad)
                    {
                        first_bad = got;
                        have_bad  = true;
                    }
                }
            }

            std::fprintf(stderr,
                         "[render-pass-probe] clear color A = (r=%u g=%u b=%u a=%u); "
                         "readback %u/%u samples match\n",
                         expect_a.r, expect_a.g, expect_a.b, expect_a.a, matched, sampled);
            if (have_bad)
            {
                std::fprintf(stderr,
                             "[render-pass-probe] first mismatching sample: "
                             "(r=%u g=%u b=%u a=%u)\n",
                             first_bad.r, first_bad.g, first_bad.b, first_bad.a);
            }

            // ── 本探针的核心断言 ──────────────────────────────────
            // 全部采样点都必须等于描述里给的 clear_value。
            // 后端若没把 LoadOp::Clear 真的实现出来（只是加了个字段），
            // 读回的就是纹理创建时的内容，这里会失败。
            ok = Step(matched == sampled,
                      "LoadOp::Clear actually wrote clear_value to every sample "
                      "(a backend that only stores the field would fail this)");
        }

        device->UnmapBuffer(readback);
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
        targets.color[0]      = target;
        targets.color_count   = 1;
        targets.color_load[0] = LoadOp::Load;
        cmd->SetRenderTargets(targets);

        std::fprintf(stderr,
                     "[render-pass-probe] the next three messages MUST be rejections "
                     "(expected, NOT a failure):\n");
        const float rgba[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        cmd->ClearRenderTarget(target, rgba);          // 拒绝：pass 内独立清屏
        cmd->ClearDepth(target, 1.0f, 0);              // 拒绝：同上（非深度图，先报 pass 内）
        cmd->CopyTextureToBuffer(region);              // 拒绝：pass 内拷贝

        cmd->EndRenderPass();
        cmd->End();
        device->EndFrame();
    }

    // ── Transition 的 before 写错必须被拒绝 ───────────────────────
    //
    // 【这是缺陷 6 修复后新获得的能力】
    // 在此之前，before 不符只打印一行警告然后**照样发屏障** ——
    // 那等于把 StateBefore 发成一个错误的值，是未定义行为。
    // 现在它拒绝：不发屏障，并说明实际状态是什么。
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        std::fprintf(stderr,
                     "[render-pass-probe] the next message MUST be a rejection "
                     "(expected, NOT a failure):\n");
        // target 在上一个 pass 之后是 RenderTarget，
        // 这里故意声称它是 CopyDst —— 必须被拒绝。
        cmd->Transition(target, ResourceState::CopyDst, ResourceState::ShaderResource);

        cmd->End();
        device->EndFrame();
    }

    // ── 查询回来的状态必须与后端内部记账一致 ─────────────────────
    {
        const Device::TextureInfo info = device->GetTextureInfo(target);
        ok = Step(info.is_valid, "GetTextureInfo(target)");
        ok = Step(info.current_state == ResourceState::RenderTarget,
                  "GetTextureInfo::current_state reflects the real tracked state");
        std::fprintf(stderr, "[render-pass-probe] target current_state = %s (size %ux%u)\n",
                     ToString(info.current_state), info.width, info.height);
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

    const Device::MemoryStats before = device->GetMemoryStats();
    std::fprintf(stderr,
                 "[render-pass-probe] before destroy: live_buffers=%llu live_textures=%llu "
                 "pending_retire=%llu\n",
                 static_cast<unsigned long long>(before.live_buffer_count),
                 static_cast<unsigned long long>(before.live_texture_count),
                 static_cast<unsigned long long>(before.pending_retire_count));

    ok = Step(before.live_buffer_count > 0 && before.live_texture_count > 0,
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
    ok = Step(!after_destroy.is_valid,
              "a destroyed handle stops resolving IMMEDIATELY (before the GPU-side release)");

    // ② 存活计数必须下降
    const Device::MemoryStats mid = device->GetMemoryStats();
    ok = Step(mid.live_buffer_count == before.live_buffer_count - 1 &&
              mid.live_texture_count == before.live_texture_count - 1,
              "live_*_count decreases by exactly one per Destroy");
    ok = Step(mid.pending_retire_count >= 2,
              "destroyed GPU resources are queued for deferred release, not freed now");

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
        ok = Step(bb_info.is_valid && bb_info.width == 128 && bb_info.height == 128,
                  "the swap chain's back buffers survive destroying unrelated textures "
                  "(they are owned by the chain, not by the pool's caller)");
    }

    // ③ 跑够 frames_in_flight 帧，让退役队列真正收割
    for (uint32_t i = 0; i < 3; ++i)
    {
        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();
        cmd->End();
        device->EndFrame();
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
    ok = Step(after.live_buffer_count == 0 && after.live_texture_count == 3,
              "exactly the swap chain's 3 back buffers remain (our 2 resources are released)");
    ok = Step(after.pending_retire_count == 0,
              "the retire queue drains once the frame-slot fences pass");

    Device::Destroy(device);
    window->ShutdownSystem();

    std::fprintf(stderr, "\n=== render pass probe %s ===\n", ok ? "DONE" : "FAILED");
    return ok ? 0 : 1;
}

} // namespace Daedalus::Render
