//
// 立方体探针 —— M4 的验收
//
// 【它验证什么（M3 没验证的那些）】
//   - 顶点缓冲：CreateBuffer + initial_data 上传 + SetVertexBuffer + 输入布局
//   - 索引缓冲：SetIndexBuffer + DrawIndexed（24 顶点 / 36 索引画立方体）
//   - 常量缓冲 + 描述符表：set 0 / binding 0 -> root signature 的 descriptor table
//   - BindGroup：CreateBindGroup 把 CBV 写进描述符堆，SetBindGroup 绑定它
//   - 描述符分配器：每帧区与常驻区互不干扰
//
// 【为什么这是 M4 而非 M3 的验证】
// M3 的着色器不读任何资源，所以"绑定模型"那套代码写了但没跑过。
// 这一次 set 0 的 CBV 真的被着色器读到了（顶点位置依赖矩阵变换）——
// 如果绑定错了，画面会是错的或不显示，而不是"报错"。
//
// 【M4 仍不验证的】纹理与采样器（M6）、深度缓冲（M4 后续）。
// 一次只引入一个变量。
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/render/renderer/math.hpp"
#include "runtime/render/renderer/mesh.hpp"
#include "runtime/render/renderer/scene_frame.hpp"
#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/resource/shader_loader.hpp"
#include "runtime/window/glfw_window.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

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
    std::fprintf(stderr, "[cube-probe] %-56s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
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
        std::fprintf(stderr, "[cube-probe] %s\n", error.c_str());
        return {};
    }

    // 【按实际识别结果填，不硬编码】第一版写的是
    // "RawDxil -> DXIL，否则 DXBC" —— 那个二分法在只有 D3D12 时
    // 恰好成立，加入 SPIR-V 之后第三种格式会被误判成 DXBC。
    // 而误判的后果不是报错，是 Vulkan 后端收到一份它看不懂的
    // 格式标签（见 vulkan_pipeline.cpp 的 magic 校验）。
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
            std::fprintf(stderr, "[cube-probe] '%s' has an unrecognised format\n", path.c_str());
            return {};
    }

    Daedalus::RHI::ShaderDesc desc;
    desc.stage = stage;
    desc.format = format;
    desc.bytecode = loaded.bytes.data();
    desc.size = loaded.bytes.size();
    // 入口点名：D3D12 忽略它，Vulkan 必须靠它。见 triangle_probe 的同名说明。
    desc.entry_point = entry_point;
    desc.debug_name = debug_name;
    return device->CreateShader(desc);
}

// ── 几何：单位立方体，24 顶点 / 36 索引 ───────────────────────
//
// 【为什么是 24 个顶点而不是 8 个】
// 立方体有 8 个角，但每个角属于 3 个面，而每个面的颜色不同。
// 顶点色的插值是按顶点做的，所以要让棱边颜色锐利，必须
// 每个面各用一套顶点 —— 8 个角 × 3 面 = 24。
//
// 这是"顶点 = 位置 + 属性"的直接后果，也是顶点缓冲与
// 索引缓冲要配合使用的原因：索引让 36 个三角形顶点复用这 24 个。
struct Vertex
{
    float position[3];
    float color[3];
};

constexpr uint32_t kVertexStride = sizeof(Vertex);
// 每像素字节数。只用于"差异占比"这类统计 —— 与行距无关
// （行距由后端回报，见 MappedBuffer::row_pitch）。
constexpr uint32_t kBytesPerPixel = 4;

// 六个面，每个面 4 个顶点。颜色按面区分，便于肉眼与回读判断。
const Vertex kCubeVertices[] = {
    // 前面 (-Z)，红
    {{-0.5f, -0.5f, -0.5f}, {1.0f, 0.25f, 0.25f}},
    {{-0.5f, 0.5f, -0.5f}, {1.0f, 0.25f, 0.25f}},
    {{0.5f, 0.5f, -0.5f}, {1.0f, 0.25f, 0.25f}},
    {{0.5f, -0.5f, -0.5f}, {1.0f, 0.25f, 0.25f}},
    // 后面 (+Z)，绿
    {{0.5f, -0.5f, 0.5f}, {0.25f, 1.0f, 0.25f}},
    {{0.5f, 0.5f, 0.5f}, {0.25f, 1.0f, 0.25f}},
    {{-0.5f, 0.5f, 0.5f}, {0.25f, 1.0f, 0.25f}},
    {{-0.5f, -0.5f, 0.5f}, {0.25f, 1.0f, 0.25f}},
    // 左面 (-X)，蓝
    {{-0.5f, -0.5f, 0.5f}, {0.25f, 0.25f, 1.0f}},
    {{-0.5f, 0.5f, 0.5f}, {0.25f, 0.25f, 1.0f}},
    {{-0.5f, 0.5f, -0.5f}, {0.25f, 0.25f, 1.0f}},
    {{-0.5f, -0.5f, -0.5f}, {0.25f, 0.25f, 1.0f}},
    // 右面 (+X)，黄
    {{0.5f, -0.5f, -0.5f}, {1.0f, 1.0f, 0.25f}},
    {{0.5f, 0.5f, -0.5f}, {1.0f, 1.0f, 0.25f}},
    {{0.5f, 0.5f, 0.5f}, {1.0f, 1.0f, 0.25f}},
    {{0.5f, -0.5f, 0.5f}, {1.0f, 1.0f, 0.25f}},
    // 上面 (+Y)，青
    {{-0.5f, 0.5f, -0.5f}, {0.25f, 1.0f, 1.0f}},
    {{-0.5f, 0.5f, 0.5f}, {0.25f, 1.0f, 1.0f}},
    {{0.5f, 0.5f, 0.5f}, {0.25f, 1.0f, 1.0f}},
    {{0.5f, 0.5f, -0.5f}, {0.25f, 1.0f, 1.0f}},
    // 下面 (-Y)，品红
    {{-0.5f, -0.5f, 0.5f}, {1.0f, 0.25f, 1.0f}},
    {{-0.5f, -0.5f, -0.5f}, {1.0f, 0.25f, 1.0f}},
    {{0.5f, -0.5f, -0.5f}, {1.0f, 0.25f, 1.0f}},
    {{0.5f, -0.5f, 0.5f}, {1.0f, 0.25f, 1.0f}},
};

// 36 个索引 = 12 个三角形。每个面两个三角形。
const uint32_t kCubeIndices[] = {
    0,  1,  2,  0,  2,  3,  // 前
    4,  5,  6,  4,  6,  7,  // 后
    8,  9,  10, 8,  10, 11,  // 左
    12, 13, 14, 12, 14, 15,  // 右
    16, 17, 18, 16, 18, 19,  // 上
    20, 21, 22, 20, 22, 23,  // 下
};

// ── 矩阵与常量布局：**不再自带一份** ──────────────────────────
//
// 【这里原来有三份实现中的一份】
// 2026-09 合并之前，本文件自带 `Mat4` / `Identity` / `Multiply` /
// `MakePerspective` / `FrameConstants`，而它们与
// `renderer/scene_frame.hpp` 的那份**逐字符相同**（连"第一版加了
// padding[3] 是错的"那段注释都一样）。现在从 `renderer/math.hpp` 取。
//
// 【当年"为什么不直接用 GeoMath"的答案是：它后来被删了】
// 原注释写着"等 M5 做相机/场景时再接 GeoMath"。真到了 M5，实测发现
// `core/math/GeoMath.hpp`（931 行、SSE 特化）**自己一行都没被调用过**，
// 于是连同同样零调用点的 `core/memory/` 一起删除（2026-09）。
// 合并的依据不是"哪个库更好"，而是**三份逐字符相同** —— 留三份没有理由。
//
// 【为什么需要下面这一组 using】
// `Daedalus::Render`（本文件所在的层）与 `Daedalus::Renderer`（数学所在的层）
// 是**兄弟**命名空间，不是父子 —— 不限定的话一个都找不到。
// 它们原来是本文件自己定义的，所以从来没这个问题。
//
// 用 using 声明而不是在调用点写全限定名：调用点的**表达式一个字都不变**，
// 于是"合并之后浮点结果不变"这件事不需要推理 —— 变的只有名字的查找路径。
using Daedalus::Renderer::DrawConstants;
using Daedalus::Renderer::FrameConstants;
using Daedalus::Renderer::Identity;
using Daedalus::Renderer::MakePerspective;
using Daedalus::Renderer::MakeRotationX;
using Daedalus::Renderer::MakeRotationY;
using Daedalus::Renderer::Mat4;
using Daedalus::Renderer::Multiply;
}  // namespace

// 【本探针的签名在本轮改过：加了 BackendApi 与着色器名录】
//
// 与 triangle / swapchain 探针同一个手法：**同一个函数体，只换参数**，
// 在两个后端上各跑一遍。四项由调用方给（目录、扩展名、两个入口名），
// 于是探针体里**没有一处 if (backend == ...)**。
//
// 【本探针到 M4 为止一直是 D3D12 专属的，而且它是"悄悄"专属的】
// rhi_probe 的 --cube-probe 从前不接受 --backend，会静默跑 D3D12
// （那一处已经改成显式拒绝，见 rhi_probe.cpp）。现在 Vulkan 侧的
// CreateTexture 与 staging 上传都落地了，它才真的能跑两个后端。
int RunCubeProbe(const char* shader_output_dir,
                 uint32_t frames_to_render,
                 Daedalus::RHI::BackendApi api,
                 const char* shader_extension,
                 const char* vs_entry,
                 const char* ps_entry)
{
    std::fprintf(stderr, "\n=== cube probe (M4) ===\n");

    constexpr uint32_t kWidth = 640;
    constexpr uint32_t kHeight = 360;

    Daedalus::RHI::DeviceDesc device_desc;
    device_desc.api = api;
    device_desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    device_desc.frames_in_flight = 2;
    device_desc.debug_name = "DaedalusCubeProbe";

    Daedalus::RHI::Device* device = Daedalus::RHI::Device::Create(device_desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[cube-probe] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = static_cast<uint16_t>(kWidth);
    window_info.height = static_cast<uint16_t>(kHeight);
    window_info.title = "Daedalus cube probe";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    bool ok = true;

    // ── 深度缓冲 ─────────────────────────────────────────────────
    //
    // 【它解决什么】没有深度测试，遮挡完全由绘制顺序决定 ——
    // 立方体之所以"看起来对"，只是因为我按面的顺序画且关了剔除。
    // 任何几何相交都会画错。深度缓冲让遮挡由**几何本身**决定。
    //
    // 【两种深度格式怎么选】
    //   D32_FLOAT          ：32 位浮点，精度均匀，最常用
    //   D24_UNORM_S8_UINT  ：24 位深度 + 8 位模板，需要模板时用
    // 教学阶段用 D32_FLOAT 就够，而且不涉及模板的整型/浮点转换。
    Daedalus::RHI::TextureDesc depth_desc;
    depth_desc.width = kWidth;
    depth_desc.height = kHeight;
    depth_desc.format = Daedalus::RHI::TextureFormat::D32_FLOAT;
    depth_desc.is_depth_stencil = true;
    // 【初始状态必须是 DEPTH_WRITE】
    // 创建时给的状态就是它在第一次使用前的状态，而"第一次使用"是
    // ClearDepth —— 清除要求资源处于 DEPTH_WRITE。
    // 给成 Common 的话第一次 ClearDepth 会被调试层报状态不匹配。
    depth_desc.initial_state = Daedalus::RHI::ResourceState::DepthWrite;
    depth_desc.debug_name = "DepthBuffer";
    const Daedalus::RHI::TextureHandle depth_buffer = device->CreateTexture(depth_desc);
    ok = ok && Step(depth_buffer.IsValid(), "CreateTexture(depth, D32_FLOAT, with DSV)");

    Daedalus::RHI::SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = kWidth;
    swap_desc.height = kHeight;
    swap_desc.vsync = false;
    const Daedalus::RHI::SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    ok = ok && Step(swap_chain.IsValid(), "CreateSwapChain");

    // ── 顶点缓冲 ─────────────────────────────────────────────────
    //
    // 【这里删掉了 CpuWritable —— 那曾经是一个真实的性能问题】
    //
    // 原来写的是 `Vertex | CpuWritable`，注释说"为了让数据直接进 UPLOAD 堆，
    // 因为 DEFAULT 堆的上传路径还没实现"。那是把**实现的缺失**写成了
    // **接口的使用方式**：CpuWritable 的语义是"CPU 需要每帧写它"，
    // 而静态几何根本不是。
    //
    // 后果是顶点数据每次绘制都要跨 PCIe 读一遍（见 ChooseHeapType 的说明）。
    // 小立方体上看不出差别，模型一大就掉到个位数帧率，而且没有任何报错 ——
    // 这正是那种"能跑但慢一个数量级"的坑。
    //
    // 现在 DEFAULT 堆的 staging 路径已经实现，所以按用途如实声明即可：
    // 只写 Vertex，落到 DEFAULT 堆（显存），上传由 CreateBuffer 内部
    // 经 staging 自动完成。
    // ── 网格：顶点 + 索引 + **描述它们的布局** ───────────────────
    //
    // 【这一段在本轮改过形状：两个 CreateBuffer + 一段布局 -> 一次 CreateMesh】
    //
    // 改之前，顶点缓冲、索引缓冲、以及"POSITION 在 0、COLOR 在 1、
    // 各是什么格式"这段布局，是**三样分开写、分开维护**的东西。
    // 它们必须互相一致，而没有任何东西在检查这一点。
    //
    // 那个不一致真实发生过（缺陷 15）：两个属性的 location 都写了 0，
    // 在 D3D12 上零症状，在 Vulkan 上 PSO 创建失败。修的时候要给
    // 每一处调用点都补上校验 —— 而"每一处"正是问题所在。
    //
    // 现在布局跟着网格走：**一处定义，用到的地方读它。**
    // 新增一个网格不会有机会把布局写错，因为它根本不写布局。
    Daedalus::Renderer::MeshPool meshes;
    Daedalus::Renderer::MeshDesc mesh_desc;
    mesh_desc.vertices = kCubeVertices;
    mesh_desc.vertex_bytes = sizeof(kCubeVertices);
    mesh_desc.indices = kCubeIndices;
    mesh_desc.index_count = static_cast<uint32_t>(std::size(kCubeIndices));
    mesh_desc.index32 = true;
    mesh_desc.debug_name = "CubeMesh";
    // 【布局只有一处定义，在这里取】
    // 从前这段 location/offset/format 在本文件里手写一遍，
    // 而缺陷 15 就出在这里（两个属性都写了 location 0）。
    // 现在它来自 renderer 层的 MakeStandardVertexLayout()，
    // 与 scene 用的是**同一份**。
    mesh_desc.layout = Daedalus::Renderer::MakeStandardVertexLayout();

    const Daedalus::Renderer::MeshHandle cube_mesh = meshes.Create(*device, mesh_desc);
    ok = ok && Step(cube_mesh.IsValid(), "CreateMesh (VB + IB + vertex layout in one place)");

    const Daedalus::Renderer::Mesh* cube = meshes.Get(cube_mesh);
    const Daedalus::RHI::BufferHandle vertex_buffer =
        cube != nullptr ? cube->vertex_buffer : Daedalus::RHI::BufferHandle{};
    const Daedalus::RHI::BufferHandle index_buffer =
        cube != nullptr ? cube->index_buffer : Daedalus::RHI::BufferHandle{};

    // ── 上传路径的对照缓冲 ───────────────────────────────────────
    //
    // 【为什么必须做这个对照 —— 一个差点漏掉的"假验证"】
    //
    // 把顶点缓冲从 UPLOAD 堆换成 DEFAULT 堆之后，本探针**照样通过**，
    // 于是我一度以为"staging 上传已被验证"。那是错的：
    //
    //   D3D12 的 CreateCommittedResource 对 DEFAULT 堆缓冲会把内容**清零**。
    //   所以"上传完全没做"得到的是**全零顶点**，而 24 个全零顶点 +
    //   36 个索引仍然是一组合法的绘制输入 —— 退化三角形落在原点，
    //   屏幕上仍然出现 56644 个像素的几何。数字一模一样，看不出区别。
    //
    // 换句话说：cube 的形状与颜色**不携带"数据是从 CPU 来的"这一信息**。
    // 上传统统失败时，画面只会在"位置"上不同，而位置差异恰好被
    // "有几何像素"这个弱判据掩盖了。
    //
    // 真正的判据必须让"数据内容"影响一个能被断言的性质。这里用
    // **同一份全零输入做对照**：如果上传工作正常，用它渲染出的图
    // 必须与真立方体**不同**；如果上传根本没执行，两者都会是全零顶点
    // 渲染的结果，于是逐字节相同 —— 断言失败。
    //
    // 这就是"注入一次已知故障"的静态版本：不需要改代码就能看出
    // 上传路径有没有生效。
    constexpr uint32_t kVertexCount = sizeof(kCubeVertices) / kVertexStride;
    std::vector<uint8_t> zero_vertices(sizeof(kCubeVertices), 0);

    Daedalus::RHI::BufferDesc zero_vb_desc;
    zero_vb_desc.size = sizeof(kCubeVertices);
    zero_vb_desc.stride = kVertexStride;
    zero_vb_desc.usage = Daedalus::RHI::BufferUsage::Vertex;
    zero_vb_desc.initial_data = zero_vertices.data();
    zero_vb_desc.debug_name = "CubeVB_ZeroControl";
    const Daedalus::RHI::BufferHandle zero_vertex_buffer = device->CreateBuffer(zero_vb_desc);
    ok = ok && Step(zero_vertex_buffer.IsValid(),
                    "CreateBuffer(zero-vertex control, DEFAULT heap, via staging)");

    // ── 常量缓冲 ─────────────────────────────────────────────────
    //
    // 【大小必须是 256 的倍数吗？不 —— 但偏移必须是】
    // D3D12 要求常量缓冲的**起始偏移**按 256 对齐
    // （D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT）。
    // 我们的常量缓冲从 0 开始，天然对齐；但大小补到 256 的倍数
    // 是常见做法（便于将来放进一个大环缓冲里切分）。
    constexpr uint64_t kConstantBufferSize = 256;

    Daedalus::RHI::BufferDesc cb_desc;
    cb_desc.size = kConstantBufferSize;
    cb_desc.usage = Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
    cb_desc.debug_name = "FrameCB";
    const Daedalus::RHI::BufferHandle constant_buffer = device->CreateBuffer(cb_desc);
    ok = ok && Step(constant_buffer.IsValid(), "CreateBuffer(constants, 256 B, UPLOAD heap)");

    // ── 深度验证用的第二个立方体 ─────────────────────────────────
    //
    // 【为什么要第二个】
    // 一个立方体的场景**没有深度冲突** —— 可见面之间互不遮挡，
    // 深度测试开不开，画面完全一样。上一轮我正是拿这种场景去做
    // "深度验证"，结果得到一个在两种情况下都会通过的假实验。
    //
    // 两个**位置重叠、深度不同**的立方体才有真正的深度冲突：
    // 同一像素上同时有近、远两个图元，深度测试决定谁可见。
    //
    // 【为什么要第二份常量缓冲】
    // 常量缓冲在一次提交内**不可变** —— 中途改它的内容，之前发出的
    // draw 也会读到新值（GPU 在所有 draw 提交完之后才执行）。
    // 所以"每个 draw 用自己的矩阵"必须用两份缓冲、两个 BindGroup。
    //
    // 【刻意不旋转】两次渲染要逐像素可比。旋转会让两次的几何位置不同，
    // 差异就不再只来自深度。
    constexpr float kNearZ = -0.9f;  // 相机在 +Z，所以负值更近
    constexpr float kFarZ = 0.9f;

    // 【世界矩阵从常量缓冲搬到了 push constant，所以它要有地方记着】
    //
    // 两个变量对应本探针的两组常量缓冲。绘制发生在另一个循环里，
    // 而那时的世界矩阵取决于最后一次 `make_depth_constants` /
    // `write_constants` 写的是什么 —— 让每个绘制点各自重算一遍，
    // 就是让它们各自有机会算得不一样。
    //
    // `depth_world` 覆盖 near 与 far 两份：它们的世界矩阵本来就相同
    // （差别只在 z_offset，而那是投影的一部分，不是世界变换）。
    Mat4 depth_world = Identity();
    Mat4 main_world = Identity();

    // 把 `DrawConstants` 推给命令列表。**这是每 draw 数据的唯一出口。**
    const auto push_world = [](Daedalus::RHI::CommandList* cmd, const Mat4& world)
    {
        DrawConstants draw{};
        draw.world = world;
        draw.material_index = 0;
        cmd->SetPushConstants(&draw, sizeof(draw));
    };

    const auto make_depth_constants = [&](const char* name,
                                          float z_offset) -> Daedalus::RHI::BufferHandle
    {
        Daedalus::RHI::BufferDesc desc;
        desc.size = kConstantBufferSize;
        desc.usage = Daedalus::RHI::BufferUsage::Constant | Daedalus::RHI::BufferUsage::CpuWritable;
        desc.debug_name = name;
        Daedalus::RHI::BufferHandle buffer = device->CreateBuffer(desc);
        if (!buffer.IsValid())
        {
            return buffer;
        }

        Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(buffer);
        if (!mapped.is_valid)
        {
            return {};
        }

        FrameConstants constants{};
        // 【世界矩阵不在这里了】它走 push constant —— 每个物体不同，
        // 而一组每帧的常量缓冲装不下"每物体"。见 scene_frame.hpp 的说明。
        const Mat4 proj = MakePerspective(1.0f, float(kWidth) / float(kHeight), 0.1f, 100.0f);
        Mat4 view = Identity();
        view.m[3][2] = 2.5f + z_offset;  // 沿视线平移
        constants.view_proj = Multiply(view, proj);
        constants.camera_position[2] = 2.5f;

        std::memcpy(mapped.data, &constants, sizeof(constants));
        device->UnmapBuffer(buffer);

        // 记下这份缓冲对应的世界矩阵 —— 见 `depth_world` 的说明。
        depth_world = MakeRotationY(0.0f, 0.75f);  // 不旋转，只缩放
        return buffer;
    };

    // 每帧往常量缓冲里写数据。
    //
    // 【必须在 GPU 不再读它之后写】这里用"每帧只写一次、写完就提交"
    // 的模式。真要做双缓冲常量环缓冲时，要按 frame slot 分槽 ——
    // 否则 CPU 写第 N+1 帧的数据时 GPU 可能还在读第 N 帧的。
    const auto write_constants = [&](float angle) -> bool
    {
        Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(constant_buffer);
        if (!mapped.is_valid)
        {
            return false;
        }
        FrameConstants constants{};
        // 世界矩阵改走 push constant（见绘制处的 SetPushConstants）。
        const Mat4 proj = MakePerspective(1.0f, float(kWidth) / float(kHeight), 0.1f, 100.0f);
        // 立方体在单位立方体内，相机放在 +Z 方向看原点：
        // 平移 -2.5 让它在视锥内。
        Mat4 view = Identity();
        view.m[3][2] = 2.5f;
        constants.view_proj = Multiply(Multiply(MakeRotationX(0.5f), view), proj);
        constants.camera_position[0] = 0.0f;
        constants.camera_position[1] = 0.0f;
        constants.camera_position[2] = 2.5f;
        constants.time_seconds = angle;

        std::memcpy(mapped.data, &constants, sizeof(constants));
        device->UnmapBuffer(constant_buffer);

        // 记下这份缓冲对应的世界矩阵 —— 见 `main_world` 的说明。
        main_world = MakeRotationY(angle, 0.9f);
        return true;
    };
    ok = ok && Step(write_constants(0.0f), "MapBuffer + fill FrameConstants + Unmap");

    // ── 着色器 ───────────────────────────────────────────────────
    const std::string vs_file = std::string("cube.vert.hlsl.") + shader_extension;
    const std::string ps_file = std::string("cube.frag.hlsl.") + shader_extension;

    const Daedalus::RHI::ShaderHandle vs = LoadAndCreateShader(device,
                                                               shader_output_dir,
                                                               vs_file.c_str(),
                                                               Daedalus::RHI::ShaderStage::Vertex,
                                                               "CubeVS",
                                                               vs_entry);
    ok = ok && Step(vs.IsValid(), "CreateShader(cube vertex)");

    const Daedalus::RHI::ShaderHandle ps = LoadAndCreateShader(device,
                                                               shader_output_dir,
                                                               ps_file.c_str(),
                                                               Daedalus::RHI::ShaderStage::Pixel,
                                                               "CubePS",
                                                               ps_entry);
    ok = ok && Step(ps.IsValid(), "CreateShader(cube pixel)");

    // ── 绑定布局：set 0 / binding 0 = 常量缓冲 ─────────────────────
    //
    // 【这就是决策 5 那张映射表被行使的地方】
    //   抽象层：PipelineLayoutDesc { sets[0] = { set=0, bindings[0] = {binding=0, UniformBuffer} } }
    //   D3D12： D3D12_DESCRIPTOR_RANGE { CBV, BaseShaderRegister=0, RegisterSpace=0 }
    //           -> D3D12_ROOT_PARAMETER { DESCRIPTOR_TABLE }
    //   后端：  CreatePipelineLayout 把 set 展开成 root parameter
    Daedalus::RHI::PipelineLayoutDesc layout_desc;
    Daedalus::RHI::BindingSetDesc frame_set;
    frame_set.set = Daedalus::RHI::BindingSetSlot::kFrame;  // set 0
    Daedalus::RHI::BindingDesc frame_cb;
    // 【为什么是 1 而不是 0】D3D12 的 root constants 没有 register space，
    // 而后端把它的 ShaderRegister 写死为 0 —— 常量缓冲放 b0 会和它重叠，
    // 症状是 CreatePipelineLayout 序列化失败（hr=0x80070057）。
    // 见 cube.vert.hlsl 里的长注释。
    frame_cb.binding = 1;
    frame_cb.type = Daedalus::RHI::BindingType::UniformBuffer;
    frame_cb.visibility = Daedalus::RHI::ShaderVisibility::Vertex;
    frame_cb.debug_name = "FrameCB";
    frame_set.bindings.push_back(frame_cb);
    layout_desc.sets.push_back(frame_set);

    // push constant：每 draw 的世界矩阵（`DrawConstants`，80 字节）。
    // 着色器侧是 `[[vk::push_constant]] ConstantBuffer<DrawConstants> g_push : register(b1)`。
    Daedalus::RHI::PushConstantRange draw_range;
    draw_range.offset = 0;
    draw_range.size = static_cast<uint32_t>(sizeof(DrawConstants));
    draw_range.visibility = Daedalus::RHI::ShaderVisibility::Vertex;
    layout_desc.push_constants.push_back(draw_range);

    layout_desc.debug_name = "CubeLayout";

    const Daedalus::RHI::PipelineLayoutHandle layout = device->CreatePipelineLayout(layout_desc);
    ok = ok && Step(layout.IsValid(), "CreatePipelineLayout (set 0 = 1 CBV)");

    // ── PSO：带顶点输入布局 ───────────────────────────────────────
    Daedalus::RHI::RenderPipelineDesc pso_desc;
    pso_desc.layout = layout;
    pso_desc.vs = vs;

    // ── PSO：开深度测试 ───────────────────────────────────────────
    pso_desc.ps = ps;
    pso_desc.color_formats[0] = Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM;
    pso_desc.color_count = 1;
    // 【深度格式是 PSO 的组成部分】与 RTV 格式一样，它一旦定下来，
    // 用别的深度格式的渲染目标就不能配这个 PSO。
    pso_desc.depth_format = Daedalus::RHI::TextureFormat::D32_FLOAT;

    // 【布局从网格来，不再在这里重写一遍】
    // PSO **读**布局，不**定义**布局 —— 定义在 mesh_desc 那一处。
    // 这一行是本次重构的落点：它让"管线描述的布局"与"网格实际的字节"
    // 在结构上不可能不一致。
    //
    // 【这里必须先判空 —— 而这是被一次注入验证抓出来的】
    // 网格建立失败时 `cube` 是 nullptr，而这一行会直接解引用它。
    // **把"值"换成"指针"引入了一个原来不存在的失败模式**：
    // 改之前 vertex_buffer 是一个值（无效句柄也是值），所以
    // "建失败"只会让后续步骤各自报错；改之后它是一根可能为空的指针。
    //
    // 这是重构里很典型的一类回归：**约束变松了，而编译器不说话。**
    // 抓到它靠的是把缺陷 15 注回去跑一遍 —— 正常情况下 CreateMesh
    // 永远成功，这条路径不会被走到。
    if (cube == nullptr)
    {
        std::fprintf(stderr,
                     "[cube-probe] the mesh is not available, so the PSO cannot be described\n");
        ok = false;
    }
    else
    {
        pso_desc.vertex_layout = cube->layout;
    }

    pso_desc.raster = Daedalus::RHI::RasterStateNoCull();
    // 【深度函数与清除值必须配套】
    // 深度清成 1.0（远），用 LESS_EQUAL 表示"越近越通过"。
    // 用 GREATER 就得把深度清成 0 —— 两者配错的表现是整个场景
    // 什么都不显示（所有像素都通不过测试），而调试层不报错。
    pso_desc.depth_stencil = Daedalus::RHI::DepthStencilState::Default();
    pso_desc.blend[0] = Daedalus::RHI::BlendState::Opaque();
    pso_desc.debug_name = "CubePSO";

    const Daedalus::RHI::PipelineHandle pipeline = device->CreateRenderPipeline(pso_desc);
    ok = ok && Step(pipeline.IsValid(), "CreateRenderPipeline (vertex layout + root sig)");

    // ── BindGroup：把常量缓冲写进描述符堆 ─────────────────────────
    Daedalus::RHI::BindGroupDesc bg_desc;
    bg_desc.layout = layout;
    bg_desc.set = Daedalus::RHI::BindingSetSlot::kFrame;
    bg_desc.debug_name = "FrameBindGroup";

    Daedalus::RHI::BindGroupItem cb_item;
    cb_item.binding = 1;  // 与 layout 的 binding 一致
    cb_item.type = Daedalus::RHI::BindingType::UniformBuffer;
    cb_item.buffer = constant_buffer;
    cb_item.offset = 0;
    cb_item.size = 64;  // 只暴露第一个 float4x4 之后的 64 字节？不 —— 见下
    // 【注意】FrameConstants 有 3 个矩阵共 192 字节，加上后面的字段。
    // cb_item.size 传 0 表示"从 offset 到缓冲末尾"，这正是我们要的。
    cb_item.size = 0;
    bg_desc.items.push_back(cb_item);

    const Daedalus::RHI::BindGroupHandle bind_group = device->CreateBindGroup(bg_desc);
    ok = ok && Step(bind_group.IsValid(), "CreateBindGroup (CBV written into descriptor heap)");

    // ── 回读缓冲 ─────────────────────────────────────────────────
    //
    // 【行距由后端决定，不由调用方规定】见 triangle_probe 里的长注释。
    // 这里同样先查询所需大小，再据此建缓冲。
    Daedalus::RHI::TextureCopy readback_region;
    readback_region.width = kWidth;
    readback_region.height = kHeight;
    readback_region.depth = 1;
    readback_region.dst_offset = 0;
    // 源纹理必须在这里填 —— requirements 依赖它的像素格式
    readback_region.texture = device->GetCurrentBackBuffer(swap_chain);

    const Daedalus::RHI::TextureCopyRequirements requirements =
        device->QueryTextureCopyRequirements(readback_region);
    ok = ok && Step(requirements.row_pitch > 0 && requirements.total_bytes > 0,
                    "QueryTextureCopyRequirements returned a usable size");

    Daedalus::RHI::BufferDesc rb_desc;
    rb_desc.usage = Daedalus::RHI::BufferUsage::CpuWritable | Daedalus::RHI::BufferUsage::CopyDst;
    rb_desc.size = requirements.total_bytes;
    rb_desc.debug_name = "CubeReadback";
    const Daedalus::RHI::BufferHandle readback = device->CreateBuffer(rb_desc);
    ok = ok && Step(readback.IsValid(), "CreateBuffer(readback, sized by the backend)");

    readback_region.dst_buffer = readback;

    // ── 深度验证的两份数据与两次回读 ──────────────────────────────
    //
    // 【判据的形态】
    // 用同一份几何、同一个 PSO，画两次**位置重叠但深度不同**的立方体：
    //
    //   基准帧：先画远（z=+0.9）、再画近（z=-0.9）
    //   对照帧：先画近、再画远            —— 只有 Draw 顺序不同
    //
    // 深度测试生效时，近的**永远**遮住远的，两帧逐像素相同。
    // 深度没生效时，"后画的赢" —— 两帧的可见立方体完全不同。
    //
    // 【为什么这一次是有效的实验】
    // 上一轮我用"一个立方体 + 反转索引顺序"做对照，那个实验**无效**：
    // 单个立方体的可见面之间没有遮挡关系，反转提交顺序本来就得到
    // 一样的画面 —— 换句话说，那个实验在没有深度测试时也会通过。
    // **一个在没有被测对象时也会通过的实验，什么都没验证。**
    // 这一次"有没有深度测试"会真正改变输出。
    const Daedalus::RHI::BufferHandle near_constants = make_depth_constants("NearCB", kNearZ);
    ok = ok && Step(near_constants.IsValid(), "CreateBuffer(near cube constants)");

    const Daedalus::RHI::BufferHandle far_constants = make_depth_constants("FarCB", kFarZ);
    ok = ok && Step(far_constants.IsValid(), "CreateBuffer(far cube constants)");

    const auto make_bind_group = [&](Daedalus::RHI::BufferHandle buffer, const char* name)
    {
        Daedalus::RHI::BindGroupDesc bg = bg_desc;
        bg.debug_name = name;
        bg.items[0].buffer = buffer;
        return device->CreateBindGroup(bg);
    };

    const Daedalus::RHI::BindGroupHandle near_bind_group =
        make_bind_group(near_constants, "NearBindGroup");
    ok = ok && Step(near_bind_group.IsValid(), "CreateBindGroup(near cube)");

    const Daedalus::RHI::BindGroupHandle far_bind_group =
        make_bind_group(far_constants, "FarBindGroup");
    ok = ok && Step(far_bind_group.IsValid(), "CreateBindGroup(far cube)");

    // 两次渲染各要一份回读缓冲 —— 分开是刻意的：合用一个的话，
    // 第二次拷贝会覆盖第一次的结果，比较就失去意义。
    Daedalus::RHI::BufferDesc rb2_desc = rb_desc;
    rb2_desc.debug_name = "CubeReadback_OrderSwapped";
    const Daedalus::RHI::BufferHandle readback2 = device->CreateBuffer(rb2_desc);
    ok = ok && Step(readback2.IsValid(), "CreateBuffer(second readback for depth comparison)");

    Daedalus::RHI::TextureCopy readback2_region = readback_region;
    readback2_region.dst_buffer = readback2;

    // 第三、第四份回读缓冲，专门给"上传路径对照实验"用。
    //
    // 【为什么对照实验不能用 readback / readback2】
    // 这两份是深度对照实验的数据源（最后一次渲染 vs 倒数第二次）。
    // 第一版实现里我让对照帧写进了 readback_region —— 那正是
    // `last_region = readback` 那条路径用的缓冲，于是它把深度对照的
    // 一半数据覆盖掉了，表现是"深度测试 FAILED"。
    //
    // 这是本项目第 5 次撞到同一类错误：**拷贝的接收者与断言的读取者必须配对**。
    // 新增一组读取者时，先问"它会不会盖掉别人要读的东西"。
    Daedalus::RHI::BufferDesc rb3_desc = rb_desc;
    rb3_desc.debug_name = "CubeReadback_StagingReal";
    const Daedalus::RHI::BufferHandle readback_real_vb = device->CreateBuffer(rb3_desc);
    ok = ok && Step(readback_real_vb.IsValid(), "CreateBuffer(readback for real-VB control)");

    Daedalus::RHI::BufferDesc rb4_desc = rb_desc;
    rb4_desc.debug_name = "CubeReadback_StagingZero";
    const Daedalus::RHI::BufferHandle readback_zero_vb = device->CreateBuffer(rb4_desc);
    ok = ok && Step(readback_zero_vb.IsValid(), "CreateBuffer(readback for zero-VB control)");

    Daedalus::RHI::TextureCopy readback_real_vb_region = readback_region;
    readback_real_vb_region.dst_buffer = readback_real_vb;

    Daedalus::RHI::TextureCopy readback_zero_vb_region = readback_region;
    readback_zero_vb_region.dst_buffer = readback_zero_vb;

    // 最后一次渲染的回读缓冲。用它来同时验证几何与深度比较。
    Daedalus::RHI::BufferHandle last_readback = readback;
    Daedalus::RHI::TextureCopy last_region = readback_region;

    // ── 渲染 ─────────────────────────────────────────────────────
    if (ok)
    {
        bool frames_ok = true;
        for (uint32_t frame = 0; frame < frames_to_render; ++frame)
        {
            // 让立方体转起来 —— 这样"画面在动"本身就是矩阵绑定生效的证据。
            write_constants(static_cast<float>(frame) * 0.3f);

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

            // ── 开始 pass ────────────────────────────────────────────
            // 颜色与深度都清。两个清除都是 pass 的初始化，不是独立命令 ——
            // 理由见 command_list.hpp 里 RenderTargets 的说明。
            Daedalus::RHI::CommandList::RenderTargets targets;
            targets.color[0] = back_buffer;
            targets.color_count = 1;
            targets.SetColorClear(0, 0.05f, 0.05f, 0.08f, 1.0f);
            targets.depth = depth_buffer;
            targets.has_depth = true;
            // 【深度也必须清】不清的话上一帧的深度会残留 ——
            // 表现是"这一帧的几何被上一帧的挡住"，而且看起来很像
            // 深度测试坏了。清成 1.0 与 LESS_EQUAL 配套。
            targets.SetDepthClear(1.0f, 0);
            cmd->SetRenderTargets(targets);

            // ── 绑定顺序：layout -> pipeline -> 资源 -> 输入装配 ──
            //
            // 【最后两帧做深度对照】
            //   frame N-2：先远后近
            //   frame N-1：先近后远（Draw 顺序恰好相反）
            // 两帧其余全部相同，所以差异只可能来自"遮挡由谁决定"。
            const bool compare_frame = (frame + 2 >= frames_to_render);
            const bool swapped_frame = (frame + 1 == frames_to_render);

            cmd->SetPipelineLayout(layout);
            cmd->SetPipeline(pipeline);
            cmd->SetVertexBuffer(0, vertex_buffer);
            cmd->SetIndexBuffer(index_buffer, 0, true);

            if (compare_frame)
            {
                // 近的先或远的先 —— 这一行就是整个实验的自变量
                const Daedalus::RHI::BindGroupHandle first =
                    swapped_frame ? near_bind_group : far_bind_group;
                const Daedalus::RHI::BindGroupHandle second =
                    swapped_frame ? far_bind_group : near_bind_group;

                cmd->SetBindGroup(Daedalus::RHI::BindingSetSlot::kFrame, first);
                push_world(cmd, depth_world);
                cmd->DrawIndexed(36, 0, 0);
                cmd->SetBindGroup(Daedalus::RHI::BindingSetSlot::kFrame, second);
                push_world(cmd, depth_world);
                cmd->DrawIndexed(36, 0, 0);

                last_readback = swapped_frame ? readback2 : readback;
                last_region = swapped_frame ? readback2_region : readback_region;
            }
            else
            {
                cmd->SetBindGroup(Daedalus::RHI::BindingSetSlot::kFrame, bind_group);
                push_world(cmd, main_world);
                cmd->DrawIndexed(36, 0, 0);
            }

            // 回读是拷贝命令，而 Vulkan 不允许拷贝出现在 pass 内 ——
            // 所以先结束 pass 再转状态。
            cmd->EndRenderPass();

            if (compare_frame)
            {
                // 见上一次的教训：拷贝的接收者与断言的读取者必须配对。
                // 这一行曾经因为一次"半次编辑"而漏改，症状是回读全零。
                last_region.texture = back_buffer;

                cmd->Transition(back_buffer,
                                Daedalus::RHI::ResourceState::RenderTarget,
                                Daedalus::RHI::ResourceState::CopySrc);
                cmd->CopyTextureToBuffer(last_region);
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

        ok = ok && Step(frames_ok, "rendered all frames (indexed draw with CBV bound)");
    }

    // ── 上传路径对照实验 ─────────────────────────────────────────
    //
    // 主循环跑完之后，再单独渲染两帧：
    //   ① 用真顶点缓冲（会重新上传一次内容相同的 triangle 数据）
    //   ② 用全零顶点缓冲
    // 两次的其余一切完全相同，所以唯一变量就是"顶点数据来自 CPU 的哪块内存"。
    //
    // 【它证明什么】
    // 如果 staging 上传正常工作，两次结果必须不同（真的立方体 vs 退化三角形）。
    // 如果上传被跳过，DEFAULT 堆的清零会让 ① 也是全零顶点 ——
    // 两者逐字节相同，断言失败。
    //
    // 【它与主循环的几何断言是什么关系】
    // 主循环断言"有 56644 个几何像素"，那条**不能**证明数据送达
    // （全零顶点也能满足它，见上面零顶点缓冲处的说明）。
    // 这一条才能。两条一起才构成完整的验证：
    //   主循环  -> "画出了东西"
    //   对照    -> "画出的东西来自 CPU 提供的数据"
    if (ok)
    {
        bool control_ok = true;
        for (int pass = 0; pass < 2; ++pass)
        {
            const Daedalus::RHI::BufferHandle vb = (pass == 0) ? vertex_buffer : zero_vertex_buffer;
            Daedalus::RHI::TextureCopy& region =
                (pass == 0) ? readback_real_vb_region : readback_zero_vb_region;

            device->BeginFrame();
            Daedalus::RHI::CommandList* cmd = device->GetCommandList();
            if (cmd == nullptr)
            {
                control_ok = false;
                break;
            }
            cmd->Begin();

            const Daedalus::RHI::TextureHandle back_buffer =
                device->GetCurrentBackBuffer(swap_chain);
            if (!back_buffer.IsValid())
            {
                control_ok = false;
                cmd->End();
                break;
            }

            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::Present,
                            Daedalus::RHI::ResourceState::RenderTarget);

            Daedalus::RHI::CommandList::RenderTargets targets;
            targets.color[0] = back_buffer;
            targets.color_count = 1;
            targets.SetColorClear(0, 0.05f, 0.05f, 0.08f, 1.0f);
            targets.depth = depth_buffer;
            targets.has_depth = true;
            targets.SetDepthClear(1.0f, 0);
            cmd->SetRenderTargets(targets);

            cmd->SetPipelineLayout(layout);
            cmd->SetPipeline(pipeline);
            cmd->SetVertexBuffer(0, vb);
            cmd->SetIndexBuffer(index_buffer, 0, true);
            cmd->SetBindGroup(Daedalus::RHI::BindingSetSlot::kFrame, bind_group);
            push_world(cmd, main_world);
            cmd->DrawIndexed(36, 0, 0);

            cmd->EndRenderPass();

            region.texture = back_buffer;
            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::RenderTarget,
                            Daedalus::RHI::ResourceState::CopySrc);
            cmd->CopyTextureToBuffer(region);
            cmd->Transition(back_buffer,
                            Daedalus::RHI::ResourceState::CopySrc,
                            Daedalus::RHI::ResourceState::Present);

            cmd->End();
            device->EndFrame();
        }

        device->WaitIdle();

        const Daedalus::RHI::Device::MappedBuffer a = device->MapBuffer(readback_real_vb);
        const Daedalus::RHI::Device::MappedBuffer b = device->MapBuffer(readback_zero_vb);

        if (!Step(a.is_valid && b.is_valid, "MapBuffer(both staging-control readbacks)"))
        {
            ok = false;
        }
        else
        {
            // 逐字节比较：两份回读缓冲大小相同、行距相同，可以直接比。
            uint64_t differing = 0;
            if (a.row_pitch == b.row_pitch)
            {
                const auto* pa = static_cast<const uint8_t*>(a.data);
                const auto* pb = static_cast<const uint8_t*>(b.data);
                const uint64_t bytes = static_cast<uint64_t>(a.row_pitch) * kHeight;
                for (uint64_t i = 0; i < bytes; ++i)
                {
                    if (pa[i] != pb[i])
                    {
                        ++differing;
                    }
                }
            }

            std::fprintf(
                stderr,
                "[cube-probe] staging control: real VB vs zero VB -- %llu of %u bytes differ\n",
                static_cast<unsigned long long>(differing),
                static_cast<unsigned>(a.row_pitch * kHeight));

            // 【判据】必须有差异。相同意味着两次渲染拿到了同一份顶点数据，
            // 也就是说"zero_vertices"这个 CPU 缓冲区的内容从来没有起过作用 ——
            // 那只有一种解释：上传路径没有把数据送到 GPU。
            ok = ok && Step(differing > 0,
                            "staging upload reached the GPU: a zeroed vertex buffer "
                            "renders DIFFERENTLY from the real cube "
                            "(identical images would mean the upload was skipped)");
        }

        device->UnmapBuffer(readback_real_vb);
        device->UnmapBuffer(readback_zero_vb);
    }

    // ── 像素回读 + 深度对照 ──────────────────────────────────────
    if (ok)
    {
        device->WaitIdle();
        // 读**最后一次**渲染的缓冲（反转顺序那一帧）—— 上一次的教训：
        // 拷贝写进哪个缓冲、断言读哪个缓冲，必须配对。
        const Daedalus::RHI::Device::MappedBuffer mapped = device->MapBuffer(last_readback);
        if (!Step(mapped.is_valid, "MapBuffer(readback)"))
        {
            ok = false;
        }
        else
        {
            const auto* pixels = static_cast<const uint8_t*>(mapped.data);

            uint32_t clear_pixels = 0;
            uint32_t geometry_pixels = 0;
            // 六种面色的计数。判据是"哪个通道突出"，不匹配具体数值 ——
            // 这样即便插值/量化与我预期不同也仍然有效。
            uint32_t red_pixels = 0, green_pixels = 0, blue_pixels = 0;
            uint32_t yellow_pixels = 0, cyan_pixels = 0, magenta_pixels = 0;
            uint32_t all_zero_bytes = 0;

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
                        ++all_zero_bytes;
                        continue;
                    }

                    // ── 判据必须有上下界 ─────────────────────────────
                    //
                    // 【这里踩过一个把排查带偏很久的坑】
                    // 最初的判据只写了下界：`r <= 32 && g <= 32 && b <= 40`。
                    // 于是**全零像素也满足它** —— "回读缓冲里什么都没有"
                    // 被统计成"满屏都是清屏色"，把一个完全不同的问题
                    // 伪装成了另一个问题。
                    //
                    // 清屏色是 (0.05, 0.05, 0.08) -> 约 (13, 13, 20)。
                    // 所以上下界都要给：下界排除全黑，上界排除几何。
                    const bool is_clear =
                        (r >= 6 && r <= 32) && (g >= 6 && g <= 32) && (b >= 12 && b <= 44);
                    if (is_clear)
                    {
                        ++clear_pixels;
                        continue;
                    }

                    if (r < 60 && g < 60 && b < 60)
                    {
                        continue;
                    }  // 抗锯齿/边界过渡

                    ++geometry_pixels;

                    if (r > 140 && g < 100 && b < 100)
                    {
                        ++red_pixels;
                    }
                    else if (g > 140 && r < 100 && b < 100)
                    {
                        ++green_pixels;
                    }
                    else if (b > 140 && r < 100 && g < 100)
                    {
                        ++blue_pixels;
                    }
                    else if (r > 140 && g > 140 && b < 100)
                    {
                        ++yellow_pixels;
                    }
                    else if (g > 140 && b > 140 && r < 100)
                    {
                        ++cyan_pixels;
                    }
                    else if (r > 140 && b > 140 && g < 100)
                    {
                        ++magenta_pixels;
                    }
                }
            }

            device->UnmapBuffer(readback);

            const uint32_t faces_seen = (red_pixels > 50 ? 1 : 0) + (green_pixels > 50 ? 1 : 0) +
                                        (blue_pixels > 50 ? 1 : 0) + (yellow_pixels > 50 ? 1 : 0) +
                                        (cyan_pixels > 50 ? 1 : 0) + (magenta_pixels > 50 ? 1 : 0);

            std::fprintf(
                stderr,
                "[cube-probe] readback: clear=%u  geometry=%u  all_zero=%u (of %u)\n"
                "[cube-probe]   faces: R=%u G=%u B=%u Y=%u C=%u M=%u  -> %u of 6 visible\n",
                clear_pixels,
                geometry_pixels,
                all_zero_bytes,
                kWidth * kHeight,
                red_pixels,
                green_pixels,
                blue_pixels,
                yellow_pixels,
                cyan_pixels,
                magenta_pixels,
                faces_seen);

            // 【先判"缓冲里到底有没有东西"】
            // 这一条放在最前面：如果整个缓冲都是 0，那说明拷贝根本没发生，
            // 后面那些"几何覆盖了多少像素"的判断全都没有意义 ——
            // 它们会在错误的前提下给出看起来合理的结论。
            ok = ok && Step(all_zero_bytes < (kWidth * kHeight) / 2,
                            "readback buffer is not blank (CopyTextureToBuffer wrote data)");
            ok = ok && Step(geometry_pixels > 8000, "cube covers pixels (vertex buffer read)");
            ok = ok && Step(clear_pixels > 8000, "clear colour still visible (viewport sane)");
            ok = ok && Step(faces_seen >= 1, "cube faces visible (constant buffer was read)");
        }
    }

    // ── 深度验证：两次不同绘制顺序的图是否逐像素相同 ───────────────
    //
    // 【判据】帧 N-2 先画远后画近，帧 N-1 先画近后画远，其余完全相同。
    //   * 有深度测试 -> 近的永远遮住远的 -> 两张图一致
    //   * 无深度测试 -> 后画的赢         -> 两张图不同
    //
    // 【为什么这一次是有效的实验】
    // 上一轮我用"一个立方体 + 反转索引顺序"做对照，那个实验**无效**：
    // 单个立方体的可见面之间没有遮挡关系，反转提交顺序本来就得到
    // 一样的画面 —— 换句话说，那个实验在没有深度测试时也会通过。
    //
    // **一个在没有被测对象时也会通过的实验，什么都没验证。**
    // 这一次"有没有深度测试"会真正改变输出，所以它有意义。
    if (ok)
    {
        const Daedalus::RHI::Device::MappedBuffer a = device->MapBuffer(readback);
        const Daedalus::RHI::Device::MappedBuffer b = device->MapBuffer(readback2);

        if (!Step(a.is_valid && b.is_valid, "MapBuffer(both depth-comparison readbacks)"))
        {
            ok = false;
        }
        else
        {
            const auto* pa = static_cast<const uint8_t*>(a.data);
            const auto* pb = static_cast<const uint8_t*>(b.data);

            uint64_t differing = 0;
            uint32_t max_delta = 0;
            for (uint32_t y = 0; y < kHeight; ++y)
            {
                const uint8_t* ra = pa + static_cast<size_t>(y) * a.row_pitch;
                const uint8_t* rb = pb + static_cast<size_t>(y) * b.row_pitch;
                for (uint32_t x = 0; x < kWidth * kBytesPerPixel; ++x)
                {
                    const uint32_t d = (ra[x] > rb[x]) ? (ra[x] - rb[x]) : (rb[x] - ra[x]);
                    if (d > 4)  // 容差：吸收驱动可能的舍入差异
                    {
                        ++differing;
                        if (d > max_delta)
                        {
                            max_delta = d;
                        }
                    }
                }
            }

            const double total = double(kWidth) * kHeight * kBytesPerPixel;
            std::fprintf(stderr,
                         "[cube-probe] depth comparison: %llu of %.0f bytes differ (%.3f%%), "
                         "max delta %u\n",
                         static_cast<unsigned long long>(differing),
                         total,
                         100.0 * double(differing) / total,
                         max_delta);

            // 【判据要能真的失败】如果没有深度测试，先后画的立方体颜色不同，
            // 差异会是整块几何的量级（百分之几十）。0.5% 这个阈值
            // 把"抗锯齿/舍入"与"遮挡关系反了"明确分开。
            ok = ok && Step(differing < total * 0.005,
                            "draw order does not change the image -> depth test works");

            // 【同时报告两张图各是什么】
            // 如果这条断言失败，需要知道"哪张显示的是近的"才能判断
            // 是深度完全没生效、还是深度效果反了。
            // 行距现在由后端回报，所以取中心像素要显式传进来 ——
            // 一张图一次拷贝，两张图各自的行距理论上可以不同
            const auto sample_centre = [&](const uint8_t* p, uint32_t pitch)
            {
                const uint8_t* px = p + static_cast<size_t>(kHeight / 2) * pitch + (kWidth / 2) * 4;
                return std::make_tuple(px[2], px[1], px[0]);  // r, g, b
            };
            const auto ca = sample_centre(pa, a.row_pitch);
            const auto cb = sample_centre(pb, b.row_pitch);
            std::fprintf(
                stderr,
                "[cube-probe]   centre pixel: order-A rgb=(%u,%u,%u)  order-B rgb=(%u,%u,%u)\n",
                std::get<0>(ca),
                std::get<1>(ca),
                std::get<2>(ca),
                std::get<0>(cb),
                std::get<1>(cb),
                std::get<2>(cb));

            device->UnmapBuffer(readback2);
            device->UnmapBuffer(readback);
        }
    }

    // ── 关于描述符用量 ────────────────────────────────────────────
    //
    // 这里**刻意不**打印描述符分配器的用量。
    //
    // 试过 device->GetDescriptorAllocator().GetUsage(0)，编译期就失败了：
    // 那是 D3D12Device 的私有能力，不在抽象层的 Device 接口上。
    // 而且**它本来也不该在抽象层**——"描述符堆用了几格"对 Vulkan 后端
    // 没有意义（那边是 descriptor pool，概念与数量都不同）。
    //
    // 探针是 RHI 的**用户**，不是后端内部；它只能看到抽象接口。
    // 这个限制是设计上正确的，不是缺陷。
    // 需要这类后端内部信息时，正确做法是加一个后端自有的诊断函数，
    // 而不是往抽象层塞一个只有 D3D12 能实现的方法。

    // ── 网格池的生命周期（renderer 层唯一一个组件的另一半）────────
    //
    // 【为什么要在这里补这一节】
    // `MeshPool` 在本探针里只被走了**顺路**：`Create` 断言过，
    // `Get` 的返回值**从来没有被断言**（上面是三元表达式，拿不到就
    // 悄悄换成无效句柄），而 `Destroy` / `DestroyAll` / `live_count`
    // **一次都没被调用过**。
    //
    // 也就是说 renderer 层唯一一个组件的销毁路径是零覆盖的 ——
    // 而"Destroy 忘了调 RHI 的 Destroy"这种 bug 不会报错，
    // 只表现为每创建一个网格漏两个缓冲，在长跑里慢慢涨。
    //
    // 【为什么放在最后】上面所有渲染都依赖这个网格的缓冲，
    // 销毁只能在渲染全部结束之后做。
    {
        // ① Get 必须真的拿得到 —— 之前这里没有断言
        ok &= Step(cube != nullptr, "MeshPool::Get returns the mesh that was just created");

        // ② live_count 必须真的在数（不是恒为 0 的占位）
        const uint64_t live_before = meshes.live_count();
        std::fprintf(stderr,
                     "[cube-probe] MeshPool live_count before destroy = %llu\n",
                     static_cast<unsigned long long>(live_before));
        ok &= Step(live_before == 1, "MeshPool::live_count() counts the live mesh");

        // ③ 销毁之后句柄必须**立刻**失效，计数必须归零。
        //    与 RHI 侧的 Destroy 同一条契约（见 render_pass_probe）：
        //    句柄失效先于 GPU 侧真正释放。
        meshes.Destroy(*device, cube_mesh);
        const Daedalus::Renderer::Mesh* after = meshes.Get(cube_mesh);
        ok &= Step(after == nullptr, "a destroyed MeshHandle stops resolving IMMEDIATELY");
        ok &= Step(meshes.live_count() == 0, "MeshPool::live_count() drops back to zero");

        // ④ 重复销毁必须是安全的（"两条清理路径"是上层的常见写法）
        meshes.Destroy(*device, cube_mesh);
        meshes.DestroyAll(*device);
        ok &= Step(meshes.live_count() == 0, "DestroyAll is safe on an already-empty pool");
    }

    if (ok)
    {
        std::fprintf(stderr,
                     "[cube-probe] OK: vertex + index + constant buffer + bind group, %u frames\n",
                     frames_to_render);
    }

    device->DestroySwapChain(swap_chain);
    Daedalus::RHI::Device::Destroy(device);
    window->ShutdownSystem();
    return (ok && g_step_failures == 0) ? 0 : 1;
}

}  // namespace Daedalus::Render
