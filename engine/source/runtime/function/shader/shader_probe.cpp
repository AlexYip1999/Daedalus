// ─────────────────────────────────────────────────────────────────────
// 着色器探针 —— M3 的前置验证
//
// 【它验证什么】
//   1. .dxil 文件能被读出来，且 DXC 容器头格式符合预期
//   2. **未签名的 DXIL 能否真的被 D3D12 驱动接受** —— 这是本文件存在的核心理由
//   3. 用这份 DXIL 创建一个最小图形 PSO 是否成功
//
// 【为什么第 2 条必须实测而不是假设】
//   本机的 Vulkan SDK 附带 dxc.exe 与 dxcompiler.dll，但**没有** dxil.dll
//   （DXIL 签名库），所以 dxc 会打印：
//     "DXIL signing library not found. Resulting DXIL will not be signed
//      for use in release environments."
//   "release environments" 这个措辞很含糊：它可能意味着"发行版需要签名"，
//   也可能意味着"开发环境也加载不了"。**猜错会导致 M3 一开工就卡住，
//   而且报错信息不会指向签名问题。** 所以这里直接用驱动试一次。
//
// 【为什么需要 -Zi】
//   不加调试信息时 dxc 生成的是裸 DXIL 字节码，以魔数 'DXIL' 直接开头。
//   加了 -Zi 之后外面会套一层 DXC 容器（magic 'DXBC'）。
//   两种都可能出现，本探针两种都识别。
//
// 【本文件用了 D3D12 类型，为什么不违反抽象边界规则】
//   因为它不在 rhi/ 公共层，而是 M3 的一次性硬件/驱动能力验证工具。
//   规则约束的是"上层渲染代码不得依赖后端类型"，不是"整个工程不得出现"。
// ─────────────────────────────────────────────────────────────────────
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace Daedalus::Shader
{

using Microsoft::WRL::ComPtr;

namespace
{
    bool ReadFileBytes(const char* path, std::vector<uint8_t>& out, std::string& error)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file)
        {
            error = std::string("cannot open '") + path + "'";
            return false;
        }

        const std::streamsize size = file.tellg();
        if (size <= 0)
        {
            error = std::string("'") + path + "' is empty";
            return false;
        }
        file.seekg(0, std::ios::beg);

        out.resize(static_cast<size_t>(size));
        if (!file.read(reinterpret_cast<char*>(out.data()), size))
        {
            error = std::string("read failed for '") + path + "'";
            return false;
        }
        return true;
    }

    // DXC 容器头：magic 'DXBC' + 16 字节哈希 + 版本 + 4 字节容器长度（偏移 24）
    bool IsDxcContainer(const std::vector<uint8_t>& bytes, uint32_t& container_size)
    {
        if (bytes.size() < 28)
        {
            return false;
        }
        if (!(bytes[0] == 'D' && bytes[1] == 'X' && bytes[2] == 'B' && bytes[3] == 'C'))
        {
            return false;
        }
        std::memcpy(&container_size, bytes.data() + 24, sizeof(uint32_t));
        return true;
    }

    bool IsRawDxil(const std::vector<uint8_t>& bytes)
    {
        return bytes.size() >= 4 &&
               bytes[0] == 'D' && bytes[1] == 'X' && bytes[2] == 'I' && bytes[3] == 'L';
    }

    ComPtr<ID3D12Device> CreateDeviceForProbe()
    {
        ComPtr<IDXGIFactory6> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
        {
            return nullptr;
        }

        // 与 D3D12Device::ChooseAdapter 同样的判据：跳过软件适配器，取显存最大者
        ComPtr<IDXGIAdapter1> best;
        SIZE_T best_memory = 0;

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0;
             factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                 IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
             ++i)
        {
            DXGI_ADAPTER_DESC1 desc{ };
            adapter->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                desc.DedicatedVideoMemory > best_memory)
            {
                best_memory = desc.DedicatedVideoMemory;
                best = adapter;
            }
            adapter.Reset();
        }

        if (!best)
        {
            return nullptr;
        }

        ComPtr<ID3D12Device> device;
        if (FAILED(D3D12CreateDevice(best.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        {
            return nullptr;
        }
        return device;
    }

    // 一个完全空的 root signature：没有任何参数、没有静态采样器。
    // 之所以能是空的，是因为 triangle 着色器不引用任何资源 ——
    // 这是 M3 刻意设计的（见 shader/hlsl/triangle.vert.hlsl 顶部说明）。
    ComPtr<ID3D12RootSignature> CreateEmptyRootSignature(ID3D12Device* device)
    {
        D3D12_ROOT_SIGNATURE_DESC desc{ };
        desc.NumParameters = 0;
        desc.pParameters   = nullptr;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers   = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> error_blob;
        const HRESULT hr = D3D12SerializeRootSignature(
            &desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error_blob);
        if (FAILED(hr))
        {
            if (error_blob)
            {
                std::fprintf(stderr, "[shader-probe] root signature serialize failed: %s\n",
                             static_cast<const char*>(error_blob->GetBufferPointer()));
            }
            return nullptr;
        }

        ComPtr<ID3D12RootSignature> root_signature;
        if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(),
                                               blob->GetBufferSize(),
                                               IID_PPV_ARGS(&root_signature))))
        {
            return nullptr;
        }
        return root_signature;
    }

    // ── 默认固定功能状态 ──────────────────────────────────────────
    //
    // 【为什么手写而不是用 CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT)】
    // CD3DX12_* 辅助来自 d3dx12.h，它**不在 Windows SDK 里**（属于
    // DirectX-Headers / DirectX-Graphics-Samples 的辅助头）。
    // 引入它意味着多一个第三方依赖；而这份工程已经把这些默认值用
    // RHI 的 RasterState / BlendState / DepthStencilState 表达过一次了
    // （见 rhi/descriptors.hpp），再引一个辅助头反而是重复。
    //
    // 顺便，手写一遍能让这些字段的含义真正过一遍脑子 ——
    // 这比照抄 D3D12_DEFAULT 有价值。
    D3D12_RASTERIZER_DESC MakeDefaultRasterizer()
    {
        D3D12_RASTERIZER_DESC desc{ };
        desc.FillMode              = D3D12_FILL_MODE_SOLID;
        // 【M3 最容易白屏的一个字段】
        // 默认剔除背面。如果三角形顶点绕序与 FrontCounterClockwise 不匹配，
        // 整个三角形会被剔掉 —— 表现是完全白屏（或清屏色），
        // 而调试层一句话都不说，因为从 API 角度看一切合法。
        // 排查第一步就是把 CullMode 改成 D3D12_CULL_MODE_NONE。
        desc.CullMode              = D3D12_CULL_MODE_NONE;   // 探针阶段先不剔除，排除干扰
        desc.FrontCounterClockwise = FALSE;
        desc.DepthBias             = D3D12_DEFAULT_DEPTH_BIAS;
        desc.DepthBiasClamp        = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.SlopeScaledDepthBias  = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.DepthClipEnable       = TRUE;
        desc.MultisampleEnable     = FALSE;
        desc.AntialiasedLineEnable = FALSE;
        desc.ForcedSampleCount     = 0;
        desc.ConservativeRaster    = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        return desc;
    }

    D3D12_BLEND_DESC MakeOpaqueBlend()
    {
        D3D12_BLEND_DESC desc{ };
        desc.AlphaToCoverageEnable  = FALSE;
        desc.IndependentBlendEnable = FALSE;
        // 8 个 RT 都要填。只填 [0] 而 IndependentBlendEnable=FALSE 时，
        // 驱动用 [0] 覆盖其余 —— 但显式填满更不容易出意外。
        for (auto& rt : desc.RenderTarget)
        {
            rt.BlendEnable           = FALSE;
            rt.LogicOpEnable         = FALSE;
            rt.SrcBlend              = D3D12_BLEND_ONE;
            rt.DestBlend             = D3D12_BLEND_ZERO;
            rt.BlendOp               = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha         = D3D12_BLEND_ONE;
            rt.DestBlendAlpha        = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha          = D3D12_BLEND_OP_ADD;
            rt.LogicOp               = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        return desc;
    }

    D3D12_DEPTH_STENCIL_DESC MakeDepthDisabled()
    {
        D3D12_DEPTH_STENCIL_DESC desc{ };
        // M3 没有深度缓冲（M4 才有），所以深度测试必须关掉。
        // 开着但没有 DSV 会触发调试层报错。
        desc.DepthEnable      = FALSE;
        desc.DepthWriteMask   = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthFunc        = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        desc.StencilEnable    = FALSE;
        desc.StencilReadMask  = D3D12_DEFAULT_STENCIL_READ_MASK;
        desc.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        desc.FrontFace.StencilFailOp      = D3D12_STENCIL_OP_KEEP;
        desc.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        desc.FrontFace.StencilPassOp      = D3D12_STENCIL_OP_KEEP;
        desc.FrontFace.StencilFunc        = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.BackFace = desc.FrontFace;
        return desc;
    }
} // namespace

int RunShaderProbe(const char* shader_output_dir)
{
    std::printf("\n=== shader probe ===\n");
    std::printf("[shader-probe] shader dir: %s\n", shader_output_dir);

    // ── ① 读文件并检查容器格式 ────────────────────────────────────
    struct ShaderFile
    {
        const char*   name;
        const char*   entry;
        std::vector<uint8_t> bytes;
    };

    ShaderFile shaders[] = {
        { "triangle.vert.hlsl.dxil", "VSMain", { } },
        { "triangle.frag.hlsl.dxil", "PSMain", { } },
    };

    int failed = 0;

    for (ShaderFile& shader : shaders)
    {
        const std::string path = std::string(shader_output_dir) + "/" + shader.name;

        std::string error;
        if (!ReadFileBytes(path.c_str(), shader.bytes, error))
        {
            std::fprintf(stderr, "[shader-probe] FAILED: %s\n", error.c_str());
            ++failed;
            continue;
        }

        uint32_t container_size = 0;
        const char* format = "unknown";
        if (IsRawDxil(shader.bytes))
        {
            format = "raw DXIL ('DXIL' magic, no debug info)";
        }
        else if (IsDxcContainer(shader.bytes, container_size))
        {
            format = "DXC container ('DXBC' magic, -Zi debug info present)";
        }
        else
        {
            std::fprintf(stderr, "[shader-probe] FAILED: %s is neither raw DXIL nor a DXC container\n",
                         shader.name);
            ++failed;
            continue;
        }

        std::printf("[shader-probe] %-28s %6zu bytes  format=%s\n",
                    shader.name, shader.bytes.size(), format);
        if (container_size != 0)
        {
            std::printf("[shader-probe] %-28s container payload = %u bytes\n",
                        "", container_size);
        }
    }

    if (failed != 0)
    {
        return 1;
    }

    // ── ② 关键测试：未签名的 DXIL 能否被 D3D12 驱动接受 ────────────
    ComPtr<ID3D12Device> device = CreateDeviceForProbe();
    if (!device)
    {
        std::fprintf(stderr, "[shader-probe] FAILED: could not create a D3D12 device\n");
        return 1;
    }

    ComPtr<ID3D12RootSignature> root_signature = CreateEmptyRootSignature(device.Get());
    if (!root_signature)
    {
        std::fprintf(stderr, "[shader-probe] FAILED: could not create root signature\n");
        return 1;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{ };
    pso_desc.pRootSignature = root_signature.Get();
    pso_desc.VS = { shaders[0].bytes.data(), shaders[0].bytes.size() };
    pso_desc.PS = { shaders[1].bytes.data(), shaders[1].bytes.size() };

    // 空的顶点输入布局：triangle 着色器用 SV_VertexID，不读顶点缓冲。
    // 这也解释了为什么 M3 不需要 M4 的资源系统。
    pso_desc.InputLayout = { nullptr, 0 };

    // 即使 M3 还没有交换链，也必须给一个 RTV 格式 ——
    // PSO 的 RT 格式是它的组成部分，格式在创建时就固定了。
    // 用 B8G8R8A8_UNORM 与 SwapChainDesc::format 的默认值保持一致。
    pso_desc.RTVFormats[0]    = DXGI_FORMAT_B8G8R8A8_UNORM;
    pso_desc.NumRenderTargets = 1;

    pso_desc.DSVFormat   = DXGI_FORMAT_UNKNOWN;   // M4 才有深度缓冲
    pso_desc.SampleDesc  = { 1, 0 };
    pso_desc.NodeMask    = 0;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.SampleMask  = UINT_MAX;

    pso_desc.RasterizerState   = MakeDefaultRasterizer();
    pso_desc.BlendState        = MakeOpaqueBlend();
    pso_desc.DepthStencilState = MakeDepthDisabled();

    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));

    std::printf("\n");
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[shader-probe] FAILED: CreateGraphicsPipelineState returned hr=0x%08lX\n"
                     "               If the HRESULT indicates invalid bytecode, the cause is most\n"
                     "               likely unsigned DXIL (dxil.dll missing from the dxc directory).\n",
                     static_cast<unsigned long>(hr));
        return 1;
    }

    std::printf("[shader-probe] OK: PSO created from UNSIGNED DXIL -- the driver accepts it.\n");
    std::printf("[shader-probe]     -> dxil.dll is NOT required for development builds.\n");
    std::printf("[shader-probe]     -> shader compilation pipeline is verified end to end.\n");
    return 0;
}

} // namespace Daedalus::Shader
