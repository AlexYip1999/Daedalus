// 纹理上传与采样探针
//
// 【这个文件要回答的问题：纹理数据真的从 CPU 走到了 GPU 的着色器里吗】
//
// 这是 M4 最后一块，也是"材质系统"的直接前置。它比前面的探针更难验证，
// 因为一条纹理采样路径上有四个独立的环节，任何一个断了表现都差不多
// （画面不对），但原因完全不同：
//
//   ① CPU 内存 -> staging 缓冲        （memcpy）
//   ② staging    -> 显存纹理           （CopyTextureRegion + 256 字节行距对齐）
//   ③ 纹理        -> SRV 描述符         （CreateShaderResourceView + 正确的格式）
//   ④ SRV + 采样器 -> 着色器            （root signature 的 t0/s0 与寄存器匹配）
//
// 只断言"画出了东西"对这四者**都没有鉴别力** —— 一个空描述符会让着色器
// 稳定采样到 (0,0,0,0)，那同样"画出了东西"（一片黑）。
//
// 所以这里的判据是**三种情况的对照**：
//
//   纹理 A 的中心纹素 = 鲜明颜色 1  ->  屏幕中心必须是颜色 1
//   纹理 B 的中心纹素 = 鲜明颜色 2  ->  屏幕中心必须是颜色 2
//   两张纹理的其余部分相同
//
// 三条断言合起来才能定位故障：
//   * A、B 都等于各自的期望值  -> ①②③④ 全部正确
//   * A、B 都等于 (0,0,0,0)    -> ③ 或 ④ 断了（空描述符/寄存器不匹配）
//   * A 等于 B（但都不是 0）    -> ③ 断了（两个 BindGroup 指向了同一个 SRV）
//   * 都等于某个错误颜色        -> ② 的行距或格式错了
//
// 【为什么用最近邻采样器】
// 线性过滤会在纹素之间插值，于是"中心像素应该是什么"取决于采样点
// 落在纹素的哪一侧。最近邻让结果就是某个纹素的原始值，可以精确断言。
// 过滤模式是无关变量，必须控制住 —— 这不是为了测试而简化。
//
// 【为什么用全屏四边形】
// 它让"屏幕坐标 -> UV"成为恒等映射，于是"纹理中心"与"屏幕中心"
// 直接对应，期望值可以手算。立方体的透视投影会让这件事变成
// 一堆矩阵推导，而那些推导本身不是本次要检验的东西。
//
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/shader/shader_loader.hpp"
#include "runtime/function/window/glfw_window.hpp"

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

using namespace Daedalus::RHI;

// 【本文件里的 ok 一律用 `&=` 累加，本轮修过一次】
// 原来是 `ok = Step(...)`（覆盖式），于是靠后的断言一通过就会把前面
// 失败的记录擦掉 —— 症状是"打了 FAILED 但退出码 0"。
// 完整说明与判据写在 render_pass_probe.cpp 的同名函数上方。
// The exit code is derived from this counter, not from ok -- see the note above.
int g_step_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_step_failures;
    }
    std::fprintf(stderr, "[texture-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// 加载一个字节码并创建 RHI 着色器句柄（与其它探针一致的做法）
//
// 【这一处曾经硬编码 .dxil + "main" + DXIL/DXBC 二选一】
// 三个都在只有 D3D12 时"恰好成立"，而 Vulkan 上三个都要变：
// 文件扩展名 .spv、入口名 VSMain/PSMain（见 CMake 的 -E 参数）、
// 格式标签 SPIRV。所以现在全部由调用方给 ——
// 这是"跨后端时，被一个后端忽略的字段是第一批要检查的"的又一次应用。
ShaderHandle LoadAndCreateShader(Device* device,
                                 const char* dir,
                                 const char* file,
                                 ShaderStage stage,
                                 const char* debug_name,
                                 const char* entry_point)
{
    const std::string path = std::string(dir) + "/" + file;

    Daedalus::Shader::LoadedBytecode loaded;
    std::string error;
    if (!Daedalus::Shader::LoadShaderBytecode(path.c_str(), loaded, error))
    {
        std::fprintf(
            stderr, "[texture-probe] failed to load %s: %s\n", path.c_str(), error.c_str());
        return {};
    }

    ShaderBytecodeFormat format = ShaderBytecodeFormat::DXIL;
    switch (loaded.format)
    {
        case Daedalus::Shader::BytecodeFormat::RawDxil: format = ShaderBytecodeFormat::DXIL; break;
        case Daedalus::Shader::BytecodeFormat::DxcContainer:
            format = ShaderBytecodeFormat::DXBC;
            break;
        case Daedalus::Shader::BytecodeFormat::Spirv: format = ShaderBytecodeFormat::SPIRV; break;
        case Daedalus::Shader::BytecodeFormat::Unknown:
            std::fprintf(stderr, "[texture-probe] '%s' has an unrecognised format\n", path.c_str());
            return {};
    }

    ShaderDesc desc;
    desc.stage = stage;
    desc.format = format;
    desc.bytecode = loaded.bytes.data();
    desc.size = loaded.bytes.size();
    desc.entry_point = entry_point;
    desc.debug_name = debug_name;
    return device->CreateShader(desc);
}

// 全屏四边形：两个三角形（6 个顶点，不用索引缓冲）
//
// 【为什么不用索引缓冲】这里是 6 个顶点 vs 4 个顶点 + 6 个索引，
// 省下的字节数还不如多一个绑定状态的成本。这个探针要检验的是纹理路径，
// 输入装配越简单越好 —— 出问题时能少一个怀疑对象。
struct QuadVertex
{
    float position[3];
    float uv[2];
};

// 生成纹理数据：所有纹素 = base，中心 2x2 = center
//
// 【为什么改中心 2x2 而不是单个纹素】
// 采样点恰好落在纹素中心还是边界，取决于 UV 与纹理尺寸的配合
// （4x4 纹理在 0.5 处采样正落在四纹素的交界）。改 2x2 让"中心采样到
// 哪个纹素"的歧义消失 —— 无论落在交界处偏向哪一边，都在 center 里。
// 这样断言就不依赖于我对 D3D12 采样点约定的精确理解，
// 而那本来也不是本次要检验的东西。
std::vector<uint8_t>
MakeTextureData(uint32_t width, uint32_t height, const uint8_t base[4], const uint8_t center[4])
{
    std::vector<uint8_t> data(static_cast<size_t>(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            const bool is_center =
                (x == width / 2 - 1 || x == width / 2) && (y == height / 2 - 1 || y == height / 2);
            const uint8_t* src = is_center ? center : base;
            const size_t offset = (static_cast<size_t>(y) * width + x) * 4;
            data[offset + 0] = src[0];
            data[offset + 1] = src[1];
            data[offset + 2] = src[2];
            data[offset + 3] = src[3];
        }
    }
    return data;
}

}  // namespace

// 【本探针的签名在本轮改过：加了 BackendApi 与着色器名录】
//
// 与 triangle / cube / swapchain 探针同一个手法：**同一个函数体，
// 只换参数**，在两个后端上各跑一遍。四项由调用方给（目录、扩展名、
// 两个入口名），于是探针体里没有一处 if (backend == ...)。
//
// 【这个探针是 Vulkan 上最后一个"能证明描述符模型完整"的探针】
// 它同时用到：纹理（含上传）、采样器、BindGroup 里的
// SampledTexture + Sampler 组合。三样在 Vulkan 上都是本轮或上一轮
// 才落地的，所以它一通，set = 2（每材质）那组绑定就在两个后端上
// 都成立 —— 而那是 M6 材质系统的前提。
int RunTextureProbe(const char* shader_output_dir,
                    uint32_t frames_to_render,
                    BackendApi api,
                    const char* shader_extension,
                    const char* vs_entry,
                    const char* ps_entry)
{
    std::fprintf(stderr, "\n=== texture upload + sampling probe (M4) ===\n");
    std::fprintf(stderr, "[texture-probe] shader dir: %s\n", shader_output_dir);

    DeviceDesc device_desc;
    device_desc.api = api;
    device_desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    device_desc.frames_in_flight = 2;
    device_desc.debug_name = "DaedalusTextureProbe";

    Device* device = Device::Create(device_desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[texture-probe] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = 256;
    window_info.height = 256;
    window_info.title = "Daedalus texture probe";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = 256;
    swap_desc.height = 256;
    swap_desc.vsync = false;

    const SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!Step(swap_chain.IsValid(), "CreateSwapChain"))
    {
        Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    bool ok = true;
    constexpr uint32_t kWidth = 256;
    constexpr uint32_t kHeight = 256;

    // ── 纹理数据 ─────────────────────────────────────────────────
    //
    // 用 B8G8R8A8_UNORM —— 与后备缓冲同格式，于是"采样结果"与
    // "回读结果"的通道顺序一致，不需要在断言里做通道换算。
    // 用 R8G8B8A8 的话，纹理里的 R 与回读出来的 B 位置不同，
    // 断言里就要多一层变换 —— 那层变换本身也是一个可能出错的地方。
    //
    // 颜色选得三通道都不同，这样 R/B 互换（BGRA 与 RGBA 的经典错位）
    // 也会被检出。
    constexpr uint32_t kTexSize = 4;
    const uint8_t base_color[4] = {40, 40, 40, 255};  // 深灰 (B,G,R,A)

    // 纹理 A 的中心：蓝通道突出，且 **B 与 R 明显不同**
    //
    // 【为什么 B 与 R 要取不同的值】这是对"通道顺序错位"的防护：
    // 如果 SRV 的格式把 BGRA 当成 RGBA 解释，读出来的 R 与 B 会互换 ——
    // 若两者恰好相等（例如都取 30），互换后结果不变，断言照样通过。
    // 这类"检查在被测性质的对称性下失效"和"判据不携带信息"是同一类问题，
    // 只是成因不同：前者是判据选得不够敏感，后者是判据与故障无关。
    // 取 (B=240, G=30, R=90) 让三个通道两两不等，任何错位都会被抓到。
    const uint8_t center_a[4] = {240, 30, 90, 255};
    // 纹理 B 的中心：绿通道突出，同样三通道两两不等
    const uint8_t center_b[4] = {30, 240, 200, 255};

    const std::vector<uint8_t> data_a = MakeTextureData(kTexSize, kTexSize, base_color, center_a);
    const std::vector<uint8_t> data_b = MakeTextureData(kTexSize, kTexSize, base_color, center_b);

    // ── 两张纹理 ─────────────────────────────────────────────────
    //
    // 【initial_state = ShaderResource】
    // 采样要求纹理处于 PIXEL_SHADER_RESOURCE 状态。CreateBindGroup 会校验
    // 这一点并报错 —— 所以这里必须给对。给 ShaderResource 也意味着
    // CreateTexture 内部的 staging 上传会把资源转到这个状态
    // （上传时临时在 COPY_DEST，拷完转到 SSRV）。
    const auto make_texture = [&](const std::vector<uint8_t>& data, const char* name)
    {
        TextureDesc desc;
        desc.width = kTexSize;
        desc.height = kTexSize;
        desc.depth = 1;
        desc.mip_levels = 1;
        desc.array_size = 1;
        desc.format = TextureFormat::B8G8R8A8_UNORM;
        desc.initial_state = ResourceState::ShaderResource;
        desc.initial_data = data.data();
        desc.debug_name = name;
        return device->CreateTexture(desc);
    };

    const TextureHandle texture_a = make_texture(data_a, "ProbeTextureA");
    ok &= Step(texture_a.IsValid(), "CreateTexture(A, 4x4, uploaded via staging)");

    const TextureHandle texture_b = make_texture(data_b, "ProbeTextureB");
    ok &= Step(texture_b.IsValid(), "CreateTexture(B, 4x4, uploaded via staging)");

    // 采样器：最近邻 + Clamp，让结果精确可判
    SamplerDesc sampler_desc;
    sampler_desc.min_filter = SamplerDesc::Filter::Nearest;
    sampler_desc.mag_filter = SamplerDesc::Filter::Nearest;
    sampler_desc.mip_filter = SamplerDesc::Filter::Nearest;
    sampler_desc.address_u = SamplerDesc::AddressMode::Clamp;
    sampler_desc.address_v = SamplerDesc::AddressMode::Clamp;
    sampler_desc.debug_name = "ProbeNearestClamp";
    const SamplerHandle sampler = device->CreateSampler(sampler_desc);
    ok &= Step(sampler.IsValid(), "CreateSampler(nearest, clamp)");

    // ── 管线布局：set 2 = 材质（t0 纹理 + s0 采样器）──────────────
    //
    // 【为什么用 kMaterial 而不是 kFrame】
    // set 的编号表达的是**更新频率**：set 0 每帧、set 1 每 pass、
    // set 2 每材质、set 3 bindless。纹理与采样器恰好是"每个材质不同"
    // 的东西，所以放在 kMaterial。这个选择不是形式上的 ——
    // 它决定了将来"切换材质"时哪些描述符需要重设。
    PipelineLayoutDesc layout_desc;
    layout_desc.debug_name = "TextureProbeLayout";

    BindingSetDesc material_set;
    material_set.set = BindingSetSlot::kMaterial;

    BindingDesc texture_binding;
    texture_binding.binding = 0;  // t0
    texture_binding.type = BindingType::SampledTexture;
    texture_binding.count = 1;
    material_set.bindings.push_back(texture_binding);

    BindingDesc sampler_binding;
    sampler_binding.binding = 1;  // s0
    sampler_binding.type = BindingType::Sampler;
    sampler_binding.count = 1;
    material_set.bindings.push_back(sampler_binding);

    layout_desc.sets.push_back(material_set);

    const PipelineLayoutHandle layout = device->CreatePipelineLayout(layout_desc);
    ok &= Step(layout.IsValid(), "CreatePipelineLayout(set 2 = t0 texture + s0 sampler)");

    // ── 两个 BindGroup（唯一的差别是引用了哪张纹理）────────────────
    const auto make_bind_group = [&](TextureHandle tex, const char* name)
    {
        BindGroupDesc desc;
        desc.layout = layout;
        desc.set = BindingSetSlot::kMaterial;
        desc.debug_name = name;

        BindGroupItem tex_item;
        tex_item.binding = 0;
        tex_item.type = BindingType::SampledTexture;
        tex_item.texture = tex;
        desc.items.push_back(tex_item);

        BindGroupItem sampler_item;
        sampler_item.binding = 1;
        sampler_item.type = BindingType::Sampler;
        sampler_item.sampler = sampler;
        desc.items.push_back(sampler_item);

        return device->CreateBindGroup(desc);
    };

    const BindGroupHandle group_a = make_bind_group(texture_a, "BindGroupA");
    ok &= Step(group_a.IsValid(), "CreateBindGroup(A: texture A + sampler)");

    const BindGroupHandle group_b = make_bind_group(texture_b, "BindGroupB");
    ok &= Step(group_b.IsValid(), "CreateBindGroup(B: texture B + sampler)");

    // ── 无效纹理句柄：两个后端都必须让**整个调用失败** ────────────
    //
    // 【为什么要主动打这一次】本轮把 D3D12 侧四个"只打印然后 continue"
    // 的分支改成了让调用失败，而**正常的调用方不会传无效句柄** ——
    // 不主动触发的话，这四条改动没有任何调用点。
    //
    // 【为什么 continue 是错的】描述符堆的内存不清零，而每帧的分配区
    // 是复用的 —— 于是没被写入的那个槽位里留着**上一帧某个别的资源**
    // 的描述符。着色器稳定地采样到一张无关的纹理，画面"有内容但不对"。
    // 空描述符至少会让着色器稳定读到 0（指向"纹理是黑的"），
    // 而留着旧描述符连那个方向都指不出来。
    //
    // Vulkan 侧对同一个错误本来就是让整个调用失败，所以这里断言的是
    // **两个后端共有的**行为。
    {
        std::fprintf(stderr,
                     "[texture-probe] the next backend message MUST be a refusal "
                     "(expected, NOT a failure): bind group with an invalid texture\n");
        const BindGroupHandle bad = make_bind_group(Daedalus::RHI::TextureHandle{}, "BadBindGroup");
        ok &= Step(!bad.IsValid(),
                   "CreateBindGroup with an invalid texture FAILS the whole call (both backends)");
    }

    // ── 着色器与 PSO ─────────────────────────────────────────────
    const std::string vs_file = std::string("texture.vert.hlsl.") + shader_extension;
    const std::string ps_file = std::string("texture.frag.hlsl.") + shader_extension;

    const ShaderHandle vs = LoadAndCreateShader(
        device, shader_output_dir, vs_file.c_str(), ShaderStage::Vertex, "TextureVS", vs_entry);
    ok &= Step(vs.IsValid(), "CreateShader(texture.vert)");

    const ShaderHandle ps = LoadAndCreateShader(
        device, shader_output_dir, ps_file.c_str(), ShaderStage::Pixel, "TexturePS", ps_entry);
    ok &= Step(ps.IsValid(), "CreateShader(texture.frag)");

    RenderPipelineDesc pso_desc;
    pso_desc.debug_name = "TextureProbePSO";
    pso_desc.layout = layout;
    pso_desc.vs = vs;
    pso_desc.ps = ps;
    pso_desc.color_count = 1;
    pso_desc.color_formats[0] = TextureFormat::B8G8R8A8_UNORM;
    // 2D 全屏四边形不需要深度缓冲 —— depth_format 留 Unknown，
    // 并且显式关掉深度测试。**这两件事必须一致**：
    // 只关测试但 PSO 里带深度格式、或反过来，都会得到"能创建但画不出东西"
    // 的 PSO（见 d3d12_pipeline.cpp 里关于深度状态的说明）。
    pso_desc.depth_format = TextureFormat::Unknown;
    pso_desc.depth_stencil = DepthStencilState::Disabled();
    pso_desc.raster.cull_mode = CullMode::None;

    VertexAttribute attrs[2];
    attrs[0].location = 0;
    attrs[0].format = TextureFormat::R32G32B32_FLOAT;
    attrs[0].offset = 0;
    attrs[0].semantic = "POSITION";
    // 【location 是语义索引，不是语义名】
    // HLSL 里 TEXCOORD0 的语义名是 TEXCOORD、索引是 0。
    // 这一条踩过坑：曾经把 location 当成语义名的一部分去拼，
    // 结果得到 TEXCOORD1 的签名不匹配，报错却指向"语义不匹配"很难归因。
    attrs[1].location = 1;
    attrs[1].format = TextureFormat::R32G32_FLOAT;
    attrs[1].offset = sizeof(float) * 3;
    attrs[1].semantic = "TEXCOORD";

    pso_desc.vertex_layout.stride = sizeof(QuadVertex);
    pso_desc.vertex_layout.attributes.push_back(attrs[0]);
    pso_desc.vertex_layout.attributes.push_back(attrs[1]);

    const PipelineHandle pipeline = device->CreateRenderPipeline(pso_desc);
    ok &= Step(pipeline.IsValid(), "CreateRenderPipeline(fullscreen quad + texture)");

    if (!ok)
    {
        std::fprintf(stderr, "[texture-probe] setup failed, aborting\n");
        Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // ── 全屏四边形顶点 ───────────────────────────────────────────
    //
    // 【UV 的 y 方向】D3D12 纹理坐标原点在左上角。
    // position.y = +1 是屏幕顶部，配 uv.y = 0（纹理顶部）。
    // 写反的症状是纹理上下颠倒，而它很容易被误认为"图片本身有问题"。
    const QuadVertex kQuad[6] = {
        {{-1.0f, 1.0f, 0.0f}, {0.0f, 0.0f}},  // 左上
        {{1.0f, 1.0f, 0.0f}, {1.0f, 0.0f}},  // 右上
        {{1.0f, -1.0f, 0.0f}, {1.0f, 1.0f}},  // 右下
        {{-1.0f, 1.0f, 0.0f}, {0.0f, 0.0f}},  // 左上
        {{1.0f, -1.0f, 0.0f}, {1.0f, 1.0f}},  // 右下
        {{-1.0f, -1.0f, 0.0f}, {0.0f, 1.0f}},  // 左下
    };

    BufferDesc vb_desc;
    vb_desc.size = sizeof(kQuad);
    vb_desc.stride = sizeof(QuadVertex);
    vb_desc.usage = BufferUsage::Vertex;
    vb_desc.initial_data = kQuad;
    vb_desc.debug_name = "TextureProbeQuadVB";
    const BufferHandle quad_vb = device->CreateBuffer(vb_desc);
    ok &= Step(quad_vb.IsValid(), "CreateBuffer(fullscreen quad, DEFAULT heap via staging)");

    // ── 回读缓冲 ─────────────────────────────────────────────────
    TextureCopy region;
    region.texture = device->GetCurrentBackBuffer(swap_chain);
    region.mip_level = 0;
    region.array_slice = 0;
    region.x = 0;
    region.y = 0;
    region.z = 0;
    region.width = kWidth;
    region.height = kHeight;
    region.depth = 1;

    const TextureCopyRequirements req = device->QueryTextureCopyRequirements(region);
    ok &= Step(req.row_pitch > 0 && req.total_bytes > 0, "QueryTextureCopyRequirements");

    BufferDesc rb_desc;
    rb_desc.usage = BufferUsage::CpuWritable | BufferUsage::CopyDst;
    rb_desc.size = req.total_bytes;
    rb_desc.debug_name = "TextureProbeReadbackA";
    const BufferHandle readback_a = device->CreateBuffer(rb_desc);
    ok &= Step(readback_a.IsValid(), "CreateBuffer(readback A)");

    BufferDesc rb2_desc = rb_desc;
    rb2_desc.debug_name = "TextureProbeReadbackB";
    const BufferHandle readback_b = device->CreateBuffer(rb2_desc);
    ok &= Step(readback_b.IsValid(), "CreateBuffer(readback B)");

    region.dst_buffer = readback_a;
    TextureCopy region_b = region;
    region_b.dst_buffer = readback_b;

    // 各渲染一帧，分别读回。用不同的回读缓冲 ——
    // 合用会让第二次拷贝覆盖第一次的结果，对照就失去意义
    // （这个错误在本项目里已经犯过一次，见 cube 探针的注释）。
    for (int pass = 0; pass < 2; ++pass)
    {
        const BindGroupHandle group = (pass == 0) ? group_a : group_b;
        TextureCopy& target_region = (pass == 0) ? region : region_b;

        device->BeginFrame();
        CommandList* cmd = device->GetCommandList();
        cmd->Begin();

        const TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
        cmd->Transition(back_buffer, ResourceState::Present, ResourceState::RenderTarget);

        CommandList::RenderTargets targets;
        targets.color[0] = back_buffer;
        targets.color_count = 1;
        // 清屏色选一个与纹理内容都不相同的值，这样"什么都没画"、
        // "画了但采样到 0"、"画对了"三种情况互不混淆。
        targets.SetColorClear(0, 0.5f, 0.0f, 0.5f, 1.0f);
        cmd->SetRenderTargets(targets);

        cmd->SetPipelineLayout(layout);
        cmd->SetPipeline(pipeline);

        // ── 绑错 set 号必须被拒绝（每后端只打一次）──────────────────
        //
        // 【为什么要主动打这一次】
        // 本轮给 D3D12 补了 `entry->set != set` 这条检查（Vulkan 一直有），
        // 而**正常的调用方不会绑错 set** —— 不主动触发的话，它就是一条
        // 零调用点的检查，写错了也没有东西能发现。
        //
        // 后果本身在 D3D12 的 `SetBindGroup` 结尾注释里已经写着：
        // "绑错 set 的表现都是'着色器读到垃圾'，而不是报错" ——
        // 也就是说这是一条**已知的、无提示的失效模式**，安全网不该有洞。
        //
        // 判据在验收脚本里：日志必须出现这条拒绝，而且两个后端都要有。
        // 只在第一趟打一次（本函数跑两趟：纹理 A 与纹理 B），避免刷屏。
        if (pass == 0)
        {
            std::fprintf(stderr,
                         "[texture-probe] the next backend message MUST be a refusal "
                         "(expected, NOT a failure): bind group set mismatch\n");
            cmd->SetBindGroup(BindingSetSlot::kFrame, group);
        }

        cmd->SetBindGroup(BindingSetSlot::kMaterial, group);
        cmd->SetVertexBuffer(0, quad_vb);
        cmd->Draw(6, 0);

        cmd->EndRenderPass();

        target_region.texture = back_buffer;
        cmd->Transition(back_buffer, ResourceState::RenderTarget, ResourceState::CopySrc);
        cmd->CopyTextureToBuffer(target_region);
        cmd->Transition(back_buffer, ResourceState::CopySrc, ResourceState::Present);

        cmd->End();
        device->EndFrame();
    }

    device->WaitIdle();

    // ── 断言 ─────────────────────────────────────────────────────
    //
    // 采样屏幕中心。全屏四边形的 UV 在屏幕上是 [0,1] 线性映射，
    // 所以屏幕中心对应 UV (0.5, 0.5) —— 也就是纹理中心那个 2x2 区域。
    constexpr uint32_t kSampleX = kWidth / 2;
    constexpr uint32_t kSampleY = kHeight / 2;

    struct Sample
    {
        uint8_t b, g, r, a;
        bool always_zero;
    };

    const auto sample_center = [&](BufferHandle buf, const char* label)
    {
        Sample out{0, 0, 0, 0, false};
        const Device::MappedBuffer mapped = device->MapBuffer(buf);
        if (!mapped.is_valid)
        {
            std::fprintf(stderr, "[texture-probe] MapBuffer(%s) failed\n", label);
            out.always_zero = true;
            return out;
        }
        const uint8_t* pixel = static_cast<const uint8_t*>(mapped.data) +
                               static_cast<size_t>(kSampleY) * mapped.row_pitch +
                               static_cast<size_t>(kSampleX) * 4;
        out.b = pixel[0];
        out.g = pixel[1];
        out.r = pixel[2];
        out.a = pixel[3];
        device->UnmapBuffer(buf);
        return out;
    };

    const Sample got_a = sample_center(readback_a, "A");
    const Sample got_b = sample_center(readback_b, "B");

    std::fprintf(
        stderr,
        "[texture-probe] center pixel: A=(b=%u g=%u r=%u a=%u) expected=(b=%u g=%u r=%u a=%u)\n",
        got_a.b,
        got_a.g,
        got_a.r,
        got_a.a,
        center_a[0],
        center_a[1],
        center_a[2],
        center_a[3]);
    std::fprintf(
        stderr,
        "[texture-probe] center pixel: B=(b=%u g=%u r=%u a=%u) expected=(b=%u g=%u r=%u a=%u)\n",
        got_b.b,
        got_b.g,
        got_b.r,
        got_b.a,
        center_b[0],
        center_b[1],
        center_b[2],
        center_b[3]);

    // 容差 2：纹理数据经过 UNORM 往返与最近邻采样，不应该有插值误差，
    // 但保留极小容差以免某代驱动在 sRGB/舍入上有一两级的差异。
    // 2 远小于 A 与 B 之间的差距（210），不会让"采到了另一张纹理"蒙混过关。
    //
    // 【名字不能叫 near】Windows SDK 的 windef.h 里有一个空宏
    // `#define near`（16 位时代的遗留），它会把这一行展开成
    // `const auto = [](...)`，报错是 "no variable declared before '='" ——
    // 一个完全看不出与 windows.h 有关的错误。同类还有 `far`。
    // 这也是本文件顶部要把 WIN32_LEAN_AND_MEAN / NOMINMAX 放在最前面的同类问题。
    const auto within_tolerance = [](uint8_t x, uint8_t y)
    {
        const int d = static_cast<int>(x) - static_cast<int>(y);
        return (d < 0 ? -d : d) <= 2;
    };

    const bool a_matches =
        within_tolerance(got_a.b, center_a[0]) && within_tolerance(got_a.g, center_a[1]) &&
        within_tolerance(got_a.r, center_a[2]) && within_tolerance(got_a.a, center_a[3]);
    const bool b_matches =
        within_tolerance(got_b.b, center_b[0]) && within_tolerance(got_b.g, center_b[1]) &&
        within_tolerance(got_b.r, center_b[2]) && within_tolerance(got_b.a, center_b[3]);

    const auto is_black = [](const Sample& s)
    {
        return s.b <= 2 && s.g <= 2 && s.r <= 2;
    };

    // ① 采样到的就是纹理 A 的中心颜色
    ok &= Step(a_matches,
               "texture A: sampled colour equals the uploaded centre texel "
               "(upload + SRV + sampler + registers all correct)");

    // ② 采样到的就是纹理 B 的中心颜色
    ok &= Step(b_matches, "texture B: sampled colour equals the uploaded centre texel");

    // ③ 换纹理必须换结果 —— 这是"绑定真的生效"的判据
    //
    // 【为什么 ①② 通过之后还需要这一条】
    // ①② 各自独立地通过，理论上已经覆盖了；但它们在同一个进程里、
    // 用同一套描述符堆。如果实现上把两个 BindGroup 的 SRV 写到了
    // **同一个描述符槽位**，那么最后一次写入（B）会覆盖 A ——
    // 此时只有 B 通过、A 失败，①② 的组合就能抓到。
    // 反过来，如果实现只写了一次描述符而两个 BindGroup 恰好都读它，
    // 同样会被 ① 抓到。
    //
    // 所以这一条严格来说是冗余的。保留它的理由是**它把结论说清楚了**：
    // 读者一眼能看到"换纹理 -> 换结果"这个物理事实，
    // 而不需要自己在脑子里做上面那段推理。
    const bool different =
        !(within_tolerance(got_a.b, got_b.b) && within_tolerance(got_a.g, got_b.g) &&
          within_tolerance(got_a.r, got_b.r));
    ok &= Step(different && !is_black(got_a) && !is_black(got_b),
               "binding two different textures produces two different images "
               "(a shared SRV descriptor slot would fail this)");

    device->Destroy(quad_vb);
    device->Destroy(readback_a);
    device->Destroy(readback_b);
    device->Destroy(texture_a);
    device->Destroy(texture_b);
    device->Destroy(sampler);
    Device::Destroy(device);
    window->ShutdownSystem();

    const bool all_passed = ok && g_step_failures == 0;
    std::fprintf(stderr, "\n=== texture probe %s ===\n", all_passed ? "DONE" : "FAILED");
    return all_passed ? 0 : 1;
}

}  // namespace Daedalus::Render
