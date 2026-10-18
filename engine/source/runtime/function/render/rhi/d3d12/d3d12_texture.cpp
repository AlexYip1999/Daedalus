//
// D3D12 后端：纹理创建（M4）
//
// 【本文件目前的实际用途：深度缓冲】
// 它是让 3D 场景"正确"的第一块 —— 没有深度测试，遮挡完全由绘制顺序决定，
// 任何几何相交都会画错。而**绘制顺序无关性正是深度缓冲的定义**，
// 所以它也给出了一个能真正验证深度的实验（见 cube_probe 的
// 反向绕序对照）。
//
// 【本文件刻意不做的事】
//   - 纹理上传（initial_data）：需要 staging 路径，与缓冲的 DEFAULT 堆
//     上传是同一个待补项
//   - SRV 与采样器：M6 的材质系统
//   - mipmap 链：M6
// 一次只引入一个变量。
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/function/render/rhi/d3d12/d3d12_device.hpp"
// 只需要状态翻译表 —— 原来包含的是命令列表的私有头，见 d3d12_translate.hpp。
#include "runtime/function/render/rhi/d3d12/d3d12_translate.hpp"

#include <d3d12sdklayers.h>
#include <windows.h>

#include <cstdio>

namespace Daedalus::RHI
{

namespace
{
DXGI_FORMAT ToDXGIFormatForTexture(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::R8_UNORM: return DXGI_FORMAT_R8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case TextureFormat::B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case TextureFormat::B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case TextureFormat::R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        case TextureFormat::R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
        case TextureFormat::R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case TextureFormat::R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case TextureFormat::R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
        case TextureFormat::R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case TextureFormat::D32_FLOAT: return DXGI_FORMAT_D32_FLOAT;
        case TextureFormat::D24_UNORM_S8_UINT: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        // 【注意 R32G32B32_FLOAT 不在这里】
        // 它不是合法的纹理格式（虽然对顶点属性合法）。列进来会让
        // CreateCommittedResource 失败而原因不明显。
        default: return DXGI_FORMAT_UNKNOWN;
    }
}
}  // namespace

TextureHandle D3D12Device::AddTexture(D3D12TextureEntry&& entry)
{
    // 【句柄 index 必须是池的下标，不是别的计数器】
    //
    // 踩过的坑有两层，都值得记下来：
    //
    // 第一次：纹理池与后背缓冲各用各的计数器（都从 1 开始），
    //   结果两者的 Handle 完全碰撞 —— FindBackBufferIndex 会把深度缓冲
    //   误判成后背缓冲。
    //
    // 第二次：改成"共用全局计数器"之后，把**计数器的值**当成了池的下标。
    //   后背缓冲先占了 1/2/3，于是第一个纹理拿到 index=4，
    //   而 m_textures 只有 1 个元素 —— 越界检查直接判定句柄无效，
    //   深度缓冲永远绑不上。表现是整个场景什么都不画，且**一个错误都不报**。
    //
    // 【正确的形态】index = 池的下标；不同池之间的区分靠 Handle<Tag>
    // 在编译期完成，运行期的解析只认"在哪个池里、下标是多少"。
    // 全局计数器留作将来做 generation 递增之用。
    // 池负责分配槽位与世代
    return m_textures.Allocate(std::move(entry));
}

D3D12TextureEntry* D3D12Device::GetTextureEntry(TextureHandle handle)
{
    if (m_textures.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_textures.Get(handle);
}

TextureHandle D3D12Device::CreateTexture(const TextureDesc& desc)
{
    if (desc.width == 0 || desc.height == 0)
    {
        std::fprintf(
            stderr, "[RHI][D3D12] CreateTexture: zero extent (%ux%u)\n", desc.width, desc.height);
        return {};
    }

    const DXGI_FORMAT format = ToDXGIFormatForTexture(desc.format);
    if (format == DXGI_FORMAT_UNKNOWN)
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateTexture: format %s is not a valid texture format\n",
                     ToString(desc.format));
        return {};
    }

    const bool is_depth = IsDepthFormat(desc.format);

    D3D12_RESOURCE_DESC resource_desc{};
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    resource_desc.Alignment = 0;
    resource_desc.Width = desc.width;
    resource_desc.Height = desc.height;
    resource_desc.DepthOrArraySize = static_cast<UINT16>(desc.array_size);
    resource_desc.MipLevels = static_cast<UINT16>(desc.mip_levels);
    resource_desc.Format = format;
    resource_desc.SampleDesc = {1, 0};
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;  // 驱动自己决定平铺方式
    // 【ALLOW_RENDER_TARGET / ALLOW_DEPTH_STENCIL 必须按用途设置】
    // 不设的话 CreateRenderTargetView / CreateDepthStencilView 会失败，
    // 而且报错只说"资源不是用对应的 flag 创建的"，不会提醒你漏了哪个 flag。
    resource_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (desc.is_render_target)
    {
        resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (is_depth)
    {
        resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }
    if (desc.allow_uav)
    {
        resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }

    // 深度缓冲必须走 DEFAULT 堆 —— 它要被 GPU 读写，放 UPLOAD 堆会慢得离谱。
    // 目前只有这一种用途，所以堆类型固定。
    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap_props.CreationNodeMask = 1;
    heap_props.VisibleNodeMask = 1;

    D3D12TextureEntry entry;
    entry.info.width = desc.width;
    entry.info.height = desc.height;
    entry.info.depth = desc.depth;
    entry.info.mip_levels = desc.mip_levels;
    entry.info.array_size = desc.array_size;
    entry.info.format = desc.format;
    entry.info.is_valid = true;
    entry.state = desc.initial_state;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed texture>";

    // ── 深度模板的清除值 ─────────────────────────────────────────
    //
    // 【必须显式传，不能传 nullptr】
    // 对深度资源，CreateCommittedResource 的 pOptimizedClearValue
    // **不能为 nullptr** —— 传了会返回 E_INVALIDARG。
    // 而错误信息只会说"参数无效"，不会指出是缺了 clear value。
    // 这是 D3D12 上一个有名的坑：颜色资源可以传 nullptr，深度不行。
    D3D12_CLEAR_VALUE clear_value{};
    D3D12_CLEAR_VALUE* clear_ptr = nullptr;
    if (is_depth)
    {
        clear_value.Format = format;
        // 深度清成 1.0（远平面），模板清成 0。
        // 【深度比较函数必须与这个初值配套】用 LESS_EQUAL 时 1.0 表示
        // "空"，任何真实几何都通过测试；用 GREATER 就得清成 0。
        clear_value.DepthStencil.Depth = 1.0f;
        clear_value.DepthStencil.Stencil = 0;
        clear_ptr = &clear_value;
    }
    else if (desc.is_render_target)
    {
        clear_value.Format = format;
        clear_value.Color[0] = 0.0f;
        clear_value.Color[1] = 0.0f;
        clear_value.Color[2] = 0.0f;
        clear_value.Color[3] = 1.0f;
        clear_ptr = &clear_value;
    }

    // 创建状态：带 initial_data 时先建在 COPY_DEST，上传完再转到
    // initial_state —— 与缓冲走同一套约定（见 d3d12_buffer.cpp 的说明）。
    // 纹理上传**必须**经 staging（显存 CPU 寻址不到），所以这一条
    // 没有"UPLOAD 堆直接 Map"那种捷径。
    const D3D12_RESOURCE_STATES creation_state = (desc.initial_data != nullptr)
                                                   ? D3D12_RESOURCE_STATE_COPY_DEST
                                                   : ToD3D12ResourceState(desc.initial_state);

    const HRESULT hr = m_device->CreateCommittedResource(&heap_props,
                                                         D3D12_HEAP_FLAG_NONE,
                                                         &resource_desc,
                                                         creation_state,
                                                         clear_ptr,
                                                         IID_PPV_ARGS(&entry.resource));
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] CreateCommittedResource(texture) failed (hr=0x%08lX) "
                     "for %ux%u %s\n",
                     static_cast<unsigned long>(hr),
                     desc.width,
                     desc.height,
                     ToString(desc.format));
        DumpDebugMessages("CreateTexture");
        return {};
    }

    if (m_caps.debug_layer_enabled)
    {
        // 与 d3d12_buffer.cpp 同一处改动、同一个理由：见 WidenDebugName。
        entry.resource->SetName(WidenDebugName(entry.name.c_str()).c_str());
    }

    // ── RTV / DSV ────────────────────────────────────────────────
    if (desc.is_render_target)
    {
        DescriptorRange range = m_descriptor_allocator.AllocateRtv(desc.mip_levels);
        if (!range.IsValid())
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateTexture: RTV allocation failed\n");
            return {};
        }

        entry.rtvs.resize(desc.mip_levels);
        const uint32_t increment =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_CPU_DESCRIPTOR_HANDLE handle = range.cpu;
        for (uint16_t mip = 0; mip < desc.mip_levels; ++mip)
        {
            entry.rtvs[mip] = handle;

            D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
            rtv_desc.Format = format;
            // 【维度必须与资源匹配】2D 纹理要用 TEXTURE2D，写成 TEXTURE2DARRAY
            // 在 array_size==1 时也可能失败。教学阶段只做 2D。
            rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            rtv_desc.Texture2D.MipSlice = mip;
            rtv_desc.Texture2D.PlaneSlice = 0;

            m_device->CreateRenderTargetView(entry.resource.Get(), &rtv_desc, handle);
            handle.ptr += increment;
        }
    }

    if (desc.is_depth_stencil || is_depth)
    {
        DescriptorRange range = m_descriptor_allocator.AllocateDsv(1);
        if (!range.IsValid())
        {
            std::fprintf(stderr, "[RHI][D3D12] CreateTexture: DSV allocation failed\n");
            return {};
        }

        entry.dsv = range.cpu;
        entry.has_dsv = true;

        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc{};
        dsv_desc.Format = format;
        dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsv_desc.Flags = D3D12_DSV_FLAG_NONE;
        dsv_desc.Texture2D.MipSlice = 0;

        m_device->CreateDepthStencilView(entry.resource.Get(), &dsv_desc, entry.dsv);
    }

    if (desc.initial_data != nullptr)
    {
        // 【纹理上传与缓冲上传是同一件事，但布局约束更强】
        // 纹理上传要求 staging 里的行距对齐到 256
        // （D3D12_TEXTURE_DATA_PITCH_ALIGNMENT），而传进来的 initial_data
        // 是**紧凑布局**，所以不能整块 memcpy —— 必须按行距逐行拷。
        // 这段布局计算在 UploadTextureInitialData 里做。
        if (!UploadTextureInitialData(entry.resource.Get(),
                                      resource_desc,
                                      desc.format,
                                      desc.initial_data,
                                      ToD3D12ResourceState(desc.initial_state),
                                      entry.name.c_str()))
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] CreateTexture: staging upload failed for '%s'; "
                         "its contents are undefined\n",
                         entry.name.c_str());
            // 不返回空句柄：纹理对象本身是有效的，只是内容没上去。
            // 返回空会让调用方以为"创建失败"，而实际上是"上传失败" ——
            // 这两件事的排查方向完全不同。上面的 fprintf 已经把区别说清楚了。
        }
    }

    std::printf("[RHI][D3D12] texture created: %ux%u %s%s%s\n",
                desc.width,
                desc.height,
                ToString(desc.format),
                desc.is_render_target ? " [RTV]" : "",
                (desc.is_depth_stencil || is_depth) ? " [DSV]" : "");

    return AddTexture(std::move(entry));
}

}  // namespace Daedalus::RHI
