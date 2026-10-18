#pragma once
//
// scene/scene_context.hpp —— 一个真实的测试场景
//
// 【它替代了什么】
// 原来 `probe/scene.cpp`（933 行）一边当探针一边当独立应用：自己开窗、
// 自己跑主循环、自己拥有 device 与 swapchain。现在那些都归宿主
// （`Engine` + `EngineRenderContext`）与游戏内容层（这个类）。
//
// 这个类只回答一件事：**这个场景里有什么、它们每帧长什么样。**
//
// 【它为什么放在 scene/ 而不是 probe/】
// 因为它不是探针。探针的判据是"验证 RHI 的某一个性质"，
// 而它是"引擎跑起来是什么样"。两者的生命周期不同：
// 探针会被删掉，场景会被养大。
//
// `--scene` 这个命令行入口仍然留在探针程序里（见 probe/scene.cpp）——
// 它现在只做三件事：建上下文、跑固定帧数、回读验证。
//
#include "runtime/frame/engine_runtime_context.hpp"
#include "runtime/render/renderer/camera.hpp"
#include "runtime/render/renderer/engine_render_context.hpp"
#include "runtime/render/renderer/mesh.hpp"
#include "runtime/render/renderer/renderer.hpp"
#include "runtime/render/renderer/scene_frame.hpp"
#include "runtime/render/rhi/types.hpp"

#include <cstdint>
#include <vector>

namespace Daedalus::Render
{

// 一个可配置的测试场景。
//
// 【为什么参数里没有"帧数"和"回读"】
// 因为它们是**验证**的事，不是场景的事。场景只管画；
// 跑多少帧、怎么把结果读回来看，由驱动它的程序决定。
// 混在一起正是 scene.cpp 长到 933 行的原因之一。
struct SceneDesc
{
    uint32_t grid_size{4};  // grid_size x grid_size 个立方体
    RHI::BackendApi api{RHI::BackendApi::D3D12};
    // 着色器产物扩展名：D3D12 用 "dxil"，Vulkan 用 "spv"。
    const char* shader_extension{"dxil"};
    const char* vs_entry{"VSMain"};
    const char* ps_entry{"PSMain"};
    const char* shader_output_dir{nullptr};
    uint32_t width{1280};
    uint32_t height{720};

    // ── 【P4b / D19：可选的 glTF 实例列表】─────────────────────────
    //
    // `nullptr` = 使用硬编码的 16 立方体场景（默认，D19 明确"默认仍硬编码"）。
    // 非空 = 从该 `.gltf` 文件的节点列表生成实例（TRS + persistent_id），
    // 网格来自文件的 primitives。
    //
    // 【为什么默认不变】硬编码场景是像素基线与四组合签名（43688/877901/0/6）
    // 的载体；把它换成资产加载会让每一次内容改动都改变基线。glTF 是
    // **可选路径**，它有自己的探针判据（`--scene-asset-probe`）。
    const char* gltf_path{nullptr};

    // 帧的**执行策略**。它属于"怎么跑"，不属于"画什么" ——
    // 放进来只是因为它必须由驱动方传进去，而驱动方就是这里。
    // 默认 Immediate：默认值必须是"现在就该通过的东西"。
    Daedalus::Renderer::RenderMode render_mode{Daedalus::Renderer::RenderMode::Immediate};
};

class SceneContext : public Daedalus::EngineRuntimeContext
{
public:
    SceneContext() = default;
    ~SceneContext() override;

    bool InitializeScene(const SceneDesc& desc);

    // ── EngineRuntimeContext ─────────────────────────────────────
    // P5b / D16 甲：内容只收到 native window handle + 实际尺寸。
    void StartSystems(void* native_window, uint16_t width, uint16_t height) override;
    void Update(float delta_time) override;
    void Render() override;
    void ShutdownSystems() override;
    // 宿主检测到窗口尺寸变化后调用（单一意图通道）。
    void OnResizeIntent(uint32_t width, uint32_t height) override;
    // 宿主每帧交来一份不可变输入快照（P5a 状态机的产物）。
    void OnInputFrame(const Daedalus::Frame::InputSnapshot& snapshot) override;

    // ── 验证用 ───────────────────────────────────────────────────
    //
    // 【为什么把回读暴露出来】
    // 因为"画了东西"与"画对了东西"是两件事，而后者只能靠回读判定。
    // 场景自己不做断言 —— 它把结果交出去，由驱动它的程序判断。
    struct ReadbackResult
    {
        bool valid{false};
        uint32_t geometry_pixels{0};
        uint32_t clear_pixels{0};
        uint32_t all_zero_pixels{0};
        uint32_t distinct_hues{0};
        uint32_t width{0};
        uint32_t height{0};
    };

    // 等待 GPU 空下来并统计最后一帧的画面。只能在 Render 之后调用。
    ReadbackResult ReadBackLastFrame();

    uint32_t GetObjectCount() const
    {
        return static_cast<uint32_t>(m_objects.size());
    }

    // 本场景每个物体用的材质，**按提交顺序**。
    //
    // 【为什么把材质单独暴露出来，而不是让探针读 `m_objects`】
    // 因为探针要验的那条性质是"渲染器绑定的次数 == 场景提交的材质变化次数"。
    // 两个数字必须**来自独立的来源**才有鉴别力：
    //   * 这个序列来自场景（内容侧）
    //   * `FrameStats::pipeline_switches` 来自渲染器（绑定侧）
    // 如果探针自己去手算棋盘格的期望值（"4×4 应该切 15 次"），
    // 那验的是**探针作者的算术**，而不是渲染器的行为 ——
    // 本轮就在这里错过一次：我手算 15，实际 13，而 13 才是对的
    // （棋盘格在 4×4 上有 3 处相邻同材质）。
    const std::vector<Daedalus::Renderer::MaterialHandle>& GetMaterialSequence() const
    {
        return m_material_sequence;
    }

    // 每帧调一次：窗口尺寸变了就重建交换链与尺寸相关资源（D15）。
    //
    // 【为什么它必须每帧被调，而不是由 `Resize` 自己触发】
    // "尺寸变了吗"这个问题只有**持有窗口的那一层**能回答，而窗口在
    // `EngineRuntimeContext` 的基类成员上、**本对象持有渲染上下文**。
    // 所以正确的分工是：宿主（或驱动方）每帧问一次，本方法比较并重建。
    //
    // 【调用点】`Engine::Run` 的循环里（真实游戏路径），以及
    // `probe/scene.cpp` 手写循环里的同一位置（探针需要固定帧数退出，
    // 所以它自己跑循环 —— 见那里的说明）。两处调的是同一个方法，
    // 所以"探针验过的"与"游戏走的"不会分叉。
    //
    // 【返回 true 表示这次真的重建了】判据用它，所以它必须诚实 ——
    // "什么都没做"与"重建成功"是两件事，而一个恒真的返回值会让
    // 这条判据退化成"函数被调过"。
    // 输入快照最新副本（内容侧可读；快照本身归宿主）。
    const Daedalus::Frame::InputSnapshot& GetInputSnapshot() const
    {
        return m_input_snapshot;
    }

    // resize 意图通道被使用次数（诊断用）。
    uint64_t GetResizeIntentCount() const
    {
        return m_resize_intent_count;
    }

    // 尺寸变化的执行回调（D15）。**静态**，理由与其它回调一样：
    // `EngineRenderContext` 不能持有场景的类型。
    //
    // 【它由 `RenderOnce` 的开头调用，不是由 `after_pass`】那个位置是
    // 实测选出来的 —— 两条约束（设备归属线程 / 不在命令列表生命周期内）
    // 同时满足的地方只有它。见实现处的记录。
    //
    // 【P0-A3：`ApplyPendingResize()` 已删】它全仓库零调用点，而且
    // 注释还声称"Threaded 走它" —— 实际走的是本回调（见 N6）。
    // 零调用点 + 注释与实现相反，是 D18 那一类"注释教错规则"。
    static void OnRequestedResize(uint32_t width, uint32_t height, void* user);
    void OnRequestedResizeImpl(uint32_t width, uint32_t height);

    // 帧队列的统计（验收用）。
    //
    // 【为什么把内部结构透出来】因为"双缓冲到底有没有换块"**像素验不出来**
    // —— 生产者与消费者同线程时，"永远用同一块"也能画出正确的画面。
    // 见 frame_queue.hpp 里 GetSlotAlternations 的说明。
    const Daedalus::Renderer::FramePacketQueue& GetPacketQueue() const
    {
        return m_render.GetPacketQueue();
    }

    // ── 【P1d：帧身份 / fence / 上下文状态的验收接口】───────────────
    //
    // 这三个计数是"判据必须进入退出码"那条纪律的落点：它们正常为 0，
    // 任何一条非 0 都说明对应不变式被违反了。探针把它们放进结果行，
    // 于是失败不可能只停留在日志里（S03 的教训）。
    uint64_t GetFrameIdentityViolations() const
    {
        return m_render.FrameIdentityViolationCount();
    }
    uint64_t GetFenceTimeouts() const
    {
        return m_render.FenceTimeoutCount();
    }

    // 本次场景是否来自 glTF 资产（P4b 的探针判据用）。
    bool IsAssetScene() const
    {
        return m_asset_mode;
    }
    uint64_t GetContextViolations() const
    {
        return m_render.ContextInvariantViolationCount();
    }
    Daedalus::Renderer::ContextState GetContextState() const
    {
        return m_render.GetContextState();
    }
    uint32_t GetMaxFramesBehind() const
    {
        return m_render.MaxFramesBehind();
    }

    // PSO 的累计统计（P2c / M6b 的四指标）：
    // created_total / cache_hits 来自设备；distinct_in_frame 来自渲染器
    // 的 FrameStats；used_never 由两者相减得出（本帧没被用到的 PSO 数）。
    Daedalus::RHI::PipelineStats GetPipelineStats() const
    {
        Daedalus::RHI::Device* device = m_render.GetDevice();
        return device != nullptr ? device->GetPipelineStats() : Daedalus::RHI::PipelineStats{};
    }

    // 状态转换的自检统计（P3 / RDG-lite 判据：`mismatched_before` 必须 0）。
    // 它来自后端的权威记账：调用方声明 before 写错时计数 +1，
    // 所以"自动屏障的 before 是从实际状态读出来的"这件事可以被断言。
    Daedalus::RHI::TransitionStats GetTransitionStats() const
    {
        Daedalus::RHI::Device* device = m_render.GetDevice();
        return device != nullptr ? device->GetTransitionStats() : Daedalus::RHI::TransitionStats{};
    }

    // 渲染器本身（验收用）。**只读** —— 返回 const 指针，
    // 因为探针要读的是 `FrameStats`，而不是去驱动渲染。
    //
    // 【为什么需要它而不是把统计再转发一层】`pipeline_switches` 是
    // 渲染器的性质（"这一帧实际切了几次 PSO"），不是场景的性质。
    // 在场景上再包一个同名方法会造出第二个真相 ——
    // 而本项目的纪律是"统计只在其产生的那一层暴露"。
    const Daedalus::Renderer::Renderer* GetRenderer() const
    {
        return m_render.GetRenderer();
    }

    // 当前相机的宽高比（P0-A3：验收用）。
    //
    // 【为什么需要它】resize 之后投影矩阵是否真的跟着变，原来没有任何
    // 可观测的判据 —— 而 `aspect` 是"投影用的是哪个宽高比"的唯一事实。
    // 探针拿它和回读尺寸算出的宽高比对，就能抓住"窗口变了、投影没变"。
    float GetCameraAspect() const
    {
        return m_camera.GetAspect();
    }

    const char* GetLastError() const
    {
        return m_last_error;
    }

private:
    struct SceneObject
    {
        Daedalus::Renderer::MeshHandle mesh{};

        // 这个物体用哪种材质（R4c）。
        //
        // 【为什么记在物体上，而不是"按索引算出来"】
        // 因为"哪个物体用哪种材质"是**场景内容**的决定，而
        // `EndPass` 只看 `RenderObject::material`。让场景在这一处决定，
        // 绘制路径就不需要知道"网格是棋盘格排布的"这类内容知识。
        Daedalus::Renderer::MaterialHandle material{};

        // 每个物体自己的索引数（P4b）。硬编码场景里所有物体都是 36，
        // 但 glTF 的每个 primitive 可以不同 —— 把它放成单物体字段，
        // 而不是场景级的一个数。
        uint32_t index_count{0};

        // ── 【P4b：场景数据模型的实例身份】───────────────────────
        //
        // `persistent_id` 是**跨帧稳定**的实例身份：硬编码场景用提交序号，
        // glTF 用节点序号。它不参与渲染，但它是"同一物体在不同帧里是同一
        // 物体"的唯一依据 —— 排序、缓存、将来的增量更新都要它。
        uint32_t persistent_id{0};

        // glTF 节点的 TRS。`use_static_transform == false` 时走硬编码
        // 场景的动画矩阵（`phase`），保证旧路径逐位不变。
        bool use_static_transform{false};
        float translation[3]{0.0f, 0.0f, 0.0f};
        float rotation[4]{0.0f, 0.0f, 0.0f, 1.0f};
        float scale[3]{1.0f, 1.0f, 1.0f};

        float phase{0.0f};
        float layout_u{0.0f};
        float layout_v{0.0f};
    };

    bool CreateShaders(RHI::Device& device);
    bool CreatePipeline(RHI::Device& device);
    bool CreateObjects(RHI::Device& device);
    // P4b：从 `SceneDesc::gltf_path` 生成实例（节点 TRS + persistent_id）。
    bool CreateObjectsFromGltf(RHI::Device& device);
    bool CreateReadback(RHI::Device& device, RHI::SwapChainHandle swap_chain);

    // 内容创建回调（T4）。**静态**，理由与 `OnBuildPacket` 一样：
    // `EngineRenderContext` 不能持有场景的类型，只能持函数指针 + void*。
    //
    // 【它跑在 `EngineRenderContext::Initialize` 内部】也就是"设备、交换链、
    // 渲染器都就绪、而帧循环还没开始"那一刻，并且**在设备的持有者线程上** ——
    // T5 之后那就是渲染线程。资源创建与"谁拥有设备"于是天然同线程。
    static bool OnSetupContent(const Daedalus::Renderer::EngineRenderContext::SetupContext& setup,
                               void* user);
    bool OnSetupContentImpl(const Daedalus::Renderer::EngineRenderContext::SetupContext& setup);

    // 内容销毁回调（D08）。**与 `OnSetupContent` 严格对称**：
    // 同样的静态形状、同样的 `void*`、同样的**设备归属线程**。
    //
    // 【它存在的理由：这个类建了 10 种 RHI 对象，却一个都没销毁】
    // 2026-10 架构审计发现 `scene_context.cpp` 全文**零个 `Destroy`** ——
    // shader / layout / PSO / CB / BindGroup / readback / 材质登记项全都
    // 活到 `RHI::Device::Destroy` 才被兜底。而"只收自己开的"是本项目
    // 明确的所有权规则（`renderer/mesh.hpp`、`material.hpp` 的文件头）。
    //
    // 【为什么不能写在 `ShutdownSystems` 里】
    // 那一段跑在主线程，而 Threaded 下设备属于渲染线程。在归属者之外
    // 销毁设备资源，Vulkan 侧没有退役队列兜底 —— 那是 UAF。
    // 所以它必须走回调，由 `EngineRenderContext::Shutdown` 在
    // "线程已停、网格已释放、设备还在"那一刻调用。
    static void OnTeardownContent(
        const Daedalus::Renderer::EngineRenderContext::SetupContext& setup, void* user);
    void OnTeardownContentImpl(
        const Daedalus::Renderer::EngineRenderContext::SetupContext& setup);

    // 真正执行一次重建。**必须在设备的归属线程上调用** ——
    // `HandleWindowResize`（Immediate 当场调用）与 `OnRequestedResizeImpl`
    // （Threaded 经帧包回调）都走这里，于是两个模式不可能分叉出两份顺序。
    bool ApplyResize(uint32_t width, uint32_t height);

    // 物体的世界矩阵。**纯数学，不碰设备** ——
    // 它能待在生产侧，正是因为这一点。它经由 `RenderObject::world`
    // 走 push constant 到 GPU（见 `scene_frame.hpp` 的 `DrawConstants`）。
    Daedalus::Renderer::Mat4 ComputeWorldMatrix(const SceneObject& object, float time) const;

    // 静态回调：**生产侧**。把"这一帧画什么"写进 packet。
    static void OnBuildPacket(Daedalus::Renderer::FramePacket& packet, void* user);
    void OnBuildPacketImpl(Daedalus::Renderer::FramePacket& packet);

    // 静态回调：**消费侧**。它需要设备。
    static void OnAfterPass(const Daedalus::Renderer::FrameContext& frame, void* user);
    void OnAfterPassImpl(const Daedalus::Renderer::FrameContext& frame);

    SceneDesc m_desc{};
    Daedalus::Renderer::EngineRenderContext m_render;

    // 相机。
    //
    // 【它为什么在场景侧而不是渲染宿主侧】
    // 因为"看哪里"是**游戏内容**的决定，不是帧结构的决定。
    // `EngineRenderContext` 只管帧怎么开关、后备缓冲怎么轮转 ——
    // 它不该知道这一帧是从哪个角度看的。将来多个场景共用一份帧结构时，
    // 每个场景有自己的相机，而是共用一个宿主。
    Daedalus::Renderer::Camera m_camera;

    // 与尺寸无关的资源：着色器、管线布局、PSO、材质、网格。
    //
    // 【R4c：两条 PSO，一条布局】
    // 这是**真实的材质系统形状**：绑定布局描述的是"set 0/1/2/3 各有什么"，
    // 它由一批共享同一套参数的材质共用；而 PSO（着色器 + 固定功能状态）
    // 每个材质可以不同。所以两个材质**共用 `m_layout`、各有自己的 PSO**。
    //
    // 【为什么刻意让它们共用布局】如果 R4c 给每个材质各建一条布局，
    // 那么"切 PSO 时布局是对齐的"会**掩盖**错配的可能 —— 而那正是
    // 这套设计里最容易写错、且 D3D12 release 下不报错的一类错误。
    // 共用布局才是压力更大的那个形状。
    RHI::ShaderHandle m_vs{};
    RHI::ShaderHandle m_ps{};
    RHI::ShaderHandle m_ps_tinted{};
    RHI::PipelineLayoutHandle m_layout{};
    RHI::PipelineHandle m_pipeline{};
    RHI::PipelineHandle m_pipeline_tinted{};
    // depth prepass 用的 PSO（P2 / M6a-b）：颜色写掩码全关、深度写开。
    // 与上面两条共用布局与着色器，只有固定功能状态不同 —— 这正是
    // "PSO 是固定功能状态的身份"的最小证明。
    RHI::PipelineHandle m_pipeline_depth{};

    // ── 【P2c / M6b：材质实例（16 instances / 2 PSO / 8-8 分组）】──
    //
    // 材质实例 = 一条 PSO + 布局 + **自己这一份** set 2 参数。
    // 16 个实例分成两组：0–7 用管线 A（set 2 为空），8–15 用管线 B
    // （set 2 是一份独立的常量缓冲，tint 按实例微调）。
    // 这就是"每物体一份材质参数，但只产生 2 条 PSO"的形状 ——
    // PSO KPI 的 `distinct_materials=16` 与 `distinct_pipelines=3`
    // （含 depth prepass）必须同时成立，否则"实例化"只是换了个名字。
    static constexpr uint32_t kMaterialInstanceCount = 16;
    static constexpr uint32_t kTintedInstanceFirst = 8;

    // 材质：把 PSO + 布局 + set 2 的参数绑成一个身份。
    // 一次绘制引用的是它，而不是分别引用管线与布局。见 material.hpp。
    Daedalus::Renderer::MaterialHandle m_material_instances[kMaterialInstanceCount]{};
    // 【共享的索引缓冲与它的口子都已删除（R4b）】
    // 原来这里有一份额外的 IB 配 `RenderObject::index_buffer_override`。
    // 实测发现每个 mesh 本来就自带 IB，所以那份是**第 17 份** ——
    // 口子避免的重复根本不存在。现在一个网格 = 一份完整几何。
    uint32_t m_index_count{0};

    // P4b：本次场景是否由 glTF 实例列表生成（决定探针走哪组判据）。
    bool m_asset_mode{false};
    // 加载器的错误文本（失败时原样进 `m_last_error` 的诊断）。
    char m_asset_error[256]{};

    std::vector<SceneObject> m_objects;

    // 提交顺序下的材质序列（见 `GetMaterialSequence` 的说明）。
    // 在 `CreateObjects` 里与 `m_objects` 一起填好，之后只读。
    std::vector<Daedalus::Renderer::MaterialHandle> m_material_sequence;

    // 每帧常量：一个 frame slot 一份，**全场景共用**。
    // 见 CreateObjects 里"从每物体一份变成每帧一份"那段说明。
    RHI::BufferHandle m_frame_constant_buffers[Daedalus::Renderer::FramePacket::kMaxFrameSlots]{};
    RHI::BindGroupHandle m_frame_bind_groups[Daedalus::Renderer::FramePacket::kMaxFrameSlots]{};

    // 每**材质**常量：一个材质一份，**不按 frame slot 分**。
    //
    // 【为什么它和上面的每帧常量不一样，不需要分槽】
    // 分槽的理由是"CPU 可以领先 GPU 一帧，写第 N 帧时 GPU 还在读第 N-1 帧
    // 用过的同一块内存"。而每材质的 tint 在场景的整个生命周期里**不变** ——
    // 它在创建时写一次，之后只读。所以没有"正在被写"的时刻，
    // 也就没有分槽的必要。
    //
    // 【将来它变了怎么办】那时会多出"每帧更新材质参数"这条路径，
    // 分槽的问题就回来了 —— 而正确的解法是**每帧每 slot 一份环形缓冲**，
    // 不是在这里给材质常量分槽（`RHI::SamplerDesc` 那一带的
    // "每帧常量环形缓冲"条目记着这件事）。
    RHI::BufferHandle m_material_constant_buffers[kMaterialInstanceCount]{};
    RHI::BindGroupHandle m_material_bind_groups[kMaterialInstanceCount]{};

    // ── 每物体常量更新的状态 ─────────────────────────────────────
    //
    // 【为什么需要这些字段】Renderer 的 PreRecordCallback 无法捕获，
    // 所以"本帧的时间"必须由调用方在发命令之前落到一个生命周期
    // 足够长的结构里。见 renderer.hpp 里 SetPreRecordCallback 的说明。
    float m_simulated_time{0.0f};
    uint64_t m_frame_index{0};

    // 【驱动动画的时间必须由帧号决定，不能用 delta_time】
    //
    // 这一条是本项目实测撞出来的：加跨后端逐像素比较时，场景的数字
    // 对不上（D3D12 28450 vs Vulkan 28503）。做了对照实验才发现问题
    // 在探针而不是后端 —— 同一个后端连跑三次是 28337/28414/28394，
    // 也就是说**每次运行渲染的图像都不一样**，那个"53 像素的差异"
    // 其实是在比两张不同角度的图。
    //
    // 后果不是"看起来有点抖"，而是**这个场景不可复现**：
    // 两个后端没法逐像素比较，出现回归也测不出来。
    //
    // 所以 Update() 只推进帧号，时间由帧号乘这个步长算出来。
    // 用 delta_time 会让 `--scene` 的验收数字随机器负载漂移。
    //
    // 【为什么是 1/200 而不是 1/60】
    // 回读发生在固定帧数之后，所以步长直接决定"读回来的是动画的哪一刻"：
    //     1/60  -> t = 10.0 s，只有 4 种颜色可见（断言阈值恰好也是 4，零余量）
    //     1/200 -> t =  3.0 s，6 种颜色都可见（阈值 4，留有余量）
    // 这一条是量出来的，不是调的：断言在值恰好等于阈值时**没有任何余量**，
    // 动画稍微一改就会翻红 —— 而那种翻红指向的是阈值，不是被测的东西。
    static constexpr double kSimulatedFrameSeconds = 1.0 / 200.0;

    // 回读用的资源。
    RHI::BufferHandle m_readback_buffer{};
    RHI::TextureCopy m_readback_region{};
    bool m_readback_ready{false};

    // ── 待生效的尺寸变化（D15）───────────────────────────────────
    //
    // 【为什么需要"待生效"而不是立刻做】
    // `Resize` 全是设备操作（`WaitIdle` + 重建交换链 + 重建深度缓冲），
    // 所以**只有设备的归属线程能做**：
    //   `Immediate` → 就是调用方线程，可以当场做
    //   `Threaded`  → 是渲染线程，生产方只能**表达意图**
    //
    // 实测过"主线程直接做"的后果（两条都当场报出来）：
    //   D3D12 ：ResizeBuffers failed (hr=0x887A0005)，命令队列有存活引用
    //   Vulkan：`[thread] MISUSE: GetCurrentBackBuffer ran on thread 1,
    //            but this device is owned by thread 2`
    //
    // ── 【P0-A3：resize 意图只由生产方拥有】────────────────────────
    //
    // 【原来的两个问题】
    // ① `m_pending_*` 生产方写、消费方清 —— Threaded 下是**未经同步的
    //    跨线程读写**（N2），症状是偶发漏/重复一次 resize 请求；
    // ② 生产方用 `m_desc.width/height` 判断"尺寸变了吗"，而 `m_desc`
    //    又被消费方在 `ApplyResize` 里写 —— 同一个竞争的另一半。
    //
    // 【现在的所有权】意图只由生产方读写：`HandleWindowResize` 写、
    // `OnBuildPacketImpl` 拷进帧包后清零，消费方**从不碰它**。
    // "上次看到的窗口尺寸"同理只由生产方维护（`m_window_width/height`），
    // 不再读 `m_desc`。消费方只写 `m_desc`（它自己的实际尺寸记账）。
    //
    // 【为什么不直接把意图写进 packet 对象】生产方拿不到"下一帧要用的
    // 那个包"——包在队列里，直到 RenderFrame 才取。所以这里需要一个
    // 生产侧自己的暂存格；关键不是"存在哪"，而是**只有一个线程碰它**。
    uint32_t m_pending_width{0};
    uint32_t m_pending_height{0};
    uint32_t m_window_width{0};
    uint32_t m_window_height{0};

    const char* m_last_error{"none"};
    bool m_scene_ready{false};
    Daedalus::Frame::InputSnapshot m_input_snapshot{};
    uint64_t m_resize_intent_count{0};
};

}  // namespace Daedalus::Render
