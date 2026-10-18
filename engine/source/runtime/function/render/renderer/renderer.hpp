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
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/renderer/mesh.hpp"
#include "runtime/function/render/renderer/render_object.hpp"

#include <cstdint>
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
    // 现在漏掉 `cmd->EndRenderPass()` 的后果是拷贝命令在 pass 内发出，
    // 而报错来自后端 —— 报错与根因方向相反。
    // （该断言是第 3 步的内容，现在 EndFrame 只做平衡检查。）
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
    void EndFrame();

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

        const char* debug_name{nullptr};
    };

    void BeginPass(const PassDesc& pass);

    // 提交一次绘制。**只记录，不立即发命令。**
    //
    // 记录到 `EndPass` 才发，原因有两个，而且第二个更重要：
    //   1. 排序必须在所有物体都知道之后才能做（提案 §3）
    //   2. 它是**唯一能被并行的阶段**，因为它不碰设备（见文件顶部的说明）
    void Submit(const RenderObject& object);

    // 结束 pass：第 1 步在这里按提交顺序发命令。
    // 第 2 步会在这里加排序，届时调用方不需要改。
    void EndPass();

    // ── 资源创建（转发给 MeshPool）──────────────────────────────
    //
    // 【为什么把设备参数留在签名里】
    // `MeshPool` 自己不持有 `Device`（见 mesh.hpp 的说明），它的每个方法
    // 都要求调用方把设备传进来。转发时**保留这个形状**而不是把它藏起来 ——
    // 藏起来会让"设备换了"这件事在调用方看不见。
    MeshHandle CreateMesh(RHI::Device& device, const MeshDesc& desc);
    const Mesh* GetMesh(MeshHandle handle) const;
    void DestroyMesh(RHI::Device& device, MeshHandle handle);

    // ── 每物体常量更新的过渡方案 ─────────────────────────────────
    //
    // 【它是什么】在 `EndPass` 发每条绘制命令**之前**调用一次，
    // 让调用方写当前物体的常量缓冲。参数是 `frame_slot` 与物体自己，
    // 因为按 slot 分槽的缓冲句柄由调用方持有。
    //
    // 【它为什么存在】`--scene` 现在每帧要为 16 个物体各写一份常量缓冲,
    // 而那需要"画到哪个物体了"这个信息 —— 只有 Renderer 知道。
    //
    // 【它不是接口设计的一部分】它是 M6 材质系统的**占位**：
    // 等常量缓冲的组织方式（每帧环缓冲？每物体分槽？材质常量？）定下来,
    // 这个回调就该被删掉，换成 RenderObject 里的材质引用。
    //
    // 现在用它而不是直接在 RenderObject 里塞"常量缓冲句柄 + 要写的数据",
    // 是因为后者会把 `RenderObject` 钉死在"每物体一份分槽 CB"这个
    // 还没被想清楚的模型上 —— 而那个模型恰好是 M6 要重新设计的东西。
    using PreRecordCallback = void (*)(uint32_t frame_slot, const RenderObject& object, void* user);
    void SetPreRecordCallback(PreRecordCallback callback, void* user);

    // ── 统计 ─────────────────────────────────────────────────────
    //
    // 【第 1 步只填 draw_calls】
    // `pipeline_switches` / `bind_group_switches` 是第 2 步的内容 ——
    // 它们要等排序存在、且有多种材质时才可能非零（否则恒为 0，
    // 而恒为 0 的统计当断言用就是一条**不会失败的检查**）。
    struct FrameStats
    {
        uint32_t draw_calls{0};  // 本帧实际发出的绘制命令数
    };
    const FrameStats& GetLastFrameStats() const;

private:
    // 把一条已提交的记录真正发成命令。BeginPass 时算出的管线状态
    // 已经设好，这里只处理逐物体的部分。
    void EmitDraw(const RenderObject& object);

    RHI::Device* m_device{nullptr};
    RHI::CommandList* m_command_list{nullptr};
    MeshPool m_meshes;

    // 本 pass 收集到的物体。**每帧复用同一块内存** ——
    // 它的容量在第一次 pass 之后就不再增长，所以稳态下没有分配。
    std::vector<RenderObject> m_pending;

    bool m_in_pass{false};
    bool m_initialized{false};
    const char* m_debug_name{nullptr};

    PreRecordCallback m_pre_record{nullptr};
    void* m_pre_record_user{nullptr};

    // 本 pass 的管线状态。第 1 步在 BeginPass 时设一次、整个 pass 不变,
    // 因为一批提交共享同一条管线。等 `RenderObject` 里的 pipeline
    // 真正被读取（第 2 步的排序）时，这里会变成"每条绘制检查是否要切"。
    RHI::PipelineLayoutHandle m_active_layout{};
    RHI::PipelineHandle m_active_pipeline{};

    FrameStats m_stats{};

    // Shutdown 是否已经跑过。析构时用它决定要不要打印那条警告。
    bool m_shutdown_done{false};
};

}  // namespace Daedalus::Renderer
