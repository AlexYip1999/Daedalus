#include "runtime/render/scene/scene_context.hpp"

#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/resource/gltf_loader.hpp"
#include "runtime/render/resource/shader_loader.hpp"
#include "runtime/window/glfw_window.hpp"
#include "runtime/window/window_system.hpp"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace Daedalus::Render
{

namespace
{

// ── 【P2c / M6b 的可证伪注入】────────────────────────────────────
// 默认 false。改成 true 重编后，所有物体都引用材质实例 0 ——
// `distinct_materials` 从 16 掉到 1，场景的实例化 KPI 断言必须失败
// （像素同时会变，但失败**只可能**来自实例化判据）。恢复后必须全绿。
constexpr bool kInjectMaterialInstanceCollapse = false;
// ── 【P4b / D19 的可证伪注入】────────────────────────────────────
// 默认 false。改成 true 重编后，glTF 路径**跳过第一个节点**：场景物体数
// 比"节点 × primitive"少 1，`--scene-asset-probe` 的物体数判据必须失败
// （像素同时会缺一块，但失败**只可能**来自数量断言）。恢复后必须全绿。
constexpr bool kInjectSkipAssetNode = false;

// 单位立方体的 24 个顶点 / 36 个索引。
//
// 【为什么 24 个而不是 8 个】立方体 8 个角，但每个角属于 3 个面，
// 而每个面的颜色不同。顶点色按顶点插值，所以要让棱边颜色锐利，
// 必须每个面各用一套顶点 —— 8 × 3 = 24。
// 所有物体共用这一份索引缓冲。
const float kCubeFaceColors[6][3] = {
    {1.00f, 0.30f, 0.30f},  // -Z 红
    {0.30f, 1.00f, 0.30f},  // +Z 绿
    {0.30f, 0.30f, 1.00f},  // -X 蓝
    {1.00f, 1.00f, 0.30f},  // +X 黄
    {0.30f, 1.00f, 1.00f},  // +Y 青
    {1.00f, 0.30f, 1.00f},  // -Y 品红
};

// 六个面各自的 4 个角（顺序：面内逆时针）
const float kFaceCorners[6][4][3] = {
    {{-0.5f, -0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}},
    {{0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, -0.5f, 0.5f}},
    {{-0.5f, -0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}},
    {{0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}},
    {{-0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, -0.5f}},
    {{-0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f}},
};

const uint32_t kCubeIndices[36] = {
    0,  1,  2,  0,  2,  3,  4,  5,  6,  4,  6,  7,  8,  9,  10, 8,  10, 11,
    12, 13, 14, 12, 14, 15, 16, 17, 18, 16, 18, 19, 20, 21, 22, 20, 22, 23,
};

constexpr uint32_t kCubeIndexCount = 36;

// 材质实例的数量由 `SceneContext::kMaterialInstanceCount` 提供
// （P2c / M6b：16 实例 / 2 PSO / 8-8 分组）。这里不再保留第二个数字 ——
// 数组长度与创建/销毁循环必须读同一个来源。

// 生成"基础色被整体染色"的立方体顶点。
//
// 【为什么把颜色烘进顶点缓冲，而不是走常量缓冲】
// 常量缓冲的结构体必须与 HLSL 侧逐字节一致，加一个颜色字段就要
// 同时改 common.hlsli。而每个物体本来就需要独立的顶点数据
// （16 个立方体 = 18KB，可忽略），所以烘进顶点更简单，
// 也让"每物体一份常量缓冲"这件事保持单一职责。
std::vector<Daedalus::Renderer::StandardVertex>
MakeTintedCube(float tint_r, float tint_g, float tint_b)
{
    std::vector<Daedalus::Renderer::StandardVertex> vertices;
    vertices.reserve(24);
    for (uint32_t face = 0; face < 6; ++face)
    {
        for (uint32_t corner = 0; corner < 4; ++corner)
        {
            Daedalus::Renderer::StandardVertex v{};
            v.position[0] = kFaceCorners[face][corner][0];
            v.position[1] = kFaceCorners[face][corner][1];
            v.position[2] = kFaceCorners[face][corner][2];
            v.color[0] = kCubeFaceColors[face][0] * tint_r;
            v.color[1] = kCubeFaceColors[face][1] * tint_g;
            v.color[2] = kCubeFaceColors[face][2] * tint_b;
            vertices.push_back(v);
        }
    }
    return vertices;
}

Daedalus::RHI::ShaderHandle LoadAndCreateShader(Daedalus::RHI::Device* device,
                                                const char* output_dir,
                                                const char* file_name,
                                                Daedalus::RHI::ShaderStage stage,
                                                const char* debug_name,
                                                const char* entry_point)
{
    const std::string path = std::string(output_dir) + "/" + file_name;
    Daedalus::Shader::LoadedBytecode loaded;
    std::string error;
    if (!Daedalus::Shader::LoadShaderBytecode(path.c_str(), loaded, error))
    {
        std::fprintf(stderr, "[scene] %s\n", error.c_str());
        return {};
    }

    // 按实际识别结果填三种格式，不写 DXIL/DXBC 的二选一 ——
    // 那个二分法在加入 SPIR-V 之后会把第三种误判成 DXBC。
    Daedalus::RHI::ShaderBytecodeFormat format = Daedalus::RHI::ShaderBytecodeFormat::DXIL;
    switch (loaded.format)
    {
        case Daedalus::Shader::BytecodeFormat::RawDxil:
            format = Daedalus::RHI::ShaderBytecodeFormat::DXIL;
            break;
        case Daedalus::Shader::BytecodeFormat::DxcContainer:
            format = Daedalus::RHI::ShaderBytecodeFormat::DXBC;
            break;
        case Daedalus::Shader::BytecodeFormat::Spirv:
            format = Daedalus::RHI::ShaderBytecodeFormat::SPIRV;
            break;
        case Daedalus::Shader::BytecodeFormat::Unknown:
            std::fprintf(stderr, "[scene] '%s' has an unrecognised format\n", path.c_str());
            return {};
    }

    Daedalus::RHI::ShaderDesc shader_desc;
    shader_desc.stage = stage;
    shader_desc.format = format;
    shader_desc.bytecode = loaded.bytes.data();
    shader_desc.size = loaded.bytes.size();
    shader_desc.entry_point = entry_point;
    shader_desc.debug_name = debug_name;
    return device->CreateShader(shader_desc);
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 生命周期
// ─────────────────────────────────────────────────────────────────────

SceneContext::~SceneContext()
{
    // 不在这里收尾：RenderContext 与 Renderer 的约定一致 ——
    // 析构时打印警告而不是假装收尾（设备可能已经销毁）。
    // 真正的收尾在 ShutdownSystems()。
}

bool SceneContext::InitializeScene(const SceneDesc& desc)
{
    // 【为什么参数要单独进来，而不是从命令行直接读】
    // 因为"用哪个后端、着色器扩展名是什么、入口点叫什么"是**驱动方**的
    // 知识，不是场景的。场景只该知道"我要 4x4 个立方体"。
    //
    // 这一步只存参数、不做任何设备工作 —— 设备与窗口的创建要等
    // 宿主调 StartSystems()，因为那时才保证工作目录已设成引擎根
    // （着色器是相对它找的）。
    if (desc.width == 0 || desc.height == 0)
    {
        m_last_error = "SceneDesc has a zero extent";
        std::fprintf(stderr, "[scene] %s\n", m_last_error);
        return false;
    }
    if (desc.grid_size == 0)
    {
        m_last_error = "SceneDesc has grid_size 0";
        std::fprintf(stderr, "[scene] %s\n", m_last_error);
        return false;
    }
    if (desc.shader_output_dir == nullptr)
    {
        m_last_error = "SceneDesc has no shader output directory";
        std::fprintf(stderr, "[scene] %s\n", m_last_error);
        return false;
    }

    m_desc = desc;
    return true;
}

void SceneContext::StartSystems()
{
    Daedalus::EngineRuntimeContext::StartSystems();

    window_system = std::make_unique<Daedalus::GlfwWindow>();

    Daedalus::WindowCreateInfo window_info;
    window_info.width = static_cast<uint16_t>(m_desc.width);
    window_info.height = static_cast<uint16_t>(m_desc.height);
    window_info.title = "Daedalus - scene";
    // ── 【D24：这里本来该设 `is_visible`，我先撤掉了】────────────────
    //
    // 计划是 `window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);`
    // —— 与那 6 个探针一致（默认隐藏）。因为 `SceneContext` 的主要使用者
    // 之一就是自动化（`--scene` 跑 600 帧后回读），而它以前**从不设这个
    // 字段**，于是每次都弹出一个真窗口、抢焦点、挡住桌面。
    //
    // 【但它把一个偶发死锁变成了稳定死锁，实测】
    //
    //     隐藏窗口后 `--scene --scene-resize-* --render-mode threaded`
    //     约 1/3 的概率卡死 —— 探针 15 分钟只用 1.2 秒 CPU、进程有响应、
    //     **没有任何输出、也没有超时**。可见窗口时同一个死锁只是偶发。
    //
    // 【死锁机理（已定位并修复）】
    // 渲染线程可能停在 `EngineRenderContext::ParkUntilResumed()` 里等
    // `m_suspend_condition`；而当时 `StopRenderThread()` 走的是
    // `ReturnAllCredits()` -> `RequestStop()` -> `Join()` —— 它唤醒的是
    // **队列那个条件变量**，不是挂起这个。于是 `Join()` 永远等不到线程退出。
    //
    // 【修法（D24 ②，已落地）】两处原子化：
    //   ① `ParkUntilResumed` 进入等待前在**同一把锁下**复查 stop；
    //   ② `RequestStop()` 之后通知 `m_suspend_condition`。
    // 见 `architecture-refactor-plan.md` §14 与 registry 的 D24 结案行。
    // （P1a 删除信用机制后，这里的 `ReturnAllCredits()` 不再是流程的一部分。）
    //
    // 【在 D24 修好之前不加 `is_visible`】把一个偶发死锁变成稳定死锁
    // 不是改进，只是让症状更响。
    window_system->Initialize(window_info);

    // 【P0-A3：生产方自己维护"上次看到的窗口尺寸"】
    // 原来 `HandleWindowResize` 拿它和 `m_desc.width/height` 比 —— 而
    // `m_desc` 由消费方在 `ApplyResize` 里写，Threaded 下是一次
    // 未同步的跨线程读（N2）。现在这两个值只由生产方读写。
    {
        const std::array<uint16_t, 2> initial_window = window_system->GetWindowSize();
        m_window_width = initial_window[0] != 0 ? initial_window[0] : m_desc.width;
        m_window_height = initial_window[1] != 0 ? initial_window[1] : m_desc.height;
    }

    Daedalus::Renderer::EngineRenderContext::Desc render_desc;
    render_desc.native_window = window_system->GetNativeWindowHandle();
    render_desc.width = m_desc.width;
    render_desc.height = m_desc.height;
    render_desc.api = m_desc.api;
    render_desc.frames_in_flight = 2;
    render_desc.debug_name = "SceneRenderContext";
    render_desc.render_mode = m_desc.render_mode;

    // 清屏色与原场景一致。差一个字节都会让回读计数变化，
    // 所以这个值是搬迁的护栏之一，不要顺手改。
    Daedalus::Renderer::EngineRenderContext::PassDesc pass;
    pass.clear_color[0] = 0.04f;
    pass.clear_color[1] = 0.05f;
    pass.clear_color[2] = 0.07f;
    pass.clear_color[3] = 1.0f;
    pass.clear_depth = 1.0f;
    pass.use_depth = true;
    m_render.SetPassDesc(pass);

    // ── 内容创建回调（T4）────────────────────────────────────────
    //
    // 【为什么必须在 `Initialize` **之前**注册】
    // 因为回调正是在 `Initialize` 内部被调用的 —— 设备建好之后、
    // 帧循环开始之前。注册晚了就等于没注册，而症状是
    // "对象数 0、什么都没画"，不是一条报错。
    //
    // 【搬走的是什么】原来这里是：
    //     m_render.Initialize(render_desc);
    //     if (!CreateShaders() || !CreatePipeline() || !CreateObjects() || !CreateReadback())
    // 那三次 `Create*` 跑在**调用方线程**上，而设备是在 `Initialize` 里
    // （将来的渲染线程）建的 —— 两件事被分到了两条线程。
    // T1 的契约是"设备由谁创建就归谁"，所以正确的顺序是
    // "设备建好之后，由设备的持有者建内容"。
    Daedalus::Renderer::EngineRenderContext::SetupCallbacks setup;
    setup.setup = &SceneContext::OnSetupContent;
    // 【teardown 与 setup 必须成对设，而且必须落在同一处】
    // 见 `engine_render_context.hpp` 里 `TeardownCallback` 的说明：
    // 销毁必须跑在**设备的归属线程**上，所以它只能经回调 ——
    // `ShutdownSystems` 在 Threaded 下跑在主线程，那里的所有权不对。
    setup.teardown = &SceneContext::OnTeardownContent;
    setup.user = this;
    m_render.SetSetupCallbacks(setup);

    // 【尺寸变化的执行回调（D15）】
    // 它由 `RenderOnce` 的开头调用 —— 那是唯一同时满足
    // "在设备归属线程上"与"不在任何命令列表生命周期内"的位置。
    // 见 `engine_render_context.hpp` 里 `ResizeCallback` 的说明。
    m_render.SetResizeCallback(&SceneContext::OnRequestedResize, this);

    if (!m_render.Initialize(render_desc))
    {
        m_last_error = "EngineRenderContext::Initialize failed";
        return;
    }

    // ── 相机 ─────────────────────────────────────────────────────
    //
    // 【位置是 (0,0,-2.6)，不是 (0,0,+2.6)】
    // 它是从接入前的 `MakeViewFromZ(2.6f)` **反推**出来的，不是选的：
    // view = 平移 (0,0,+2.6) 且旋转为单位阵，而 view 空间的 z 在相机前方
    // 为正 ⇒ 相机在世界 z = -2.6、朝 +Z 看。推导写在 camera.hpp 的文件头。
    //
    // 【判据】接进相机前后 `--scene` 的回读必须**逐字节相同**
    // （`43699/877901/0/7`）。所以这里的每一个数字都必须与接入前一致：
    //   fov_y = 1.0 弧度、near = 0.1、far = 100、aspect = width/height
    // 它们就是接入前 `MakePerspective(1.0f, aspect, 0.1f, 100.0f)` 的实参。
    {
        const float eye[3] = {0.0f, 0.0f, -2.6f};
        const float target[3] = {0.0f, 0.0f, 0.0f};
        const float up[3] = {0.0f, 1.0f, 0.0f};
        m_camera.SetLookAt(eye, target, up);
        m_camera.SetPerspective(1.0f, 0.1f, 100.0f);
        m_camera.SetAspect(float(m_desc.width) / float(m_desc.height));

        std::fprintf(stderr,
                     "[scene] camera: eye=(%.2f, %.2f, %.2f) fov_y=%.2f rad near=%.2f far=%.2f "
                     "aspect=%.4f\n",
                     static_cast<double>(m_camera.GetPosition()[0]),
                     static_cast<double>(m_camera.GetPosition()[1]),
                     static_cast<double>(m_camera.GetPosition()[2]),
                     static_cast<double>(1.0f),
                     static_cast<double>(0.1f),
                     static_cast<double>(100.0f),
                     static_cast<double>(float(m_desc.width) / float(m_desc.height)));
    }

    // 【实际尺寸只有这一层知道】
    // `WindowSystem::GetWindowSize()` 报的是初始化时的请求值，而实际生效
    // 的尺寸由渲染上下文持有。说出来，免得"窗口按 1280x720 建的、
    // 但回读尺寸是别的"变成一个需要现场推断的问题。
    std::fprintf(stderr,
                 "[scene] %ux%u, %u objects, %u frame slot(s)\n",
                 m_render.GetWidth(),
                 m_render.GetHeight(),
                 static_cast<unsigned>(m_objects.size()),
                 m_render.GetDevice()->GetCaps().frames_in_flight);

    Daedalus::Renderer::EngineRenderContext::FrameCallbacks callbacks;
    callbacks.build_packet = &SceneContext::OnBuildPacket;
    callbacks.after_pass = &SceneContext::OnAfterPass;
    callbacks.user = this;
    m_render.SetFrameCallbacks(callbacks);

    m_scene_ready = true;
}

void SceneContext::ShutdownSystems()
{
    if (m_render.GetDevice() != nullptr)
    {
        // 【为什么这里**只有**一行，不再自己调 `Renderer::Shutdown()`】
        //
        // 原来这里是两行：
        //     m_render.GetRenderer()->Shutdown();   // ← 已删除
        //     m_render.Shutdown();
        // 注释写着"先网格、后设备，这一条由调用顺序强制"。
        //
        // 那两行**两个模式都错**，而且错法不同（2026-10 架构审计发现）：
        //
        //   Threaded：`m_render.Shutdown()` 内部第一步才是
        //     `StopRenderThread()`（`engine_render_context.cpp:440`），
        //     所以那一行在主线程上、**渲染线程仍然活着**的时候就拆掉了
        //     Renderer —— 它会 `m_meshes.DestroyAll(*m_device)`（32 次设备
        //     销毁）并 `m_pending.clear(); shrink_to_fit()`，而渲染线程此刻
        //     可能正在 `EndPass` 里索引 `m_pending`。**释放它正在读的数组。**
        //     今天不炸只因为 `--scene` 在 600 帧后已不再发包：那是探针的
        //     性质，不是引擎的性质。
        //
        //   Immediate：`m_render.Shutdown()` 内部顺序是
        //     停线程（空操作）→ 尺寸资源 → **`m_renderer.Shutdown()`（:445）**
        //     → 交换链 → **设备（:447）**。也就是说
        //     **`EngineRenderContext` 自己已经保证"网格先于设备"** ——
        //     外面那一行是重复的。
        //
        // 【所以正确的修法是删掉，不是挪到最后】
        // 挪到 `m_render.Shutdown()` 之后会让它跑在**设备已经销毁**之后，
        // 而 `Renderer::Shutdown` 需要 `Device&` 去 Destroy 网格 ——
        // 那是把一个竞态换成一个确定的 UAF。
        // 删掉之后：Threaded 由渲染线程在退出前做掉（`Renderer::Shutdown`
        // 幂等），Immediate 由 `:445` 做掉，两个模式下"网格先于设备"
        // 都由 `EngineRenderContext` 内部强制，不再靠调用方记得。
        m_render.Shutdown();
    }

    if (window_system != nullptr)
    {
        window_system->ShutdownSystem();
    }
    m_scene_ready = false;
}

// ─────────────────────────────────────────────────────────────────────
// 内容创建（T4）
// ─────────────────────────────────────────────────────────────────────

bool SceneContext::OnSetupContent(
    const Daedalus::Renderer::EngineRenderContext::SetupContext& setup, void* user)
{
    return static_cast<SceneContext*>(user)->OnSetupContentImpl(setup);
}

bool SceneContext::OnSetupContentImpl(
    const Daedalus::Renderer::EngineRenderContext::SetupContext& setup)
{
    // ── 【P1c / C6：着色器格式必须由设备回答，而不是上层手填】────────
    //
    // 【修的是什么】`SceneDesc.shader_extension` 一直由调用方（探针 CLI）
    // 按后端手填 "dxil"/"spv" —— 那是后端知识泄漏进上层。现在设备回答
    // "我吃什么字节码"，上层拿它做**校验**；将来 shader_loader 直接用它
    // 选文件，手填字段可以彻底删掉。
    //
    // 【为什么在 setup 回调里校验，而不是 InitializeScene 里】设备在
    // setup 回调那一刻才存在（T4 的顺序），在那之前无法回答这个问题。
    {
        const Daedalus::RHI::ShaderBytecodeFormat device_format =
            setup.device->GetShaderBytecodeFormat();
        const char* expected_extension =
            (device_format == Daedalus::RHI::ShaderBytecodeFormat::SPIRV) ? "spv" : "dxil";
        const char* given_extension =
            m_desc.shader_extension != nullptr ? m_desc.shader_extension : "<null>";
        if (std::strcmp(given_extension, expected_extension) != 0)
        {
            std::fprintf(stderr,
                         "[scene] FAILED: SceneDesc.shader_extension='%s' but the device "
                         "produces '%s' bytecode (P1c/C6: the device is the source of truth)\n",
                         given_extension,
                         expected_extension);
            m_last_error = "shader_extension does not match the device bytecode format";
            return false;
        }
    }

    // 【顺序仍然是 Shaders -> Pipeline -> Objects -> Readback】
    // 与搬迁前逐字相同 —— 这一次改的是**在哪条线程、由谁调用**，
    // 不是创建顺序。判据因此是"像素逐字节不变"。
    //
    // 【设备从参数来，不再从 `m_render.GetDevice()` 取】
    // 后者能拿到同一个指针，但它会让"这个函数依赖设备"这件事
    // 藏在一个全局可达的访问器后面 —— 而在 T5 之后，
    // "从哪儿拿到设备"正是最需要看得见的东西。
    if (setup.device == nullptr || setup.renderer == nullptr)
    {
        m_last_error = "setup context has no device or renderer";
        std::fprintf(stderr, "[scene] FAILED: %s\n", m_last_error);
        return false;
    }

    // 【T4 的判据：内容创建必须在**设备的持有者线程**上】
    //
    // 这不是一句注释里的约定，而是一条能失败的断言 —— 而它现在之所以
    // **必然成立**，是因为回调就是在 `EngineRenderContext::Initialize`
    // 里、紧跟设备创建之后被调的，中间没有任何线程切换的机会。
    //
    // 【为什么值得写】T5 真起渲染线程时，"内容创建跑到主线程去了"
    // 是最可能的失败形态，而它的症状是 RHI 层的线程归属断言（T1）
    // 在**很远的地方**报错、指向某个 `CreateBuffer`。这一句让报错
    // 落在**原因**上：回调被安排错了时机。
    //
    // 设备侧也有同一份断言（`DAEDALUS_REQUIRE_THREAD_AFFINITY`），
    // 所以这里是"提前一步把话说清楚"，不是唯一的防线。
    const Daedalus::ThreadId owner = setup.device->GetRenderOwner();
    const Daedalus::ThreadId here = Daedalus::ThisThreadId();
    std::fprintf(stderr,
                 "[scene] content setup on thread %u (device owner %u, %s)\n",
                 here,
                 owner,
                 (here == owner) ? "same -- T4 holds" : "DIFFERENT");
    if (here != owner)
    {
        m_last_error = "content creation ran on a thread that does not own the device";
        std::fprintf(
            stderr, "[scene] FAILED: %s. See docs/render-thread-design.md §3.6.\n", m_last_error);
        return false;
    }

    return CreateShaders(*setup.device) && CreatePipeline(*setup.device) &&
           CreateObjects(*setup.device) && CreateReadback(*setup.device, setup.swap_chain);
}

// ─────────────────────────────────────────────────────────────────────
// 内容销毁（D08）
//
// 【它补的是什么洞】在这个函数出现之前，`scene_context.cpp` 全文**零个
// `Destroy`** —— 而它建了 10 种 RHI 对象（3 个 shader、1 个 layout、
// 2 条 PSO、2 个材质 CB、1 个材质 BindGroup、每 slot 一个 FrameCB 与
// FrameBindGroup、1 个回读缓冲）以及 16 个网格与 2 个材质登记项。
// 全都在 `RHI::Device::Destroy` 时被兜底释放。
//
// 危险不在于"漏了释放"（设备析构会兜），而在于**兜底让顺序问题隐形**：
// 资源以设备析构的任意顺序释放，而"PSO 在 layout 之前销毁"这类要求
// 在两个后端上表现不同 —— Vulkan 侧没有退役队列，D3D12 侧
// `ReportLiveObjects` 又在资源池析构**之前**跑（所以它永远报存活对象，
// 分不清"应用漏了"与"依赖兜底"）。
//
// 【顺序：从"依赖别人的"到"被别人依赖的"】
// 材质登记项先摘 —— 因为它**引用** PSO/布局/BindGroup（`material.hpp`
// 的那三个句柄）。先摘登记再销毁被引用者，句柄不会出现"指向已释放对象"
// 的中间状态。然后按创建顺序的**逆序**销毁 RHI 对象。
//
// 【网格为什么不在这个函数里销毁 —— 这不是遗漏】
// 因为两个池的所有权规则**有意相反**（`mesh.hpp` 与 `material.hpp`
// 的文件头各写了一次）：
//     `MeshPool::DestroyAll` : 池创建了缓冲，所以池销毁它们 →
//                              `Renderer::Shutdown` 已经做了
//     `MaterialPool::Destroy`: 池什么都没创建，只摘登记项 → 零调用者，
//                              所以由本函数摘
// 两条规则的表现不同，是因为**它们拥有的东西不同**，不是因为不一致。
void SceneContext::OnTeardownContent(
    const Daedalus::Renderer::EngineRenderContext::SetupContext& setup, void* user)
{
    static_cast<SceneContext*>(user)->OnTeardownContentImpl(setup);
}

void SceneContext::OnTeardownContentImpl(
    const Daedalus::Renderer::EngineRenderContext::SetupContext& setup)
{
    using Daedalus::Renderer::MaterialHandle;

    // 【归属判据与创建侧对称】创建时断言了"在设备的持有者线程上"，
    // 销毁必须断言同一件事 —— 而它的必要性更高：在归属者之外销毁
    // 正在被 GPU 引用的资源，Vulkan 侧是 UAF（没有退役队列兜底）。
    const Daedalus::ThreadId owner = setup.device->GetRenderOwner();
    const Daedalus::ThreadId here = Daedalus::ThisThreadId();
    std::fprintf(stderr,
                 "[scene] content teardown on thread %u (device owner %u, %s)\n",
                 here,
                 owner,
                 (here == owner) ? "same -- D08 holds" : "DIFFERENT");

    // ① 材质登记项（摘掉它们对 PSO / 布局 / BindGroup 的引用）
    for (MaterialHandle handle : m_material_sequence)
    {
        setup.renderer->DestroyMaterial(handle);
    }
    m_material_sequence.clear();

    // ② 每帧常量缓冲与它的 BindGroup（按 slot）
    for (uint32_t slot = 0; slot < Daedalus::Renderer::FramePacket::kMaxFrameSlots; ++slot)
    {
        setup.device->Destroy(m_frame_bind_groups[slot]);
        setup.device->Destroy(m_frame_constant_buffers[slot]);
    }

    // ③ 每材质常量缓冲与它的 BindGroup
    for (uint32_t i = 0; i < kMaterialInstanceCount; ++i)
    {
        setup.device->Destroy(m_material_bind_groups[i]);
        setup.device->Destroy(m_material_constant_buffers[i]);
    }

    // ④ 管线与布局（PSO 引用布局，所以 PSO 先）
    setup.device->Destroy(m_pipeline_depth);
    setup.device->Destroy(m_pipeline_tinted);
    setup.device->Destroy(m_pipeline);
    setup.device->Destroy(m_layout);

    // ⑤ 着色器（PSO 引用它们，所以最后）
    setup.device->Destroy(m_ps_tinted);
    setup.device->Destroy(m_ps);
    setup.device->Destroy(m_vs);

    // ⑥ 回读缓冲
    setup.device->Destroy(m_readback_buffer);

    // 【为什么把句柄逐个重置成默认值，而不是整体赋值】
    // 它们是**定长 C 数组**（`BufferHandle[2]` / `[kMaxFrameSlots]`），
    // 数组类型不可赋值。逐个置默认值就够 —— `Handle` 的默认值是
    // `kInvalidIndex`，那正是"无效"的表达。
    for (uint32_t slot = 0; slot < Daedalus::Renderer::FramePacket::kMaxFrameSlots; ++slot)
    {
        m_frame_bind_groups[slot] = {};
        m_frame_constant_buffers[slot] = {};
    }
    for (uint32_t i = 0; i < kMaterialInstanceCount; ++i)
    {
        m_material_bind_groups[i] = {};
        m_material_constant_buffers[i] = {};
        m_material_instances[i] = {};
    }
    m_pipeline_depth = {};
    m_pipeline_tinted = {};
    m_pipeline = {};
    m_layout = {};
    m_ps_tinted = {};
    m_ps = {};
    m_vs = {};
    m_readback_buffer = {};

    // 【网格的句柄在这一层没有单独记】它们记在 `m_objects[i].mesh` 上，
    // 而释放由 `Renderer::Shutdown` 的 `DestroyAll` 完成（它在那之前已经
    // 跑过 —— 见 `EngineRenderContext::Shutdown` 的调用顺序）。
    // 所以这里只把场景对象清空，不逐个 `DestroyMesh`：那会是**第二份**
    // 释放同一批网格的代码，而"同一概念两份实现"正是本项目反复踩的坑。
    m_objects.clear();
    m_index_count = 0;
}

// ─────────────────────────────────────────────────────────────────────
// 资源创建
// ─────────────────────────────────────────────────────────────────────

bool SceneContext::CreateShaders(RHI::Device& device_ref)
{
    Daedalus::RHI::Device* device = &device_ref;

    const std::string vs_file = std::string("cube.vert.hlsl.") + m_desc.shader_extension;
    const std::string ps_file = std::string("cube.frag.hlsl.") + m_desc.shader_extension;
    const std::string ps_tinted_file =
        std::string("cube_tint.frag.hlsl.") + m_desc.shader_extension;

    m_vs = LoadAndCreateShader(device,
                               m_desc.shader_output_dir,
                               vs_file.c_str(),
                               Daedalus::RHI::ShaderStage::Vertex,
                               "SceneVS",
                               m_desc.vs_entry);
    m_ps = LoadAndCreateShader(device,
                               m_desc.shader_output_dir,
                               ps_file.c_str(),
                               Daedalus::RHI::ShaderStage::Pixel,
                               "ScenePS",
                               m_desc.ps_entry);
    // R4c：第二种材质的像素着色器。**顶点着色器共用**上面那个 ——
    // 一个 PSO 由 VS 与 PS 共同决定，所以"同 VS、不同 PS"就够成一个
    // 真实的材质差异，不需要第三份文件。
    m_ps_tinted = LoadAndCreateShader(device,
                                      m_desc.shader_output_dir,
                                      ps_tinted_file.c_str(),
                                      Daedalus::RHI::ShaderStage::Pixel,
                                      "ScenePSTinted",
                                      m_desc.ps_entry);

    if (!m_vs.IsValid() || !m_ps.IsValid() || !m_ps_tinted.IsValid())
    {
        m_last_error = "shader creation failed";
        return false;
    }
    return true;
}

bool SceneContext::CreatePipeline(RHI::Device& device_ref)
{
    Daedalus::RHI::Device* device = &device_ref;

    // 绑定布局：set 0 / binding 1 = **每帧**常量缓冲（相机、时间）
    //
    // 【为什么 binding 是 1 而不是 0】D3D12 的 root constants 没有 register
    // space，而后端把它的 ShaderRegister 写死为 0 —— 于是它占住了扁平的 b0。
    // 常量缓冲放 b0 会和它重叠，症状是 `CreatePipelineLayout` 直接
    // 序列化失败（hr=0x80070057），不是画面不对。见 cube.vert.hlsl 里的长注释。
    Daedalus::RHI::PipelineLayoutDesc layout_desc;
    Daedalus::RHI::BindingSetDesc object_set;
    object_set.set = Daedalus::RHI::BindingSetSlot::kFrame;
    Daedalus::RHI::BindingDesc object_cb;
    object_cb.binding = 1;
    object_cb.type = Daedalus::RHI::BindingType::UniformBuffer;
    object_cb.visibility = Daedalus::RHI::ShaderVisibility::Vertex;
    object_set.bindings.push_back(object_cb);
    layout_desc.sets.push_back(object_set);

    // set 2 / binding 0 = **每材质**常量（tint）。
    //
    // 【binding 是 0，而 set 0 的绑定是 1 —— 两者不冲突】
    // 因为它们在不同的 register space 里：D3D12 的
    // `BindingSetDesc.set = N` 映射成 `DESCRIPTOR_RANGE::RegisterSpace = N`，
    // 所以 set 2 的 binding 0 是 `b0, space2`，与 push constant 占的
    // 扁平 `b0`（root constants 不占 space）互不影响。
    // 这与 set 0 那个"必须退到 b1"是两件事 —— 那条约束只发生在 space0 内。
    //
    // 【可见性是 Pixel】因为读它的只有像素着色器（cube_tint.frag.hlsl）。
    // 声明成 Vertex 也能跑，但那是"声明与实际不符"，而这类不符
    // 在 Vulkan 上会被描述符集布局校验抓出来、在 D3D12 上不会。
    Daedalus::RHI::BindingSetDesc material_set;
    material_set.set = Daedalus::RHI::BindingSetSlot::kMaterial;
    Daedalus::RHI::BindingDesc material_cb;
    material_cb.binding = 0;
    material_cb.type = Daedalus::RHI::BindingType::UniformBuffer;
    material_cb.visibility = Daedalus::RHI::ShaderVisibility::Pixel;
    material_set.bindings.push_back(material_cb);
    layout_desc.sets.push_back(material_set);

    // push constant：**每 draw** 的世界矩阵（`DrawConstants`，80 字节）。
    //
    // 【为什么它在这里而不是在 set 0 里】它每个物体都不同，而 set 0 是每帧的。
    // 这正是"每 draw 变化的小数据走 root constants / push constants"那条
    // 约定 —— 见 common.hlsli 的寄存器空间表。
    //
    // 【80 字节**必须**与 `DrawConstants` 的大小一致】声明少了着色器读到
    // 垃圾，声明多了是浪费 —— 两种都不报错。`SetPushConstants` 那边有
    // 尺寸校验（两个后端都会拒绝越界），但那发生在运行期。
    Daedalus::RHI::PushConstantRange draw_range;
    draw_range.offset = 0;
    draw_range.size = static_cast<uint32_t>(sizeof(Daedalus::Renderer::DrawConstants));
    draw_range.visibility = Daedalus::RHI::ShaderVisibility::Vertex;
    layout_desc.push_constants.push_back(draw_range);

    layout_desc.debug_name = "SceneLayout";
    m_layout = device->CreatePipelineLayout(layout_desc);
    if (!m_layout.IsValid())
    {
        m_last_error = "CreatePipelineLayout failed";
        return false;
    }

    Daedalus::RHI::RenderPipelineDesc pso_desc;
    pso_desc.layout = m_layout;
    pso_desc.vs = m_vs;
    pso_desc.ps = m_ps;
    pso_desc.color_formats[0] = Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM;
    pso_desc.color_count = 1;
    pso_desc.depth_format = Daedalus::RHI::TextureFormat::D32_FLOAT;

    // 布局从 renderer 层取 —— 本文件不手写 location/offset/format。
    // 那曾经是两个探针里各一份的手写副本，而缺陷 15 就出在两份副本不一致上。
    pso_desc.vertex_layout = Daedalus::Renderer::MakeStandardVertexLayout();
    pso_desc.raster = Daedalus::RHI::RasterStateDefault();
    // 【M6a-b：主通道深度只读】prepass 已经写好深度，主通道只测试不写；
    // Vulkan 的深度附件在 READ_ONLY layout 下**不能**同时声明可写 ——
    // 不改成 ReadOnly 时会渲染出全清屏色（实测）。对比度：prepass PSO
    // 保持 `DepthStencilState::Default()`（测试开 + 写开）。
    pso_desc.depth_stencil = Daedalus::RHI::DepthStencilState::ReadOnly();
    pso_desc.blend[0] = Daedalus::RHI::BlendState::Opaque();
    pso_desc.debug_name = "ScenePSO";
    m_pipeline = device->CreateRenderPipeline(pso_desc);
    if (!m_pipeline.IsValid())
    {
        m_last_error = "CreateRenderPipeline failed";
        return false;
    }

    // ── 第二条 PSO（R4c）─────────────────────────────────────────
    //
    // 【它与上面那条只差一个字段：像素着色器】
    // 布局**共用** —— 这是有意的，理由见 scene_context.hpp 里那组成员的说明：
    // 两个材质共用一条布局才是压力更大的形状（错配才有可能被写出来）。
    //
    // 【为什么不用 raster 状态差异来造"第二种材质"】
    // 那也能让画面不同（线框/剔除），但它验不出 **set 2 有没有重绑** ——
    // 而 set 2 正是 R4c 真正要建立的东西。着色器读材质常量才验得出来。
    Daedalus::RHI::RenderPipelineDesc pso_desc_tinted = pso_desc;
    pso_desc_tinted.ps = m_ps_tinted;
    pso_desc_tinted.debug_name = "ScenePSOTinted";
    m_pipeline_tinted = device->CreateRenderPipeline(pso_desc_tinted);
    if (!m_pipeline_tinted.IsValid())
    {
        m_last_error = "CreateRenderPipeline (tinted) failed";
        return false;
    }

    // 【判据：两条 PSO 必须是两个不同的对象】PSO 缓存若键不完整，
    // 第二条会**命中第一条的缓存**并返回同一个句柄 —— 那时"两种材质"
    // 是假的：画面一样，而且切换次数恒为 0。这条断言在 R4c 之前
    // 无从写起（只有一个 PSO 时它恒真）。
    if (m_pipeline == m_pipeline_tinted)
    {
        std::fprintf(stderr,
                     "[scene] FAILED: the two materials got the SAME pipeline handle -- the PSO "
                     "cache key must be missing a field that PSO creation consumes.\n");
        m_last_error = "two materials share one pipeline";
        return false;
    }

    // ── 第三条 PSO（P2 / M6a-b）：depth prepass ────────────────────
    //
    // 【它证明的是"固定功能状态属于 PSO，而不是属于 draw 调用"】
    // 与主 PSO 相比只有两处不同：
    //   * `blend[0].write_mask = 0x0` —— 不写颜色（prepass 只写深度）；
    //   * 深度状态保持 Default（测试开 + 写开），而主通道要改成只读。
    // 着色器与布局**完全相同**，所以它不是"另一套材质"，而是同一条
    // 内容管线在另一个 pass 里的固定功能形态。
    //
    // 【为什么必须是一条独立的 PSO】用主 PSO 假装 prepass 的话，
    // 颜色写并不会关掉 —— "prepass 省掉 color write"这个收益为 0，
    // 而那正是加 prepass 的全部理由。
    Daedalus::RHI::RenderPipelineDesc pso_desc_depth = pso_desc;
    pso_desc_depth.blend[0].write_mask = 0x0;
    pso_desc_depth.depth_stencil = Daedalus::RHI::DepthStencilState::Default();
    pso_desc_depth.debug_name = "ScenePSODepthPrepass";
    m_pipeline_depth = device->CreateRenderPipeline(pso_desc_depth);
    if (!m_pipeline_depth.IsValid())
    {
        m_last_error = "CreateRenderPipeline (depth prepass) failed";
        return false;
    }
    // PSO 缓存键必须区分"写掩码/深度状态"—— 否则第三条会命中第一条，
    // 而那时 prepass 实际上还在写颜色（画面看不出来，KPI 才对得上假值）。
    if (m_pipeline_depth == m_pipeline || m_pipeline_depth == m_pipeline_tinted)
    {
        std::fprintf(stderr,
                     "[scene] FAILED: the depth-prepass PSO reused a material pipeline handle -- "
                     "the PSO cache key ignores blend/depth state.\n");
        m_last_error = "depth prepass PSO shares a material pipeline";
        return false;
    }
    // 注册到 renderer：depth_only pass 会用它，而不是材质自己的 PSO。
    // 这里用 `m_render.GetRenderer()` 而不是构造函数参数 —— `CreatePipeline`
    // 的入参只有 Device，而 Renderer 是本场景持有的渲染上下文的一部分。
    if (Daedalus::Renderer::Renderer* renderer = m_render.GetRenderer())
    {
        renderer->SetDepthPrepassPipeline(m_pipeline_depth);
    }

    // ── 材质：两个（R4c）─────────────────────────────────────────
    //
    // 【这里的形状就是材质系统的定义】一次绘制引用的是"哪个材质"，
    // 而不是分别引用"哪条 PSO / 哪条布局 / 哪份 set 2"。三样东西
    // 只能一起变 —— 所以它们有一个共同的句柄。
    //
    // 【材质 0 的 set 2 是空的，这是有意的】
    // 它的着色器（cube.frag.hlsl）根本不声明 space2，所以那里没有东西可绑。
    // 保留"某个材质的 set 2 可以为空"这条路径是值得的：`MaterialDesc`
    // 允许它，而一个真实引擎里总有只靠顶点色/push constant 着色的材质。
    // 于是 R4c 顺带覆盖了 `BindMaterial` 里那句 `IsValid()` 判断的**两个分支**。
    Daedalus::Renderer::Renderer* renderer = m_render.GetRenderer();

    // ── 【P2c / M6b：16 个材质实例 / 2 条 PSO / 8-8 分组】───────────
    //
    // 实例 0–7：管线 A（un-tinted PS，不声明 space2 → set 2 为空）。
    // 实例 8–15：管线 B（tinted PS），每个实例一份**自己的** set2 常量
    //            缓冲，tint 乘一个 0.85–1.20 的亮度系数（j = 0..7）。
    //            亮度系数改变像素值（于是"实例参数真的被绑上去"可观测），
    //            但各通道比例不变 → 色相桶不变。
    //
    // 【这一段必须排在材质创建之前】`MaterialDesc` 里放的是**已经建好的**
    // 句柄（见 material.hpp 那条所有权规则），顺序反了会登记空句柄 ——
    // 症状是"整个场景什么都不画"，而不是一条指向顺序的报错（R4c 的教训）。
    //
    // 【为什么 set2 每实例一份 CB，而不是共用一个**更新**的 CB】
    // 共用需要每帧写，而写要等"上一帧 GPU 用完"（N-buffering 问题）。
    // 16 份静态 CB 的内存量可忽略，却把"实例参数"变成真正的只读数据 ——
    // 这正是 MaterialInstance 的定义。
    for (uint32_t i = 0; i < kMaterialInstanceCount; ++i)
    {
        const bool tinted = i >= kTintedInstanceFirst;

        Daedalus::Renderer::MaterialDesc material_desc;
        material_desc.layout = m_layout;
        material_desc.pipeline = tinted ? m_pipeline_tinted : m_pipeline;

        if (tinted)
        {
            const uint32_t instance_index = i - kTintedInstanceFirst;
            const float scale = 0.85f + 0.05f * static_cast<float>(instance_index);

            Daedalus::Renderer::MaterialConstants constants{};
            constants.tint[0] = 0.55f * scale;
            constants.tint[1] = 0.78f * scale;
            constants.tint[2] = 1.35f * scale;
            constants.tint[3] = 1.0f;

            Daedalus::RHI::BufferDesc cb;
            cb.size = 256;
            cb.usage =
                Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
            cb.initial_data = &constants;
            cb.debug_name = "MaterialCBInstance";
            m_material_constant_buffers[i] = device->CreateBuffer(cb);
            if (!m_material_constant_buffers[i].IsValid())
            {
                m_last_error = "material instance constant buffer creation failed";
                return false;
            }

            Daedalus::RHI::BindGroupDesc bg;
            bg.layout = m_layout;
            bg.set = Daedalus::RHI::BindingSetSlot::kMaterial;
            bg.debug_name = "MaterialInstanceBindGroup";
            Daedalus::RHI::BindGroupItem item;
            item.binding = 0;  // 与 layout 的 binding 一致（b0, space2）
            item.type = Daedalus::RHI::BindingType::UniformBuffer;
            item.buffer = m_material_constant_buffers[i];
            item.size = 0;
            bg.items.push_back(item);
            m_material_bind_groups[i] = device->CreateBindGroup(bg);
            if (!m_material_bind_groups[i].IsValid())
            {
                m_last_error = "material instance bind group creation failed";
                return false;
            }

            material_desc.material_bind_group = m_material_bind_groups[i];
        }

        // 【名字必须在这里拷贝进池】`MaterialPool::Create` 会构造
        // `std::string name(desc.debug_name)`，所以栈上的名字是安全的；
        // 但设备侧的 `debug_name` 不要用同样的局部数组（不同后端对
        // desc.debug_name 的生命周期要求不同）。
        char material_name[32] = {};
        std::snprintf(material_name, sizeof(material_name), "SceneMaterial%u", i);
        material_desc.debug_name = material_name;

        m_material_instances[i] = renderer->CreateMaterial(material_desc);
        if (!m_material_instances[i].IsValid())
        {
            std::fprintf(stderr, "[scene] FAILED: CreateMaterial(%u) failed\n", i);
            m_last_error = "CreateMaterial (instance) failed";
            return false;
        }
    }

    // 【判据：16 个实例必须是 16 个不同的句柄，但只对应 2+1 条 PSO】
    // 句柄相同说明材质池去重了（不应发生）；管线数多于 2 说明实例化
    // 退化成了"每实例一条 PSO" —— 那正是 M6b 要避免的形状。
    for (uint32_t i = 1; i < kMaterialInstanceCount; ++i)
    {
        if (m_material_instances[i] == m_material_instances[0])
        {
            std::fprintf(stderr,
                         "[scene] FAILED: material instance %u reused handle 0 -- instances are not "
                         "distinct.\n",
                         i);
            m_last_error = "material instances share a handle";
            return false;
        }
    }

    return true;
}

bool SceneContext::CreateObjects(RHI::Device& device_ref)
{
    Daedalus::RHI::Device* device = &device_ref;
    Daedalus::Renderer::Renderer* renderer = m_render.GetRenderer();

    // ── 【P4b / D19：可选的 glTF 实例列表】────────────────────────
    //
    // 默认（`gltf_path == nullptr`）仍走下面的硬编码 16 立方体场景 ——
    // 那是像素基线的载体。资产路径是**另一条**内容创建路径，两条都
    // 产出 `m_objects` + `m_material_sequence`，之后的生产/消费代码
    // 完全相同（这正是"内容与渲染解耦"的可检验形式）。
    //
    // 【P4b 修过的一个真实缺陷】最初这里写的是 `return CreateObjectsFromGltf(...)`，
    // 于是资产分支**提前返回**，跳过了函数尾部"每帧常量缓冲 + set 0 bind group"
    // 的创建 —— 症状是资产场景 draw_calls/passes/PSO 统计全都正常，但整屏
    // 只有清屏色（view_proj 是垃圾，几何被裁光）。统计正常 + 像素全空这个
    // 组合就是"set 0 没绑上"的特征。现在两条内容路径都**汇合**到同一段
    // 尾部初始化，分支只决定"物体从哪来"。
    const uint32_t frames_in_flight = device->GetCaps().frames_in_flight;
    if (frames_in_flight < 1 || frames_in_flight > 2)
    {
        // 与 RenderObject 的槽位上限一致（FramePacket::kMaxFrameSlots 是 4）。
        // 超出时立刻说清楚，而不是越界写。
        std::fprintf(stderr,
                     "[scene] FAILED: unexpected frames_in_flight=%u (this scene supports 1..2)\n",
                     frames_in_flight);
        m_last_error = "unexpected frames_in_flight";
        return false;
    }

    if (m_desc.gltf_path != nullptr)
    {
        if (!CreateObjectsFromGltf(device_ref))
        {
            return false;
        }
    }
    else
    {

    // ── 共享索引缓冲：**已删除（R4b）** ──────────────────────────
    //
    // 这里原来额外建一份 36 个索引的缓冲，专门给
    // `RenderObject::index_buffer_override` 用 —— 因为 `Mesh` 假设
    // VB 与 IB 成对，而本场景的直觉是"一个 IB 配 16 个 VB"。
    //
    // 实测发现那个前提是错的：**每个 mesh 本来就自带一份 IB**
    // （下面 `mesh_desc.indices = kCubeIndices`），所以共用那份是第 17 份。
    // 口子避免的重复根本不存在 —— 它只是让 16 份相同的索引数据里有一份被选中。
    //
    // 现在一个网格 = 一份完整几何，与 `Mesh` 的定义一致。
    // 代价是 16 × 36 × 4 = 2304 字节的重复索引数据。
    m_index_count = kCubeIndexCount;

    const uint32_t grid_size = m_desc.grid_size;
    const uint32_t object_count = grid_size * grid_size;

    m_objects.reserve(object_count);
    m_material_sequence.reserve(object_count);
    // 16 个材质实例按"8 个 un-tinted + 8 个 tinted"分组分配，每个物体
    // 拿到**不同**实例；棋盘格保持相邻提交交替管线（判据需要 15 次
    // 提交顺序转移，排序才有的可压）。
    uint32_t next_untinted_instance = 0;
    uint32_t next_tinted_instance = kTintedInstanceFirst;
    for (uint32_t i = 0; i < object_count; ++i)
    {
        const float u = float(i % grid_size) / float(grid_size == 1 ? 1 : grid_size - 1) - 0.5f;
        const float v = float(i / grid_size) / float(grid_size == 1 ? 1 : grid_size - 1) - 0.5f;

        // 每个物体一个色相，便于分辨
        const float hue = float(i) / float(object_count == 0 ? 1 : object_count);
        const float r = 0.5f + 0.5f * std::sin(hue * 6.2831853f);
        const float g = 0.5f + 0.5f * std::sin(hue * 6.2831853f + 2.09f);
        const float b = 0.5f + 0.5f * std::sin(hue * 6.2831853f + 4.19f);

        const std::vector<Daedalus::Renderer::StandardVertex> vertices = MakeTintedCube(r, g, b);

        SceneObject object{};
        object.phase = float(i) * 0.4f;
        object.layout_u = u;
        object.layout_v = v;
        // P4b：每个物体自己的索引数 / 稳定身份。硬编码场景里索引数都相同，
        // 但 glTF 的 primitive 可以不同 —— 字段口径从一开始就统一。
        object.index_count = kCubeIndexCount;
        object.persistent_id = i;

        // ── 材质实例按棋盘格分配（P2c / M6b）─────────────────────
        //
        // 【为什么仍是棋盘格】它让相邻提交交替使用两条管线，于是
        // "提交顺序的管线转移"= 15 —— 排序要证明的正是把它压到 1。
        // 每个物体拿到的是**不同的材质实例**（16 个），而管线只有 2 条：
        // 这正是 M6b 的 16 instances / 2 PSO / 8-8 分组的形状。
        const uint32_t row = i / grid_size;
        const uint32_t col = i % grid_size;
        const bool tinted = ((row + col) & 1u) != 0;
        uint32_t instance_index = 0;
        if constexpr (kInjectMaterialInstanceCollapse)
        {
            instance_index = 0;  // 注入：所有物体共用实例 0
        }
        else
        {
            instance_index =
                tinted ? next_tinted_instance++ : next_untinted_instance++;
        }
        object.material = m_material_instances[instance_index];

        Daedalus::Renderer::MeshDesc mesh_desc;
        mesh_desc.vertices = vertices.data();
        mesh_desc.vertex_bytes = vertices.size() * sizeof(Daedalus::Renderer::StandardVertex);
        mesh_desc.layout = Daedalus::Renderer::MakeStandardVertexLayout();
        mesh_desc.indices = kCubeIndices;
        // 【36 写死而不是 sizeof/sizeof】后者在数组退化成指针时会静默算错
        // （sizeof 变成指针大小，得到 2），而两种写法都不报错。
        mesh_desc.index_count = kCubeIndexCount;
        mesh_desc.debug_name = "SceneCube";
        object.mesh = renderer->CreateMesh(*device, mesh_desc);
        if (!object.mesh.IsValid())
        {
            m_last_error = "CreateMesh failed";
            return false;
        }

        m_objects.push_back(object);
        m_material_sequence.push_back(object.material);
    }
    }  // else: hardcoded grid scene

    // ── 每帧常量：**一个 slot 一份，全场景共用** ─────────────────
    //
    // 【R4a 之后这里从"每物体每 slot 一份"变成"每帧每 slot 一份"】
    //
    // 原来是 16 个物体 × 2 个 slot = 32 份缓冲与 32 个 BindGroup，
    // 因为每个物体把自己的世界矩阵写在 set 0 里。那让 set 0 不再是
    // "每帧"的 —— 而材质需要 set 2，每物体的数据没有地方去。
    //
    // 现在世界矩阵走 push constant（`DrawConstants`），set 0 只剩
    // 相机、时间这些**整个 pass 共用**的东西，所以一份就够。
    //
    // 【为什么仍然要按 frames_in_flight 分槽】
    // 不是因为"每物体"，而是因为 CPU 可以领先 GPU 一帧：写第 N 帧的
    // 这一份时，GPU 可能还在读第 N-1 帧用过的**同一块**缓冲。
    // 症状是画面偶尔闪一下，而且只在 CPU 恰好跑得快时出现。
    {
        Daedalus::RHI::BufferDesc cb;
        cb.size = 256;
        cb.usage = Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
        cb.debug_name = "FrameCB";

        for (uint32_t slot = 0; slot < frames_in_flight; ++slot)
        {
            m_frame_constant_buffers[slot] = device->CreateBuffer(cb);

            Daedalus::RHI::BindGroupDesc bg;
            bg.layout = m_layout;
            bg.set = Daedalus::RHI::BindingSetSlot::kFrame;
            bg.debug_name = "FrameBindGroup";
            Daedalus::RHI::BindGroupItem item;
            item.binding = 1;  // 与 layout 的 binding 一致；见 CreatePipeline 里的说明
            item.type = Daedalus::RHI::BindingType::UniformBuffer;
            item.buffer = m_frame_constant_buffers[slot];
            item.size = 0;
            bg.items.push_back(item);
            m_frame_bind_groups[slot] = device->CreateBindGroup(bg);

            if (!m_frame_constant_buffers[slot].IsValid() || !m_frame_bind_groups[slot].IsValid())
            {
                m_last_error = "frame constant buffer or bind group creation failed";
                return false;
            }
        }
    }

    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 【P4b / D19】从 glTF 实例列表创建物体
//
// 【为什么它复用同一批材质实例】内容侧只描述"哪些实例、什么 TRS、哪个
// primitive"；材质仍然来自 `CreatePipeline` 建好的 16 个材质实例。
// 于是资产加载不会在渲染器里多出一条分支 —— `--scene` 与
// `--scene-asset-probe` 走的是同一段生产/消费代码。
//
// 【persistent_id 取什么】节点序号 + primitive 序号（打包成一个稳定的
// 32 位 id）。它在不同帧之间不变，是"同一实例"的唯一依据。
// ─────────────────────────────────────────────────────────────────────
bool SceneContext::CreateObjectsFromGltf(RHI::Device& device_ref)
{
    m_asset_mode = true;
    Daedalus::Renderer::Renderer* renderer = m_render.GetRenderer();

    Daedalus::Resource::GltfAsset asset;
    if (!Daedalus::Resource::LoadGltfFile(
            m_desc.gltf_path, asset, m_asset_error, sizeof(m_asset_error)))
    {
        std::fprintf(stderr,
                     "[scene] FAILED to load glTF '%s': %s\n",
                     m_desc.gltf_path,
                     m_asset_error);
        m_last_error = "glTF load failed";
        return false;
    }

    uint32_t instance = 0;
    for (uint32_t node_index = 0; node_index < asset.nodes.size(); ++node_index)
    {
        const Daedalus::Resource::GltfNode& node = asset.nodes[node_index];
        if (kInjectSkipAssetNode && node_index == 0) { continue; }  // P4b 注入（默认关闭）
        if (node.mesh == Daedalus::Resource::GltfNode::kNoMesh || node.mesh >= asset.meshes.size())
        {
            continue;
        }
        const Daedalus::Resource::GltfMesh& mesh = asset.meshes[node.mesh];
        for (uint32_t p = 0; p < mesh.primitive_count; ++p)
        {
            const Daedalus::Resource::GltfPrimitive& primitive =
                asset.primitives[mesh.first_primitive + p];
            if (primitive.vertex_count == 0 ||
                primitive.positions.size() != static_cast<size_t>(primitive.vertex_count) * 3)
            {
                m_last_error = "glTF primitive has no POSITION data";
                return false;
            }

            std::vector<Daedalus::Renderer::StandardVertex> vertices(primitive.vertex_count);
            for (uint32_t v = 0; v < primitive.vertex_count; ++v)
            {
                Daedalus::Renderer::StandardVertex& vertex = vertices[v];
                vertex.position[0] = primitive.positions[v * 3 + 0];
                vertex.position[1] = primitive.positions[v * 3 + 1];
                vertex.position[2] = primitive.positions[v * 3 + 2];
                if (primitive.colors.size() == static_cast<size_t>(primitive.vertex_count) * 4)
                {
                    vertex.color[0] = primitive.colors[v * 4 + 0];
                    vertex.color[1] = primitive.colors[v * 4 + 1];
                    vertex.color[2] = primitive.colors[v * 4 + 2];
                }
                else
                {
                    vertex.color[0] = 1.0f;
                    vertex.color[1] = 1.0f;
                    vertex.color[2] = 1.0f;
                }
            }

            std::vector<uint32_t> indices = primitive.indices;
            if (indices.empty())
            {
                indices.resize(primitive.vertex_count);
                for (uint32_t v = 0; v < primitive.vertex_count; ++v)
                {
                    indices[v] = v;
                }
            }

            Daedalus::Renderer::MeshDesc mesh_desc;
            mesh_desc.vertices = vertices.data();
            mesh_desc.vertex_bytes =
                vertices.size() * sizeof(Daedalus::Renderer::StandardVertex);
            mesh_desc.layout = Daedalus::Renderer::MakeStandardVertexLayout();
            mesh_desc.indices = indices.data();
            mesh_desc.index_count = static_cast<uint32_t>(indices.size());
            mesh_desc.index32 = true;
            mesh_desc.debug_name = "GltfPrimitive";

            SceneObject object{};
            object.mesh = renderer->CreateMesh(device_ref, mesh_desc);
            if (!object.mesh.IsValid())
            {
                m_last_error = "CreateMesh (glTF) failed";
                return false;
            }
            object.index_count = static_cast<uint32_t>(indices.size());
            object.persistent_id = (node_index << 5) | p;
            object.use_static_transform = true;
            for (uint32_t c = 0; c < 3; ++c)
            {
                object.translation[c] = node.translation[c];
                object.scale[c] = node.scale[c];
            }
            for (uint32_t c = 0; c < 4; ++c)
            {
                object.rotation[c] = node.rotation[c];
            }
            object.material = m_material_instances[instance % kMaterialInstanceCount];            if (instance == 0)
            {
                std::fprintf(stderr, "[debug] first asset vertex=(%.3f,%.3f,%.3f) color=(%.3f,%.3f,%.3f) indices=%zu count=%u\n",
                             vertices[0].position[0], vertices[0].position[1], vertices[0].position[2],
                             vertices[0].color[0], vertices[0].color[1], vertices[0].color[2],
                             indices.size(), object.index_count);
            }

            // TEMP DEBUG: keep vertex/index memory alive (test deferred-upload hypothesis)
            static std::vector<std::vector<Daedalus::Renderer::StandardVertex>> s_vertices;
            static std::vector<std::vector<uint32_t>> s_indices;
            s_vertices.push_back(vertices);
            s_indices.push_back(indices);
            m_objects.push_back(object);
            m_material_sequence.push_back(object.material);
            ++instance;
        }
    }

    if (m_objects.empty())
    {
        std::fprintf(stderr, "[scene] FAILED: glTF '%s' produced zero drawable instances\n",
                     m_desc.gltf_path);
        m_last_error = "glTF produced no instances";
        return false;
    }

    std::fprintf(stderr,
                 "[scene] glTF: '%s' -> %zu instance(s), %u material instance(s) (persistent_id from nodes)\n",
                 m_desc.gltf_path,
                 m_objects.size(),
                 instance);
    return true;
}

bool SceneContext::CreateReadback(RHI::Device& device_ref, RHI::SwapChainHandle swap_chain)
{
    Daedalus::RHI::Device* device = &device_ref;

    Daedalus::RHI::TextureCopy region;
    region.width = m_desc.width;
    region.height = m_desc.height;
    region.depth = 1;
    region.dst_offset = 0;
    // 【交换链句柄是**参数**，不是 `m_render.GetSwapChain()`（T4）】
    // 后者能拿到同一个句柄，但它把"回读的是哪条交换链"藏进了
    // `m_render` 的状态里。做成参数之后，这个依赖在签名上看得见 ——
    // 而它正是"内容创建需要什么"的一部分。
    region.texture = device->GetCurrentBackBuffer(swap_chain);

    const Daedalus::RHI::TextureCopyRequirements requirements =
        device->QueryTextureCopyRequirements(region);

    Daedalus::RHI::BufferDesc desc;
    desc.usage = Daedalus::RHI::BufferUsage::CpuWritable | Daedalus::RHI::BufferUsage::CopyDst;
    desc.size = requirements.total_bytes;
    desc.debug_name = "SceneReadback";
    m_readback_buffer = device->CreateBuffer(desc);
    if (!m_readback_buffer.IsValid())
    {
        m_last_error = "readback buffer creation failed";
        return false;
    }

    m_readback_region = region;
    m_readback_region.dst_buffer = m_readback_buffer;
    m_readback_ready = true;
    return true;
}

bool SceneContext::HandleWindowResize()
{
    // 【这个函数补的是"没有任何一层负责"（D15）】
    //
    // 三块拼图里已经有两块现成，缺的是**把它们接起来的那一块**：
    //   * `WindowSystem::GetWindowSize()`  —— 现在实时问平台（本轮修的）
    //   * `EngineRenderContext::Resize()`  —— 早就能重建，但**零调用者**
    //   * 场景自己的 `m_desc` 与回读缓冲 —— 它们按**旧尺寸**分配，
    //     而回读缓冲的尺寸必须与后备缓冲一致，否则 `m_readback_region`
    //     会指向一块比它小的缓冲
    //
    // 【为什么尺寸取自窗口，而不是取自 `m_render`】
    // 因为"窗口现在是多大"是窗口的事实。`m_render` 的 `m_width/m_height`
    // 是**交换链**的尺寸 —— 它是结果，不是原因。用结果当原因会让这个
    // 函数在重建失败之后永远认为"已经同步了"。
    if (!m_scene_ready || window_system == nullptr)
    {
        return false;
    }

    const std::array<uint16_t, 2> window_size = window_system->GetWindowSize();
    const uint32_t width = window_size[0];
    const uint32_t height = window_size[1];

    // 【P0-A3：0x0 不是"一个 resize 请求"】最小化时 framebuffer 就是 0x0，
    // `Resize` 也会拒绝它；把它当成"变了"只会产生一条无意义的意图。
    if (width == 0 || height == 0)
    {
        return false;
    }

    // 尺寸没变 —— 这是**绝大多数帧**的情形，所以它必须便宜。
    //
    // 【P0-A3：与生产方自己的记账比，不读 m_desc】`m_desc` 属于消费方
    // 的实际尺寸记账；生产方读它 = 跨线程竞争（N2）。
    if (width == m_window_width && height == m_window_height)
    {
        return false;
    }

    // ── 分模式：谁能碰设备，谁就负责重建 ─────────────────────────
    //
    // 【这一条是本轮实测撞出来的，不是设计出来的】
    // 第一版让这个函数无条件直接调 `m_render.Resize()`，于是：
    //   `Immediate` ✅ 一切正常
    //   `Threaded`  ❌ 两个后端以不同方式拒绝：
    //       D3D12 ：`ResizeBuffers failed (hr=0x887A0005)` —— 主线程在
    //               销毁渲染线程仍在用的后备缓冲（命令队列有存活引用）
    //       Vulkan：`[thread] MISUSE: GetCurrentBackBuffer ran on thread 1,
    //               but this device is owned by thread 2` —— 归属守卫直接拒绝
    //
    // `Resize` 会 `WaitIdle` + `ResizeSwapChain` + 重建深度缓冲，**全是
    // 设备操作**，所以它只能跑在设备的归属线程上。`Immediate` 下那就是
    // 调用方线程，可以当场做；`Threaded` 下是渲染线程，所以这里只能
    // **记下意图**，由消费侧在执行时读走。
    //
    // 【为什么不是"等在下一帧生效"这么简单就完了】
    // 因为在 Threaded 下这个函数跑在主线程，而 `m_desc` 的更新、回读缓冲
    // 的重建也都必须发生在重建**成功之后** —— 那件事发生在渲染线程上。
    // 所以 `m_desc` 与回读由 `ApplyPendingResize()` 在消费侧更新
    // （见那里的说明），而这个函数只负责"发现"与"表达意图"。
    if (m_desc.render_mode == Daedalus::Renderer::RenderMode::Threaded)
    {
        m_pending_width = width;
        m_pending_height = height;
        m_window_width = width;
        m_window_height = height;
        return true;  // 意图已记录 —— 是否生效由消费侧的日志说了算
    }

    // Immediate：当场做。
    //
    // 【为什么把"渲染上下文拒绝重建"当成"没变"】
    // `Resize` 在三种情况下返回 false：未初始化、宽或高为 0、尺寸相同。
    // 前两种都意味着**现在不该重建**（最小化时 framebuffer 就是 0x0），
    // 而第三种到不了这里。所以直接返回 —— 不更新记账，
    // 于是下一帧会再问一次，窗口恢复大小时自然接上。
    const bool resized = ApplyResize(width, height);
    if (resized)
    {
        m_window_width = width;
        m_window_height = height;
    }
    return resized;
}

bool SceneContext::ApplyResize(uint32_t width, uint32_t height)
{
    // 【这个函数是"重建"的全部内容，两个模式与两个调用点共用它】
    // 它**必须是设备归属线程上执行的** —— 见 `HandleWindowResize` 里
    // 那段实测记录（主线程直接调会让 D3D12 的 ResizeBuffers 失败，
    // 并让 Vulkan 的归属守卫拒绝）。
    //
    // 调用点：
    //   `Immediate` → `HandleWindowResize` 直接调（调用方就是归属线程）
    //   `Threaded`  → `ApplyPendingResize` 从 `RenderOnce` 里调
    //                 （那里跑在渲染线程上）
    if (!m_render.Resize(width, height))
    {
        return false;
    }

    // 【顺序：先把 desc 改成新尺寸，再重建回读缓冲】
    // 因为 `CreateReadback` 自己从 `m_desc` 取区域尺寸 —— 反过来的话
    // 它会按**旧**尺寸建一块缓冲，而交换链已经是新的了。
    //
    // 【但旧值必须先存下来，否则打点会恒真】
    // 第一版直接在打印里读 `m_desc.width`，而那时它**已经被改成新值** ——
    // 于是那行日志永远是 `800x450 -> 800x450`，看起来像"什么都没变"。
    // 一个"看不出变化"的打点比没有打点更糟：它会让人以为尺寸没变过。
    const uint32_t old_width = m_desc.width;
    const uint32_t old_height = m_desc.height;

    // ── 【P0-A3：实际尺寸以交换链为准，不以请求为准】────────────────
    //
    // D3D12 听请求、Vulkan 听 surface（`ue-and-modern-api-correspondence.md`
    // §八 第 2 条）。原实现把请求值直接写进 `m_desc` —— 在 Vulkan 上
    // 这会让"实际尺寸"成为一个假事实，而 `FrameContext` 与投影都信它。
    const uint32_t actual_width = m_render.GetWidth();
    const uint32_t actual_height = m_render.GetHeight();
    m_desc.width = actual_width != 0 ? actual_width : width;
    m_desc.height = actual_height != 0 ? actual_height : height;

    // ── 【P0-A3：resize 之后必须更新投影的 aspect（N1）】────────────
    //
    // 原来 `SetAspect` 只在 `StartSystems` 里调一次，`ApplyResize` 只改
    // `m_desc`。指纹：800x450 与 800x600 的几何覆盖率**都是 4.74%** ——
    // 比例没变，说明投影仍在用 16:9。拉伸在静止画面上不容易被看出来，
    // 所以必须有断言（探针里读 `GetCameraAspect()` 与回读尺寸比）。
    if (m_desc.height != 0)
    {
        m_camera.SetAspect(static_cast<float>(m_desc.width) / static_cast<float>(m_desc.height));
    }

    if (m_render.GetDevice() != nullptr)
    {
        if (!CreateReadback(*m_render.GetDevice(), m_render.GetSwapChain()))
        {
            // 【失败要报，但不算致命】画面仍然是对的，只是回读读不到 ——
            // 而回读是验证路径，不是渲染路径。把它说清楚，
            // 否则症状是"像素签名突然全零"，指向完全无关的地方。
            //
            // （`m_last_error` 是 `const char*`，默认 "none" —— 它**不是**
            //   std::string，所以没有 `.empty()`。）
            std::fprintf(stderr,
                         "[scene] resize to %ux%u succeeded but the READBACK buffer could not be "
                         "recreated (%s). Rendering continues; readback will be wrong.\n",
                         width,
                         height,
                         m_last_error);
        }
    }

    // 【打点：它是判据的一半】
    // 另一半在验收脚本里断言的"回读尺寸 == 新尺寸"上。数字必须来自
    // **重建之后**（也就是 `m_render.GetWidth()`），而不是来自调用方的
    // 请求 —— 后者验的是"我请求了"，不是"它生效了"。
    //
    // 【它同时说明"在哪条线程上生效"】Threaded 下这行只可能由渲染线程
    // 打出来 —— 于是"尺寸变化真的在归属线程上执行了"这件事在日志里
    // 可见，而不需要读代码。
    std::fprintf(stderr,
                 "[scene] resized: %ux%u -> %ux%u (swap chain reports %ux%u; aspect=%.4f; "
                 "readback recreated; applied on thread %u)\n",
                 old_width,
                 old_height,
                 width,
                 height,
                 actual_width,
                 actual_height,
                 static_cast<double>(m_camera.GetAspect()),
                 Daedalus::ThisThreadId());
    return true;
}

void SceneContext::OnRequestedResize(uint32_t width, uint32_t height, void* user)
{
    static_cast<SceneContext*>(user)->OnRequestedResizeImpl(width, height);
}

void SceneContext::OnRequestedResizeImpl(uint32_t width, uint32_t height)
{
    // 【这个函数由 `RenderOnce` 的开头调用 —— 那是唯一正确的时机】
    // 三条约束同时被满足的地方只有它：
    //   ① 在设备的归属线程上（`RenderOnce` 整个跑在消费线程上）
    //   ② 不在任何命令列表的生命周期内（上一帧的刚在 `EndFrame` 提交并丢弃，
    //      这一帧的还没取）
    //   ③ 由内容侧执行（本类持有渲染上下文与回读缓冲）
    //
    // 详见 `engine_render_context.hpp` 里 `ResizeCallback` 的说明，
    // 以及 `OnAfterPass` 顶部那段"试过错位置"的记录。
    //
    // 【`width/height` 是参数，不是从 `m_pending_*` 读的】
    // 它们来自**包**（生产方在那一帧发现的尺寸）。参数化之后，这个函数
    // 与"意图存在哪里"解耦 —— 而 `m_pending_*` 只是生产侧的表达方式。
    if (width == 0 || height == 0)
    {
        return;
    }

    // 意图已经被执行，清掉它 —— 否则下一帧会重复重建（而 `Resize`
    // 对"尺寸相同"会返回 false，所以不会死循环，但那是一次无谓的尝试）。
    //
    // 【P0-A3：这里已经不再清 `m_pending_*`】本函数跑在消费侧（渲染线程），
    // 而 `m_pending_*` 现在**只由生产方读写**（见 scene_context.hpp 的
    // 所有权说明）。清理由生产方在把意图拷进帧包之后完成。
    //
    // 【失败不重试，下一帧重新发现】
    // `Resize` 返回 false 的两种情形（未初始化、零尺寸）都意味着
    // "现在不该重建"，而下一帧 `HandleWindowResize` 会重新发现尺寸
    // 仍然不同并再次记下意图 —— 所以这里丢掉是安全的。
    ApplyResize(width, height);
}

// ─────────────────────────────────────────────────────────────────────
// 每帧
// ─────────────────────────────────────────────────────────────────────

void SceneContext::Update(float /*delta_time*/)
{
    if (!m_scene_ready)
    {
        return;
    }

    // 【顺序不能反：先按当前帧号算时间，再推进帧号】
    //
    // 这一条是搬迁时实测撞出来的。原来 `scene.cpp` 的写法是
    // "循环开头用 frame_index 算时间，循环末尾 ++frame_index"，
    // 而 frame_index **从 0 开始** —— 所以第 600 帧用的是索引 599，
    // 时间 599/200 = 2.995 s。
    //
    // 我第一版写成"先自增、再算时间"，于是第 600 帧用的是 600/200 = 3.0 s。
    // 差的这一个步长让画面变了 144 个像素（43699 -> 43555）——
    // 数值很小，很容易被当成"搬迁本来就会有细微差别"而放过去。
    //
    // 但动画是**确定性**的，所以任何差异都必然是某个具体原因造成的，
    // 不存在"正常的细微差别"。找到它比解释它便宜。
    m_simulated_time =
        static_cast<float>(static_cast<double>(m_frame_index) * kSimulatedFrameSeconds);
    ++m_frame_index;
}

void SceneContext::Render()
{
    if (!m_scene_ready)
    {
        return;
    }

    // 【尺寸检查必须在生产之前】（D15）
    //
    // `Immediate` 下这一句会**当场**重建（调用方就是设备归属线程），
    // 于是紧接着的生产与消费都按新尺寸走 —— 顺序天然正确。
    // `Threaded` 下它只记下意图，而意图经帧包传到消费侧执行。
    //
    // 【为什么放在这里而不是让调用方记得调】它紧挨着"用这个尺寸生产"
    // 那一步，所以"忘了调"的后果（画面冻在旧尺寸上）在代码上是显眼的。
    // `probe/scene.cpp` 与将来的 `Engine::Run` 都只需每帧调 `Render()`。
    HandleWindowResize();

    m_render.RenderFrame();
}

Daedalus::Renderer::Mat4 SceneContext::ComputeWorldMatrix(const SceneObject& object,
                                                          float time) const
{
    // 【P4b：glTF 实例用静态 TRS】与硬编码场景的动画矩阵**互斥**：
    // 旧路径一个浮点运算都不多，所以四组合签名逐位不变。
    if (object.use_static_transform)
    {
        return Daedalus::Renderer::MakeTRS(object.translation, object.rotation, object.scale);
    }

    const float angle = time * 0.7f + object.phase;
    const float bob = 0.12f * std::sin(time * 1.5f + object.phase);

    return Daedalus::Renderer::Multiply(
        Daedalus::Renderer::Multiply(Daedalus::Renderer::MakeRotationY(angle, 0.28f),
                                     Daedalus::Renderer::MakeRotationX(angle * 0.6f)),
        Daedalus::Renderer::MakeTranslation(object.layout_u * 1.15f,
                                            object.layout_v * 1.15f + bob,
                                            -0.35f * std::cos(time * 0.9f + object.phase)));
}

void SceneContext::OnBuildPacket(Daedalus::Renderer::FramePacket& packet, void* user)
{
    static_cast<SceneContext*>(user)->OnBuildPacketImpl(packet);
}

void SceneContext::OnBuildPacketImpl(Daedalus::Renderer::FramePacket& packet)
{
    // 【这个函数里一个设备调用都没有 —— 那是硬约束】
    //
    // 见 engine_render_context.hpp 里回调的说明：生产方一旦需要设备
    // （哪怕只是 `GetFrameIndex()`），生产就被钉死在设备的持有者线程上，
    // 而渲染线程的意义正是把生产与设备分开。
    //
    // 所以这里只做两件事：从场景的**纯数据**里取值、算矩阵。
    // `m_render.GetDevice()` 在下面出现一次都不行。

    // ── 尺寸变化请求（D15，Threaded）──────────────────────────────
    //
    // 【为什么在包里传，而不是生产方直接调 `Resize`】
    // 因为 `Resize` 全是设备操作，而 Threaded 下设备属于渲染线程。
    // 直接调会被两个后端以不同方式拒绝（实测，见 `HandleWindowResize`
    // 里那段记录）。包里传的是**意图**，执行在消费侧 ——
    // 这与本函数"一个设备调用都没有"的硬约束是同一条。
    //
    // 【为什么 0 表示"没有请求"】因为"改成 0x0"不是一个有意义的请求
    // （`Resize` 自己也会拒绝它），所以 0 可以安全地当作空值。
    // 位置在函数**最前面**：它描述的是"这一帧整体怎么跑"，
    // 而不是"画什么" —— 与后面那些 per-object 的数据不同层。
    packet.requested_width = m_pending_width;
    packet.requested_height = m_pending_height;

    // 【P0-A3：生产方自己清意图】它是唯一读写 `m_pending_*` 的线程。
    // 若留给消费方清，Threaded 下就是跨线程写（N2 的原始形态）。
    m_pending_width = 0;
    m_pending_height = 0;

    // ── 每帧全局（set 0）─────────────────────────────────────────
    //
    // 相机与时间。**整个 pass 共用一份** —— 2026-09 之前这里每个物体
    // 各写一份，因为当时世界矩阵被塞在 set 0 里。
    packet.frame.view_proj = m_camera.GetViewProjection();
    packet.frame.camera_position[0] = m_camera.GetPosition()[0];
    packet.frame.camera_position[1] = m_camera.GetPosition()[1];
    packet.frame.camera_position[2] = m_camera.GetPosition()[2];
    packet.frame.time_seconds = m_simulated_time;

    // 缓冲与绑定：每 slot 一份。生产方只**填句柄**，写数据的是消费方 ——
    // 因为写哪一份取决于 slot，而那只有调过 BeginFrame 之后才知道。
    for (uint32_t s = 0; s < Daedalus::Renderer::FramePacket::kMaxFrameSlots; ++s)
    {
        packet.frame_constant_buffers[s] = m_frame_constant_buffers[s];
        packet.frame_bind_groups[s] = m_frame_bind_groups[s];
    }

    // ── 每个物体 ─────────────────────────────────────────────────
    for (const SceneObject& object : m_objects)
    {
        // 满了就停 —— `AddObject` 会记下丢了多少，由宿主统一报出来。
        Daedalus::Renderer::RenderObject* slot = packet.AddObject();
        if (slot == nullptr)
        {
            return;
        }

        slot->mesh = object.mesh;
        slot->material = object.material;
        // P4b：索引数来自物体自己（glTF primitive 可以不同），
        // 不再是场景级的一个数。
        slot->index_count = object.index_count;
        slot->world = ComputeWorldMatrix(object, m_simulated_time);

        // `sort_key`：`R2` 要用它把同材质的绘制聚到一起。
        //
        // 【为什么现在就填，尽管排序还没实现】
        // 因为一个**填了但没人读**的字段与一个**没填**的字段，
        // 在排序实现之前是完全一样的 —— 而本项目已经吃过这个亏
        // （`render_object.hpp` 里 `sort_key` 长期恒为 0）。
        // 现在填上它，`R2` 落地时才有真值可排；而它当前**唯一**的
        // 可观测后果是：R4c 的 `pipeline_switches` 是 15 而不是 0，
        // 也就是排序有实实在在的收益空间。
        //
        // 两种**管线** → 两个键。16 个材质实例共享 2 条管线，
        // 所以 sort_key 必须按管线而不是按实例算 —— 否则排序会把
        // 同管线的实例也拆开，"切换数下降"就失去了意义。
        {
            const Daedalus::Renderer::Material* material =
                m_render.GetRenderer()->GetMaterial(object.material);
            slot->sort_key =
                (material != nullptr && material->pipeline == m_pipeline_tinted) ? 1u : 0u;
        }
        slot->debug_name = "SceneCube";
    }
}

void SceneContext::OnAfterPass(const Daedalus::Renderer::FrameContext& frame, void* user)
{
    SceneContext* self = static_cast<SceneContext*>(user);

    // 【尺寸变化的生效点**不在这里** —— 试过，两个后端都以不同方式炸了】
    //
    // 第一版把 `ApplyPendingResize()` 放在这里，理由听起来很对：
    // "消费侧唯一能跑内容代码的地方"。实测结果：
    //   D3D12 ：**访问违例**（exit 0xC0000005）
    //   Vulkan：回读全零（geometry=0 all_zero=360000）
    //
    // 根因是时机：这一帧的命令列表**已经录进了旧后备缓冲的拷贝**
    // （就在下面那句），而 `Resize` 会销毁那些后备缓冲并在池里创建新的 ——
    // 于是刚才录的那条拷贝指向一块**已释放**的资源。回读全零正是它的表现。
    //
    // 正确的时机是"整帧结束之后、下一帧开始之前"，因为那时命令列表
    // 已经提交且**每帧都会被丢弃重建**。那个点在 `RenderOnce` 的开头
    // （`BeginFrame` 之前），见那里的调用。
    if (!self->m_readback_ready)
    {
        return;
    }

    // 回读是拷贝命令，不能出现在 pass 内 —— 宿主已经替我们结束了 pass，
    // 这正是 after_pass 这个回调存在的理由。
    self->m_readback_region.texture = frame.back_buffer;
    frame.command_list->CopyTextureToBuffer(self->m_readback_region);
}

// ─────────────────────────────────────────────────────────────────────
// 验证
// ─────────────────────────────────────────────────────────────────────

SceneContext::ReadbackResult SceneContext::ReadBackLastFrame()
{
    ReadbackResult result;
    result.width = m_desc.width;
    result.height = m_desc.height;

    if (!m_readback_ready || m_render.GetDevice() == nullptr)
    {
        return result;
    }

    Daedalus::RHI::Device* device = m_render.GetDevice();

    // 【T5：先等这一帧**真的**被消费掉】
    //
    // `Threaded` 模式下 `RenderFrame()` 只负责发布，消费者是渲染线程 ——
    // 不等的话这里会读到**另一帧**（实测差 280 个像素，而两张图各自都是对的，
    // 只是帧号不同、动画角度不同）。那看起来像渲染 bug，实际是同步 bug。
    //
    // 【P1d：从 "void 等待" 改成 "fence + WaitResult"】
    // 旧接口只打印超时然后继续，于是调用方在"这一帧还没画完"时读图；
    // 现在超时会返回非 Ok，回读直接放弃（`valid=false`），探针据此失败。
    const Daedalus::Frame::RenderFence frame_fence = m_render.BeginFence();
    const Daedalus::Frame::WaitResult frame_wait = m_render.WaitForFence(frame_fence);
    if (!frame_wait.ok())
    {
        std::fprintf(stderr,
                     "[scene] ReadBackLastFrame: WaitForFence(frames=%llu) failed: %s "
                     "(waited %u ms) -- refusing to read a frame that was not rendered\n",
                     static_cast<unsigned long long>(frame_wait.frame_number),
                     Daedalus::Frame::ToString(frame_wait.status),
                     frame_wait.waited_ms);
        return result;
    }

    // ── 【D09：等它画完之后，再取得独占】────────────────────────
    //
    // 【顺序是实测定下来的，不能反】第一版把 `SuspendRenderThread()`
    // 放在等待**之前**，理由听起来对（"先独占再等，免得它继续跑"）。实测结果：
    //
    //     WaitForRenderedFrames 每次都**超时**
    //     geometry 43699 → 43834（clear 877901 → 877766）
    //
    // 原因：渲染线程在"已发布但还没消费完"的尾帧上被暂停了 ——
    // 于是主线程等的那个帧号**永远不会到达**，超时后读到的是上一张图。
    // 也就是说：**暂停早了，把要等的东西一起冻住了。**
    //
    // 正确的顺序是"先让它把已发布的帧跑完，再独占" ——
    // 因为暂停的语义是"别再开始新帧"，而不是"手头这帧也别做完"。
    //
    // 【为什么用 RAII 而不是在末尾配对调用】这个函数有**四个 return 点**
    // （两次失败早退 + 正常返回），而漏掉任何一处配对都会让渲染线程
    // **永久停住** —— 症状是挂起，不是报错。RAII 让"恢复"与作用域绑定，
    // 于是它不可能被漏掉。P1d 起 `SuspendRenderThread()` 返回 bool：
    // 没拿到独占就不能碰设备，直接放弃这次回读（以前会照样往下走）。
    const bool suspended = m_render.SuspendRenderThread();
    struct RenderThreadResume
    {
        Daedalus::Renderer::EngineRenderContext* context;
        bool active;
        ~RenderThreadResume()
        {
            if (active)
            {
                context->ResumeRenderThread();
            }
        }
    };
    const RenderThreadResume resume_guard{&m_render, suspended};
    if (!suspended)
    {
        std::fprintf(stderr,
                     "[scene] ReadBackLastFrame: SuspendRenderThread() failed -- the caller does "
                     "not have exclusive access to the device, so the readback is cancelled.\n");
        return result;
    }

    device->WaitIdle();

    const Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(m_readback_buffer);
    if (!mapped.is_valid)
    {
        std::fprintf(stderr, "[scene] FAILED: MapBuffer(readback)\n");
        return result;
    }

    const auto* pixels = static_cast<const uint8_t*>(mapped.data);
    uint32_t hue_buckets[12] = {0};

    for (uint32_t y = 0; y < m_desc.height; ++y)
    {
        const uint8_t* row = pixels + static_cast<size_t>(y) * mapped.row_pitch;
        for (uint32_t x = 0; x < m_desc.width; ++x)
        {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];

            if (r == 0 && g == 0 && b == 0)
            {
                ++result.all_zero_pixels;
                continue;
            }
            // 清屏色 (0.04, 0.05, 0.07) -> 约 (10, 13, 18)
            if (r >= 5 && r <= 32 && g >= 6 && g <= 34 && b >= 12 && b <= 44)
            {
                ++result.clear_pixels;
                continue;
            }
            if (r < 40 && g < 40 && b < 40)
            {
                continue;
            }

            ++result.geometry_pixels;
            // 粗粒度色相分档：哪个通道最大 + 次大通道是否接近，共 12 档
            const uint32_t max_c = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
            const uint32_t min_c = (r < g) ? ((r < b) ? r : b) : ((g < b) ? g : b);
            if (max_c == 0)
            {
                continue;
            }
            const uint32_t bucket = ((max_c == r)   ? 0u
                                     : (max_c == g) ? 4u
                                                    : 8u) +
                                    ((min_c * 3u) / (max_c + 1u));
            hue_buckets[bucket < 12 ? bucket : 11]++;
        }
    }
    device->UnmapBuffer(m_readback_buffer);

    for (uint32_t count : hue_buckets)
    {
        if (count > 200)
        {
            ++result.distinct_hues;
        }
    }

    result.valid = true;
    return result;
}

}  // namespace Daedalus::Render
