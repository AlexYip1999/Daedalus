//
// 三角形探针 —— M3 的验收
//
// 【这是本项目第一个"真正的里程碑"】
// 它跑通的是完整的图形管线：着色器 -> 绑定布局(root signature) -> PSO
// -> 命令列表绑定 -> Draw。
//
// 【为什么用隐藏窗口】
// 和交换链探针同样的理由：管线的正确性不依赖窗口可见性。
// 但**这一支的意义在于它是自动化可验证的** —— 渲染管线出问题时的
// 症状往往只是"黑屏"，而黑屏无法告诉你哪一步错了。
// 这里每一步都单独报告，失败的那一行会指出该怀疑哪里。
//
// 【M3 刻意不用任何 Buffer】
// triangle.vert.hlsl 用 SV_VertexID 直接算三角形，不读顶点缓冲、
// 不绑常量缓冲。目的是把"管线能不能通"与"资源/绑定模型对不对"
// 分开验证。顶点缓冲与常量缓冲都留到 M4。
// 一次只引入一个变量。
//
#include "runtime/function/render/rhi/device.hpp"
#include "runtime/function/render/rhi/command_list.hpp"
#include "runtime/function/shader/shader_loader.hpp"
#include "runtime/function/window/glfw_window.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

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
    // stderr 无缓冲：崩溃时不会丢进度（见 docs/known-issue-dxgi-teardown.md）
    std::fprintf(stderr, "[triangle-probe] %-52s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// "这个像素算不算几何" —— 两处计数**必须用同一个判据**。
//
// 【为什么它被提出来成一个函数，而不是两处各写一遍】
// 写 push constant 那一节时我在第二处用了另一个判据
// （"任一通道 > 40"），然后打印出 "geometry pixels = 56448
// (was 52004 before the offset)"。
//
// 那个 52004 **不是同一个量** —— 它是用"明显饱和"的判据数出来的，
// 而 56448 是用"有点亮"数出来的。两个数放在一起对比，读起来像
// "偏移之后几何变多了"，而实际上那是**两把不同的尺子**。
//
// 更糟的是它出现在一个**负例**里：当时 push constant 是空实现，
// 正确的结果本应是"两个数相等"。数字不等会让人去查
// "为什么推了偏移几何反而变多"，而那是条错的路。
//
// 判据：**凡是要放在一起比较的两个数，必须来自同一段代码。**
// 复制一份表达式"看起来一样"是靠不住的 —— 改一处就会分叉。
bool IsGeometryPixel(uint8_t r, uint8_t g, uint8_t b)
{
    const uint32_t brightest = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
    const uint32_t min_channel = (r < g) ? ((r < b) ? r : b) : ((g < b) ? g : b);
    return brightest > 90 && (brightest - min_channel) > 40;
}

// 从磁盘加载一份着色器并创建 RHI 句柄。
//
// 【本函数在泛化到两个后端时改过一处，值得记下来】
//
// 原来 format 是二选一：RawDxil -> DXIL，否则 DXBC。
// **加进 SPIR-V 之后那个二选一就错了** —— SPIR-V 会被归到
// "否则" 分支，于是被标成 DXBC 交给 Vulkan，而 Vulkan 只吃 SPIR-V。
//
// 这类"两个选项时够用、第三个出现就错"的写法在枚举上很常见，
// 而它的危险在于改的人不会想到去看这里。所以现在写成显式三分支，
// 且**不认识就报错**而不是猜一个。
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
        std::fprintf(stderr, "[triangle-probe] %s\n", error.c_str());
        return {};
    }

    Daedalus::RHI::ShaderBytecodeFormat rhi_format = Daedalus::RHI::ShaderBytecodeFormat::DXIL;
    switch (loaded.format)
    {
        case Daedalus::Shader::BytecodeFormat::RawDxil:
            rhi_format = Daedalus::RHI::ShaderBytecodeFormat::DXIL;
            break;
        case Daedalus::Shader::BytecodeFormat::DxcContainer:
            rhi_format = Daedalus::RHI::ShaderBytecodeFormat::DXBC;
            break;
        case Daedalus::Shader::BytecodeFormat::Spirv:
            rhi_format = Daedalus::RHI::ShaderBytecodeFormat::SPIRV;
            break;
        case Daedalus::Shader::BytecodeFormat::Unknown:
            std::fprintf(
                stderr, "[triangle-probe] '%s' has an unrecognised format\n", path.c_str());
            return {};
    }

    Daedalus::RHI::ShaderDesc shader_desc;
    shader_desc.stage = stage;
    // 按**实际识别结果**填，不硬编码 —— 硬编码一种会在换编译参数后失效。
    shader_desc.format = rhi_format;
    shader_desc.bytecode = loaded.bytes.data();
    shader_desc.size = loaded.bytes.size();
    // 【入口点名：D3D12 忽略它，Vulkan 必须靠它】
    //
    // 这一处是泛化到两个后端时暴露的：原来写死 "main"，
    // 而 dxc 编 SPIR-V 时的入口名是 **HLSL 函数名**（VSMain/PSMain）。
    // D3D12 侧完全不受影响（入口名烘在字节码里），
    // 而 Vulkan 直接报 pName entrypoint not found。
    //
    // 所以现在由调用方按后端给出 —— 这是"跨后端时，
    // 被一个后端忽略的字段是第一批要检查的"的一个实例。
    shader_desc.entry_point = entry_point;
    shader_desc.debug_name = debug_name;

    return device->CreateShader(shader_desc);
}
}  // namespace

// 【本探针的签名在本轮改过：加了 BackendApi 与着色器目录】
//
// 与 swapchain 探针同一个手法：**同一个函数体，只换一个参数**，
// 在两个后端上各跑一遍。而着色器目录必须由调用方给 ——
// DXIL 与 SPIR-V 在不同目录（build/shader 与 build/shader_spv），
// 而"该用哪个"取决于后端。
//
// 【为什么不让探针自己按后端拼路径】
// 那条 if 会出现在探针体内部 —— 而"探针体里出现后端判断"
// 正是这个手法要排除的东西。放在参数里，"只换一个参数"才成立。
int RunTriangleProbe(const char* shader_output_dir,
                     uint32_t frames_to_render,
                     Daedalus::RHI::BackendApi api,
                     const char* shader_extension,
                     const char* vs_entry,
                     const char* ps_entry)
{
    const char* api_name = Daedalus::RHI::ToString(api);
    std::fprintf(stderr, "\n=== triangle probe (M3) -- backend=%s ===\n", api_name);
    std::fprintf(stderr, "[triangle-probe] shader dir: %s\n", shader_output_dir);

    Daedalus::RHI::DeviceDesc device_desc;
    device_desc.api = api;
    device_desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    device_desc.frames_in_flight = 2;
    device_desc.adapter_index = 0;
    device_desc.debug_name = "DaedalusTriangleProbe";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(device_desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[triangle-probe] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = 640;
    window_info.height = 360;
    window_info.title = "Daedalus triangle probe";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    Daedalus::RHI::SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = 640;
    swap_desc.height = 360;
    swap_desc.vsync = false;

    const Daedalus::RHI::SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!Step(swap_chain.IsValid(), "CreateSwapChain"))
    {
        Daedalus::RHI::Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // ── ① 着色器 ──────────────────────────────────────────────────
    //
    // 【为什么用 ok 链而不是 goto】
    // goto 会跳过后续变量的初始化，C++ 直接拒绝编译
    // （"initialization is skipped by 'goto'"）。在需要逐步失败、
    // 每步都有局部变量的场景里，串联的 bool 比 goto 更省事也更清晰。
    bool ok = true;

    // ── 回读缓冲 ──────────────────────────────────────────────────
    //
    // 【行对齐 256 字节：一个"常见分辨率碰巧都对"的陷阱】
    // D3D12 要求回读缓冲里每一行的起始地址是 256 的倍数
    // （D3D12_TEXTURE_DATA_PITCH_ALIGNMENT）。
    //
    //   640 × 4  = 2560  -> 恰好是 256 的倍数  ✓
    //   1280 × 4 = 5120  -> 恰好是 256 的倍数  ✓
    //   1920 × 4 = 7680  -> 恰好是 256 的倍数  ✓
    //   1919 × 4 = 7676  -> **不是**，必须补到 7936
    //
    // 于是"直接用 width*4 当 pitch"在小分辨率上能跑，换成奇数宽就崩 ——
    // 而且错误信息不会提"对齐"。所以这里显式算对齐后的 pitch，
    // 并把它一路传到 CopyTextureToBuffer。
    // ── 回读缓冲 ──────────────────────────────────────────────────
    //
    // 【行距不再由调用方决定 —— 这是抽象层的一次真实修正】
    //
    // 原来的写法是自己算 `((width*4 + 255)/256)*256` 并把它传给
    // CopyTextureToBuffer。那个 256 是 **D3D12 的要求**
    // （D3D12_TEXTURE_DATA_PITCH_ALIGNMENT），而 Vulkan 没有。
    // 于是"能在 D3D12 上跑"的代价被写进了上层代码。
    //
    // 现在改成：**先问后端需要多大的缓冲**，再按它建；行距由后端决定，
    // 并通过 MappedBuffer::row_pitch 回报。
    constexpr uint32_t kWidth = 640;
    constexpr uint32_t kHeight = 360;

    Daedalus::RHI::TextureCopy readback_region;
    readback_region.width = kWidth;
    readback_region.height = kHeight;
    readback_region.depth = 1;
    readback_region.dst_offset = 0;
    // 【必须在这里就填源纹理】requirements 依赖源纹理的格式 ——
    // 不同的像素格式有不同的紧凑行距。漏填的话查询会失败。
    readback_region.texture = device->GetCurrentBackBuffer(swap_chain);

    // 【在 Device 上问，不是在 CommandList 上】
    // 这里是帧循环**之外**。在 BeginFrame 之前调 GetCommandList() 会创建
    // 命令列表并关联分配器，随后 BeginFrame 重置分配器就失败了 ——
    // 而报错是 `CommandAllocator::Reset failed`，与"查尺寸"看不出关系。
    const Daedalus::RHI::TextureCopyRequirements requirements =
        device->QueryTextureCopyRequirements(readback_region);
    ok = ok && Step(requirements.row_pitch > 0 && requirements.total_bytes > 0,
                    "QueryTextureCopyRequirements returned a usable size");

    Daedalus::RHI::BufferDesc readback_desc;
    // 【堆类型由这两个标志决定】CpuWritable 让 CPU 能映射，
    // CopyDst 让它可以作为拷贝目标 —— 两者同时具备才会落到 READBACK 堆
    // （见 D3D12Device::ChooseHeapType）。只写 CpuWritable 会落到 UPLOAD 堆，
    // 而 UPLOAD 堆的 GPU 写入性能很差。
    readback_desc.usage =
        Daedalus::RHI::BufferUsage::CpuWritable | Daedalus::RHI::BufferUsage::CopyDst;
    readback_desc.size = requirements.total_bytes;
    readback_desc.debug_name = "TriangleReadback";

    const Daedalus::RHI::BufferHandle readback_buffer = device->CreateBuffer(readback_desc);
    ok = ok && Step(readback_buffer.IsValid(), "CreateBuffer(readback, sized by the backend)");

    readback_region.dst_buffer = readback_buffer;

    // 【文件名由参数拼，不在探针体里判断后端】
    // 见函数头：探针体里出现后端判断，"只换一个参数"这个手法就失效了。
    const std::string vs_file = std::string("triangle.vert.hlsl.") + shader_extension;
    const std::string ps_file = std::string("triangle.frag.hlsl.") + shader_extension;

    const Daedalus::RHI::ShaderHandle vs = LoadAndCreateShader(device,
                                                               shader_output_dir,
                                                               vs_file.c_str(),
                                                               Daedalus::RHI::ShaderStage::Vertex,
                                                               "TriangleVS",
                                                               vs_entry);
    ok = ok && Step(vs.IsValid(), "CreateShader(vertex)");

    const Daedalus::RHI::ShaderHandle ps =
        ok ? LoadAndCreateShader(device,
                                 shader_output_dir,
                                 ps_file.c_str(),
                                 Daedalus::RHI::ShaderStage::Pixel,
                                 "TrianglePS",
                                 ps_entry)
           : Daedalus::RHI::ShaderHandle{};
    ok = ok && Step(ps.IsValid(), "CreateShader(pixel)");

    // ── ② 绑定布局（root signature）───────────────────────────────
    //
    // 【M3 的布局里除了 push constant 什么都没有，这是刻意的】
    // triangle 着色器不引用任何资源 —— 位置从 SV_VertexID 来，
    // 颜色是硬编码的。所以 root signature 没有任何描述符参数。
    //
    // 这看起来"什么都没验证"，恰恰相反：它验证了
    // "root signature 与 PSO 的对接"这条路径，而把绑定模型的验证
    // 推迟到 M4。一次只引入一个变量。
    //
    // 【push constant 是本轮新加的，而它加在这里有一个具体理由】
    // 它是唯一一个"值真的到达着色器"可以被**肉眼可验证地**观测到的
    // 通道：着色器把它的 float2 偏移直接加到顶点位置上。
    // 推一个足够大的偏移，三角形就整块离开屏幕 ——
    // 而"画面里还有没有几何"不可能碰巧成立。
    Daedalus::RHI::PipelineLayoutDesc layout_desc;
    layout_desc.debug_name = "TriangleLayout";
    {
        Daedalus::RHI::PushConstantRange pc;
        pc.offset = 0;
        pc.size = sizeof(float) * 2;  // float2 offset
        layout_desc.push_constants.push_back(pc);
    }

    const Daedalus::RHI::PipelineLayoutHandle layout =
        ok ? device->CreatePipelineLayout(layout_desc) : Daedalus::RHI::PipelineLayoutHandle{};
    ok = ok && Step(layout.IsValid(), "CreatePipelineLayout (push constant range only)");

    // 【第二个 layout：内容是同一份，但是另一个句柄】
    // 它的唯一用途是触发"换了 PSO 但 layout 不同"那条提示 ——
    // 见下面 ⑦ 那一节。没有第二个 layout 就造不出这个条件，
    // 而那条检查在 D3D12 侧是本轮才补的（Vulkan 侧一直有）。
    Daedalus::RHI::PipelineLayoutDesc layout_desc2 = layout_desc;
    layout_desc2.debug_name = "TriangleLayoutAlt";
    const Daedalus::RHI::PipelineLayoutHandle layout_alt =
        ok ? device->CreatePipelineLayout(layout_desc2) : Daedalus::RHI::PipelineLayoutHandle{};
    ok = ok && Step(layout_alt.IsValid() && layout_alt != layout,
                    "CreatePipelineLayout returns a DISTINCT handle for a separate call");

    // ── ③ PSO ────────────────────────────────────────────────────
    Daedalus::RHI::RenderPipelineDesc pso_desc;
    pso_desc.layout = layout;
    pso_desc.vs = vs;
    pso_desc.ps = ps;
    pso_desc.color_formats[0] = Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM;
    pso_desc.color_count = 1;
    pso_desc.depth_format = Daedalus::RHI::TextureFormat::Unknown;  // M4 才有深度
    // 没有顶点缓冲 —— 顶点从 SV_VertexID 来
    pso_desc.vertex_layout.stride = 0;
    // 【M3 最容易白屏的一处】关掉背面剔除。
    //
    // triangle.vert.hlsl 里的三个顶点在 NDC 里是顺时针，
    // 而 RasterState 的默认 front_face 是 CounterClockwise + CullMode::Back
    // —— 绕序不匹配的话整个三角形会被剔掉，表现是完全黑屏，
    // 而 D3D12 调试层一句话都不说（从 API 角度看一切合法）。
    pso_desc.raster = Daedalus::RHI::RasterStateNoCull();
    pso_desc.depth_stencil = Daedalus::RHI::DepthStencilState::Disabled();
    pso_desc.blend[0] = Daedalus::RHI::BlendState::Opaque();
    pso_desc.debug_name = "TrianglePSO";

    const Daedalus::RHI::PipelineHandle pipeline =
        ok ? device->CreateRenderPipeline(pso_desc) : Daedalus::RHI::PipelineHandle{};
    ok = ok && Step(pipeline.IsValid(), "CreateRenderPipeline (PSO)");

    // 【第三个 SetObjectName 重载也要有人调】
    //
    // 本项目刚补上这三个重载的实现，而在此之前它们**全仓库零调用点**——
    // 一个零调用点的接口，无论实现得多正确都没有被验证过。
    // buffer / texture 两个重载在 render_pass_probe 里被调用；
    // pipeline 这个只有这里能调到（PSO 在这个探针里创建）。
    //
    // 名字同样是 UTF-8 转义字节，理由见 render_pass_probe.cpp 的那段说明：
    // 旧写法（逐字节提升）对纯 ASCII 恰好正确，所以必须用非 ASCII 才测得出来。
    if (pipeline.IsValid())
    {
        // "\xE4\xB8\x89\xE8\xA7\x92\xE5\xBD\xA2\xE7\xAE\xA1\xE7\xBA\xBF" = "三角形管线"
        device->SetObjectName(pipeline,
                              "\xE4\xB8\x89\xE8\xA7\x92\xE5\xBD\xA2\xE7\xAE\xA1\xE7\xBA\xBF");
    }

    // ── ④ 渲染 ───────────────────────────────────────────────────
    if (ok)
    {
        bool frames_ok = true;
        for (uint32_t frame = 0; frame < frames_to_render; ++frame)
        {
            device->BeginFrame();

            Daedalus::RHI::CommandList* cmd = device->GetCommandList();
            if (cmd == nullptr)
            {
                frames_ok = false;
                break;
            }
            cmd->Begin();

            const Daedalus::RHI::TextureHandle back_buffer =
                device->GetCurrentBackBuffer(swap_chain);
            if (!back_buffer.IsValid())
            {
                frames_ok = false;
                cmd->End();
                break;
            }

            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::Present,
                            Daedalus::RHI::ResourceState::RenderTarget);

            // ── 开始 pass：一次性给出附着点与加载语义 ────────────────
            //
            // 【这段代码在本轮改过形状，值得对比一下】
            // 原来是"SetRenderTargets(...) 然后 ClearRenderTarget(...)"——
            // 两步、两条命令。现在清屏是 RenderTargets 的一部分。
            //
            // 原因不是风格：Vulkan 的 loadOp 只能在 pass 开始时定，
            // 没有"pass 开始之后再清一下"这种操作。所以清屏必须是
            // "附着点的初始化"，而不是一条独立命令。
            Daedalus::RHI::CommandList::RenderTargets targets;
            targets.color[0] = back_buffer;
            targets.color_count = 1;
            targets.SetColorClear(0, 0.06f, 0.06f, 0.10f, 1.0f);
            cmd->SetRenderTargets(targets);

            // ── 管线绑定 ──
            // 【顺序】先 layout 后 pipeline。这是 D3D12 的要求：
            // root signature 必须在使用 PSO 之前设好。
            cmd->SetPipelineLayout(layout);
            cmd->SetPipeline(pipeline);

            // ── 两种必须被拒绝的 push constant 调用 ──────────────────
            //
            // 【为什么要主动打这两次】
            // 本轮给 D3D12 补了两条检查（size 不是 4 的倍数、size 超过 layout
            // 声明的范围），而**没有任何调用方会传这种值**。不主动触发的话，
            // 它们就是零调用点的检查 —— 写错了也不会有任何东西发现。
            // 这与上一轮给对齐检查补调用点是同一条纪律：
            // **一条永远不会被走到的检查，和一条不存在的检查一样。**
            //
            // 只跑第一帧，否则日志会被刷屏。
            // 判据在验收脚本里：日志必须出现这两条拒绝，而且两个后端都要有。
            if (frame == 0)
            {
                std::fprintf(stderr,
                             "[triangle-probe] the next two backend messages MUST be refusals "
                             "(expected, NOT a failure): push constant size\n");
                const float kBadPush[16] = {};
                // 6 字节：不是 4 的倍数（D3D12 会静默截断成 1 个常量）
                cmd->SetPushConstants(kBadPush, 6);
                // 64 字节：超过 layout 声明的 8 字节
                cmd->SetPushConstants(kBadPush, 64);
            }

            // 【push constant 必须在 layout 之后、draw 之前】
            // 它的偏移进入顶点位置，所以这一段用 (0,0) ——
            // 下面所有针对三角形的断言都基于"它在原位"。
            const float kZeroOffset[2] = {0.0f, 0.0f};
            cmd->SetPushConstants(kZeroOffset, sizeof(kZeroOffset));

            cmd->Draw(3, 0);

            // ── 结束 pass ────────────────────────────────────────────
            // 必须显式结束：下面的回读是拷贝命令，而 Vulkan 不允许在
            // pass 内做拷贝。这不是形式要求 —— 漏掉的话后端会报错。
            cmd->EndRenderPass();

            // ── 最后一帧顺便把画面回读回来 ──────────────────────────
            //
            // 【这才是"三角形画出来了"的证明】
            // 前面那些 ok 只说明 API 调用成功。黑屏同样是"全部 ok"。
            // 所以最后一帧多走两步：转到 COPY_SOURCE、拷进回读缓冲，
            // 再由 CPU 读出像素来判断。
            const bool last_frame = (frame + 1 == frames_to_render);
            if (last_frame)
            {
                // 【源纹理必须在这里填】回读区域是循环外定义的，
                // 而"当前后备缓冲是哪一个"只有在循环内取到才知道。
                // 漏了这一行的症状是 CopyTextureToBuffer 报"invalid handle"。
                readback_region.texture = back_buffer;

                cmd->Transition(back_buffer,
                                Daedalus::RHI::ResourceState::RenderTarget,
                                Daedalus::RHI::ResourceState::CopySrc);
                cmd->CopyTextureToBuffer(readback_region);
                cmd->Transition(back_buffer,
                                Daedalus::RHI::ResourceState::CopySrc,
                                Daedalus::RHI::ResourceState::Present);
            }
            else
            {
                cmd->Transition(back_buffer,
                                Daedalus::RHI::ResourceState::RenderTarget,
                                Daedalus::RHI::ResourceState::Present);
            }

            cmd->End();
            device->EndFrame();
        }

        ok = ok && Step(frames_ok, "rendered all frames (clear + 1 draw each)");
    }

    // ── ⑤ 像素回读：把"画出来了"从假设变成事实 ────────────────────
    //
    // 【triangle_pixels_for_report 提到这一层，是为了给后面那节用】
    // 它本来只活在上面的 else 块里，而 push constant 那一节要拿它做
    // "偏移之前有多少几何像素"的对照。**对照值是判据的一部分** ——
    // 少了它，"偏移之后是 0"这句话读起来像"什么都没画"，
    // 而有了它才读得出"原来在那里，推了偏移之后不见了"。
    uint32_t triangle_pixels_for_report = 0;
    if (ok)
    {
        // 【时机是硬性的】Map 之前必须等 GPU 写完回读缓冲。
        // 过早在 CPU 侧读会拿到未定义内容，而且**不报错** ——
        // 表现是"有时候对有时候不对"，最难查的一类。
        device->WaitIdle();

        const Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(readback_buffer);
        if (!Step(mapped.is_valid, "MapBuffer(readback)"))
        {
            ok = false;
        }
        else
        {
            // BGRA8 布局：字节顺序是 B, G, R, A
            const auto* pixels = static_cast<const uint8_t*>(mapped.data);

            uint32_t clear_pixels = 0;
            uint32_t triangle_pixels = 0;
            uint32_t max_channel_seen = 0;

            for (uint32_t y = 0; y < kHeight; ++y)
            {
                // 【用后端回报的行距跨行】这是唯一正确的来源：
                // D3D12 会把它向上对齐到 256，Vulkan 会给一个更紧凑的值。
                // 自己算（例如 width*4）在常见分辨率上碰巧相等，
                // 换成奇数宽度就错位 —— 而且不报错。
                const uint8_t* row = pixels + static_cast<size_t>(y) * mapped.row_pitch;

                for (uint32_t x = 0; x < kWidth; ++x)
                {
                    const uint8_t b = row[x * 4 + 0];
                    const uint8_t g = row[x * 4 + 1];
                    const uint8_t r = row[x * 4 + 2];

                    const uint32_t brightest = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
                    if (brightest > max_channel_seen)
                    {
                        max_channel_seen = brightest;
                    }

                    // 清屏色是 (0.06, 0.06, 0.10) —— 量化后约 (15, 15, 26)。
                    // 容差取 ±10 以吸收 sRGB/量化差异。
                    const bool is_clear =
                        (r >= 8 && r <= 30) && (g >= 8 && g <= 30) && (b >= 18 && b <= 40);
                    if (is_clear)
                    {
                        ++clear_pixels;
                        continue;
                    }

                    // 三角形内部：插值出的颜色，饱和度明显高于清屏色 ——
                    // 判据用"某个通道明显突出"，而不是匹配某一个具体颜色，
                    // 这样即便顶点颜色的插值方式与我预期不同，也仍然有效。
                    if (IsGeometryPixel(r, g, b))
                    {
                        ++triangle_pixels;
                    }
                }
            }

            device->UnmapBuffer(readback_buffer);

            triangle_pixels_for_report = triangle_pixels;

            std::fprintf(stderr,
                         "[triangle-probe] readback: clear=%u  triangle=%u  max_channel=%u\n",
                         clear_pixels,
                         triangle_pixels,
                         max_channel_seen);

            // 三个断言，各自排除一类失败：
            //   a) 一个三角形像素都没有  -> draw 没生效 / 被剔除 / PSO 不匹配
            //   b) 整屏都是三角形颜色    -> viewport 或 scissor 不对
            //   c) 最亮通道很低          -> 画面全黑，说明根本没渲染
            ok = ok && Step(triangle_pixels > 5000, "triangle actually covers pixels (not blank)");
            ok = ok &&
                 Step(clear_pixels > 5000, "clear colour still visible around it (viewport sane)");
            ok = ok &&
                 Step(max_channel_seen > 120, "bright pixels present (not an all-black frame)");

            // ── 逐通道检查：确认颜色插值与朝向 ────────────────────
            //
            // 上面的统计只能证明"有彩色像素"。这一步才真正验证几何 ——
            // 顶点着色器给三个角分别指定了红/绿/蓝：
            //     vertex 0 -> 上中   (1, 0.2, 0.2) 红
            //     vertex 1 -> 右下   (0.2, 1, 0.2) 绿
            //     vertex 2 -> 左下   (0.2, 0.2, 1) 蓝
            //
            // 【为什么这一步值得单独做】
            // "有彩色像素"这个词太宽：一个填满屏幕的三角形、或者
            // 上下颠倒的三角形，都能通过前面三条断言。
            // 而按位置采样三个角，能同时验证：顶点顺序、坐标方向、
            // 插值是否发生。这是本探针里唯一真正检查"图像内容"的部分。
            //
            // 采样点取各角稍靠内的位置（NDC 的 0.55），避免踩在边界上。
            struct ChannelProbe
            {
                const char* label;
                uint32_t x, y;
                int dominant;  // 0=R 1=G 2=B
            };

            const uint32_t cx = kWidth / 2;
            const uint32_t cy = kHeight / 2;
            const uint32_t ox =
                static_cast<uint32_t>(kWidth * 0.13f);  // 0.7 * 0.55 / 2 * width ≈ 0.19w
            const uint32_t oy = static_cast<uint32_t>(kHeight * 0.19f);

            const ChannelProbe probes[] = {
                {"top-centre (expect RED)", cx, cy - oy, 0},
                {"bottom-right (expect GREEN)", cx + ox, cy + oy, 1},
                {"bottom-left (expect BLUE)", cx - ox, cy + oy, 2},
            };

            uint32_t probes_passed = 0;
            for (const ChannelProbe& probe : probes)
            {
                if (probe.x >= kWidth || probe.y >= kHeight)
                {
                    continue;
                }
                const uint8_t* px =
                    pixels + static_cast<size_t>(probe.y) * mapped.row_pitch + probe.x * 4;
                const uint8_t b = px[0];
                const uint8_t g = px[1];
                const uint8_t r = px[2];
                const uint8_t dominant = (probe.dominant == 0) ? r : (probe.dominant == 1) ? g : b;
                const uint8_t other1 = (probe.dominant == 0) ? g : (probe.dominant == 1) ? r : r;
                const uint8_t other2 = (probe.dominant == 0) ? b : (probe.dominant == 1) ? b : g;

                const bool passed =
                    (dominant > 90) && (dominant > other1 + 30) && (dominant > other2 + 30);
                std::fprintf(stderr,
                             "[triangle-probe]   %-30s rgb=(%3u,%3u,%3u)  %s\n",
                             probe.label,
                             r,
                             g,
                             b,
                             passed ? "ok" : "WRONG");
                if (passed)
                {
                    ++probes_passed;
                }
            }

            ok =
                ok && Step(probes_passed == 3, "all 3 vertex colours land at the expected corners");
        }
    }

    // ── ⑥ push constant：值必须真的到达着色器 ─────────────────────
    //
    // 【为什么单独一节，以及为什么它是本轮的重点】
    //
    // 在此之前 push constant 在两个后端上只验证到"**布局能建出来**" ——
    // 而"推进去的值有没有到着色器"没有任何东西在检查（审计文档缺陷 23
    // 里记的就是这件事）。一个只做到一半的验证，与没有验证，
    // 在"能不能发现故障"这个意义上是等价的。
    //
    // 【为什么用"移出屏幕"这个手法】
    // 判据的可观测性最好：着色器把这个 float2 直接加到顶点位置上，
    // 所以推一个大偏移就能让三角形整块离开视口。
    // 而"画面里还有没有几何"这个量**不可能碰巧成立** ——
    // 如果 push constant 没生效（比如 Vulkan 侧 SetPushConstants
    // 还是个空实现），三角形照旧在原处，三角形像素数就不会掉到 0。
    //
    // 【为什么不用"移动一点点然后比对像素位置"】
    // 那需要一个"移动了多少"的容差判断，而容差是可调的 ——
    // 一个可调松紧的判据容易被调松到永远通过。
    // 全有/全无没有这个问题。
    if (ok)
    {
        constexpr float kOffscreenOffset[2] = {10.0f, 10.0f};  // 远在 NDC 之外

        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        const Daedalus::RHI::TextureHandle back_buffer =
            cmd != nullptr ? device->GetCurrentBackBuffer(swap_chain)
                           : Daedalus::RHI::TextureHandle{};

        bool phase_ok = (cmd != nullptr) && back_buffer.IsValid();
        if (phase_ok)
        {
            cmd->Begin();
            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::Present,
                            Daedalus::RHI::ResourceState::RenderTarget);

            Daedalus::RHI::CommandList::RenderTargets targets;
            targets.color[0] = back_buffer;
            targets.color_count = 1;
            targets.SetColorClear(0, 0.06f, 0.06f, 0.10f, 1.0f);
            cmd->SetRenderTargets(targets);

            cmd->SetPipelineLayout(layout);
            cmd->SetPipeline(pipeline);
            cmd->SetPushConstants(kOffscreenOffset, sizeof(kOffscreenOffset));
            cmd->Draw(3, 0);
            cmd->EndRenderPass();

            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::RenderTarget,
                            Daedalus::RHI::ResourceState::CopySrc);
            readback_region.texture = back_buffer;
            cmd->CopyTextureToBuffer(readback_region);
            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::CopySrc,
                            Daedalus::RHI::ResourceState::Present);
            cmd->End();
        }
        device->EndFrame();

        phase_ok = Step(phase_ok, "rendered the push-constant phase") && phase_ok;

        // 【同一个回读缓冲被复用】它的尺寸与行距约束都没变，
        // 所以不需要重新 Query/创建 —— 而"复用"这件事在这里是安全的，
        // 因为上一阶段的 Map 已经 Unmap 过了。
        device->WaitIdle();
        const Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(readback_buffer);
        if (phase_ok && mapped.is_valid)
        {
            const auto* pixels = static_cast<const uint8_t*>(mapped.data);
            uint32_t geometry_after_offset = 0;
            for (uint32_t y = 0; y < kHeight; ++y)
            {
                const uint8_t* row = pixels + static_cast<size_t>(y) * mapped.row_pitch;
                for (uint32_t x = 0; x < kWidth; ++x)
                {
                    const uint8_t* px = row + x * 4;
                    // 【与上面那一遍用**同一个函数**】理由见它的定义处 ——
                    // 这两处的计数会被放在一起对比，所以必须是同一把尺子。
                    if (IsGeometryPixel(px[2], px[1], px[0]))  // BGRA: r=px[2], g=px[1], b=px[0]
                    {
                        ++geometry_after_offset;
                    }
                }
            }
            device->UnmapBuffer(readback_buffer);

            std::fprintf(stderr,
                         "[triangle-probe] push constant offset (%.1f, %.1f): geometry pixels "
                         "= %u (was %u before the offset)\n",
                         static_cast<double>(kOffscreenOffset[0]),
                         static_cast<double>(kOffscreenOffset[1]),
                         geometry_after_offset,
                         triangle_pixels_for_report);
            phase_ok = Step(geometry_after_offset == 0,
                            "a pushed offset actually reached the shader (triangle left the "
                            "viewport)") &&
                       phase_ok;
        }
        else if (phase_ok)
        {
            std::fprintf(stderr, "[triangle-probe] push-constant phase: MapBuffer failed\n");
            phase_ok = false;
        }
        ok = ok && phase_ok;
    }

    // ── ⑦ PSO 统计 ───────────────────────────────────────────────
    //
    // 【为什么这一步是 M3 的核心，而不是附属】
    // PSO 编译在官方数据里是"按需创建可能耗时 100ms 以上"、
    // 超过 20ms 就判定为卡顿的操作。所以"建了几个、命中缓存几次"
    // 是必须被度量的东西，而不是优化细节。
    {
        const Daedalus::RHI::PipelineStats stats = device->GetPipelineStats();
        std::fprintf(
            stderr,
            "[triangle-probe] PSO stats: created=%u  cache_hits=%u  total_create_ms=%llu\n",
            stats.created_count,
            stats.cache_hit_count,
            static_cast<unsigned long long>(stats.total_create_ms));
        ok = ok &&
             Step(stats.created_count == 1, "exactly one PSO was compiled (not one per frame)");
    }

    // ── ⑦ 状态转换的自检：正常帧必须一次不符都没有 ───────────────
    //
    // 【这一节存在的理由是一次"修好了但没有测试"的改动】
    //
    // Vulkan 的 Transition 在发现调用者声明的 before 与真实 layout 不符时
    // 只打印一行警告。而后备缓冲被 vkAcquireNextImageKHR 拿回来时
    // layout 有可能是 UNDEFINED —— 抽象层却承诺"当前后备缓冲的状态是
    // Present"，调用者无从知道"这是这张图的第一次使用"。于是每一次运行、
    // 每一张后备缓冲、第一次使用，都会触发一次警告。
    //
    // 修法是把这个**不可避免**的组合从警告里排除掉。但排除属于
    // "让一个检查变宽松"，而变宽松之后日志上只会表现为"没有警告" ——
    // 排除得刚好、排除得过多，看起来一模一样。
    //
    // 所以这里断言两件事，缺一不可：
    //   ① 正常跑完若干帧，mismatched_before 恰好是 0
    //      （把上面那处排除删掉，这条在 Vulkan 上会变成 3 而失败）
    //   ② 故意声明一个错误的 before，mismatched_before 恰好变成 1
    //      （证明这个检查还有能力失败，不是被一路放行）
    // ①单独存在是不够的：一个永远返回 0 的计数器能让①通过。
    if (ok)
    {
        const Daedalus::RHI::TransitionStats ts = device->GetTransitionStats();
        std::fprintf(stderr,
                     "[triangle-probe] transition stats: total=%llu  mismatched_before=%llu  "
                     "first_use_after_acquire=%llu\n",
                     static_cast<unsigned long long>(ts.total),
                     static_cast<unsigned long long>(ts.mismatched_before),
                     static_cast<unsigned long long>(ts.first_use_after_acquire));
        ok = ok && Step(ts.mismatched_before == 0,
                        "no frame declared a before-state that disagreed with the backend");
        ok = ok &&
             Step(ts.total >= frames_to_render, "every frame's transitions were actually counted");
    }

    // ── ⑧ 故意写错 before：必须被后端发现 ────────────────────────
    //
    // 【为什么故意用「before == after」这种看起来没意义的转换】
    //
    // 第一版写的是 Transition(bb, CopyDst, ShaderResource) —— 一个真的
    // 会改变资源的转换。它立刻暴露了问题：两个后端在"发现 before 写错"
    // 之后的**动作不同**（D3D12 拒绝，不发屏障；Vulkan 照发屏障），
    // 于是同一次误用之后，两个后端的资源状态**不一样了**：
    //   D3D12：仍在 Present（屏障被拒）
    //   Vulkan：已经变成 CopySrc（屏障发了）
    // 而抽象层没有任何 API 能把它们调和回来 —— 探针接下来无论声明
    // 什么 before，都必然在其中一个后端上是错的。
    // 更糟的是，Vulkan 那次真实的转换把后备缓冲留在了
    // SHADER_READ_ONLY / TRANSFER_SRC，EndFrame 呈现时直接产生两条
    // 校验层错误（VUID-VkPresentInfoKHR-pImageIndices-01430）。
    //
    // 也就是说：这个"故意写错"的测试本身必须**无副作用**，否则它
    // 测的就不是后端的检测能力，而是两个后端的行为差异。
    //
    // before == after 正好满足：
    //   D3D12：先校验（计数 + 拒绝 + 返回），状态不变
    //   Vulkan：先校验（计数 + 警告），然后 `before == after` 提前返回，
    //           **不发屏障、不提交 layout**，状态不变
    // 两个后端都停在同一处，计数都加一，而资源一动不动。
    //
    // 【顺带验证了一件事】检测发生在"before == after 提前返回"之前 ——
    // 换句话说，一次空转换也不能绕过 before 校验。
    //
    // 【两个后端的反应不同，但这一步两边都要过】
    //   D3D12：拒绝，不发屏障
    //   Vulkan：报告，但仍不改变资源
    // 差异是刻意的（见两边 Transition 里的说明），而**两边都能发现**
    // 这件事是共同的契约 —— 这里断言的就是那个共同部分。
    if (ok)
    {
        std::fprintf(stderr,
                     "[triangle-probe] next line MUST report a mismatch "
                     "(deliberate, NOT a failure):\n");
        device->BeginFrame();
        Daedalus::RHI::CommandList* cmd = device->GetCommandList();
        if (cmd != nullptr)
        {
            cmd->Begin();
            const Daedalus::RHI::TextureHandle back_buffer =
                device->GetCurrentBackBuffer(swap_chain);

            // 记下转换前的状态，用来证明这次误用**没有**改变任何东西
            const Daedalus::RHI::ResourceState state_before =
                device->GetTextureInfo(back_buffer).current_state;

            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::CopyDst,
                            Daedalus::RHI::ResourceState::CopyDst);

            const Daedalus::RHI::ResourceState state_after =
                device->GetTextureInfo(back_buffer).current_state;

            std::fprintf(stderr,
                         "[triangle-probe] declared before=CopyDst, real state is %s; "
                         "the state is %s after the call\n",
                         Daedalus::RHI::ToString(state_before),
                         Daedalus::RHI::ToString(state_after));

            ok = ok && Step(state_after == state_before,
                            "a detected mismatch leaves the resource state untouched");

            cmd->End();
        }
        device->EndFrame();

        const Daedalus::RHI::TransitionStats ts = device->GetTransitionStats();
        ok = ok && Step(ts.mismatched_before == 1,
                        "a deliberately wrong before-state IS detected by the backend");
    }

    // ── ⑥ PSO 缓存命中验证 ───────────────────────────────────────
    //
    // 用完全相同的描述再建一次，必须命中缓存而不是再编译一个。
    // 这条测试的价值在于：它证明**缓存键覆盖了全部字段** ——
    // 如果哪天新增了影响 PSO 的字段却忘了加进 hash，
    // 症状会是"参数不同的 PSO 被错误复用"（最难查的一类 bug），
    // 而这条测试至少能确认"完全相同的描述确实会命中"。
    if (ok)
    {
        const Daedalus::RHI::PipelineHandle duplicate = device->CreateRenderPipeline(pso_desc);
        const Daedalus::RHI::PipelineStats stats = device->GetPipelineStats();
        const bool cached = (duplicate == pipeline) && (stats.created_count == 1);
        ok = ok && Step(cached, "identical desc reuses the cached PSO");
    }

    // ── ⑦ 缓存键必须覆盖每一个影响 PSO 的字段 ─────────────────────
    //
    // 【上一节那段注释其实已经描述了这个 bug，只是当时承认没测】
    // 它写着："如果哪天新增了影响 PSO 的字段却忘了加进 hash，
    // 症状会是'参数不同的 PSO 被错误复用'（最难查的一类 bug），
    // 而这条测试至少能确认'完全相同的描述确实会命中'。"
    //
    // 本轮发现**那不是"哪天"，而是当时就已经发生了**：
    // D3D12 的哈希漏了 `depth_bias` 三个字段与 `stencil_enable`，
    // 而这四个字段在同一个文件下面**确实被写进了 PSO**
    // （`RasterizerState.DepthBias` / `DepthStencilState.StencilEnable`）。
    // 于是两个只差 depth_bias 的管线算出同一个键 ——
    // 缓存直接把第一个的句柄还回来，深度偏移静默失效。
    //
    // 症状是阴影贴图失去深度偏移（阴影痤疮），**全程不报任何错**。
    // 而 D3D12 侧在缓存命中时**不做完整描述符比对**
    // （Vulkan 侧有 `m_pipelines.Matches(...)` 兜一层），所以没有任何
    // 别的东西会发现这件事。
    //
    // 判据：**只改一个字段的描述，必须建出第二个 PSO。**
    // 这一条同时是"缓存键完整"这个性质目前唯一的自动化检查。
    if (ok)
    {
        const uint32_t created_before = device->GetPipelineStats().created_count;

        Daedalus::RHI::RenderPipelineDesc biased_desc = pso_desc;
        biased_desc.raster.depth_bias = 8;  // 只改这一个字段
        const Daedalus::RHI::PipelineHandle biased = device->CreateRenderPipeline(biased_desc);

        ok = ok && Step(biased.IsValid() && biased != pipeline,
                        "a desc differing ONLY in depth_bias is not served from the cache");

        // 【为什么还要数一次 created_count】
        // 上面那条只比句柄。如果实现改成"每次返回新句柄但不建 PSO"，
        // 句柄会不同而缓存仍然是坏的 —— 计数是另一条独立判据。
        ok = ok && Step(device->GetPipelineStats().created_count == created_before + 1,
                        "the differing desc actually compiled a second PSO");

        // ── 两个"这个引擎还不支持"的字段：两个后端都必须拒绝 ──────
        //
        // 【为什么要主动打这两次】本轮给 D3D12 补了这两条拒绝
        // （在此之前它照单全收、静默建出用不了的 PSO），而**正常的
        // 调用方不会去开 MSAA 或模板** —— 不主动触发的话它们就是
        // 零调用点的检查。判据在验收脚本里：两条拒绝都必须出现。
        std::fprintf(stderr,
                     "[triangle-probe] the next two backend messages MUST be refusals "
                     "(expected, NOT a failure): unsupported pipeline fields\n");

        Daedalus::RHI::RenderPipelineDesc msaa_desc = pso_desc;
        msaa_desc.sample_count = 2;
        const Daedalus::RHI::PipelineHandle msaa = device->CreateRenderPipeline(msaa_desc);

        Daedalus::RHI::RenderPipelineDesc stencil_desc = pso_desc;
        stencil_desc.depth_stencil.stencil_enable = true;
        const Daedalus::RHI::PipelineHandle stencil = device->CreateRenderPipeline(stencil_desc);

        ok = ok && Step(!msaa.IsValid() && !stencil.IsValid(),
                        "sample_count != 1 and stencil_enable are refused on BOTH backends");

        // ── 换了 PSO 但 layout 不同：两个后端都必须给出提示 ──────────
        //
        // D3D12 侧的这条提示是本轮才补的（Vulkan 侧一直有）。
        // 它守的是"root signature 与 PSO 不匹配"：命令列表上设的
        // root signature 来自 layout，而 draw 时生效的是 PSO 自带的那个 ——
        // 之前按旧 layout 下标设的 root 参数会被按新的解释，
        // 描述符落进错误的槽位，而 D3D12 不报错。
        //
        // 判据在验收脚本里：两个后端的日志都必须出现这条提示。
        std::fprintf(stderr,
                     "[triangle-probe] the next backend message MUST be a notice "
                     "(expected, NOT a failure): PSO/layout mismatch\n");
        device->BeginFrame();
        if (Daedalus::RHI::CommandList* mismatch_cmd = device->GetCommandList())
        {
            mismatch_cmd->Begin();
            mismatch_cmd->SetPipelineLayout(layout_alt);  // 先绑另一个 layout
            mismatch_cmd->SetPipeline(pipeline);  // 再绑老 layout 的 PSO
            mismatch_cmd->End();
        }
        device->EndFrame();
        device->WaitIdle();
    }

    if (ok)
    {
        std::fprintf(
            stderr,
            "[triangle-probe] OK: shader -> root signature -> PSO -> bind -> draw, %u frames\n",
            frames_to_render);
    }

    device->DestroySwapChain(swap_chain);
    Daedalus::RHI::Device::Destroy(device);
    window->ShutdownSystem();
    return (ok && g_step_failures == 0) ? 0 : 1;
}

}  // namespace Daedalus::Render
