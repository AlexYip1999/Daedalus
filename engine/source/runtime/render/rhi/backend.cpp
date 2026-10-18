//
// RHI 后端注册表与公共类型的实现
//
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/types.hpp"
#include "runtime/render/rhi/descriptors.hpp"

#include <cstdio>
#include <cstring>

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// 后端注册表
//
// 见设计文档决策 8：后端通过运行时数据结构登记，而不是靠 CMake 条件编译选入。
// 好处是同一份 DeviceDesc 换个 api 字段就能切后端，M5 用它反向验证抽象边界。
// ─────────────────────────────────────────────────────────────────────
namespace
{
struct BackendEntry
{
    BackendApi api{BackendApi::Null};
    const char* name{nullptr};
    Device::BackendFactory factory{nullptr};
    // 【P1c / C3】无设备枚举适配器。可以在 RegisterBackend 之后单独登记，
    // 因为"能建设备"与"能枚举适配器"是两件独立的能力（例如诊断构建
    // 可能只登记前者）。未登记时 EnumerateAdapters 返回 0。
    Device::AdapterEnumerator enumerate_adapters{nullptr};
};

// 后端数量很少（Null / D3D12 / Vulkan），线性数组足够，别上 map
constexpr uint32_t kMaxBackends = 8;
BackendEntry g_backends[kMaxBackends];
uint32_t g_backend_count = 0;
}

void Device::RegisterBackend(BackendApi api, const char* name, BackendFactory factory)
{
    if (factory == nullptr || g_backend_count >= kMaxBackends)
    {
        std::fprintf(stderr, "[RHI] RegisterBackend failed for '%s'\n", name ? name : "<null>");
        return;
    }

    for (uint32_t i = 0; i < g_backend_count; ++i)
    {
        if (g_backends[i].api == api)
        {
            // 重复注册说明两个 .cpp 用了同一个 BackendApi，属于编程错误
            std::fprintf(stderr, "[RHI] backend '%s' already registered\n", name ? name : "<null>");
            return;
        }
    }

    g_backends[g_backend_count++] = BackendEntry{api, name, factory};
}

Device* Device::Create(const DeviceDesc& desc)
{
    // 保证后端已注册。即使上层没有显式调用 InitializeRHI()，
    // 第一次创建设备也不会拿到「语焉不详的 nullptr」。
    InitializeRHI();

    for (uint32_t i = 0; i < g_backend_count; ++i)
    {
        if (g_backends[i].api == desc.api)
        {
            return g_backends[i].factory(desc);
        }
    }

    std::fprintf(stderr, "[RHI] no backend registered for api=%s\n", ToString(desc.api));
    return nullptr;
}

void Device::RegisterAdapterEnumerator(BackendApi api, AdapterEnumerator fn)
{
    if (fn == nullptr)
    {
        std::fprintf(stderr, "[RHI] RegisterAdapterEnumerator(nullptr) for api=%s\n",
                     ToString(api));
        return;
    }
    for (uint32_t i = 0; i < g_backend_count; ++i)
    {
        if (g_backends[i].api == api)
        {
            g_backends[i].enumerate_adapters = fn;
            return;
        }
    }
    // 【为什么要求先 RegisterBackend】枚举器是后端表的一项，不是独立注册表。
    // 一个"只有枚举器没有工厂"的后端在 Create 时仍会失败 —— 那会让
    // "能列出适配器但不能用"成为一个可进入的状态，没有意义。
    std::fprintf(stderr,
                 "[RHI] RegisterAdapterEnumerator: backend api=%s is not registered yet\n",
                 ToString(api));
}

uint32_t Device::EnumerateAdapters(BackendApi api, AdapterInfo* out, uint32_t capacity)
{
    InitializeRHI();
    for (uint32_t i = 0; i < g_backend_count; ++i)
    {
        if (g_backends[i].api != api)
        {
            continue;
        }
        if (g_backends[i].enumerate_adapters == nullptr)
        {
            std::fprintf(stderr,
                         "[RHI] EnumerateAdapters: backend '%s' has no adapter enumerator\n",
                         g_backends[i].name ? g_backends[i].name : "?");
            return 0;
        }
        return g_backends[i].enumerate_adapters(out, capacity);
    }
    std::fprintf(stderr, "[RHI] EnumerateAdapters: no backend registered for api=%s\n",
                 ToString(api));
    return 0;
}

void Device::Destroy(Device* device)
{
    // 后端析构里会 WaitIdle，所以这里直接 delete 即可确保 GPU 不再引用任何对象
    delete device;
}

void Device::LogRegisteredBackends()
{
    std::printf("[RHI] registered backends (%u):\n", g_backend_count);
    for (uint32_t i = 0; i < g_backend_count; ++i)
    {
        std::printf("        [%u] %-8s api=%s\n",
                    i,
                    g_backends[i].name ? g_backends[i].name : "?",
                    ToString(g_backends[i].api));
    }
}

// ─────────────────────────────────────────────────────────────────────
// 枚举转字符串
// ─────────────────────────────────────────────────────────────────────

const char* ToString(BackendApi api)
{
    switch (api)
    {
        case BackendApi::Null: return "Null";
        case BackendApi::D3D12: return "D3D12";
        case BackendApi::Vulkan: return "Vulkan";
    }
    return "Unknown";
}

const char* ToString(ResourceState state)
{
    switch (state)
    {
        case ResourceState::Undefined: return "Undefined";
        case ResourceState::Common: return "Common";
        case ResourceState::VertexBuffer: return "VertexBuffer";
        case ResourceState::IndexBuffer: return "IndexBuffer";
        case ResourceState::ConstantBuffer: return "ConstantBuffer";
        case ResourceState::ShaderResource: return "ShaderResource";
        case ResourceState::UnorderedAccess: return "UnorderedAccess";
        case ResourceState::RenderTarget: return "RenderTarget";
        case ResourceState::DepthWrite: return "DepthWrite";
        case ResourceState::DepthRead: return "DepthRead";
        case ResourceState::CopySrc: return "CopySrc";
        case ResourceState::CopyDst: return "CopyDst";
        case ResourceState::Present: return "Present";
    }
    return "Unknown";
}

// 这两个名字只出现在诊断里，但它们必须存在：
// 报错时打印 "LoadOp=1" 没有任何用处，调用方看不出是 Clear 还是 DontCare。
const char* ToString(LoadOp op)
{
    switch (op)
    {
        case LoadOp::Load: return "Load";
        case LoadOp::Clear: return "Clear";
        case LoadOp::DontCare: return "DontCare";
    }
    return "Unknown";
}

const char* ToString(StoreOp op)
{
    switch (op)
    {
        case StoreOp::Store: return "Store";
        case StoreOp::DontCare: return "DontCare";
    }
    return "Unknown";
}

const char* ToString(SamplerDesc::Filter filter)
{
    switch (filter)
    {
        case SamplerDesc::Filter::Nearest: return "Nearest";
        case SamplerDesc::Filter::Linear: return "Linear";
        case SamplerDesc::Filter::Anisotropic: return "Anisotropic";
    }
    return "Unknown";
}

const char* ToString(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::Unknown: return "Unknown";
        case TextureFormat::R8_UNORM: return "R8_UNORM";
        case TextureFormat::R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case TextureFormat::R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
        case TextureFormat::B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case TextureFormat::B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
        case TextureFormat::R16_FLOAT: return "R16_FLOAT";
        case TextureFormat::R16G16_FLOAT: return "R16G16_FLOAT";
        case TextureFormat::R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
        case TextureFormat::R32_FLOAT: return "R32_FLOAT";
        case TextureFormat::R32G32_FLOAT: return "R32G32_FLOAT";
        case TextureFormat::R32G32B32_FLOAT: return "R32G32B32_FLOAT";
        case TextureFormat::R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
        case TextureFormat::D32_FLOAT: return "D32_FLOAT";
        case TextureFormat::D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    }
    return "Unknown";
}

uint32_t GetFormatByteSize(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::R8_UNORM: return 1;
        case TextureFormat::R8G8B8A8_UNORM:
        case TextureFormat::R8G8B8A8_UNORM_SRGB:
        case TextureFormat::B8G8R8A8_UNORM:
        case TextureFormat::B8G8R8A8_UNORM_SRGB:
        case TextureFormat::R32_FLOAT:
        case TextureFormat::D32_FLOAT: return 4;
        case TextureFormat::R16_FLOAT: return 2;
        case TextureFormat::R16G16_FLOAT: return 4;
        case TextureFormat::R32G32_FLOAT: return 8;
        case TextureFormat::D24_UNORM_S8_UINT: return 4;
        case TextureFormat::R16G16B16A16_FLOAT: return 8;
        case TextureFormat::R32G32B32_FLOAT: return 12;
        case TextureFormat::R32G32B32A32_FLOAT: return 16;
        case TextureFormat::Unknown: return 0;
    }
    return 0;
}

bool IsDepthFormat(TextureFormat format)
{
    return format == TextureFormat::D32_FLOAT || format == TextureFormat::D24_UNORM_S8_UINT;
}

const char* ToString(DeviceStatus status)
{
    switch (status)
    {
        case DeviceStatus::Ok: return "Ok";
        case DeviceStatus::SwapChainOutOfDate: return "SwapChainOutOfDate";
        case DeviceStatus::DeviceLost: return "DeviceLost";
        case DeviceStatus::Suspended: return "Suspended";
    }
    return "Unknown";
}

void LogDeviceCaps(const DeviceCaps& caps)
{
    std::printf("[RHI] adapter        : %s\n", caps.adapter_name);
    std::printf("[RHI] vendor/device  : 0x%04X / 0x%04X\n", caps.vendor_id, caps.device_id);
    std::printf("[RHI] video memory   : %.2f GiB dedicated, %.2f GiB shared\n",
                double(caps.dedicated_video_memory) / (1024.0 * 1024.0 * 1024.0),
                double(caps.dedicated_system_memory) / (1024.0 * 1024.0 * 1024.0));
    std::printf("[RHI] binding tier   : %u  (bindless=%s)\n",
                caps.max_binding_tier,
                caps.bindless ? "yes" : "no");
    std::printf("[RHI] descriptors    : %u CBV/SRV/UAV, %u samplers\n",
                caps.max_cbv_srv_uav_descriptors,
                caps.max_sampled_descriptors);
    std::printf("[RHI] frames in flight: %u, debug layer=%s, GPU validation=%s\n",
                caps.frames_in_flight,
                caps.debug_layer_enabled ? "on" : "off",
                caps.gpu_validation_enabled ? "on" : "off");
}

// ─────────────────────────────────────────────────────────────────────
// 固定功能状态预设
// ─────────────────────────────────────────────────────────────────────

BlendState BlendState::Opaque()
{
    return BlendState{};
}
BlendState BlendState::Additive()
{
    BlendState s;
    s.enable = true;
    s.src_color = BlendFactor::One;
    s.dst_color = BlendFactor::One;
    s.color_op = BlendOp::Add;
    return s;
}
BlendState BlendState::AlphaBlend()
{
    BlendState s;
    s.enable = true;
    s.src_color = BlendFactor::SrcAlpha;
    s.dst_color = BlendFactor::InvSrcAlpha;
    s.color_op = BlendOp::Add;
    s.src_alpha = BlendFactor::One;
    s.dst_alpha = BlendFactor::InvSrcAlpha;
    s.alpha_op = BlendOp::Add;
    return s;
}

DepthStencilState DepthStencilState::Disabled()
{
    DepthStencilState s;
    s.depth_test_enable = false;
    s.depth_write_enable = false;
    s.depth_compare = CompareOp::Always;
    return s;
}
DepthStencilState DepthStencilState::ReadOnly()
{
    DepthStencilState s;
    s.depth_test_enable = true;
    s.depth_write_enable = false;
    return s;
}
DepthStencilState DepthStencilState::Default()
{
    return DepthStencilState{};
}

RasterState RasterStateDefault()
{
    return RasterState{};
}
RasterState RasterStateNoCull()
{
    RasterState s;
    s.cull_mode = CullMode::None;
    return s;
}
RasterState RasterStateWireframe()
{
    RasterState s;
    s.fill_mode = FillMode::Wireframe;
    return s;
}

bool RenderPipelineDesc::IsValid() const
{
    return layout.IsValid() && vs.IsValid() && ps.IsValid() && color_count > 0 &&
           color_count <= 8 && [this]
    {
        for (uint32_t i = 0; i < color_count; ++i)
        {
            if (color_formats[i] == TextureFormat::Unknown)
                return false;
        }
        return true;
    }();
}

}  // namespace Daedalus::RHI
