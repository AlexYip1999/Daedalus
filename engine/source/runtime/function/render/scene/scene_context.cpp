#include "runtime/function/render/scene/scene_context.hpp"

#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/shader/shader_loader.hpp"
#include "runtime/function/window/glfw_window.hpp"
#include "runtime/function/window/window_system.hpp"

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
std::vector<Daedalus::Renderer::StandardVertex> MakeTintedCube(float tint_r,
                                                               float tint_g,
                                                               float tint_b)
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
    if (!m_render.Initialize(render_desc))
    {
        m_last_error = "EngineRenderContext::Initialize failed";
        return;
    }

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

    if (!CreateShaders() || !CreatePipeline() || !CreateObjects() || !CreateReadback())
    {
        return;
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
    callbacks.draw = &SceneContext::OnDraw;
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
// 资源创建
// ─────────────────────────────────────────────────────────────────────

bool SceneContext::CreateShaders()
{
    Daedalus::RHI::Device* device = m_render.GetDevice();

    const std::string vs_file = std::string("cube.vert.hlsl.") + m_desc.shader_extension;
    const std::string ps_file = std::string("cube.frag.hlsl.") + m_desc.shader_extension;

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

    if (!m_vs.IsValid() || !m_ps.IsValid())
    {
        m_last_error = "shader creation failed";
        return false;
    }
    return true;
}

bool SceneContext::CreatePipeline()
{
    Daedalus::RHI::Device* device = m_render.GetDevice();

    // 绑定布局：set 0 / binding 0 = 每物体常量缓冲
    Daedalus::RHI::PipelineLayoutDesc layout_desc;
    Daedalus::RHI::BindingSetDesc object_set;
    object_set.set = Daedalus::RHI::BindingSetSlot::kFrame;
    Daedalus::RHI::BindingDesc object_cb;
    object_cb.binding = 0;
    object_cb.type = Daedalus::RHI::BindingType::UniformBuffer;
    object_cb.visibility = Daedalus::RHI::ShaderVisibility::Vertex;
    object_set.bindings.push_back(object_cb);
    layout_desc.sets.push_back(object_set);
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
    return true;
}

bool SceneContext::CreateObjects()
{
    Daedalus::RHI::Device* device = m_render.GetDevice();
    Daedalus::Renderer::Renderer* renderer = m_render.GetRenderer();

    const uint32_t frames_in_flight = device->GetCaps().frames_in_flight;
    if (frames_in_flight < 1 || frames_in_flight > 2)
    {
        // 与 RenderObject 的槽位上限一致（SceneObject 里两个数组）。
        // 超出时立刻说清楚，而不是越界写。
        std::fprintf(stderr,
                     "[scene] FAILED: unexpected frames_in_flight=%u (this scene supports 1..2)\n",
                     frames_in_flight);
        m_last_error = "unexpected frames_in_flight";
        return false;
    }

    // ── 共享索引缓冲 ─────────────────────────────────────────────
    Daedalus::RHI::BufferDesc ib_desc;
    ib_desc.size = sizeof(kCubeIndices);
    ib_desc.stride = sizeof(uint32_t);
    ib_desc.usage = Daedalus::RHI::BufferUsage::Index | Daedalus::RHI::BufferUsage::CpuWritable;
    ib_desc.initial_data = kCubeIndices;
    ib_desc.debug_name = "SceneIB";
    m_shared_index_buffer = device->CreateBuffer(ib_desc);
    if (!m_shared_index_buffer.IsValid())
    {
        m_last_error = "shared index buffer creation failed";
        return false;
    }
    m_index_count = kCubeIndexCount;

    const uint32_t grid_size = m_desc.grid_size;
    const uint32_t object_count = grid_size * grid_size;

    m_objects.reserve(object_count);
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

        // 【每物体 N 份常量缓冲 + N 个 BindGroup，N = frames_in_flight】
        //
        // 这不是浪费：frames_in_flight = 2 意味着 CPU 可以领先 GPU 一帧，
        // 所以写第 N 帧的常量时，GPU 可能还在读第 N-1 帧用过的**同一块**缓冲。
        // 症状是画面偶尔闪一下、或者物体的矩阵串到别的物体上，
        // 而且**只在 CPU 恰好跑得快时出现** —— 最难复现的一类 bug。
        //
        // 分槽之后就安全了：写 slot 0 时 GPU 至多在读 slot 1，
        // 而 slot 0 上次被用是两帧前，那一帧的 fence 已经在 BeginFrame 里等过了。
        Daedalus::RHI::BufferDesc cb;
        cb.size = 256;
        cb.usage = Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
        cb.debug_name = "ObjectCB";

        bool slots_ok = true;
        for (uint32_t slot = 0; slot < frames_in_flight; ++slot)
        {
            object.constant_buffers[slot] = device->CreateBuffer(cb);

            Daedalus::RHI::BindGroupDesc bg;
            bg.layout = m_layout;
            bg.set = Daedalus::RHI::BindingSetSlot::kFrame;
            bg.debug_name = "ObjectBindGroup";
            Daedalus::RHI::BindGroupItem item;
            item.binding = 0;
            item.type = Daedalus::RHI::BindingType::UniformBuffer;
            item.buffer = object.constant_buffers[slot];
            item.size = 0;
            bg.items.push_back(item);
            object.bind_groups[slot] = device->CreateBindGroup(bg);

            slots_ok = slots_ok && object.constant_buffers[slot].IsValid() &&
                       object.bind_groups[slot].IsValid();
        }

        if (!slots_ok)
        {
            m_last_error = "constant buffer or bind group creation failed";
            return false;
        }

        m_objects.push_back(object);
    }

    // 每物体常量走 Renderer 的回调。见 scene_context.hpp 里
    // "为什么需要这些字段"的说明。
    renderer->SetPreRecordCallback(&SceneContext::OnPreRecord, this);
    return true;
}

bool SceneContext::CreateReadback()
{
    Daedalus::RHI::Device* device = m_render.GetDevice();

    Daedalus::RHI::TextureCopy region;
    region.width = m_desc.width;
    region.height = m_desc.height;
    region.depth = 1;
    region.dst_offset = 0;
    region.texture = device->GetCurrentBackBuffer(m_render.GetSwapChain());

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

void SceneContext::OnPreRecord(uint32_t frame_slot,
                               const Daedalus::Renderer::RenderObject& object,
                               void* user)
{
    static_cast<SceneContext*>(user)->OnPreRecordImpl(frame_slot, object);
}

void SceneContext::OnPreRecordImpl(uint32_t frame_slot,
                                   const Daedalus::Renderer::RenderObject& draw)
{
    // 【怎么把 RenderObject 认回它的 SceneObject】
    //
    // `RenderObject` 是"一次绘制需要知道的一切" —— 它不该再带一个
    // "我是第几个物体"。那是场景的知识，不是绘制的属性。
    //
    // 而身份信息已经在了：`bind_group` 是**每个物体每个 frame slot
    // 都不同**的句柄（见上面的构造），所以它本身就是身份。
    for (const SceneObject& object : m_objects)
    {
        if (object.bind_groups[frame_slot].index != draw.bind_group.index ||
            object.bind_groups[frame_slot].generation != draw.bind_group.generation)
        {
            continue;
        }
        WriteObjectConstants(frame_slot, object, m_simulated_time);
        return;
    }

    std::fprintf(stderr,
                 "[scene] pre-record callback could not match bind group (idx=%u gen=%u)\n",
                 draw.bind_group.index,
                 draw.bind_group.generation);
}

void SceneContext::WriteObjectConstants(uint32_t slot, const SceneObject& object, float time)
{
    Daedalus::RHI::Device* device = m_render.GetDevice();

    Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(object.constant_buffers[slot]);
    if (!mapped.is_valid)
    {
        return;
    }

    const float angle = time * 0.7f + object.phase;
    const float bob = 0.12f * std::sin(time * 1.5f + object.phase);

    using Daedalus::Renderer::Mat4;
    const Mat4 world = Daedalus::Renderer::Multiply(
        Daedalus::Renderer::Multiply(Daedalus::Renderer::MakeRotationY(angle, 0.28f),
                                     Daedalus::Renderer::MakeRotationX(angle * 0.6f)),
        Daedalus::Renderer::MakeTranslation(object.layout_u * 1.15f,
                                            object.layout_v * 1.15f + bob,
                                            -0.35f * std::cos(time * 0.9f + object.phase)));

    Daedalus::Renderer::FrameConstants constants{};
    constants.view = world;
    constants.proj = Daedalus::Renderer::MakePerspective(
        1.0f, float(m_desc.width) / float(m_desc.height), 0.1f, 100.0f);
    constants.view_proj = Daedalus::Renderer::Multiply(Daedalus::Renderer::MakeViewFromZ(2.6f),
                                                       constants.proj);
    constants.camera_position[2] = 2.6f;
    constants.time_seconds = time;

    std::memcpy(mapped.data, &constants, sizeof(constants));
    device->UnmapBuffer(object.constant_buffers[slot]);
}

void SceneContext::OnDraw(const Daedalus::Renderer::FrameContext& frame, void* user)
{
    static_cast<SceneContext*>(user)->OnDrawImpl(frame);
}

void SceneContext::OnDrawImpl(const Daedalus::Renderer::FrameContext& frame)
{
    for (const SceneObject& object : m_objects)
    {
        Daedalus::Renderer::RenderObject draw;
        draw.mesh = object.mesh;
        // 16 个物体共用一个索引缓冲 —— 见 scene_context.hpp 里
        // m_shared_index_buffer 的说明。
        draw.index_buffer_override = m_shared_index_buffer;
        draw.pipeline = m_pipeline;
        draw.layout = m_layout;
        draw.bind_group = object.bind_groups[frame.frame_slot];
        draw.index_count = m_index_count;
        draw.debug_name = "SceneCube";
        frame.renderer->Submit(draw);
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
            const uint32_t bucket =
                ((max_c == r) ? 0u : (max_c == g) ? 4u : 8u) + ((min_c * 3u) / (max_c + 1u));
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
