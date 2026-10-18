#pragma once
//
// renderer/renderer.hpp —— 帧结构
//
// 【本层收掉的是什么】
// 见 render_object.hpp 的说明：把"画什么"变成数据结构之后，
// 帧边界、状态转换、附着点描述、pass 边界这些样板就不必在每个场景里重写。
//
// 【本层明确不做的事（写下来当作检查清单）】
//   * 不持有后端类型、不做能力分支      —— 能力查询走 RHI::DeviceCaps
//   * 不重建 RHI                        —— 它只**编排** RHI，不替代它
//   * 不做跨帧 draw command 缓存        —— 见 docs/ue-critique-and-our-roadmap.md
//   * 不做多线程收集                    —— 见提案 §7（预留设计，现在不实现）
//   * 不做视锥剔除 / 相机               —— 需要先有材质，形状才定得下来
//
// ─────────────────────────────────────────────────────────────────────
// 【多线程：这一层的形状已经为它留好了路】
//
// 提案 §7 的结论是"现在不用为线程改任何形状"，而它成立的理由就在本文件里：
//
//   `Submit` 是**唯一能被并行的阶段**，而它之所以能被并行，
//   正因为它是纯记录、不碰设备。
//
// 反过来说：如果 `Submit` 里直接发命令，多线程就退化成"多个线程往同一个
// 命令列表写" —— 直接崩。所以 `Submit` / `EndPass` 的分离不只是为了排序，
// 它同时是并行化的前提。
//
// 真要并行时的第一步（`GetCommandList` 带桶参数、分配器池展开）**全在后端里**,
// 不改本文件的任何签名。见 §7.8 的触发条件。
// ─────────────────────────────────────────────────────────────────────
//
#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/renderer/material.hpp"
#include "runtime/render/renderer/mesh.hpp"
#include "runtime/render/renderer/render_object.hpp"

#include <cstdint>
#include <mutex>
#include <vector>

namespace Daedalus::Renderer
{

struct RendererDesc
{
    // 不持有：生命周期由调用方保证，必须活过 Renderer。
    RHI::Device* device{nullptr};
    const char* debug_name{nullptr};
};

class Renderer
{
public:
    Renderer() = default;
    ~Renderer();

    // 不可拷贝：它持有一个 Device* 与一个 MeshPool，
    // 复制之后两个 Renderer 会对同一批网格做 DestroyAll。
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool Initialize(const RendererDesc& desc);

    // 释放本层创建的全部资源（目前是全部网格）。
    //
    // 【为什么必须有它，而且不能省】
    // `MeshPool` 不持有 `Device`（见 mesh.hpp），所以它**没法自己收尾** ——
    // 设备销毁前必须由持有者显式调用 `DestroyAll`。这是 RHI 侧已有的约定。
    //
    // 但"约定"不等于"不会被忘记"：本引擎的典型症状是设备先销毁、
    // 网格后释放，而那时 `device->Destroy()` 面对的是一个已经失效的
    // 指针 —— 不是崩溃就是静默无事发生。
    //
    // 所以这里做两件事：
    //   1. 提供一个显式的收尾入口（调用方在设备销毁前调）
    //   2. 析构时如果还没收尾，**打印一条警告**并尽力收尾
    //
    // 第 2 条不是"自动管理"，而是把一个静默的误用变成可见的。
    // 它排在设备析构之后时仍然救不回来 —— 但那至少会说出来。
    void Shutdown();

    // ── 帧 ───────────────────────────────────────────────────────
    //
    // 【为什么包一层 device-> 的同名调用，而不是让调用方直接调】
    // 不是多余的转发，它们在帧边界上多做两件事：
    //   * BeginFrame：确定本帧的 frame slot（见 GetFrameSlot）
    //   * EndFrame：断言本帧没有未结束的 pass
    //
    // 第二条是把"忘记 EndPass"从"下一帧行为诡异"变成"当帧立刻报错"。
    //
    // 【P2 / M6a：EndRenderPass 现在由 `Renderer::EndPass` 拥有】每开一个
    // pass 必须配对关闭；把这一步留给调用方等于让"漏写一次"变成
    // Vulkan 校验层才看得见的错误（D3D12 可能完全静默）。回读拷贝
    // 仍然在所有 pass 结束之后才发 —— `RenderOnce` 的 after_pass 回调
    // 自然落在最后一个 EndPass 之后。
    // （`EndFrame` 的"未结束 pass"平衡检查仍在。）
    //
    // ─────────────────────────────────────────────────────────────────
    // 【硬性顺序：帧级资源必须在 BeginFrame 之后获取】
    //
    // 这一条是实测撞出来的，不是抄来的。把
    // `device->GetCurrentBackBuffer(swap_chain)` 写在 `BeginFrame()` **之前**
    // （构造 PassDesc 时顺手取，很自然的写法）会让 Vulkan 报：
    //
    //     VUID-VkPresentInfoKHR-pImageIndices-01430:
    //     image ... is in VK_IMAGE_LAYOUT_UNDEFINED
    //
    // **而 D3D12 没有任何症状** —— 画面完全正确。
    //
    // 原因：`GetCurrentBackBuffer` 在 Vulkan 侧就是 `vkAcquireNextImageKHR`，
    // 它必须在"等待上一帧完成"之后才发生，而那个等待在 BeginFrame 里面。
    // 提前取等于在 GPU 还在用那张图时就去拿它。
    //
    // 更麻烦的是**后端的诊断帮不上忙**：`mismatched_before` 仍然是 0 ——
    // 状态跟踪自洽，只是自洽在错误的前提下。唯一的信号是 Vulkan 校验层。
    //
    // 我验证这一条的方式：`git stash` 跑改前的基线，确认那里是 0 个校验错误，
    // 所以它不是既存问题。
    //
    // 凡是要拿"本帧的东西"（后备缓冲、frame slot），都在 BeginFrame 之后。
    // ─────────────────────────────────────────────────────────────────
    void BeginFrame();
    // 【P1c/C1】把后端的帧结果原样交回调用方：设备丢失/交换链失效
    // 必须在**帧结束时**就能被读到，而不是靠下一帧行为诡异。
    RHI::FrameResult EndFrame();

    // 本帧的 frame slot，[0, frames_in_flight)。
    // 每帧被写的资源（每物体常量缓冲等）按它分槽 —— 这是"N-buffering
    // 下 CPU 可以领先 GPU 一帧"的唯一正确解法。
    uint32_t GetFrameSlot() const;

    // ── pass ─────────────────────────────────────────────────────
    //
    // 【为什么用"描述"而不是一串 Set* 调用】
    // 因为 pass 的边界在 Vulkan 上是**硬边界**：pass 内不能拷贝、
    // 不能独立清屏、load/store 只能在开始时定。把它做成一个对象，
    // 这些约束就在类型上，而不是靠调用方记得。
    struct PassDesc
    {
        RHI::TextureHandle color[8];
        uint32_t color_count{0};
        RHI::TextureHandle depth{};
        bool has_depth{false};

        // ── load 语义 ────────────────────────────────────────────
        //
        // 【默认值选 Clear，而不是像 RHI 的 RenderTargets 那样选 Load】
        // 这是一个**刻意的分歧**，理由是两者的使用者不同：
        //
        //   RHI 的 `RenderTargets` 是底层描述，"什么都不做"是它的中立默认值。
        //   而本结构体是"一次 pass"的描述，最常见的形状就是
        //   "开一个新 pass，把它清干净再画"。
        //
        // 【但多 pass 时必须显式改回来】
        // 第 2 个及以后的 pass 如果渲染到同一个附件上，必须把
        // `load_color[i]`（或 `load_depth`）设成 `LoadOp::Load`，
        // 否则前一个 pass 的结果会被清掉 —— 而且**不会报错**。
        //
        // 这就是为什么本结构体**不复用** `CommandList::RenderTargets`：
        // 两者字段集与默认值都已经分叉（RHI 侧还有 color_store /
        // depth_store / stencil_clear_value，本结构体没有），
        // 复用得写一张翻译表，而那张表只会在两边演化时分叉。
        RHI::LoadOp load_color[8]{RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear,
                                  RHI::LoadOp::Clear};
        float clear_color[8][4]{};
        RHI::LoadOp load_depth{RHI::LoadOp::Clear};
        float clear_depth{1.0f};

        // ── set 0：每帧全局的绑定 ────────────────────────────────
        //
        // 相机、时间、光照。**同一个 pass 里每个物体用的是同一份。**
        //
        // 【为什么它是 pass 的属性而不是物体的属性】
        // 它以前在 `RenderObject` 上（按物体绑），那是因为"每物体"的数据
        // （世界矩阵）当时被塞在 set 0 里。世界矩阵搬去 push constant 之后
        // set 0 才真的是每帧的 —— 见 render_object.hpp 里 `world` 的说明。
        //
        // 【为什么绑定的时机在 EndPass 而不是 BeginPass】
        // 因为 `SetBindGroup` 要求布局已经绑好，而布局来自**第一个提交的
        // 物体**（本层现在还不排序，见 EndPass 里的说明）。在 BeginPass 里
        // 绑会撞上"还没有布局"。
        RHI::BindGroupHandle frame_bind_group{};

        // ── 【P2 / M6a-b：深度预通道】───────────────────────────────
        //
        // true = 本 pass 只写深度、不写颜色（depth prepass）。此时：
        //   * `color_count` 应为 0；
        //   * PSO 用 `SetDepthPrepassPipeline()` 注册的那条（而不是材质自己的）；
        //   * 深度缓冲转换到 DepthWrite。
        // false = 普通颜色 pass：深度转换到 DepthRead（预通道已经写好深度，
        // 主通道只测不写 —— 这是 depth prepass 的全部意义：主通道的
        // 深度测试不再产生写带宽，且 overdraw 的像素着色被省掉）。
        bool depth_only{false};

        // ── 【P3 / RDG-lite：pass 的资源声明】───────────────────────
        //
        // 每个 pass 声明"我要用哪些纹理、用完希望它们在什么状态"。
        // `Renderer::BeginPass` 据此**自动**发屏障（从 `GetTextureInfo`
        // 读到的实际状态 → 声明的目标状态），不再手写 Present→RT /
        // 深度转换 —— 手写版本在加一个 pass 时就要多写一段，而漏写的
        // 症状是"某个后端画面不对"，不是一条屏障错误。
        //
        // `write=true` 还决定**死 pass 剔除**：一个所有声明都是读的 pass
        // 不产生任何输出（线性、无别名、无副作用），直接跳过。
        struct ResourceDecl
        {
            RHI::TextureHandle texture{};
            RHI::ResourceState state{RHI::ResourceState::Undefined};
            bool write{false};
        };
        static constexpr uint32_t kMaxResourceDecls = 4;
        ResourceDecl resources[kMaxResourceDecls];
        uint32_t resource_count{0};

        const char* debug_name{nullptr};
    };

    void BeginPass(const PassDesc& pass);

    // 提交一次绘制。**只记录，不立即发命令。**
    //
    // 记录到 `EndPass` 才发，原因有两个，而且第二个更重要：
    //   1. 排序必须在所有物体都知道之后才能做（提案 §3）
    //   2. 它是**唯一能被并行的阶段**，因为它不碰设备（见文件顶部的说明）
    void Submit(const RenderObject& object);

    // 结束 pass：按提交顺序（排序后）发出命令，并**关闭本 pass**
    // （`EndRenderPass` 在 M6a 起由这里负责，见 `BeginPass` 的对称性）。
    void EndPass();

    // ── 资源创建（转发给 MeshPool）──────────────────────────────
    //
    // 【为什么把设备参数留在签名里】
    // `MeshPool` 自己不持有 `Device`（见 mesh.hpp 的说明），它的每个方法
    // 都要求调用方把设备传进来。转发时**保留这个形状**而不是把它藏起来 ——
    // 藏起来会让"设备换了"这件事在调用方看不见。
    MeshHandle CreateMesh(RHI::Device& device, const MeshDesc& desc);
    void DestroyMesh(RHI::Device& device, MeshHandle handle);

    // 这个句柄是否指向一个活着的网格。
    //
    // 【它取代了 `const Mesh* GetMesh(handle)`】那一个返回的是**内部结构体**，
    // 而 `Mesh` 里有两个 `RHI::BufferHandle` —— 渲染器发绘制命令时必须读它们
    // （`SetVertexBuffer` / `SetIndexBuffer`），但那**不是应用层该拿到的东西**。
    //
    // 【为什么这是一次真的收窄，而不是换名字】`GetMesh` 是**唯一**能拿到
    // `Mesh*` 的路径，而它零调用点。有它在，`vertex_buffer` 就只是
    // "一层函数调用之外"的公共 API；删掉它，那扇门就不存在了 ——
    // 保证从"靠没人调"变成"没有这条路"。
    //
    // 【为什么是 bool 而不是把 Mesh 私有】把结构体移出公共头需要把
    // `using MeshHandle` 拆到单独的头（`render_object.hpp` 与
    // `scene_context.hpp` 现在 include `mesh.hpp` 只为拿那个别名）。
    // 那是更大的改动，而这个 bool 已经把**可达性**这件事解决了 ——
    // 字段仍然可见，但不可得。
    //
    // 【应用层真正需要的是这个】它要问的是"我这个句柄还有效吗"，
    // 而不是"给我看它的缓冲句柄"。
    bool IsMeshValid(MeshHandle handle) const;

    // ── 材质（转发给 MaterialPool）──────────────────────────────
    //
    // 【为什么它**不**收 `Device&`，而上面三个都收】
    // 因为材质池不创建任何 GPU 对象 —— `MaterialDesc` 里拿到的是已经建好的
    // 句柄。所以签名上的差别不是风格，是所有权差别的直接体现。
    // 见 material.hpp 的文件头。
    MaterialHandle CreateMaterial(const MaterialDesc& desc);
    const Material* GetMaterial(MaterialHandle handle) const;

    // 摘掉登记项。**不销毁**它引用的 pipeline / layout / bind group ——
    // 那些不是本层建的（见 material.hpp）。
    void DestroyMaterial(MaterialHandle handle);

    // ── 【P2 / M6a-b：depth prepass 的 PSO】───────────────────────
    //
    // 【为什么由场景注册、而不是 Renderer 自己建】PSO 需要着色器与布局，
    // 那属于内容侧（scene 里有两套材质着色器）。Renderer 只负责"在
    // depth_only pass 里用它"—— 它不拥有、也不销毁这条 PSO。
    //
    // 【为什么必须是独立 PSO】depth prepass 与主通道的固定功能状态不同
    // （颜色写掩码全关 + 深度写开 vs 颜色写开 + 深度只读）。用同一条
    // PSO 假装做 prepass 的话，"省掉颜色写"这个收益根本不存在。
    void SetDepthPrepassPipeline(RHI::PipelineHandle pipeline)
    {
        m_depth_prepass_pipeline = pipeline;
    }

    // 把本层之外发生的屏障计入本帧 KPI（例如 `RenderOnce` 末尾的
    // RenderTarget→CopySrc→Present）。不计入的话 `barrier_count` 只是
    // "本层发的屏障"，与"这一帧总共发了多少"差两条，判据会写错。
    void CountExternalBarriers(uint32_t count)
    {
        CountBarrier(count);
    }

    // 【P3 / M7b】链式死输出的剔除发生在**消费侧的计划阶段**（它需要在
    // 执行前看到整帧的读写集合）；本层只负责把这个数记进 FrameStats。
    void CountDeadOutputCulled(uint32_t count);

    // ── 统计 ─────────────────────────────────────────────────────
    //
    // 【为什么 `pipeline_switches` 到现在才出现（R4c）】
    // 在它出现之前，一个 pass 里**只有一种材质**，管线在 `EndPass` 开头
    // 设一次、整个 pass 不变。那时这个计数器必然恒为 0 ——
    // 而恒为 0 的统计当断言用，就是一条**不会失败的检查**，
    // 比没有更糟（它会让人以为"排序已经不需要了"）。
    //
    // 现在 `--scene` 有两种材质，于是它有真值，也就能被证伪：
    //   * 全部提交用同一种材质 → 必须是 0
    //   * 两种材质交替提交     → 必须是「材质变化次数」，不是绘制次数
    struct FrameStats
    {
        uint32_t draw_calls{0};  // 本帧实际发出的绘制命令数

        // 本帧真正改过 PSO 的次数。**"改"的定义是句柄不同**，
        // 与提交顺序有关而与绘制数无关 —— 所以它是 `R2` 排序
        // 唯一的观测手段：排序的意义就是把同一个数压下去。
        uint32_t pipeline_switches{0};

        // ── 【P2 / M6a：pass 拓扑 KPI】──────────────────────────────
        //
        // `passes`：本帧真正开了几个 pass（数据来自 FramePacket，不是代码顺序）；
        // `distinct_pipelines`：本帧用到的**不同** PSO 数（不是切换次数）；
        // `barrier_count`：本层显式发出的资源屏障数（不含 RHI 内部动作）。
        // 这三个数与 `draw_calls/pipeline_switches` 一起构成 M6a 的判据，
        // 见蓝图 §6.1 的 metrics。
        uint32_t passes{0};
        uint32_t distinct_pipelines{0};
        uint32_t barrier_count{0};

        // 本帧各 pass **内部**的 PSO 转移数（不含每个 pass 的首次绑定）。
        // 【为什么需要它】多 pass 之后 `pipeline_switches` 的期望值不能再
        // 写成 `1 + 材质转移数`：每个 pass 的第一次绑定都算一次切换。
        // 正确的关系式是 `switches == passes + pass_pipeline_transitions`，
        // 而右边两个量都由渲染器自己数 —— 判据与实现只有一处来源。
        uint32_t pass_pipeline_transitions{0};

        // 本帧用到的**不同材质实例**数。它把"材质实例"与"PSO"分开：
        // M6b 的目标形状是 16 个实例 / 2–3 条 PSO —— 实例之间只换 set 2，
        // 不换管线。`distinct_pipelines` 与它是两个不同层次的量。
        uint32_t distinct_materials{0};

        // ── 【P3 / RDG-lite】───────────────────────────────────────
        // 本帧被剔除的 pass 数（无写声明的 pass）。它必须可数，否则
        // "剔除"与"忘了执行"在结果里长得一样。
        uint32_t culled_passes{0};
        // 【P3 / M7b】被"链式死输出"剔除的 pass 数：有写声明，但它的
        // 写入没有任何后续 pass 读取、也不是外部输出。与上面的
        // `culled_passes` 分开计数 —— 两种剔除的判据不同，混在一个
        // 数字里会让"是哪条规则生效"变得不可知。
        uint32_t culled_dead_output_passes{0};
    };
    // ── 统计（T5 之后**跨线程**，所以有锁）────────────────────────
    //
    // 【为什么这里需要一把锁 —— 它是 T5 引入的一个真数据竞争】
    //
    // `m_stats` 由**渲染线程**写（`BeginFrame` 重置、`EmitDraw` 与
    // `BindMaterial` 递增），而 `GetLastFrameStats()` 可能由**主线程**调
    // （读回、诊断、验收断言）。两条线程之间没有任何同步 ——
    // 那是数据竞争，UB。
    //
    // 【症状是"撕裂的快照"，不是崩溃】`++m_stats.draw_calls` 是
    // 读-改-写，而读取方可能正好在中间：于是拿到的结构里
    // `draw_calls` 是第 N 帧的、`pipeline_switches` 是第 N+1 帧的。
    // 那种数字**看起来完全合理**，所以它不会被发现 ——
    // 只会让某次断言偶尔翻红。
    //
    // 【为什么用锁而不是原子字段】因为要保证的是**整个结构的一致快照**，
    // 而不是每个字段各自原子。逐字段原子仍然允许撕裂的**组合**。
    //
    // 【代价说清楚】每次读统计要拿一次锁，而写侧是"每帧两次 + 每条绘制一次"。
    // 在 `--scene` 的规模上（16 条绘制）这完全可忽略。真正需要无锁统计时，
    // 该做的是双缓冲快照（写侧写副本、读侧取整块），而不是把字段改成原子。
    FrameStats GetLastFrameStats() const
    {
        const std::lock_guard<std::mutex> lock(m_stats_mutex);
        return m_stats;
    }

    // 上一帧**实际发出命令的顺序**下的材质序列（R2）。
    //
    // 【为什么需要它，而不是让调用方自己推】
    // `R2` 加了排序之后，"提交顺序"与"发出顺序"**不再是同一个东西**了 ——
    // 而 `pipeline_switches` 是由后者决定的。于是判据必须能拿到后者：
    // 期望值 = `1 + 这个序列里的材质转移数`。
    //
    // 若不暴露它，外面就只能拿提交顺序去推 —— 那在排序存在的前提下
    // 是**错的**，而且错得很隐蔽：数字对不上时，你会先怀疑渲染器。
    //
    // 【元素是 `MaterialHandle` 而不是 `RenderObject`】
    // 因为判据只需要材质。暴露整个物体列表会让"排序有没有生效"
    // 变成一堆字段的对比，而真正重要的只有这一列。
    const std::vector<MaterialHandle>& GetEmittedMaterialOrder() const
    {
        return m_emitted_materials;
    }

    // 上一帧**发出顺序**下的 PSO 序列（M6b）。
    //
    // 【为什么需要它】材质实例化之后，"材质句柄序列"不再等于"管线序列"：
    // 16 个实例共享 2 条管线时，材质转移有 15 次而管线转移只有 1 次。
    // 排序的收益（切换数下降）只能用**管线**序列来验证；用材质序列会
    // 把"实例多"误判成"排序没生效"。
    const std::vector<RHI::PipelineHandle>& GetEmittedPipelineOrder() const
    {
        return m_emitted_pipelines;
    }

private:
    // 把一条已提交的记录真正发成命令。返回它**是否真的发出去了**
    // （网格或材质句柄失效时会被跳过并打印原因）。
    //
    // 【为什么返回 bool 而不是 void】`R2` 之后 `EndPass` 要用它决定
    // "这一条算不算进发出序列"。让 `EndPass` 自己去判断句柄有效性
    // 等于把 `EmitDraw` 的跳过条件写第二遍 —— 两处条件必然分叉，
    // 而分叉的症状是"发出序列里有几条其实没发"。
    //
    // 【R4c 之后它多了"按需切材质"这一件事】
    // 材质必须在这一层解析成 layout + PSO + set 2，**一起切或一起不切**。
    // 见下面 `m_active_material` 的说明。
    bool EmitDraw(const RenderObject& object);

    // 若 `handle` 与本 pass 当前生效的材质不同，就把三件事一起绑上去
    // （layout -> PSO -> set 2），并累计 `pipeline_switches`。
    // 返回该材质 —— 取不到（失效句柄）时返回 nullptr，调用方据此跳过这条绘制。
    //
    // 【为什么返回 Material* 而不是 bool】调用方紧接着就要用它，
    // 再查一次就是两次查找，而两次之间池可能已经变了（句柄有效期只有一瞬）。
    const Material* BindMaterial(MaterialHandle handle);

    // 统计的写侧。**必须走这两个函数，不要直接 ++ `m_stats`** ——
    // 写侧在渲染线程、读侧可能在主线程，直接写就是数据竞争。
    // 把它们做成函数而不是散落的 `lock_guard`，是为了让"加一个统计量"
    // 这条路只有一种写法（见 `GetLastFrameStats` 的说明）。
    void CountDraw();
    void CountPipelineSwitch();
    // pass 拓扑计数（M6a）。写侧必须走这些函数 —— 理由同上。
    void CountPass();
    void CountBarrier(uint32_t count);
    // 本帧各 pass 内部的 PSO 转移（不含 pass 首次绑定）—— 见 FrameStats。
    void CountPassPipelineTransition();
    // 被剔除的 pass（P3 / RDG-lite）。
    void CountCulledPass();
    // 记录本帧第一次见到的 PSO；同一个 PSO 重复出现不重复计数。
    void CountDistinctPipeline(RHI::PipelineHandle pipeline);
    // 记录本帧第一次见到的材质实例（M6b）。同一材质重复绘制不重复计数。
    void CountDistinctMaterial(MaterialHandle material);

    RHI::Device* m_device{nullptr};
    RHI::CommandList* m_command_list{nullptr};
    MeshPool m_meshes;
    MaterialPool m_materials;

    // 本 pass 收集到的物体。**每帧复用同一块内存** ——
    // 它的容量在第一次 pass 之后就不再增长，所以稳态下没有分配。
    //
    // 【R2 之后它在 `EndPass` 里被就地排序】所以它的顺序在
    // `EndPass` 之后是**发出顺序**，不是提交顺序。见 `EndPass` 里那段说明。
    std::vector<RenderObject> m_pending;

    // 上一帧发出顺序下的材质列（见 `GetEmittedMaterialOrder`）。
    // 与 `m_pending` 同一个"每帧复用"策略，稳态下无分配。
    std::vector<MaterialHandle> m_emitted_materials;

    bool m_in_pass{false};
    bool m_initialized{false};
    const char* m_debug_name{nullptr};

    // 本帧出现过的 PSO（去重）。`distinct_pipelines` 由它的长度得出 ——
    // 不用单独的计数器，因为"去重"这件事只有一处实现才不会分叉。
    // 规模上限是 PSO 数量（当前 3 条），线性查找足够。
    std::vector<RHI::PipelineHandle> m_frame_pipelines;
    // 本帧出现过的材质实例（去重）。`distinct_materials` 由它的长度得出。
    std::vector<MaterialHandle> m_frame_materials;
    // 上一帧发出顺序下的 PSO 序列（M6b，见 `GetEmittedPipelineOrder`）。
    std::vector<RHI::PipelineHandle> m_emitted_pipelines;

    // 本 pass 的 set 0 绑定（每帧全局）。来自 `PassDesc` —— 见那里的说明。
    RHI::BindGroupHandle m_pass_frame_bind_group{};

    // ── 【P2 / M6a-b】depth prepass 状态 ──────────────────────────
    //
    // 场景注册的 depth-only PSO（本层不拥有、不销毁）。
    RHI::PipelineHandle m_depth_prepass_pipeline{};
    // 本 pass 生效的 PSO 覆盖（depth_only pass 用 prepass PSO）。
    // `BindMaterial` 用 `m_pipeline_override.IsValid() ? ... : material->pipeline`
    // 选出**唯一**的有效管线 —— 覆盖与材质管线不会出现"两个来源"。
    RHI::PipelineHandle m_pipeline_override{};
    // 本 pass 是否写颜色。只有写颜色的 pass 才把材质序列记进
    // `m_emitted_materials`（排序与切换判据只关心这些 pass）。
    bool m_pass_write_color{true};
    // 本 pass 是否被死 pass 剔除（P3）。被剔除时 Submit 不进队列、
    // EndPass 直接返回 —— `BeginPass`/`EndPass` 仍成对，调用方无需特判。
    bool m_pass_culled{false};

    // ── 本 pass 当前生效的材质（R4c）──────────────────────────────
    //
    // 【为什么记的是"材质"而不是分别记 layout 与 PSO】
    // 因为 layout 与 PSO 必须**成对**。分开记会出现"layout 是 A 的、
    // PSO 是 B 的"这种状态 —— 而那正是最容易被写出来的错误，
    // 且 D3D12 在 release 下不报错（只有 debug 层会说 root signature
    // 与 PSO 不匹配），症状是描述符被按错误的布局解释，画错而不崩。
    //
    // 记成一个材质句柄之后，那种状态**无法表示**：两者只有一个来源。
    //
    // 【它在 BeginPass 重置为无效】因为每个 pass 都是新的命令列表状态
    // 起点，"上一个材质"不跨 pass 成立 —— 与 `RHI::CommandList` 在
    // 开始录制时清空 `m_current_layout` 是同一个理由。
    MaterialHandle m_active_material{};

    // 上一个真正绑上去的 PSO。`pipeline_switches` 数的是它变了几次 ——
    // 而不是 `m_active_material` 变了几次：两个材质可能共用同一条 PSO
    // （只有 set 2 不同），那时**切换成本并不存在**，不该记进去。
    RHI::PipelineHandle m_last_bound_pipeline{};

    // 本帧统计。**必须经 `m_stats_mutex` 访问** —— 它跨线程（见
    // `GetLastFrameStats` 的说明：写侧在渲染线程、读侧可能在主线程）。
    // 直接读 `m_stats` 只有一处允许：`BeginFrame` 里自己重置。
    FrameStats m_stats{};
    mutable std::mutex m_stats_mutex;

    // Shutdown 是否已经跑过。析构时用它决定要不要打印那条警告。
    //
    // 【它不是原子，而这是安全的 —— 但理由要说清】写它的是渲染线程
    // 退出时那一次 `Shutdown()`，之后主线程 `StopRenderThread()` 里的
    // `Join()` 建立了同步；主线程随后读它。**没有 join 就没有这个保证**，
    // 所以这条注释是那个前提的载体，不是装饰。
    bool m_shutdown_done{false};
};

}  // namespace Daedalus::Renderer
