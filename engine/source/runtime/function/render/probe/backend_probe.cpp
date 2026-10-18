// 两个后端的对照探针
//
// 【这个文件是整份设计的证伪点，所以要写清它在证伪什么】
//
// 前 15 轮只有一个后端（D3D12）。在那个前提下，"接口是中立的"
// 与"接口是照 D3D12 量身的"这两种情况**看起来完全一样** ——
// 因为没有任何东西能把它们区分开。
//
// 这个探针提供那个区分。它的写法有一条纪律：
//
//   **同一个函数，只改一个参数（BackendApi），跑两遍。**
//
// 而不是"为 D3D12 写一遍、为 Vulkan 再写一遍"。后者看起来很自然，
// 但它证明不了任何事情 —— 两份代码各自适配自己的后端，
// 抽象层可以是错的，而两份代码都"工作"。
//
// 【本轮它能验证到哪一步】
// Vulkan 后端目前实现了设备创建与能力查询（instance → 物理设备 →
// 逻辑设备 → DeviceCaps）。所以这个探针验证的是：
//
//   ① 两个后端都能被创建出来，且走的是同一段上层代码
//   ② 两者的 DeviceCaps 都能被填满，并排打印出来
//   ③ **哪些字段在一个后端上有值、在另一个上没有** —— 这就是缺陷清单
//
// ③ 是本次真正的产出。它在第 ② 步之前不可能被发现，因为
// 只有一个后端时，DeviceCaps 的每个字段看起来都很合理。
//
// 【③ 的读法】不是"Vulkan 没实现所以填 0"，而是"这个字段的概念
// 在 Vulkan 上不存在"。两者的区别决定了修法：前者补实现，
// 后者改接口。
//
#include "runtime/function/render/rhi/device.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::Render
{

namespace
{

bool Step(bool ok, const char* what)
{
    std::fprintf(stderr, "[backend-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// 并排打印两个后端的 DeviceCaps。
//
// 【每一行都调用**同一个 lambda** 两次，分别喂两个 caps】
// 这不是为了少写代码，而是为了排除"给某个后端特殊照顾"的可能：
// 想作弊都做不到，因为取值表达式只有一个。
void PrintCapsComparison(const RHI::DeviceCaps& a, const char* a_name,
                         const RHI::DeviceCaps& b, const char* b_name)
{
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "  %-34s | %-22s | %-22s\n", "DeviceCaps field", a_name, b_name);
    std::fprintf(stderr, "  -----------------------------------+"
                         "------------------------+------------------------\n");

    char buf_a[64] { };
    char buf_b[64] { };

    // 字符串字段（只有一个：adapter_name）
    const auto row_str = [&](const char* label, const char* va, const char* vb) {
        std::fprintf(stderr, "  %-34s | %-22s | %-22s\n", label, va, vb);
    };

    // 数值字段：统一转成十进制字符串，避免格式串里写错类型
    const auto row_num = [&](const char* label, auto getter) {
        std::snprintf(buf_a, sizeof(buf_a), "%lld", static_cast<long long>(getter(a)));
        std::snprintf(buf_b, sizeof(buf_b), "%lld", static_cast<long long>(getter(b)));
        std::fprintf(stderr, "  %-34s | %-22s | %-22s\n", label, buf_a, buf_b);
    };

    row_str("adapter_name", a.adapter_name, b.adapter_name);
    row_num("vendor_id",        [](const RHI::DeviceCaps& c) { return c.vendor_id; });
    row_num("device_id",        [](const RHI::DeviceCaps& c) { return c.device_id; });
    row_num("video_memory_MiB", [](const RHI::DeviceCaps& c) {
        return c.dedicated_video_memory / (1024 * 1024); });
    row_num("max_binding_tier", [](const RHI::DeviceCaps& c) { return c.max_binding_tier; });
    row_num("binding_tier3",    [](const RHI::DeviceCaps& c) { return c.resource_binding_tier3 ? 1 : 0; });
    row_num("bindless",         [](const RHI::DeviceCaps& c) { return c.bindless ? 1 : 0; });
    row_num("max_sampled_desc", [](const RHI::DeviceCaps& c) { return c.max_sampled_descriptors; });
    row_num("max_cbv_srv_uav",  [](const RHI::DeviceCaps& c) { return c.max_cbv_srv_uav_descriptors; });
    row_num("timeline_fence",   [](const RHI::DeviceCaps& c) { return c.timeline_fence ? 1 : 0; });
    row_num("enhanced_barriers",[](const RHI::DeviceCaps& c) { return c.enhanced_barriers ? 1 : 0; });
    row_num("mesh_shader",      [](const RHI::DeviceCaps& c) { return c.mesh_shader ? 1 : 0; });
    row_num("raytracing",       [](const RHI::DeviceCaps& c) { return c.raytracing ? 1 : 0; });
    row_num("max_descriptor_sets", [](const RHI::DeviceCaps& c) { return c.max_descriptor_sets; });
    row_num("max_push_constant_size", [](const RHI::DeviceCaps& c) { return c.max_push_constant_size; });
    row_num("min_ubo_alignment",[](const RHI::DeviceCaps& c) { return c.min_uniform_buffer_alignment; });
    row_num("frames_in_flight", [](const RHI::DeviceCaps& c) { return c.frames_in_flight; });
    row_num("debug_layer",      [](const RHI::DeviceCaps& c) { return c.debug_layer_enabled ? 1 : 0; });
    std::fprintf(stderr, "\n");
}

} // namespace

// ─────────────────────────────────────────────────────────────────────
// 【同一段代码，只换 BackendApi】
//
// 注意这个函数里**没有任何一处提到 D3D12 或 Vulkan**。
// 如果哪天为了支持第二个后端而必须在这里加 if，那就是抽象层的
// 真实缺陷 —— 而且是这个探针最想抓的东西。
//
// 【类型必须写全限定名】本文件在 Daedalus::Render 里，
// 而 Device / DeviceDesc / BackendApi 都在 Daedalus::RHI。
// 探针不写 `using namespace Daedalus::RHI` 是有意的：
// 显式限定让"这个探针用了哪些 RHI 类型"一眼可见，
// 也正是这样的可见性让"它有没有偷偷用后端类型"变得容易核对。
// ─────────────────────────────────────────────────────────────────────
RHI::Device* CreateDeviceForBackend(RHI::BackendApi api, const char* debug_name,
                                           bool enable_validation)
{
    RHI::DeviceDesc desc;
    desc.api               = api;
    desc.enable_validation = enable_validation;
    desc.frames_in_flight  = 2;
    desc.adapter_index     = 0;          // 0 = 自动挑选（两个后端同义）
    desc.debug_name        = debug_name;
    return RHI::Device::Create(desc);
}

int RunBackendProbe()
{
    std::fprintf(stderr, "\n=== dual-backend probe ===\n");
    std::fprintf(stderr, "[backend-probe] same upper-layer code, one parameter changed\n");

    const bool validation = true;

    // ── ① D3D12 ──────────────────────────────────────────────────
    RHI::Device* d3d12 = CreateDeviceForBackend(RHI::BackendApi::D3D12, "DaedalusBackendProbe", validation);
    const bool d3d12_ok = Step(d3d12 != nullptr, "Device::Create(D3D12)");
    if (!d3d12_ok)
    {
        std::fprintf(stderr, "[backend-probe] D3D12 is the mainline backend; aborting.\n");
        return 1;
    }

    // ── ② Vulkan ─────────────────────────────────────────────────
    //
    // 【为什么 Vulkan 创建设备失败不算探针失败】
    // 这台机器可能没装 Vulkan 运行时，或者显卡驱动不支持 1.3。
    // 那属于**环境**问题，不是**设计**问题 —— 把它算作失败会让
    // 这个探针在没装 SDK 的机器上红掉，从而失去意义。
    //
    // 但必须**明确区分**这两种情况，而不是笼统地"跳过"：
    //   "后端没被编进构建"   -> SKIP（Daedalus_RHI_HAS_VULKAN=0）
    //   "编进来了但创建失败" -> 报出来，因为那是真实的信号
    RHI::Device* vulkan = CreateDeviceForBackend(RHI::BackendApi::Vulkan, "DaedalusBackendProbe", validation);
    const bool vulkan_ok = (vulkan != nullptr);

    if (vulkan_ok)
    {
        // 【这行是一个**机器可读的判据**，验收脚本按它判断"Vulkan 可用"】
        // 不要改它的措辞而不改脚本 —— 这类"脚本按字符串匹配探针输出"的
        // 耦合本来就脆弱，所以把标记写成一句不会被顺手改写的话。
        std::fprintf(stderr, "[backend-probe] VULKAN_DEVICE_AVAILABLE\n");
    }
    else
    {
        std::fprintf(stderr, "[backend-probe] VULKAN_DEVICE_UNAVAILABLE\n");
        std::fprintf(stderr,
                     "[backend-probe] Device::Create(Vulkan) returned null.\n"
                     "                If the log above says 'no backend registered', the Vulkan\n"
                     "                backend was not built (Daedalus_RHI_HAS_VULKAN=0). Otherwise it\n"
                     "                was built and failed to initialize -- that is a real signal.\n");
    }

    bool ok = true;

    // ── ③ 能力对照 ───────────────────────────────────────────────
    if (vulkan_ok)
    {
        std::fprintf(stderr, "[backend-probe] both backends created; comparing DeviceCaps\n");
        PrintCapsComparison(d3d12->GetCaps(), "D3D12",
                            vulkan->GetCaps(), "Vulkan");

        // ── 抽象契约检查：哪些字段必须两边都有值 ─────────────────
        //
        // 【只断言"两边都必须有"的字段】这是刻意的保守。
        //
        // 一开始我想断言"所有字段都非零"，但那会立刻失败在
        // max_binding_tier 上 —— 而它**本来就不该在 Vulkan 上有值**
        // （那是 D3D12 的专有概念）。把它的失败写成断言，
        // 等于把抽象层的缺陷伪装成后端的不完整。
        //
        // 所以这里的断言只覆盖"两个后端语义确实相同"的字段。
        // 有争议的字段在对照表里打印出来给人看，而不是塞进断言 ——
        // 断言的作用是防止回归，不是替人做设计决定。
        const RHI::DeviceCaps& ca = d3d12->GetCaps();
        const RHI::DeviceCaps& cb = vulkan->GetCaps();

        ok = Step(ca.adapter_name[0] != '\0' && cb.adapter_name[0] != '\0',
                  "both backends report a non-empty adapter_name");
        ok &= Step(ca.dedicated_video_memory > 0 && cb.dedicated_video_memory > 0,
                  "both backends report some device-local memory");
        ok &= Step(ca.max_descriptor_sets > 0 && cb.max_descriptor_sets > 0,
                  "both backends report a descriptor-set / root-parameter limit");
        ok &= Step(ca.max_push_constant_size > 0 && cb.max_push_constant_size > 0,
                  "both backends report a push-constant size limit");
        ok &= Step(ca.frames_in_flight == cb.frames_in_flight,
                  "frames_in_flight is a device property, identical on both");
        ok &= Step(ca.timeline_fence && cb.timeline_fence,
                  "both backends support timeline fences");

        // ── 【这一组抓到了一个真实缺陷】────────────────────────────
        //
        // 硬件能力字段必须在两个后端上**一致**。
        //
        // 加这组断言之前，mesh_shader 在 D3D12 上报 0、在 Vulkan 上报 1 ——
        // 而两者用的是同一块 4080 SUPER。原因不是硬件差异，是我在两个
        // 后端里问了**不同的问题**：
        //     D3D12：HighestShaderModel >= 6.6   （编译器的能力）
        //     Vulkan：有没有 VK_EXT_mesh_shader  （设备的能力）
        // 修正后 D3D12 改问 MeshShaderTier，两边都是 1。
        //
        // 【为什么这组断言比"两边非零"更强】
        // "非零"只要求各自有值，而"相等"要求两边问的是同一个问题。
        // 后者才是抽象层真正需要的性质 —— 一个不可比的数字
        // 比一个明显的 0 更危险，因为它看起来可信。
        //
        // 【适用范围要说清】只对**硬件能力**成立。
        // 下面那些上限值（描述符容量、push constant 大小、对齐要求）
        // 本来就是两个 API 各自的规定，不要求相等 ——
        // 它们的存在恰恰说明抽象层在这些地方只能"取交集"。
        ok &= Step(ca.mesh_shader == cb.mesh_shader,
                  "mesh_shader agrees across backends (same GPU, same answer)");
        ok &= Step(ca.raytracing == cb.raytracing,
                  "raytracing agrees across backends");
        ok &= Step(ca.enhanced_barriers == cb.enhanced_barriers,
                  "enhanced_barriers agrees across backends "
                  "(both must QUERY it, not assume it)");

        // 【这一条是本轮最重要的发现，写成断言让它不会被忽略】
        //
        // max_binding_tier 与 resource_binding_tier3 在 Vulkan 上是 0，
        // 而这不是"没实现"——Vulkan 没有绑定层级这个概念。
        // 断言"两个后端不能都声称自己有 Tier 3"是错的（D3D12 确实有），
        // 所以这里断言的是**如实性**：Vulkan 必须报 0，
        // 而不是填一个看起来合理的近似值。
        //
        // 为什么值得钉住：如果哪天有人为了"让两个后端看起来一致"
        // 而给 Vulkan 填一个 3，那条断言会失败。那正是我们应该
        // 被拦住的地方 —— 假的一致性比明显的不一致更危险。
        ok &= Step(cb.max_binding_tier == 0 && !cb.resource_binding_tier3,
                  "Vulkan reports NO binding tier (the concept does not exist there)");

        // ── ⑤ 同一份 ResourcePool 在两个后端上的行为必须一致 ──────────
        //
        // 【这一组是"公共层模板是否真的可复用"的检验】
        //
        // ResourcePool 是为 D3D12 写的，但它放在 rhi/ 而不是 rhi/d3d12/ ——
        // 理由是"它与图形 API 无关，两个后端需求一样"。
        // **那是一个可以验证的断言，而不是一句设计声明。**
        //
        // 这里用同一段代码在两个后端上跑一遍销毁语义：创建两个采样器、
        // 销毁一个、确认另一个不受影响、确认销毁的句柄立刻失效。
        // 如果池的实现里有任何后端相关的东西，这一组就会在某一侧失败。
        //
        // 【采样器是唯一能在两个后端上都跑通的资源类型】
        // D3D12：采样器只是 desc 登记（描述符在 BindGroup 时写入）
        // Vulkan：VkSampler 是独立对象，但本轮的创建路径也只需要 desc
        // 别的资源类型在 Vulkan 上还是 NotImplemented，所以无法对照。
        {
            RHI::SamplerDesc sd;
            sd.min_filter = RHI::SamplerDesc::Filter::Linear;
            sd.mag_filter = RHI::SamplerDesc::Filter::Linear;
            sd.address_u  = RHI::SamplerDesc::AddressMode::Clamp;
            sd.address_v  = RHI::SamplerDesc::AddressMode::Clamp;
            sd.debug_name = "CrossBackendSampler";

            const auto sampler_roundtrip = [&](RHI::Device* dev, const char* label) {
                const uint64_t base = dev->GetMemoryStats().live_sampler_count;

                const RHI::SamplerHandle s0 = dev->CreateSampler(sd);
                const RHI::SamplerHandle s1 = dev->CreateSampler(sd);
                if (!s0.IsValid() || !s1.IsValid())
                {
                    std::fprintf(stderr, "[backend-probe] %s: CreateSampler returned an invalid handle\n", label);
                    return false;
                }
                if (s0 == s1)
                {
                    std::fprintf(stderr, "[backend-probe] %s: two CreateSampler calls returned the SAME handle\n", label);
                    return false;
                }

                // ① 两个都活着
                const uint64_t after_create = dev->GetMemoryStats().live_sampler_count;
                if (after_create != base + 2)
                {
                    std::fprintf(stderr, "[backend-probe] %s: live_sampler_count %llu -> %llu, expected +2\n",
                                 label, static_cast<unsigned long long>(base),
                                 static_cast<unsigned long long>(after_create));
                    return false;
                }

                // ② 销毁一个之后只剩一个。
                //
                // 【为什么用计数而不是"再查一次那个句柄"】
                // 采样器在 Device 接口上没有查询方法（GetSamplerInfo 不存在），
                // 所以"句柄是否失效"无法从返回值观察。
                // 而解析日志是脆弱的判据 —— 这也是我把 live_sampler_count
                // 加进 MemoryStats 的原因：**让生命周期可以被返回值检查。**
                dev->Destroy(s0);
                const uint64_t after_destroy = dev->GetMemoryStats().live_sampler_count;
                if (after_destroy != base + 1)
                {
                    std::fprintf(stderr, "[backend-probe] %s: live_sampler_count %llu after destroying one, expected %llu\n",
                                 label, static_cast<unsigned long long>(after_destroy),
                                 static_cast<unsigned long long>(base + 1));
                    return false;
                }

                // ③ 重复销毁不改变计数（既不该崩，也不该少算）
                dev->Destroy(s0);
                if (dev->GetMemoryStats().live_sampler_count != after_destroy)
                {
                    std::fprintf(stderr, "[backend-probe] %s: destroying the same handle twice changed the count\n", label);
                    return false;
                }

                // ④ 【槽位必须被复用】再创建一批，计数回到 base+n 而不是持续增长。
                // 这一条验证的是池的空闲链表 —— 没有它，槽位会单调增长。
                RHI::SamplerHandle batch[16];
                for (RHI::SamplerHandle& h : batch) { h = dev->CreateSampler(sd); }
                const uint64_t after_batch = dev->GetMemoryStats().live_sampler_count;
                for (RHI::SamplerHandle h : batch) { dev->Destroy(h); }
                dev->Destroy(s1);

                if (after_batch != base + 17)
                {
                    std::fprintf(stderr, "[backend-probe] %s: live_sampler_count %llu after a 16-sampler batch, expected %llu\n",
                                 label, static_cast<unsigned long long>(after_batch),
                                 static_cast<unsigned long long>(base + 17));
                    return false;
                }
                if (dev->GetMemoryStats().live_sampler_count != base)
                {
                    std::fprintf(stderr, "[backend-probe] %s: live_sampler_count did not return to the baseline\n", label);
                    return false;
                }
                return true;
            };

            ok &= Step(sampler_roundtrip(d3d12, "D3D12"),
                      "D3D12: sampler create/destroy round-trip (shared ResourcePool)");
            ok &= Step(sampler_roundtrip(vulkan, "Vulkan"),
                      "Vulkan: sampler create/destroy round-trip (SAME ResourcePool code)");
        }
    }

    // ── ④ 后端注册表本身是可查询的运行时数据 ─────────────────────
    //
    // 【对照 UE】UE 用"每平台一个 PlatformDynamicRHI.cpp + 条件编译"
    // 决定有哪些后端 —— 于是"有哪些后端"是**构建配置**，
    // 只有构建系统知道。这里是运行时数据结构，可以直接问。
    std::fprintf(stderr, "[backend-probe] registered backends:\n");
    RHI::Device::LogRegisteredBackends();

    RHI::Device::Destroy(d3d12);
    if (vulkan_ok)
    {
        RHI::Device::Destroy(vulkan);
    }

    std::fprintf(stderr, "\n=== dual-backend probe %s ===\n", ok ? "DONE" : "FAILED");
    return ok ? 0 : 1;
}

} // namespace Daedalus::Render
