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
#include "runtime/function/context/engine_context.hpp"
#include "runtime/function/render/renderer/engine_render_context.hpp"
#include "runtime/function/render/renderer/mesh.hpp"
#include "runtime/function/render/renderer/renderer.hpp"
#include "runtime/function/render/renderer/scene_frame.hpp"
#include "runtime/function/render/rhi/types.hpp"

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
};

class SceneContext : public Daedalus::EngineRuntimeContext
{
public:
    SceneContext() = default;
    ~SceneContext() override;

    bool InitializeScene(const SceneDesc& desc);

    // ── EngineRuntimeContext ─────────────────────────────────────
    void StartSystems() override;
    void Update(float delta_time) override;
    void Render() override;
    void ShutdownSystems() override;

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
    const char* GetLastError() const
    {
        return m_last_error;
    }

private:
    struct SceneObject
    {
        Daedalus::Renderer::MeshHandle mesh{};
        RHI::BufferHandle constant_buffers[2]{};
        RHI::BindGroupHandle bind_groups[2]{};
        float phase{0.0f};
        float layout_u{0.0f};
        float layout_v{0.0f};
    };

    bool CreateShaders();
    bool CreatePipeline();
    bool CreateObjects();
    bool CreateReadback();

    // 把物体的世界矩阵写进**当前 frame slot** 的那份常量缓冲。
    void WriteObjectConstants(uint32_t slot, const SceneObject& object, float time);

    // 静态回调：Renderer 的 PreRecordCallback 是普通函数指针，无法捕获。
    static void OnPreRecord(uint32_t frame_slot,
                            const Daedalus::Renderer::RenderObject& object,
                            void* user);
    void OnPreRecordImpl(uint32_t frame_slot, const Daedalus::Renderer::RenderObject& object);

    // 静态回调：EngineRenderContext 的 draw / after_pass 同理。
    static void OnDraw(const Daedalus::Renderer::FrameContext& frame, void* user);
    static void OnAfterPass(const Daedalus::Renderer::FrameContext& frame, void* user);
    void OnDrawImpl(const Daedalus::Renderer::FrameContext& frame);

    SceneDesc m_desc{};
    Daedalus::Renderer::EngineRenderContext m_render;

    // 与尺寸无关的资源：着色器、管线布局、PSO、网格、常量缓冲。
    RHI::ShaderHandle m_vs{};
    RHI::ShaderHandle m_ps{};
    RHI::PipelineLayoutHandle m_layout{};
    RHI::PipelineHandle m_pipeline{};

    // 【共享的索引缓冲】16 个物体是同一个立方体，只是颜色烘进了顶点里，
    // 所以索引完全共享。`Mesh` 假设 VB 与 IB 成对，于是这里用
    // `RenderObject::index_buffer_override` 把共享的那份盖上去。
    RHI::BufferHandle m_shared_index_buffer{};
    uint32_t m_index_count{0};

    std::vector<SceneObject> m_objects;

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

    const char* m_last_error{"none"};
    bool m_scene_ready{false};
};

}  // namespace Daedalus::Render
