//
// rhi_scene —— 一个"能看"的多物体场景
//
// 【它和探针的分工】
//   探针（--triangle-probe / --cube-probe）  机器看的：断言、回读、验证
//   本程序                                  人看的：真实场景、真实负载
//
// 【它存在的理由】
// 前四轮我一直在写"一次验证一件事"的探针。那些探针证明了每块拼图单独
// 能工作，但没有证明它们**合起来能用** —— 尤其是"每物体一份常量缓冲 +
// 一个 BindGroup"这套绑定模型（设计文档决策 4）在多个物体时是否成立。
//
// 本程序就是那个负载测试：16 个立方体，各自独立的世界矩阵，
// 每帧更新。它会暴露三类问题：
//   - 描述符堆容量（常驻区分配只增不减）
//   - 常量缓冲的每帧写入与 GPU 读取的竞争
//   - 绑定状态的切换开销
//
// 【用法】
//   rhi_scene            跑 600 帧后自动退出
//   rhi_scene --unbounded  一直跑（想看的时候用）
//   rhi_scene --grid 8     改成 8x8
//
#include "runtime/function/render/renderer/mesh.hpp"
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/shader/shader_loader.hpp"
#include "runtime/function/render/probe/probe_common.hpp"
#include "runtime/function/window/glfw_window.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace Daedalus::Render
{

namespace
{
using namespace Daedalus::Probe;

constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;

struct Vertex
{
    float position[3];
    float color[3];
};
constexpr uint32_t kVertexStride = sizeof(Vertex);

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

// 生成"基础色被整体染色"的立方体顶点。
//
// 【为什么把颜色烘进顶点缓冲，而不是走常量缓冲】
// 常量缓冲的结构体必须与 HLSL 侧逐字节一致，加一个颜色字段就要
// 同时改 common.hlsli。而每个物体本来就需要独立的顶点数据
// （16 个立方体 = 18KB，可忽略），所以烘进顶点更简单，
// 也让"每物体一份常量缓冲"这件事保持单一职责。
std::vector<Vertex> MakeTintedCube(float tint_r, float tint_g, float tint_b)
{
    std::vector<Vertex> vertices;
    vertices.reserve(24);
    for (uint32_t face = 0; face < 6; ++face)
    {
        for (uint32_t corner = 0; corner < 4; ++corner)
        {
            Vertex v{};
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

    Daedalus::RHI::ShaderDesc desc;
    desc.stage = stage;
    desc.format = format;
    desc.bytecode = loaded.bytes.data();
    desc.size = loaded.bytes.size();
    desc.entry_point = entry_point;
    desc.debug_name = debug_name;
    return device->CreateShader(desc);
}
}  // namespace

int RunScene(const char* shader_output_dir,
             uint32_t grid_size,
             bool unbounded,
             Daedalus::RHI::BackendApi api,
             const char* shader_extension,
             const char* vs_entry,
             const char* ps_entry)
{
    std::printf("=== rhi_scene: %ux%u grid ===\n", grid_size, grid_size);

    Daedalus::RHI::DeviceDesc device_desc;
    device_desc.api = api;
    device_desc.frames_in_flight = 2;
    device_desc.debug_name = "DaedalusScene";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(device_desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[scene] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = static_cast<uint16_t>(kWidth);
    window_info.height = static_cast<uint16_t>(kHeight);
    window_info.title = "Daedalus - RHI scene";
    window->Initialize(window_info);

    Daedalus::RHI::SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = kWidth;
    swap_desc.height = kHeight;
    const Daedalus::RHI::SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!swap_chain.IsValid())
    {
        std::fprintf(stderr, "[scene] FAILED: CreateSwapChain\n");
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // ── 深度缓冲 ─────────────────────────────────────────────────
    Daedalus::RHI::TextureDesc depth_desc;
    depth_desc.width = kWidth;
    depth_desc.height = kHeight;
    depth_desc.format = Daedalus::RHI::TextureFormat::D32_FLOAT;
    depth_desc.is_depth_stencil = true;
    depth_desc.initial_state = Daedalus::RHI::ResourceState::DepthWrite;
    depth_desc.debug_name = "SceneDepth";
    const Daedalus::RHI::TextureHandle depth_buffer = device->CreateTexture(depth_desc);

    // ── 索引缓冲（所有物体共用）───────────────────────────────────
    Daedalus::RHI::BufferDesc ib_desc;
    ib_desc.size = sizeof(kCubeIndices);
    ib_desc.stride = sizeof(uint32_t);
    ib_desc.usage = Daedalus::RHI::BufferUsage::Index | Daedalus::RHI::BufferUsage::CpuWritable;
    ib_desc.initial_data = kCubeIndices;
    ib_desc.debug_name = "SceneIB";
    const Daedalus::RHI::BufferHandle index_buffer = device->CreateBuffer(ib_desc);

    // ── 着色器 ───────────────────────────────────────────────────
    const std::string vs_file = std::string("cube.vert.hlsl.") + shader_extension;
    const std::string ps_file = std::string("cube.frag.hlsl.") + shader_extension;

    const Daedalus::RHI::ShaderHandle vs = LoadAndCreateShader(device,
                                                               shader_output_dir,
                                                               vs_file.c_str(),
                                                               Daedalus::RHI::ShaderStage::Vertex,
                                                               "SceneVS",
                                                               vs_entry);
    const Daedalus::RHI::ShaderHandle ps = LoadAndCreateShader(device,
                                                               shader_output_dir,
                                                               ps_file.c_str(),
                                                               Daedalus::RHI::ShaderStage::Pixel,
                                                               "ScenePS",
                                                               ps_entry);

    // ── 绑定布局：set 0 / binding 0 = 每物体常量缓冲 ────────────────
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
    const Daedalus::RHI::PipelineLayoutHandle layout = device->CreatePipelineLayout(layout_desc);

    // ── PSO ──────────────────────────────────────────────────────
    Daedalus::RHI::RenderPipelineDesc pso_desc;
    pso_desc.layout = layout;
    pso_desc.vs = vs;
    pso_desc.ps = ps;
    pso_desc.color_formats[0] = Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM;
    pso_desc.color_count = 1;
    pso_desc.depth_format = Daedalus::RHI::TextureFormat::D32_FLOAT;
    // 【布局从 renderer 层取 —— 本文件不再手写一份】
    //
    // 改之前这段 location/offset/format 在本文件里是**第二份手写副本**
    // （第一份在 cube_probe）。缺陷 15 就出在这两份副本上：
    // 两处都把 col 的 location 写成 0，D3D12 零症状、Vulkan PSO 失败，
    // 修的时候要两处都改。
    //
    // 现在两个探针用的是 `MakeStandardVertexLayout()` 的**同一份**定义，
    // 所以"两处副本不一致"这件事在结构上不可能发生。
    //
    // 【注意这里没有用 MeshPool】
    // 因为本探针的形状与 cube_probe 不同：它**一个索引缓冲配 16 个
    // 顶点缓冲**（每个物体把自己的颜色烘进顶点里），而 Mesh 假设
    // VB 与 IB 成对。硬套会让这里多出 15 份重复的索引数据。
    //
    // > **共享的应该是布局，不是缓冲。**
    // 布局被提成独立的一份之后，两种形状都能用它 —— 这才是
    // 这次重构真正要共享的东西。
    pso_desc.vertex_layout = Daedalus::Renderer::MakeStandardVertexLayout();
    pso_desc.raster = Daedalus::RHI::RasterStateDefault();
    pso_desc.depth_stencil = Daedalus::RHI::DepthStencilState::Default();
    pso_desc.blend[0] = Daedalus::RHI::BlendState::Opaque();
    pso_desc.debug_name = "ScenePSO";
    const Daedalus::RHI::PipelineHandle pipeline = device->CreateRenderPipeline(pso_desc);

    // ── 物体 ─────────────────────────────────────────────────────
    //
    // 【每个物体一份顶点缓冲 + 一份常量缓冲 + 一个 BindGroup】
    // 这正是要验证的绑定模型。它的代价是常驻描述符区每个物体用掉一格
    // （分配只增不减），所以物体数量上限 = kPersistentCbvSrvUav。
    // 【常量缓冲必须按 frame slot 分槽 —— 这就是"帧循环缓冲"】
    //
    // frames_in_flight = 2 意味着 CPU 可以领先 GPU 一帧。所以写第 N 帧的
    // 常量时，GPU 可能还在读第 N-1 帧用过的**同一块**缓冲。
    //
    // 症状：画面偶尔闪一下、或者物体的矩阵串到别的物体上，而且**只在
    // CPU 恰好跑得快时出现** —— 最难复现的一类 bug。
    //
    // 分槽之后就安全了：写 slot 0 时 GPU 至多在读 slot 1，而 slot 0 上次
    // 被用是两帧前，那一帧的 fence 已经在 BeginFrame 里等过了。
    //
    // 【为什么不是"每帧新建缓冲"】那会每帧产生垃圾并耗尽描述符堆；
    // 分槽是复用，只是把"一份"变成"每 slot 一份"。
    //
    // 【代价】每个物体 N 份常量缓冲 + N 个 BindGroup，N = frames_in_flight。
    // 描述符常驻区因此多消耗 (N-1) 格/物体 —— 这是 d3d12_spec 里
    // "任何每帧被写的资源都必须分槽"那条规则的直接成本。
    constexpr uint32_t kMaxFramesInFlight = 2;

    struct SceneObject
    {
        Daedalus::RHI::BufferHandle vertex_buffer;
        Daedalus::RHI::BufferHandle constant_buffers[kMaxFramesInFlight];
        Daedalus::RHI::BindGroupHandle bind_groups[kMaxFramesInFlight];
        float phase;
        float layout_u;
        float layout_v;
    };

    const uint32_t frames_in_flight = device->GetCaps().frames_in_flight;
    if (frames_in_flight < 1 || frames_in_flight > kMaxFramesInFlight)
    {
        std::fprintf(stderr, "[scene] FAILED: unexpected frames_in_flight=%u\n", frames_in_flight);
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    const uint32_t object_count = grid_size * grid_size;

    // ── 回读缓冲（用于自动验证）────────────────────────────────────
    //
    // 【为什么场景程序也要回读】只是"跑完了 600 帧"证明不了任何东西 ——
    // 一个什么都没画出来的程序同样能跑满 600 帧。
    // 上一轮的教训：判据必须能区分"有内容"与"没有内容"。
    // 行距由后端决定 —— 见 triangle_probe 里的长注释。
    Daedalus::RHI::TextureCopy readback_region;
    readback_region.width = kWidth;
    readback_region.height = kHeight;
    readback_region.depth = 1;
    readback_region.dst_offset = 0;
    readback_region.texture = device->GetCurrentBackBuffer(swap_chain);

    const Daedalus::RHI::TextureCopyRequirements requirements =
        device->QueryTextureCopyRequirements(readback_region);

    Daedalus::RHI::BufferDesc readback_desc;
    readback_desc.usage =
        Daedalus::RHI::BufferUsage::CpuWritable | Daedalus::RHI::BufferUsage::CopyDst;
    readback_desc.size = requirements.total_bytes;
    readback_desc.debug_name = "SceneReadback";
    const Daedalus::RHI::BufferHandle readback = device->CreateBuffer(readback_desc);

    readback_region.dst_buffer = readback;

    std::vector<SceneObject> objects;
    objects.reserve(object_count);

    bool ok = true;
    for (uint32_t i = 0; i < object_count; ++i)
    {
        const float u = float(i % grid_size) / float(grid_size == 1 ? 1 : grid_size - 1) - 0.5f;
        const float v = float(i / grid_size) / float(grid_size == 1 ? 1 : grid_size - 1) - 0.5f;

        // 每个物体一个色相，便于分辨
        const float hue = float(i) / float(object_count == 0 ? 1 : object_count);
        const float r = 0.5f + 0.5f * std::sin(hue * 6.2831853f);
        const float g = 0.5f + 0.5f * std::sin(hue * 6.2831853f + 2.09f);
        const float b = 0.5f + 0.5f * std::sin(hue * 6.2831853f + 4.19f);

        const std::vector<Vertex> vertices = MakeTintedCube(r, g, b);

        SceneObject object{};
        object.phase = float(i) * 0.4f;

        Daedalus::RHI::BufferDesc vb;
        vb.size = vertices.size() * sizeof(Vertex);
        vb.stride = kVertexStride;
        vb.usage = Daedalus::RHI::BufferUsage::Vertex | Daedalus::RHI::BufferUsage::CpuWritable;
        vb.initial_data = vertices.data();
        vb.debug_name = "SceneVB";
        object.vertex_buffer = device->CreateBuffer(vb);

        Daedalus::RHI::BufferDesc cb;
        cb.size = 256;
        cb.usage = Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
        cb.debug_name = "ObjectCB";
        // 每个 frame slot 一份常量缓冲 + 一个 BindGroup
        bool slots_ok = true;
        for (uint32_t slot = 0; slot < frames_in_flight; ++slot)
        {
            object.constant_buffers[slot] = device->CreateBuffer(cb);

            Daedalus::RHI::BindGroupDesc bg;
            bg.layout = layout;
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

        if (!object.vertex_buffer.IsValid() || !slots_ok)
        {
            ok = false;
            break;
        }

        // 记住初始位置，每帧在此基础上加动画偏移
        object.layout_u = u;
        object.layout_v = v;
        objects.push_back(object);
    }

    ok = Probe::Step("scene", ok, "created all objects (VB + CB + BindGroup each)");
    if (!ok)
    {
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // 每帧更新一个物体的常量缓冲
    // 写进**当前 frame slot** 的那一份，而不是唯一的一份 —— 这就是分槽的意义。
    const auto update_object = [&](const SceneObject& object, uint32_t slot, float time)
    {
        Daedalus::RHI::Device::MappedBuffer mapped =
            device->MapBuffer(object.constant_buffers[slot]);
        if (!mapped.is_valid)
        {
            return;
        }

        const float angle = time * 0.7f + object.phase;
        const float bob = 0.12f * std::sin(time * 1.5f + object.phase);

        const Mat4 world =
            Multiply(Multiply(MakeRotationY(angle, 0.28f), MakeRotationX(angle * 0.6f)),
                     MakeTranslation(object.layout_u * 1.15f,
                                     object.layout_v * 1.15f + bob,
                                     -0.35f * std::cos(time * 0.9f + object.phase)));

        FrameConstants constants{};
        constants.view = world;
        constants.proj = MakePerspective(1.0f, float(kWidth) / float(kHeight), 0.1f, 100.0f);
        constants.view_proj = Multiply(MakeViewFromZ(2.6f), constants.proj);
        constants.camera_position[2] = 2.6f;
        constants.time_seconds = time;

        std::memcpy(mapped.data, &constants, sizeof(constants));
        device->UnmapBuffer(object.constant_buffers[slot]);
    };

    // 【每帧写常量缓冲的同步问题】
    //
    // frames_in_flight = 2 意味着 CPU 可以领先 GPU 一帧。所以在写第 N 帧的
    // 常量时，GPU 可能还在读第 N-1 帧用过的**同一块**缓冲 —— 画面会闪。
    //
    // 真正的解法是把常量缓冲也按 frame slot 分槽（每个物体 N 份），
    // 也就是"每帧被写的资源必须分槽"那条规则。这里先用 WaitIdle
    // 把问题压住，把分槽留作 M5 的内容 —— 先让场景可看，再谈并发。
    std::printf("[scene] objects=%u, awaiting M5: constant buffers are NOT yet per-frame-slot\n",
                object_count);

    const auto start_time = std::chrono::steady_clock::now();

    // 【模拟时间的步长：动画由帧号驱动，不由墙上时钟驱动】
    // 见循环里那段说明 —— 墙上时钟会让每次运行的图像都不同，
    // 而"每次都不一样"的运行没法当基线，也没法跨后端比较。
    //
    // 【为什么是 1/200 而不是 1/60】
    // 回读发生在第 600 帧，所以步长直接决定"读回来的是动画的哪一刻"：
    //     1/60  -> t = 10.0 s，只有 4 种颜色可见（断言阈值恰好也是 4，零余量）
    //     1/200 -> t =  3.0 s，6 种颜色都可见（阈值 4，留有余量）
    // 这一条是量出来的，不是调的：断言 `distinct_hues >= 4` 在值恰好为 4 时
    // **没有任何余量**，动画稍微一改就会翻红 —— 而那种翻红指向的是阈值，
    // 不是被测的东西。选一个有余量的时刻，断言才在检验它想检验的性质。
    constexpr double kSimulatedFrameSeconds = 1.0 / 200.0;

    uint32_t frame_index = 0;
    uint32_t frames_per_report = 60;
    double accumulated = 0.0;
    uint32_t reported = 0;

    std::printf("\n=== scene loop ===\n");
    while (true)
    {
        window->ProcessMessage();
        if (window->ShouldClose())
        {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - start_time).count();

        // 【驱动动画的时间必须由帧号决定，不能用墙上时钟】
        //
        // 这一条是本轮实测出来的：加跨后端逐像素比较时，
        // 场景的数字对不上（D3D12 28450 vs Vulkan 28503，差 53 像素）。
        // 但**先做对照实验**才发现问题在探针而不是后端 ——
        // 同一个后端连跑三次：28337 / 28414 / 28394。
        // 也就是说本探针**每次运行渲染的图像都不一样**，
        // 那个"53 像素的跨后端差异"其实是在比两张不同角度的图。
        //
        // 后果不是"看起来有点抖"，而是**这个探针的图像不可复现**：
        //   * 两个后端没法逐像素比较
        //   * 出现回归也测不出来 —— 每次的基线都不一样
        // 一个每次输出都不同的探针，等于没有基线。
        //
        // 所以动画改用 frame_index 推出的固定步长。它仍然是动的
        // （600 帧走完同样的时间跨度），但**每次运行完全一样**。
        // 墙上时钟只留做 FPS 报告 —— 它不参与渲染，所以不影响复现性。
        const double simulated_time = static_cast<double>(frame_index) * kSimulatedFrameSeconds;

        // 【这里原来有一次 device->WaitIdle()，已经去掉】
        //
        // 它是为了压住"写常量缓冲时 GPU 可能还在读同一块"的竞争 ——
        // 代价是**每帧都把 CPU 和 GPU 完全串行化**，N-buffering 的意义
        // 被抵消干净。
        //
        // 正确的做法是常量缓冲按 frame slot 分槽（见 SceneObject 的说明）：
        // 写 slot 0 时 GPU 至多在读 slot 1，而 slot 0 上次被用是两帧前，
        // 那一帧的 fence 已经在 BeginFrame 里等过了。
        //
        // 所以现在这里不需要任何等待 —— 分槽本身就把问题解决了。
        const uint32_t frame_slot = device->GetFrameIndex();

        for (const SceneObject& object : objects)
        {
            update_object(object, frame_slot, static_cast<float>(simulated_time));
        }

        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        const Daedalus::RHI::TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
        cmd->Transition(back_buffer,
                        Daedalus::RHI::ResourceState::Present,
                        Daedalus::RHI::ResourceState::RenderTarget);

        Daedalus::RHI::CommandList::RenderTargets targets;
        targets.color[0] = back_buffer;
        targets.color_count = 1;
        targets.SetColorClear(0, 0.04f, 0.05f, 0.07f, 1.0f);
        targets.depth = depth_buffer;
        targets.has_depth = true;
        targets.SetDepthClear(1.0f, 0);
        cmd->SetRenderTargets(targets);

        cmd->SetPipelineLayout(layout);
        cmd->SetPipeline(pipeline);
        cmd->SetIndexBuffer(index_buffer, 0, true);

        for (const SceneObject& object : objects)
        {
            cmd->SetBindGroup(Daedalus::RHI::BindingSetSlot::kFrame,
                              object.bind_groups[frame_slot]);
            cmd->SetVertexBuffer(0, object.vertex_buffer);
            cmd->DrawIndexed(36, 0, 0);
        }

        // 回读是拷贝命令，不能出现在 pass 内 —— 先结束 pass。
        cmd->EndRenderPass();

        cmd->Transition(back_buffer,
                        Daedalus::RHI::ResourceState::RenderTarget,
                        Daedalus::RHI::ResourceState::CopySrc);
        // 【这一行漏过一次】TextureCopy 是从另一个 region 拷出来的，
        // 源纹理句柄必须在拷贝**之前**填上。漏了的话
        // ResolveResource 返回 nullptr，函数在开头静默 return ——
        // 拷贝命令没执行，回读全零，而参数打印看起来一切正常。
        readback_region.texture = back_buffer;
        cmd->CopyTextureToBuffer(readback_region);
        cmd->Transition(back_buffer,
                        Daedalus::RHI::ResourceState::CopySrc,
                        Daedalus::RHI::ResourceState::Present);
        cmd->End();
        device->EndFrame();

        ++frame_index;
        if (++reported >= frames_per_report)
        {
            reported = 0;
            accumulated = elapsed;
            std::printf(
                "[scene] frame %5u  %u objects  %.1f s\n", frame_index, object_count, elapsed);
            std::fflush(stdout);
        }

        if (!unbounded && frame_index >= 600)
        {
            break;
        }
    }

    const Daedalus::RHI::PipelineStats pso_stats = device->GetPipelineStats();
    std::printf("\n[scene] %u frames, %u objects\n", frame_index, object_count);
    std::fprintf(stderr,
                 "[scene] PSO: created=%u cache_hits=%u total_ms=%llu\n",
                 pso_stats.created_count,
                 pso_stats.cache_hit_count,
                 static_cast<unsigned long long>(pso_stats.total_create_ms));

    // ── 验证：16 个物体真的画出来了吗 ──────────────────────────────
    //
    // 判据要能区分三种情况：
    //   a) 画面全黑/全清屏色  -> 什么都没画（绑定模型没生效）
    //   b) 有一块几何          -> 只画出了部分物体
    //   c) 大面积几何 + 多色   -> 多个物体都在
    // 所以数三样东西：非清屏色像素数、非零像素数、以及不同色相的数量。
    device->WaitIdle();
    const Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(readback);
    bool scene_ok = false;
    if (mapped.is_valid)
    {
        const auto* pixels = static_cast<const uint8_t*>(mapped.data);
        uint32_t clear_pixels = 0;
        uint32_t geometry_pixels = 0;
        uint32_t all_zero = 0;

        // 把色相粗略分档，用来估计"有几个不同颜色的物体可见"
        uint32_t hue_buckets[12] = {0};

        for (uint32_t y = 0; y < kHeight; ++y)
        {
            const uint8_t* row = pixels + static_cast<size_t>(y) * mapped.row_pitch;
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                const uint8_t b = row[x * 4 + 0];
                const uint8_t g = row[x * 4 + 1];
                const uint8_t r = row[x * 4 + 2];

                if (r == 0 && g == 0 && b == 0)
                {
                    ++all_zero;
                    continue;
                }
                // 清屏色 (0.04, 0.05, 0.07) -> 约 (10, 13, 18)
                if (r >= 5 && r <= 32 && g >= 6 && g <= 34 && b >= 12 && b <= 44)
                {
                    ++clear_pixels;
                    continue;
                }
                if (r < 40 && g < 40 && b < 40)
                {
                    continue;
                }

                ++geometry_pixels;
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
        device->UnmapBuffer(readback);

        uint32_t distinct_hues = 0;
        for (uint32_t count : hue_buckets)
        {
            if (count > 200)
            {
                ++distinct_hues;
            }
        }

        std::fprintf(
            stderr,
            "[scene] readback: geometry=%u clear=%u all_zero=%u distinct_hues=%u (of %ux%u)\n",
            geometry_pixels,
            clear_pixels,
            all_zero,
            distinct_hues,
            kWidth,
            kHeight);

        // 【这几个数字不能用来做跨后端逐像素比较 —— 说清楚为什么】
        //
        // 本探针的场景是**随时间动的**（update_object 收一个 time）。
        // 于是同一个后端连跑三次得到的 geometry 是：
        //     28344 / 28394 / 28337      —— 同后端内的波动范围 57
        // 而同一次 D3D12 与 Vulkan 的差是 18 —— **比后端内的波动还小**。
        //
        // 也就是说：这个数在两个后端之间的差异，完全被"采样时刻不同"
        // 淹没了。它没有鉴别力。
        //
        // 这不是后端有问题，是**判据选错了**：这正是本项目元教训第 8 条
        // （"判据必须携带被验证性质的信息"）在探针层面的一次复现。
        //
        //   想证明"两个后端逐像素一致" -> 用 triangle / cube / texture
        //                                  那三个静态探针（它们确实逐字节相同）
        //   想证明"这一套上层代码在两个后端上都能跑出合理的多物体画面"
        //                                -> 用本探针
        //
        // 两个命题都值得验证，但它们不是同一个命题。
        // 把后者的输出当成前者的证据，就是"看起来验证过了"。
        std::fprintf(stderr,
                     "[scene] NOTE: this scene is time-animated, so this count varies between "
                     "runs of the SAME backend (observed range ~57). Do not read a "
                     "cross-backend difference here as a backend discrepancy -- use "
                     "--triangle-probe / --cube-probe / --texture-probe for pixel equality.\n");

        // 三个断言各自排除一类失败：
        //   全零      -> CopyTextureToBuffer 没写数据
        //   无几何    -> 什么都没画（绑定或 PSO 没生效）
        //   色相太少  -> 只画出了一个物体（每物体绑定没生效）
        const bool not_blank = (all_zero < (kWidth * kHeight) / 2);
        const bool has_geometry = (geometry_pixels > 20000);
        const bool many_colors = (distinct_hues >= 4);

        Probe::Step("scene", not_blank, "readback is not blank");
        Probe::Step("scene", has_geometry, "scene geometry covers pixels");
        Probe::Step("scene", many_colors, "multiple differently-coloured objects visible");
        scene_ok = not_blank && has_geometry && many_colors;
    }
    else
    {
        std::fprintf(stderr, "[scene] FAILED: MapBuffer(readback)\n");
    }

    if (scene_ok)
    {
        // 【走 stderr】关键结论不能用 stdout —— 它是有缓冲的，而本程序在
        // 退出时还会撞上已知的 DXGI 拆除崩溃（见 known-issue-dxgi-teardown），
        // 缓冲区内容会整个丢掉。
        // 症状很隐蔽：**测试通过了，但结论没打印出来**，验收脚本把它
        // 误判成失败。排查时还以为场景坏了，其实只是输出丢了。
        std::fprintf(
            stderr, "[scene] OK: %u objects, per-object VB + CB + BindGroup\n", object_count);
    }
    else
    {
        std::fprintf(stderr, "[scene] FAILED: the scene did not render as expected\n");
    }

    device->DestroySwapChain(swap_chain);
    Daedalus::RHI::Device::Destroy(device);
    window->ShutdownSystem();
    return scene_ok ? 0 : 1;
}

}  // namespace Daedalus::Render
