//
// affinity_probe.cpp —— 线程归属契约的验收（T1）
//
// 【为什么它必须跑在两个后端上，而不是只在 D3D12 的 selftest 里做】
//
// 归属检查收在两个后端各自的录制守卫 `RequireRecording` 里。而这一层
// 的核心价值恰恰是「同一段上层代码，两个后端给出同一个反应」——
// 只验一边的话，另一边可以**静默地永不检查**：
//
//     如果某条后端忘了记下所有者，`kInvalidThreadId` 会让每次调用都放行，
//     而**所有现有探针仍然全绿**。
//
// 那正是本项目反复吃亏的"检查在，但不会失败"。所以这里对两个后端
// 跑同一段代码，只换 `BackendApi` 一个参数。
//
// ─────────────────────────────────────────────────────────────────────
// 【它数的是"拒绝了几次"，不是"崩没崩"】
//
// 16 个会产生命令的操作各从另一条线程调一次，断言拒绝计数**恰好等于 16**。
// 少一个就说明那个操作没走统一守卫 —— 而"新加的第 17 个操作忘了它"
// 正是这种覆盖最容易被破坏的方式。
//
// 这与 `engine/cmake/README.md` 里"录制状态守卫覆盖度"是同一个手法，
// 而那一行至今标着"探针版本尚未写"。本文件把那个缺口补上了。
//
// 【它同时证伪了一个很容易犯的设计错误】
// 断言写成"必须在渲染线程上"看起来对，但 Immediate 模式下**根本不存在
// 渲染线程**，那样写会让每次调用都误报。而"必须在设备的所有者线程上"
// 天然可证伪：主线程创建了设备，于是主线程合法；换一条线程立刻非法。
// 本探针验的就是这条分界线。
//
#include "runtime/core/thread/thread.hpp"
#include "runtime/core/thread/thread_affinity.hpp"
#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/rhi/device.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace Daedalus::Render
{

namespace
{

bool Step(const char* what, bool ok)
{
    std::fprintf(stderr, "[affinity-probe] %-56s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// 与两个后端 `RequireRecording` 的调用点一一对应。少一个就会被数出来。
constexpr uint32_t kRecordingOpCount = 16;

// 【D09】销毁类入口的条数。它们是 `RenderOwnerOrStopped` 那一档，
// 与上面 16 个录制操作是**两类不同的判据**，所以分开数。
//
// 5 个 = WaitIdle / MapBuffer / UnmapBuffer / Destroy / DestroySwapChain。
// `Destroy` 有 8 个重载但归属检查在每个重载的第一条语句上，
// 所以这里挑一个（fence）就代表这一类 —— 数的是**入口种类**，不是重载数。
constexpr uint32_t kDestroyClassOpCount = 5;

// 从**另一条线程**把 16 个录制操作各发一次。
//
// 【为什么参数一律用默认句柄是安全的】
// 归属检查排在每个函数的**第一条语句**（16 处已逐个核对过），
// 所以这里根本走不到"句柄无效"那些分支。
void SweepRecordingOps(Daedalus::RHI::CommandList& cmd)
{
    using Daedalus::RHI::BufferHandle;
    using Daedalus::RHI::ResourceState;
    using Daedalus::RHI::TextureHandle;

    const TextureHandle tex{};
    const BufferHandle buf{};

    cmd.Transition(tex, ResourceState::Common, ResourceState::RenderTarget);
    cmd.Transition(buf, ResourceState::Common, ResourceState::VertexBuffer);
    cmd.SetPipelineLayout({});
    cmd.SetPipeline({});
    cmd.SetBindGroup(0, {});
    int push_constant = 0;
    cmd.SetPushConstants(&push_constant, sizeof(push_constant));
    cmd.SetVertexBuffer(0, buf);
    cmd.SetIndexBuffer(buf);
    cmd.Draw(3);
    cmd.DrawIndexed(3);
    Daedalus::RHI::CommandList::RenderTargets targets;
    cmd.SetRenderTargets(targets);
    const float rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    cmd.ClearRenderTarget(tex, rgba);
    cmd.ClearDepth(tex);
    cmd.CopyBuffer({}, {}, {});
    cmd.CopyTextureToBuffer({});
    cmd.BeginEvent("sweep");
}

}  // namespace

int RunAffinityProbe(Daedalus::RHI::BackendApi api)
{
    std::fprintf(stderr, "\n=== thread affinity probe (%s) ===\n", Daedalus::RHI::ToString(api));

#if !defined(_DEBUG)
    // 【Release 下这条检查不存在，所以这个探针也不该假装跑过】
    // 归属检查是 Debug-only（见 core/thread/thread_affinity.hpp 的文件头）。
    // 把它印出来，让"少了什么"可见 —— 而验收脚本会**拒绝**这一行：
    // 见到它就说明验收工具被指向了一个 Release 探针。
    std::fprintf(stderr, "[affinity-probe] SKIPPED -- thread-affinity checks are Debug-only\n");
    return 0;
#else
    Daedalus::RHI::DeviceDesc desc;
    desc.api = api;
    desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    desc.frames_in_flight = 2;
    desc.debug_name = "DaedalusAffinityProbe";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[affinity-probe] FAILED: could not create the device\n");
        return 1;
    }

    bool ok = true;

    // ① 帧与命令列表都取在**主线程**上 —— 设备就是它创建的。
    device->BeginFrame();
    Daedalus::RHI::CommandList* cmd = device->GetCommandList();
    if (cmd == nullptr)
    {
        std::fprintf(stderr, "[affinity-probe] FAILED: GetCommandList returned null\n");
        Daedalus::RHI::Device::Destroy(device);
        return 1;
    }
    cmd->Begin();

    // ② 换一条线程，把 16 个操作各发一次。
    //
    // 【为什么在计数前重置】上一次运行的残留会让"恰好 16"变成一句空话。
    Daedalus::ResetThreadAffinityRefusalCount();

    Daedalus::Thread intruder;
    const bool started = intruder.Start("affinity-probe-intruder",
                                        [cmd]
                                        {
                                            SweepRecordingOps(*cmd);
                                        });
    if (!started)
    {
        // 【为什么不忽略返回值】启动失败与"线程起来了但立刻结束"看起来一样，
        // 而后者会让这个探针**静默地什么都没验证** —— 那正是它要防的事。
        std::fprintf(stderr, "[affinity-probe] FAILED: could not start the intruder thread\n");
        Daedalus::RHI::Device::Destroy(device);
        return 1;
    }
    intruder.Join();

    const uint32_t refusals = Daedalus::GetThreadAffinityRefusalCount();

    // 【断言写成"恰好等于"，不是"大于 0"】
    // "大于 0"只能证明**某个**操作受保护。"恰好 16"才能证明**每一个**都受保护，
    // 而覆盖度正是最容易被下一次改动破坏的东西。
    char summary[128] = {};
    std::snprintf(
        summary, sizeof(summary), "%u of %u recording op(s) refused", refusals, kRecordingOpCount);
    ok &= Step(summary, refusals == kRecordingOpCount);

    // ③ 主线程自己的调用**必须放行**。
    //
    // 【这一条与上一条是同一枚硬币的两面】
    // 只数拒绝的话，"把归属检查写成永远拒绝"也能通过。
    // 所以还要证明合法的那条线程不被误伤 —— 尤其是 Immediate 模式下
    // 根本不存在"渲染线程"，写死它会让这里全部误报。
    Daedalus::ResetThreadAffinityRefusalCount();
    cmd->Draw(0);
    ok &= Step("the owning thread is NOT refused", Daedalus::GetThreadAffinityRefusalCount() == 0);

    cmd->End();
    device->EndFrame();

    // ── ④ 【D09】销毁类入口：**未停时**必须拒绝 ──────────────────
    //
    // 上面 ①–③ 验的是"录制操作"，而 D09 给另一类入口加了守卫：
    //     Destroy* / DestroySwapChain / MapBuffer / UnmapBuffer / WaitIdle
    // 它们的判据是 `RenderOwnerOrStopped` —— 两选一。所以要**两侧都踩**：
    //
    //   ④ 未停 + 非所有者线程 → 必须拒绝
    //   ⑤ 已停 + 非所有者线程 → 必须放行
    //
    // 【为什么 ⑤ 是关键，而不是"顺带验一下"】少了它，这些守卫完全可能是
    // **恒拒绝**的（那样 ④ 照样通过，而设备在关停路径上会直接坏掉）。
    // 一条只验"拒绝"的检查与一条恒真的检查是同一类问题。
    //
    // 【为什么这两步只需要 5 次调用】`Destroy` 有 8 个重载，但归属检查
    // 在**每个重载的第一条语句**上（逐个核对过），所以随便挑一个重载就
    // 能代表这一类。这里挑 `Destroy(FenceHandle)`：它**没有 GPU 资源**
    // （用户级 fence 还没实现，见那里的说明），所以在任何线程上调用都
    // 不会碰到设备内存 —— 于是这两步验的是**守卫本身**，而不是"销毁是否
    // 安全"。这很重要：否则 ⑤ 就会变成一次真的越界销毁。
    {
        Daedalus::ResetThreadAffinityRefusalCount();

        Daedalus::Thread destroy_intruder;
        const bool d_started = destroy_intruder.Start("affinity-probe-destroy-intruder",
                                                      [device]
                                                      {
                                                          // 5 个入口，各一次。
                                                          device->WaitIdle();
                                                          device->MapBuffer(
                                                              Daedalus::RHI::BufferHandle{});
                                                          device->UnmapBuffer(
                                                              Daedalus::RHI::BufferHandle{});
                                                          device->Destroy(
                                                              Daedalus::RHI::FenceHandle{});
                                                          device->DestroySwapChain(
                                                              Daedalus::RHI::SwapChainHandle{});
                                                      });
        if (!d_started)
        {
            std::fprintf(stderr,
                         "[affinity-probe] FAILED: could not start the destroy-intruder thread\n");
            Daedalus::RHI::Device::Destroy(device);
            return 1;
        }
        destroy_intruder.Join();

        const uint32_t d_refusals = Daedalus::GetThreadAffinityRefusalCount();
        char d_summary[128] = {};
        std::snprintf(d_summary,
                      sizeof(d_summary),
                      "%u of %u destroy-class op(s) refused while running",
                      d_refusals,
                      kDestroyClassOpCount);
        ok &= Step(d_summary, d_refusals == kDestroyClassOpCount);
    }

    // ── ⑤ 已停之后，同一批入口必须**放行** ───────────────────────
    {
        device->SetRenderStopped(true);
        Daedalus::ResetThreadAffinityRefusalCount();

        Daedalus::Thread stopped_intruder;
        const bool s_started = stopped_intruder.Start("affinity-probe-stopped-intruder",
                                                      [device]
                                                      {
                                                          device->WaitIdle();
                                                          device->MapBuffer(
                                                              Daedalus::RHI::BufferHandle{});
                                                          device->UnmapBuffer(
                                                              Daedalus::RHI::BufferHandle{});
                                                          device->Destroy(
                                                              Daedalus::RHI::FenceHandle{});
                                                          device->DestroySwapChain(
                                                              Daedalus::RHI::SwapChainHandle{});
                                                      });
        if (!s_started)
        {
            std::fprintf(stderr,
                         "[affinity-probe] FAILED: could not start the stopped-intruder thread\n");
            Daedalus::RHI::Device::Destroy(device);
            return 1;
        }
        stopped_intruder.Join();

        // 【断言"恰好 0"而不是"不崩"】恒拒绝的实现会让 ④ 通过而这里翻红 ——
        // 这正是"两侧都踩"的意义。
        const uint32_t s_refusals = Daedalus::GetThreadAffinityRefusalCount();
        char s_summary[128] = {};
        std::snprintf(s_summary,
                      sizeof(s_summary),
                      "%u of %u destroy-class op(s) refused after SetRenderStopped(true) "
                      "-- must be 0 (the guard allows a non-owner AFTER the render stops)",
                      s_refusals,
                      kDestroyClassOpCount);
        ok &= Step(s_summary, s_refusals == 0);

        // 收回来，免得影响后面的销毁路径（那条路径也需要"已停"为真，
        // 但它自己会置位 —— 这里只是不留一个假的中间状态）。
        device->SetRenderStopped(false);
    }

    Daedalus::RHI::Device::Destroy(device);

    std::fprintf(stderr, "[affinity-probe] %s\n", ok ? "OK" : "FAILED");
    return ok ? 0 : 1;
#endif
}

}  // namespace Daedalus::Render
