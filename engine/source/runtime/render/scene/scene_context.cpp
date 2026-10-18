#include "runtime/render/scene/scene_context.hpp"

#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/resource/shader_loader.hpp"
#include "runtime/window/glfw_window.hpp"
#include "runtime/window/window_system.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace Daedalus::Render
{

namespace
{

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
    window_system->Initialize(window_info);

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
    setup.user = this;
    m_render.SetSetupCallbacks(setup);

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
        // 【顺序：先网格，后设备】
        // Renderer::Shutdown 会释放网格，而它需要 Device& ——
        // 必须在 EngineRenderContext::Shutdown（它销毁设备）之前。
        // 这一条曾经是"要靠人记得"的约定，现在由调用顺序强制。
        m_render.GetRenderer()->Shutdown();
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
    pso_desc.depth_stencil = Daedalus::RHI::DepthStencilState::Default();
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

    // ── 每材质常量（set 2）───────────────────────────────────────
    //
    // 【这一段必须排在材质创建之前】`MaterialDesc` 里放的是**已经建好的**
    // 句柄（见 material.hpp 那条所有权规则），所以顺序反了的话，
    // 第二个材质登记的就是一个还没建出来的空句柄 —— 而症状是
    // "整个场景什么都不画"（PSO 声明了 space2、命令列表上却没有任何绑定），
    // 不是一条指向顺序的报错。这个顺序错了 20 分钟，值得写下来。
    //
    // 【为什么只有 `[1]` 有内容，`[0]` 一直是空句柄】
    // 材质 0 的像素着色器不声明 space2，所以那里没有东西可绑。
    // `m_material_bind_groups[0]` 保持无效，`MaterialDesc` 也就留空 ——
    // 这条路径是被有意保留下来的（见下面材质 0 的说明）。
    //
    // 【tint 是 (0.55, 0.78, 1.35)】一个偏冷的提亮：它同时改**亮度**与
    // **色相**，所以"set 2 到底有没有生效"在像素统计的多个量上都看得出来。
    // 值不是调出来的 —— 判据是"接入前后必须不同"，而任何非 (1,1,1)
    // 的值都满足它；选一个不会把任何通道乘到溢出的值即可
    // （最大顶点色分量是 1.0，乘 1.35 后仍在 [0,2) 内，由 8 位目标截断）。
    {
        Daedalus::Renderer::MaterialConstants constants{};
        constants.tint[0] = 0.55f;
        constants.tint[1] = 0.78f;
        constants.tint[2] = 1.35f;
        constants.tint[3] = 1.0f;

        Daedalus::RHI::BufferDesc cb;
        // 256 与 `FrameCB` 同尺寸：常量缓冲的对齐要求由后端处理，
        // 而一个 32 字节的结构放进 256 字节的缓冲是安全的。
        cb.size = 256;
        cb.usage = Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
        cb.initial_data = &constants;
        cb.debug_name = "MaterialCB";
        m_material_constant_buffers[1] = device->CreateBuffer(cb);
        if (!m_material_constant_buffers[1].IsValid())
        {
            m_last_error = "material constant buffer creation failed";
            return false;
        }

        Daedalus::RHI::BindGroupDesc bg;
        bg.layout = m_layout;
        bg.set = Daedalus::RHI::BindingSetSlot::kMaterial;
        bg.debug_name = "MaterialBindGroup";
        Daedalus::RHI::BindGroupItem item;
        item.binding = 0;  // 与 layout 的 binding 一致（b0, space2）
        item.type = Daedalus::RHI::BindingType::UniformBuffer;
        item.buffer = m_material_constant_buffers[1];
        item.size = 0;
        bg.items.push_back(item);
        m_material_bind_groups[1] = device->CreateBindGroup(bg);
        if (!m_material_bind_groups[1].IsValid())
        {
            m_last_error = "material bind group creation failed";
            return false;
        }
    }

    Daedalus::Renderer::MaterialDesc material_desc;
    material_desc.pipeline = m_pipeline;
    material_desc.layout = m_layout;
    material_desc.debug_name = "SceneMaterial";
    m_material = renderer->CreateMaterial(material_desc);
    if (!m_material.IsValid())
    {
        m_last_error = "CreateMaterial failed";
        return false;
    }

    material_desc.pipeline = m_pipeline_tinted;
    material_desc.material_bind_group = m_material_bind_groups[1];
    material_desc.debug_name = "SceneMaterialTinted";
    m_material_tinted = renderer->CreateMaterial(material_desc);
    if (!m_material_tinted.IsValid())
    {
        m_last_error = "CreateMaterial (tinted) failed";
        return false;
    }
    if (m_material == m_material_tinted)
    {
        std::fprintf(stderr,
                     "[scene] FAILED: both CreateMaterial calls returned the same handle.\n");
        m_last_error = "two materials share one handle";
        return false;
    }

    return true;
}

bool SceneContext::CreateObjects(RHI::Device& device_ref)
{
    Daedalus::RHI::Device* device = &device_ref;
    Daedalus::Renderer::Renderer* renderer = m_render.GetRenderer();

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

        // ── 材质按棋盘格分配（R4c）───────────────────────────────
        //
        // 【为什么是棋盘格，而不是"前一半用一种、后一半用另一种"】
        // 因为棋盘格让**相邻提交**交替使用两种材质，于是
        // `pipeline_switches` 等于"材质变化次数"（16 个物体 → 15 次）。
        // 分块分配会让它变成 1 —— 而 1 与"排序已经做好了"的 1
        // 无法区分，于是这条统计就失去了鉴别力。
        //
        // 换句话说：**这个排布是判据的一部分，不是美观选择。**
        // `R2` 的排序要证明的正是"把这个 15 压下去"，起点必须是 15。
        const uint32_t row = i / grid_size;
        const uint32_t col = i % grid_size;
        object.material = ((row + col) & 1u) ? m_material_tinted : m_material;
        (void)row;
        (void)col;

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
    m_render.RenderFrame();
}

Daedalus::Renderer::Mat4 SceneContext::ComputeWorldMatrix(const SceneObject& object,
                                                          float time) const
{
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
        slot->index_count = m_index_count;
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
        // 两种材质 → 两个键。用材质句柄的下标而不是"哪个句柄"，
        // 因为排序要的是**可比较的顺序**，而句柄没有序。
        slot->sort_key = (object.material == m_material_tinted) ? 1u : 0u;
        slot->debug_name = "SceneCube";
    }
}

void SceneContext::OnAfterPass(const Daedalus::Renderer::FrameContext& frame, void* user)
{
    SceneContext* self = static_cast<SceneContext*>(user);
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
    // `Immediate` 下这是一个空操作。
    m_render.WaitForRenderedFrames(m_frame_index);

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
