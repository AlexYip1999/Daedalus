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
#include "runtime/render/rhi/device.hpp"
// 【为什么必须显式包含 command_list.hpp】
//
// device.hpp 里只有 `class CommandList;` —— 一个**前置声明**，它
// 故意不包含 command_list.hpp（那会形成循环包含，见 device.hpp 的说明）。
//
// 前置声明足够做两件事：声明 `CommandList*` 指针、调用返回它的函数。
// 但**不足以命名它的嵌套类型** —— 而 `CommandList::BufferCopy` 正是
// 嵌套类型。所以本文件要多这一行。
//
// 【这个错误的报错信息很不像它本身】
// MSVC 给的是：
//     error C3878: syntax error: unexpected token 'region' following 'expression'
// 它指着**变量名** `region`，而真正的原因是 `BufferCopy` 不是已知类型
// （不完整类型里查不到嵌套名）。于是人会去给变量改名，
// 而改名当然没用。
//
// 这与本仓库已经踩过的另一处是同一族：vulkan_device.hpp 里
// "成员声明在使用之后" 报的是 "missing type specifier - int assumed" ——
// **同样是"类型不完整"，同样报得不像**。
// 规律：C++ 在不认识一个名字时，倾向于把它当成表达式继续解析，
// 于是错误落在下一个 token 上。
#include "runtime/render/rhi/command_list.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::Render
{

namespace
{

// The exit code is derived from this counter, not from ok -- see the note above.
int g_step_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_step_failures;
    }
    std::fprintf(stderr, "[backend-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// 并排打印两个后端的 DeviceCaps。
//
// 【每一行都调用**同一个 lambda** 两次，分别喂两个 caps】
// 这不是为了少写代码，而是为了排除"给某个后端特殊照顾"的可能：
// 想作弊都做不到，因为取值表达式只有一个。
void PrintCapsComparison(const RHI::DeviceCaps& a,
                         const char* a_name,
                         const RHI::DeviceCaps& b,
                         const char* b_name)
{
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "  %-34s | %-22s | %-22s\n", "DeviceCaps field", a_name, b_name);
    std::fprintf(stderr,
                 "  -----------------------------------+"
                 "------------------------+------------------------\n");

    char buf_a[64]{};
    char buf_b[64]{};

    // 字符串字段（只有一个：adapter_name）
    const auto row_str = [&](const char* label, const char* va, const char* vb)
    {
        std::fprintf(stderr, "  %-34s | %-22s | %-22s\n", label, va, vb);
    };

    // 数值字段：统一转成十进制字符串，避免格式串里写错类型
    const auto row_num = [&](const char* label, auto getter)
    {
        std::snprintf(buf_a, sizeof(buf_a), "%lld", static_cast<long long>(getter(a)));
        std::snprintf(buf_b, sizeof(buf_b), "%lld", static_cast<long long>(getter(b)));
        std::fprintf(stderr, "  %-34s | %-22s | %-22s\n", label, buf_a, buf_b);
    };

    row_str("adapter_name", a.adapter_name, b.adapter_name);
    row_num("vendor_id",
            [](const RHI::DeviceCaps& c)
            {
                return c.vendor_id;
            });
    row_num("device_id",
            [](const RHI::DeviceCaps& c)
            {
                return c.device_id;
            });
    row_num("video_memory_MiB",
            [](const RHI::DeviceCaps& c)
            {
                return c.dedicated_video_memory / (1024 * 1024);
            });
    row_num("max_binding_tier",
            [](const RHI::DeviceCaps& c)
            {
                return c.max_binding_tier;
            });
    row_num("binding_tier3",
            [](const RHI::DeviceCaps& c)
            {
                return c.resource_binding_tier3 ? 1 : 0;
            });
    row_num("bindless",
            [](const RHI::DeviceCaps& c)
            {
                return c.bindless ? 1 : 0;
            });
    row_num("max_sampled_desc",
            [](const RHI::DeviceCaps& c)
            {
                return c.max_sampled_descriptors;
            });
    row_num("max_cbv_srv_uav",
            [](const RHI::DeviceCaps& c)
            {
                return c.max_cbv_srv_uav_descriptors;
            });
    row_num("enhanced_barriers",
            [](const RHI::DeviceCaps& c)
            {
                return c.enhanced_barriers ? 1 : 0;
            });
    row_num("mesh_shader",
            [](const RHI::DeviceCaps& c)
            {
                return c.mesh_shader ? 1 : 0;
            });
    row_num("raytracing",
            [](const RHI::DeviceCaps& c)
            {
                return c.raytracing ? 1 : 0;
            });
    row_num("max_descriptor_sets",
            [](const RHI::DeviceCaps& c)
            {
                return c.max_descriptor_sets;
            });
    row_num("max_push_constant_size",
            [](const RHI::DeviceCaps& c)
            {
                return c.max_push_constant_size;
            });
    row_num("min_ubo_alignment",
            [](const RHI::DeviceCaps& c)
            {
                return c.min_uniform_buffer_alignment;
            });
    row_num("frames_in_flight",
            [](const RHI::DeviceCaps& c)
            {
                return c.frames_in_flight;
            });
    row_num("debug_layer",
            [](const RHI::DeviceCaps& c)
            {
                return c.debug_layer_enabled ? 1 : 0;
            });
    std::fprintf(stderr, "\n");
}

}  // namespace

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
RHI::Device*
CreateDeviceForBackend(RHI::BackendApi api, const char* debug_name, bool enable_validation)
{
    RHI::DeviceDesc desc;
    desc.api = api;
    desc.enable_validation = enable_validation;
    desc.frames_in_flight = 2;
    desc.adapter_index = 0;  // 0 = 自动挑选（两个后端同义）
    desc.debug_name = debug_name;
    return RHI::Device::Create(desc);
}

int RunBackendProbe()
{
    std::fprintf(stderr, "\n=== dual-backend probe ===\n");
    std::fprintf(stderr, "[backend-probe] same upper-layer code, one parameter changed\n");

    const bool validation = true;

    // ── ① D3D12 ──────────────────────────────────────────────────
    RHI::Device* d3d12 =
        CreateDeviceForBackend(RHI::BackendApi::D3D12, "DaedalusBackendProbe", validation);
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
    RHI::Device* vulkan =
        CreateDeviceForBackend(RHI::BackendApi::Vulkan, "DaedalusBackendProbe", validation);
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
        std::fprintf(
            stderr,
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
        PrintCapsComparison(d3d12->GetCaps(), "D3D12", vulkan->GetCaps(), "Vulkan");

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
        ok &= Step(ca.frames_in_flight == cb.frames_in_flight,
                   "frames_in_flight is a device property, identical on both");

        // ── 【这两条原本只查字段非零 —— 而那正好放过了一类真实的谎】──
        //
        // 改之前它们是：
        //     Step(ca.max_push_constant_size > 0 && cb.max_push_constant_size > 0, ...)
        //     Step(ca.timeline_fence && cb.timeline_fence, ...)
        // 两条都通过了，而在那个时刻：
        //     Vulkan 报 max_push_constant_size = 256，而 SetPushConstants 是 NotImplemented
        //     Vulkan 报 timeline_fence = true，而 CreateFence 是 NotImplemented
        //
        // **一条只读字段的断言，检查的是"后端填了什么数字"，
        //   而不是"后端能不能做那件事"。** 两者在"字段填对、实现缺失"时
        // 完全脱节 —— 而那恰恰是最危险的情形，因为数字看起来是对的。
        //
        // 所以这里改成**去用一次**：能真的建出对象才算数。
        // 判据从"声明"变成"行为"。
        {
            // ① push constant：按**各自**报出来的上限建一个布局。
            //    这验证的是"那个数字是可用的"，而不只是"非零"。
            //
            // 【这里有一个我自己踩过的坑，值得留着】
            // 第一版对两个后端用的是**同一个数字**（`ca.max_push_constant_size`，
            // 也就是 D3D12 的值 64）。于是当我把 Vulkan 的上限谎报成 100000
            // 去验证这条断言时，它**照样通过** —— 因为 Vulkan 那次建布局
            // 用的是 64，而 64 完全合法。
            //
            // 也就是说那条断言测的是"D3D12 的数字在两个后端上都能用"，
            // 而不是"每个后端报的数字都能用"。**一个用错输入的检查，
            // 与一个没有检查，在报告上是同一件事。**
            // （这正是本项目元教训第 8 条"判据必须携带被测性质的信息"。）
            //
            // 【这条断言**能**抓到什么、抓不到什么，必须写清楚】
            //
            // 能抓：布局路径整个坏掉（返回空句柄）。
            //       实测方式是把这个函数在 Vulkan 上改成"有 push constant
            //       range 就返回空"，断言立刻失败。
            //
            // 抓不到：后端**谎报一个比自己真实上限更大的数字**。
            //       我试过把 Vulkan 的上限改成 100000，断言照样通过 ——
            //       因为 ① 那个赋值被后面一行真值覆盖了（所以谎根本没生效），
            //       而且 ② 即使生效，后端自己的守卫读的也是同一个被改过的
            //       字段，于是"100000 不大于 100000"，而
            //       vkCreatePipelineLayout 在校验层报 VUID 之后**仍然返回成功**，
            //       于是 IsValid() 为真。
            //
            // **一条只能证明"没坏"的检查，不能拿来证明"数字是对的"。**
            // 要真正验证它，需要一条读 push constant 的着色器：
            // 推一个值进去，让它影响可见输出。那件事没有做 ——
            // 这里写下这一点，而不是让上面那句 ok 冒充它。
            const auto push_constant_usable =
                [](RHI::Device* dev, const char* label, uint32_t claimed)
            {
                RHI::PipelineLayoutDesc pl;
                RHI::PushConstantRange pc;
                pc.offset = 0;
                pc.size = claimed;  // 用这个后端**自己**声称的上限
                pl.push_constants.push_back(pc);
                pl.debug_name = label;
                const RHI::PipelineLayoutHandle h = dev->CreatePipelineLayout(pl);
                const bool valid = h.IsValid();
                if (valid)
                {
                    dev->Destroy(h);
                }
                return valid;
            };

            ok &=
                Step(push_constant_usable(d3d12, "CapProbeLayoutD3D12", ca.max_push_constant_size),
                     "D3D12: its own max_push_constant_size is actually usable");
            ok &= Step(
                push_constant_usable(vulkan, "CapProbeLayoutVulkan", cb.max_push_constant_size),
                "Vulkan: its own max_push_constant_size is actually usable");
        }
        {
            // 【P1c：原来这里有一条"timeline_fence 声称支持就必须能创建出
            // 一个 fence"的断言 —— 随假能力字段与未实现接口一起删除了】
            // 它记录的教训仍然成立，而且现在更强：能力字段必须**有真实
            // 消费者**才能存在。`--backend-probe` 现在通过"能力为真就必须
            // 能用出来"的通用规则覆盖 push constant / mesh / rt 等字段；
            // 用户级 fence 在公共接口回来时，这条断言也要一起回来。
        }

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
        ok &= Step(ca.raytracing == cb.raytracing, "raytracing agrees across backends");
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

        // ── ④b 帧索引契约：GetFrameIndex 必须是 [0, fif) 的轮转值 ──────
        //
        // 【为什么这条必须存在】
        // vulkan_device.cpp 里它曾经恒返回 0，而 `EngineRenderContext::RenderOnce`
        // 正拿它索引 per-slot 数组（每帧常量缓冲 / BindGroup / 帧包槽）。
        // 一个恒 0 的"帧槽"在低负载下**看起来完全正常**：槽 0 的数据每帧被
        // 重写，像素对、探针绿 —— 所以没有任何既有检查会失败。
        // 这条断言把"契约是否被遵守"变成一条**会失败**的检查。
        //
        // 【判据的形状：不是"非零"，是序列】
        // 0 本身是合法值。正确判据是 `第 i 帧 == i % frames_in_flight`，
        // 并且两个后端给出**同一条序列**。恒 0 的实现会在第二帧失败。
        const auto frame_index_sequence =
            [](RHI::Device* dev, const char* label, std::vector<uint32_t>& out) -> bool
        {
            out.clear();
            const uint32_t fif = dev->GetCaps().frames_in_flight;
            if (fif == 0)
            {
                std::fprintf(stderr, "[backend-probe] %s: frames_in_flight is 0\n", label);
                return false;
            }

            bool good = true;
            for (uint32_t i = 0; i < 6; ++i)
            {
                dev->BeginFrame();
                const uint32_t slot = dev->GetFrameIndex();
                dev->EndFrame();
                out.push_back(slot);
                if (slot >= fif || slot != (i % fif))
                {
                    good = false;
                }
            }

            std::fprintf(stderr, "[backend-probe] frame-index %s:", label);
            for (uint32_t s : out)
            {
                std::fprintf(stderr, " %u", s);
            }
            std::fprintf(stderr, "  (fif=%u, expected 0..%u cycle)\n", fif, fif - 1);
            return good;
        };

        std::vector<uint32_t> seq_d3d12;
        std::vector<uint32_t> seq_vulkan;
        ok &= Step(frame_index_sequence(d3d12, "D3D12", seq_d3d12),
                   "D3D12: GetFrameIndex rotates within [0, frames_in_flight)");
        ok &= Step(frame_index_sequence(vulkan, "Vulkan", seq_vulkan),
                   "Vulkan: GetFrameIndex rotates within [0, frames_in_flight)");
        ok &= Step(seq_d3d12 == seq_vulkan,
                   "both backends produce the SAME frame-index sequence");

        // ── ④b3 FrameResult / DeviceStatus（P1c / C1）────────────────
        //
        // 【为什么要断言"帧号递增"而不是只断言 presented】一个恒返回
        // `{Ok,true,0,0}` 的假结果能通过"presented==true"；而
        // `submitted_frame_count` 来自后端真实记账（D3D12/Vulkan 都在
        // EndFrame 里推进 m_absolute_frame），所以它的连续性证明
        // "结果确实来自这一帧"。
        {
            const auto check_frame_results = [](RHI::Device* dev, const char* label) -> bool
            {
                uint64_t last_submitted = 0;
                for (uint32_t i = 0; i < 3; ++i)
                {
                    dev->BeginFrame();
                    const RHI::FrameResult r = dev->EndFrame();
                    if (r.status != RHI::DeviceStatus::Ok || !r.presented)
                    {
                        std::fprintf(stderr,
                                     "[backend-probe] %s: frame result not ok "
                                     "(status=%s presented=%d)\n",
                                     label,
                                     RHI::ToString(r.status),
                                     r.presented ? 1 : 0);
                        return false;
                    }
                    if (i > 0 && r.submitted_frame_count != last_submitted + 1)
                    {
                        std::fprintf(stderr,
                                     "[backend-probe] %s: submitted_frame_count is not contiguous "
                                     "(%llu -> %llu)\n",
                                     label,
                                     static_cast<unsigned long long>(last_submitted),
                                     static_cast<unsigned long long>(r.submitted_frame_count));
                        return false;
                    }
                    last_submitted = r.submitted_frame_count;
                }
                if (dev->GetStatus() != RHI::DeviceStatus::Ok)
                {
                    std::fprintf(stderr, "[backend-probe] %s: GetStatus() != Ok\n", label);
                    return false;
                }
                return true;
            };

            ok &= Step(check_frame_results(d3d12, "D3D12"),
                       "D3D12: EndFrame() reports a real FrameResult and GetStatus() stays Ok");
            ok &= Step(check_frame_results(vulkan, "Vulkan"),
                       "Vulkan: EndFrame() reports a real FrameResult and GetStatus() stays Ok");
        }

        // ── ④c 适配器枚举 + 字节码格式（P1c / C3、C6）────────────────
        //
        // 【为什么这两条放一起】它们是同一类"后端知识必须由后端回答"的
        // 查询：选卡前用 AdapterInfo 枚举，编译着色器前问格式。
        // 两者都必须能在**不信任后端内部状态**的前提下被判据覆盖。
        {
            const auto check_adapters = [](RHI::BackendApi api,
                                           RHI::Device* dev,
                                           const char* label) -> bool
            {
                // ① capacity=0 只查询数量（允许 out=nullptr）。
                const uint32_t total = RHI::Device::EnumerateAdapters(api, nullptr, 0);
                if (total == 0)
                {
                    std::fprintf(stderr, "[backend-probe] %s: EnumerateAdapters returned 0\n", label);
                    return false;
                }

                // ② 填充：返回值必须是总数（可能 > capacity）。
                constexpr uint32_t kCap = 8;
                RHI::AdapterInfo list[kCap]{};
                const uint32_t filled = RHI::Device::EnumerateAdapters(api, list, kCap);
                if (filled != total || !list[0].is_valid)
                {
                    std::fprintf(stderr,
                                 "[backend-probe] %s: adapter enumeration inconsistent "
                                 "(query=%u fill=%u valid0=%d)\n",
                                 label,
                                 total,
                                 filled,
                                 list[0].is_valid ? 1 : 0);
                    return false;
                }

                // ③ 与 Create() 实际选中的那块对账：caps.adapter_name 必须
                //    出现在枚举列表里（否则"枚举"与"创建"用了两套顺序/过滤）。
                const uint32_t limit = filled < kCap ? filled : kCap;
                bool found = false;
                for (uint32_t i = 0; i < limit; ++i)
                {
                    if (std::strcmp(list[i].name, dev->GetCaps().adapter_name) == 0)
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    std::fprintf(stderr,
                                 "[backend-probe] %s: selected adapter '%s' is not in the "
                                 "enumerated list (first='%s')\n",
                                 label,
                                 dev->GetCaps().adapter_name,
                                 list[0].name);
                    return false;
                }

                std::fprintf(stderr,
                             "[backend-probe] %s adapters: total=%u first='%s' software=%d\n",
                             label,
                             total,
                             list[0].name,
                             list[0].is_software ? 1 : 0);
                return true;
            };

            ok &= Step(check_adapters(RHI::BackendApi::D3D12, d3d12, "D3D12"),
                       "D3D12: EnumerateAdapters lists the adapter that Create() selected");
            ok &= Step(check_adapters(RHI::BackendApi::Vulkan, vulkan, "Vulkan"),
                       "Vulkan: EnumerateAdapters lists the adapter that Create() selected");

            ok &= Step(d3d12->GetShaderBytecodeFormat() == RHI::ShaderBytecodeFormat::DXIL,
                       "D3D12: bytecode format is DXIL (device answers, not the caller)");
            ok &= Step(vulkan->GetShaderBytecodeFormat() == RHI::ShaderBytecodeFormat::SPIRV,
                       "Vulkan: bytecode format is SPIRV (device answers, not the caller)");
        }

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
            sd.address_u = RHI::SamplerDesc::AddressMode::Clamp;
            sd.address_v = RHI::SamplerDesc::AddressMode::Clamp;
            sd.debug_name = "CrossBackendSampler";

            const auto sampler_roundtrip = [&](RHI::Device* dev, const char* label)
            {
                const uint64_t base = dev->GetMemoryStats().live_sampler_count;

                const RHI::SamplerHandle s0 = dev->CreateSampler(sd);
                const RHI::SamplerHandle s1 = dev->CreateSampler(sd);
                if (!s0.IsValid() || !s1.IsValid())
                {
                    std::fprintf(stderr,
                                 "[backend-probe] %s: CreateSampler returned an invalid handle\n",
                                 label);
                    return false;
                }
                if (s0 == s1)
                {
                    std::fprintf(
                        stderr,
                        "[backend-probe] %s: two CreateSampler calls returned the SAME handle\n",
                        label);
                    return false;
                }

                // ① 两个都活着
                const uint64_t after_create = dev->GetMemoryStats().live_sampler_count;
                if (after_create != base + 2)
                {
                    std::fprintf(
                        stderr,
                        "[backend-probe] %s: live_sampler_count %llu -> %llu, expected +2\n",
                        label,
                        static_cast<unsigned long long>(base),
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
                    std::fprintf(
                        stderr,
                        "[backend-probe] %s: live_sampler_count %llu after destroying one, expected %llu\n",
                        label,
                        static_cast<unsigned long long>(after_destroy),
                        static_cast<unsigned long long>(base + 1));
                    return false;
                }

                // ③ 重复销毁不改变计数（既不该崩，也不该少算）
                dev->Destroy(s0);
                if (dev->GetMemoryStats().live_sampler_count != after_destroy)
                {
                    std::fprintf(
                        stderr,
                        "[backend-probe] %s: destroying the same handle twice changed the count\n",
                        label);
                    return false;
                }

                // ④ 【槽位必须被复用】再创建一批，计数回到 base+n 而不是持续增长。
                // 这一条验证的是池的空闲链表 —— 没有它，槽位会单调增长。
                RHI::SamplerHandle batch[16];
                for (RHI::SamplerHandle& h : batch)
                {
                    h = dev->CreateSampler(sd);
                }
                const uint64_t after_batch = dev->GetMemoryStats().live_sampler_count;
                for (RHI::SamplerHandle h : batch)
                {
                    dev->Destroy(h);
                }
                dev->Destroy(s1);

                if (after_batch != base + 17)
                {
                    std::fprintf(
                        stderr,
                        "[backend-probe] %s: live_sampler_count %llu after a 16-sampler batch, expected %llu\n",
                        label,
                        static_cast<unsigned long long>(after_batch),
                        static_cast<unsigned long long>(base + 17));
                    return false;
                }
                if (dev->GetMemoryStats().live_sampler_count != base)
                {
                    std::fprintf(
                        stderr,
                        "[backend-probe] %s: live_sampler_count did not return to the baseline\n",
                        label);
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

    // ── ⑤ 缓冲的初始状态必须两个后端一致 ─────────────────────────
    //
    // 【这一节是"一次真实分歧"的产物，不是设想出来的检查】
    //
    // 在两个后端上创建**同一批描述**的缓冲，比较
    // GetBufferInfo().current_state。在此之前两边各算各的，
    // 而且依据不同的输入：
    //   D3D12 ：堆类型（READBACK 堆 -> CopyDst），而堆类型由
    //           `CpuWritable && CopyDst` 决定
    //   Vulkan：usage 里的 CopyDst 位
    //
    // "带 CopyDst 但不带 CpuWritable"（GPU 侧的拷贝目标，比如
    // 计算着色器写入顶点缓冲）两边答案不同：D3D12 -> Common，
    // Vulkan -> CopyDst。当时没有任何探针用到那个组合，
    // 所以分歧潜伏着 —— 直到 Vulkan 侧真的开始校验 before 才暴露。
    //
    // 修法是把规则收进公共层的 InitialBufferState。
    // **而这一节的作用是让"收进公共层"这件事有一个能失败的断言**：
    // 谁哪天把某一侧改回手写，这里立刻红。
    {
        struct UsageCase
        {
            RHI::BufferUsage usage;
            const char* label;
        };
        const UsageCase cases[] = {
            {RHI::BufferUsage::Vertex, "Vertex"},
            {RHI::BufferUsage::Index, "Index"},
            {RHI::BufferUsage::Constant | RHI::BufferUsage::CpuWritable, "Constant|CpuWritable"},
            {RHI::BufferUsage::CpuWritable | RHI::BufferUsage::CopyDst,
             "CpuWritable|CopyDst (readback)"},
            // 【这一条是关键的反例】带 CopyDst 但不带 CpuWritable ——
            // 就是当初两个后端给出不同答案的那个组合。
            {RHI::BufferUsage::CopyDst, "CopyDst only (device-local copy target)"},
            {RHI::BufferUsage::Vertex | RHI::BufferUsage::CopyDst, "Vertex|CopyDst (staged VB)"},
            {RHI::BufferUsage::CopySrc, "CopySrc only"},
        };

        for (const UsageCase& c : cases)
        {
            RHI::BufferDesc bd;
            bd.size = 256;
            bd.usage = c.usage;
            bd.debug_name = c.label;

            const RHI::BufferHandle ha = d3d12->CreateBuffer(bd);
            const RHI::BufferHandle hb = vulkan->CreateBuffer(bd);
            if (!ha.IsValid() || !hb.IsValid())
            {
                std::fprintf(
                    stderr, "[backend-probe] could not create the '%s' buffer on both\n", c.label);
                ok = false;
                continue;
            }

            const RHI::ResourceState sa = d3d12->GetBufferInfo(ha).current_state;
            const RHI::ResourceState sb = vulkan->GetBufferInfo(hb).current_state;
            const bool same = (sa == sb);
            std::fprintf(stderr,
                         "[backend-probe]   %-38s D3D12=%-14s Vulkan=%-14s %s\n",
                         c.label,
                         RHI::ToString(sa),
                         RHI::ToString(sb),
                         same ? "ok" : "DISAGREE");
            ok &= Step(same, "both backends agree on the initial buffer state");

            d3d12->Destroy(ha);
            vulkan->Destroy(hb);
        }
    }

    // ── ⑥ 缓冲到缓冲的拷贝：两个后端必须搬出同样的字节 ───────────
    //
    // 【为什么这条测试值得写】
    // Transition(buffer) 与 CopyBuffer 在 Vulkan 上在此之前分别是
    // 空实现与未实现 —— 也就是说**这一整条路径在两个后端上从来没被
    // 一起跑过**。而它正是"显式同步 + 显式拷贝"这套模型的最小闭环：
    // 转换 -> 拷贝 -> 转换 -> 读回 -> 比对。
    //
    // 【判据是字节相等，不是"没报错"】
    // 拷贝"成功"但搬错数据是完全可能的（偏移写错、拷贝长度用了错的
    // 字段）。所以这里比对的是**具体内容**，而且要求两个后端
    // 读出**完全相同**的字节 —— 那是"同一段上层代码在两个后端上
    // 等价"的直接证据。
    {
        constexpr uint64_t kBytes = 1024;
        std::vector<uint8_t> source_data(kBytes);
        for (uint64_t i = 0; i < kBytes; ++i)
        {
            // 用一个有结构的图案而不是全零：全零数据无法区分
            // "拷贝做对了"与"拷贝根本没发生"（缓冲区本来就是零）。
            // 这正是本项目元教训第 8 条（判据必须携带被测性质的信息）。
            source_data[i] = static_cast<uint8_t>((i * 7 + 13) & 0xFF);
        }

        const auto copy_roundtrip =
            [&](RHI::Device* dev, const char* label, std::vector<uint8_t>& out)
        {
            // 源：device-local（走 staging 上传，顺带验证上传后的可见性屏障）
            RHI::BufferDesc src_desc;
            src_desc.size = kBytes;
            src_desc.usage = RHI::BufferUsage::CopySrc;
            src_desc.initial_data = source_data.data();
            src_desc.debug_name = "CopySrcBuffer";
            const RHI::BufferHandle src = dev->CreateBuffer(src_desc);
            if (!src.IsValid())
            {
                std::fprintf(stderr, "[backend-probe] %s: CreateBuffer(src) failed\n", label);
                return false;
            }

            // 目标：CPU 可读，才能 Map 出结果来比对
            RHI::BufferDesc dst_desc;
            dst_desc.size = kBytes;
            dst_desc.usage = RHI::BufferUsage::CpuWritable | RHI::BufferUsage::CopyDst;
            dst_desc.debug_name = "CopyDstBuffer";
            const RHI::BufferHandle dst = dev->CreateBuffer(dst_desc);
            if (!dst.IsValid())
            {
                std::fprintf(stderr, "[backend-probe] %s: CreateBuffer(dst) failed\n", label);
                dev->Destroy(src);
                return false;
            }

            bool ok_local = true;
            dev->BeginFrame();
            RHI::CommandList* cmd = dev->GetCommandList();
            if (cmd == nullptr)
            {
                std::fprintf(stderr, "[backend-probe] %s: no command list\n", label);
                dev->EndFrame();
                dev->Destroy(src);
                dev->Destroy(dst);
                return false;
            }

            cmd->Begin();
            // 【两次转换的 before 都取自查询结果，不写死】
            // 写死会在 InitialBufferState 变化时静默失效；
            // 取自 GetBufferInfo 则永远与后端记账一致 ——
            // 而"记账与调用方声明一致"正是 Transition 要校验的东西。
            const RHI::ResourceState src_before = dev->GetBufferInfo(src).current_state;
            const RHI::ResourceState dst_before = dev->GetBufferInfo(dst).current_state;
            cmd->Transition(src, src_before, RHI::ResourceState::CopySrc);
            cmd->Transition(dst, dst_before, RHI::ResourceState::CopyDst);

            // 【BufferCopy 是 CommandList 的嵌套类型，不是 RHI 的顶层类型】
            // 它只在录制命令时有意义，所以住在 CommandList 里是对的 ——
            // 顺带也让 "RHI::BufferCopy" 这种写法直接编译失败，
            // 而不是变成一个能编过但含义模糊的名字。
            RHI::CommandList::BufferCopy region;
            region.src_offset = 0;
            region.dst_offset = 0;
            region.size = kBytes;
            cmd->CopyBuffer(dst, src, region);

            cmd->End();
            dev->EndFrame();
            dev->WaitIdle();

            // ── 转换的 before 写错必须被后端发现 ─────────────────
            //
            // 【与 texture 侧那条"故意写错"的测试同一个手法】
            // 只验证"正确用法能跑"是不够的 —— 一个**从来不校验**的
            // 实现同样能让上面全部通过。这条负例证明校验是活的。
            //
            // 【判据是计数器，不是"状态没变"】
            // "状态没变"这个判据有个致命弱点：一个**什么都不做**的
            // 实现也满足它。所以这里看的是 TransitionStats ——
            // 后端必须**报告它发现了**，而不只是"没有做错事"。
            // 这与 texture 侧那条断言是同一个理由。
            //
            // 【为什么用 before == after 这种"没意义"的转换】
            // 它让这次误用在资源状态上**无副作用**（两边都会因为
            // before 不符而拒绝，而且即使不拒绝也不会发屏障），
            // 于是它不会把后面的断言拖下水。代价是它只覆盖了
            // "校验发生在提前返回之前"这一种情形 —— 而那正是要测的。
            dev->BeginFrame();
            RHI::CommandList* ctl = dev->GetCommandList();
            if (ctl != nullptr)
            {
                const uint64_t mismatches_before = dev->GetTransitionStats().mismatched_before;

                ctl->Begin();
                // 【必须是**真的错**的声明】
                // src 在上一段里已经被转到 CopySrc 了，所以传 CopySrc 是
                // 正确用法、不会触发校验。这里传 Undefined —— 它一定不等于
                // 真实状态，而且 after 也传 Undefined，于是即使某个后端
                // 不校验、放行过去，也不会发出任何屏障、不会改变状态。
                ctl->Transition(src, RHI::ResourceState::Undefined, RHI::ResourceState::Undefined);
                ctl->End();

                const uint64_t mismatches_after = dev->GetTransitionStats().mismatched_before;
                if (mismatches_after != mismatches_before + 1)
                {
                    std::fprintf(stderr,
                                 "[backend-probe] %s: a deliberately wrong buffer before-state "
                                 "was NOT detected (mismatched_before %llu -> %llu, expected +1)\n",
                                 label,
                                 static_cast<unsigned long long>(mismatches_before),
                                 static_cast<unsigned long long>(mismatches_after));
                    ok_local = false;
                }
            }
            dev->EndFrame();

            const RHI::Device::MappedBuffer mapped = dev->MapBuffer(dst);
            if (!mapped.is_valid || mapped.data == nullptr)
            {
                std::fprintf(stderr, "[backend-probe] %s: MapBuffer(dst) failed\n", label);
                ok_local = false;
            }
            else
            {
                out.assign(static_cast<const uint8_t*>(mapped.data),
                           static_cast<const uint8_t*>(mapped.data) + kBytes);
                dev->UnmapBuffer(dst);
            }

            dev->Destroy(src);
            dev->Destroy(dst);
            return ok_local;
        };

        std::vector<uint8_t> got_d3d12;
        std::vector<uint8_t> got_vulkan;
        const bool ran_d3d12 = copy_roundtrip(d3d12, "D3D12", got_d3d12);
        const bool ran_vulkan = copy_roundtrip(vulkan, "Vulkan", got_vulkan);

        ok &= Step(ran_d3d12, "D3D12: buffer copy round-trip ran");
        ok &= Step(ran_vulkan, "Vulkan: buffer copy round-trip ran");

        if (ran_d3d12 && ran_vulkan)
        {
            const bool d3d12_matches_source = (got_d3d12 == source_data);
            const bool vulkan_matches_source = (got_vulkan == source_data);
            const bool backends_agree = (got_d3d12 == got_vulkan);
            std::fprintf(stderr,
                         "[backend-probe]   copied %llu bytes: D3D12==source %d, "
                         "Vulkan==source %d, D3D12==Vulkan %d\n",
                         static_cast<unsigned long long>(kBytes),
                         d3d12_matches_source ? 1 : 0,
                         vulkan_matches_source ? 1 : 0,
                         backends_agree ? 1 : 0);
            ok &= Step(d3d12_matches_source, "D3D12: copied bytes equal the source");
            ok &= Step(vulkan_matches_source,
                       "Vulkan: copied bytes equal the source (staging "
                       "upload + Transition(buffer) + CopyBuffer)");
            ok &= Step(backends_agree, "both backends copied the SAME bytes");
        }
    }

    // ── ④b2 SetResourceState(Buffer) 往返（P1c / R-05）──────────────
    //
    // 【为什么需要这条】`GetBufferInfo().current_state` 早就可读，却长期
    // 没有**写**入口 —— 跨帧初始状态只能靠"伪造一次 Transition"绕过，
    // 而 M7 的 pass 声明需要它作为地基。
    //
    // 【判据是往返】set → get 必须读到新状态；再设回原值必须恢复。
    // 只断言"调用没崩"是没有信息量的（空实现也能过）。
    {
        const auto buffer_state_roundtrip = [](RHI::Device* dev, const char* label) -> bool
        {
            RHI::BufferDesc bd;
            bd.size = 256;
            bd.usage = RHI::BufferUsage::ShaderResource | RHI::BufferUsage::CopyDst;
            bd.debug_name = "BufferStateProbe";
            const RHI::BufferHandle b = dev->CreateBuffer(bd);
            if (!b.IsValid())
            {
                std::fprintf(stderr, "[backend-probe] %s: CreateBuffer for state probe failed\n", label);
                return false;
            }

            const RHI::ResourceState before = dev->GetBufferInfo(b).current_state;
            dev->SetResourceState(b, RHI::ResourceState::ShaderResource);
            const RHI::ResourceState after = dev->GetBufferInfo(b).current_state;
            if (after != RHI::ResourceState::ShaderResource)
            {
                std::fprintf(stderr,
                             "[backend-probe] %s: SetResourceState(Buffer) did not take effect "
                             "(state=%s)\n",
                             label,
                             RHI::ToString(after));
                dev->Destroy(b);
                return false;
            }

            dev->SetResourceState(b, before);
            const bool restored = dev->GetBufferInfo(b).current_state == before;
            dev->Destroy(b);
            return restored;
        };

        ok &= Step(buffer_state_roundtrip(d3d12, "D3D12"),
                   "D3D12: SetResourceState(Buffer) round-trips through GetBufferInfo");
        ok &= Step(buffer_state_roundtrip(vulkan, "Vulkan"),
                   "Vulkan: SetResourceState(Buffer) round-trips through GetBufferInfo");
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

    const bool all_passed = ok && g_step_failures == 0;
    std::fprintf(stderr, "\n=== dual-backend probe %s ===\n", all_passed ? "DONE" : "FAILED");
    return all_passed ? 0 : 1;
}

}  // namespace Daedalus::Render
