//
// D3D12 后端：枚举翻译表的实现
//
// 【为什么单独一个 .cpp】
// 见 d3d12_translate.hpp 的说明：翻译表是后端共用的，不属于任何单个
// 实现文件。原来它在 d3d12_command_list.cpp 里，代价是每个用到它的
// 文件都要包含命令列表的定义（连完全不用的 d3d12_swapchain.cpp 也包含）。
//
#include "runtime/function/render/rhi/d3d12/d3d12_translate.hpp"

#include <Windows.h>  // MultiByteToWideChar

// 【为什么这个 .cpp 也要写一遍 dxguid】
// WKPDID_D3DDebugObjectName(W) 是 DEFINE_GUID 出来的**外部符号**，
// 由 dxguid.lib 提供。d3d12_device.cpp 里已经有一句同样的 pragma，
// 而那个 pragma 是针对**那个目标文件**生效的 —— 链接器只在
// 那个 .o 被拉进来时才会记住它。这里显式再写一次，
// 是为了让本文件不依赖"另一个 .cpp 恰好被链进来了"这个巧合。
#pragma comment(lib, "dxguid.lib")

namespace Daedalus::RHI
{

// ─────────────────────────────────────────────────────────────────────
// ResourceState -> D3D12_RESOURCE_STATES
//
// 这是整个后端里最需要「想清楚」的一张表，而不是照抄。
// 它同时也是 Vulkan 后端要做同一件事的地方 —— 到那时你会看到
// 这张表在 D3D12 上是 1:1，在 Vulkan 上要展开成 stage + access mask 两组。
// 那个不对称就是设计文档决策 5 说的「抽象边界证伪点」的具体形态。
//
// 【两处值得留意的映射】
//
//   Undefined/Common -> COMMON
//     "未定义"与"通用"在 D3D12 上是同一个状态。抽象层把两者分开是为了
//     Vulkan（那边的 UNDEFINED 有特殊语义：内容丢弃）。这里合并是
//     正确的翻译，不是偷懒。
//
//   ShaderResource -> PIXEL | NON_PIXEL
//     抽象层只有一个"可被着色器读"的概念，而 D3D12 分像素/非像素两类。
//     必须**两个都写**：只写 PIXEL 的话，顶点着色器里采样会读到未定义内容，
//     而且不报错（调试层也只在特定条件下提示）。Vulkan 那边对应的是
//     VK_ACCESS_SHADER_READ_BIT，一个位就够 —— 不对称再次出现。
// ─────────────────────────────────────────────────────────────────────
D3D12_RESOURCE_STATES ToD3D12ResourceState(ResourceState state)
{
    switch (state)
    {
        case ResourceState::Undefined: return D3D12_RESOURCE_STATE_COMMON;
        case ResourceState::Common: return D3D12_RESOURCE_STATE_COMMON;
        case ResourceState::VertexBuffer: return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        case ResourceState::IndexBuffer: return D3D12_RESOURCE_STATE_INDEX_BUFFER;
        case ResourceState::ConstantBuffer: return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        case ResourceState::ShaderResource:
            return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        case ResourceState::UnorderedAccess: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        case ResourceState::RenderTarget: return D3D12_RESOURCE_STATE_RENDER_TARGET;
        case ResourceState::DepthWrite: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        case ResourceState::DepthRead: return D3D12_RESOURCE_STATE_DEPTH_READ;
        case ResourceState::CopySrc: return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case ResourceState::CopyDst: return D3D12_RESOURCE_STATE_COPY_DEST;
        case ResourceState::Present: return D3D12_RESOURCE_STATE_PRESENT;
    }
    // 【为什么留一个兜底而不是 default: 标签】
    // 不用 `default:` 是为了让"新增了 ResourceState 却没在这里映射"
    // 触发编译器警告（switch 未穷尽）。但函数必须有返回值，
    // 所以循环外这一句是语法必需 —— 它同时也是一个断言：
    // 走到这里就说明上表的 switch 没被穷尽。
    return D3D12_RESOURCE_STATE_COMMON;
}

// ─────────────────────────────────────────────────────────────────────
// 调试名字的翻译
// ─────────────────────────────────────────────────────────────────────
std::wstring WidenDebugName(const char* utf8)
{
    if (utf8 == nullptr || utf8[0] == '\0')
    {
        return std::wstring();
    }

    // 【MultiByteToWideChar 要调两次，这是它的固定形状】
    // 第一次传 (0, nullptr) 只问"需要多少个 wchar_t"，第二次才真正写。
    // 常见的错法是只调第二次并猜一个缓冲区大小（比如固定 256），
    // 后果是长名字被**静默截断** —— 名字截断了不会报错，
    // 只会在抓帧里显示成半截，而看图的人会以为是调试工具的问题。
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (needed <= 0)
    {
        return std::wstring();
    }

    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    // 【为什么要 needed 而不是 out.size()】
    // 上面按 needed - 1 预留是为了不让结尾的 '\0' 进 string，
    // 但 MultiByteToWideChar 这一趟要连 '\0' 一起写，所以缓冲区
    // 必须至少能放 needed 个字符。C++11 起 wstring 保证 data() 后面
    // 有一个可写的 '\0' 位置，所以 &out[0] 配 needed 是安全的。
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &out[0], needed);
    return out;
}

std::string NarrowDebugName(const std::wstring& wide)
{
    if (wide.empty())
    {
        return std::string();
    }

    // 与 WidenDebugName 同一个"调两次"的形状：先问长度，再转换。
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
    {
        return std::string();
    }

    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, &out[0], needed, nullptr, nullptr);
    return out;
}

std::wstring ReadDebugName(ID3D12Object* object)
{
    if (object == nullptr)
    {
        return std::wstring();
    }

    // 【先读宽字符槽，再读窄字符槽】
    //
    // SetName 写的是宽的那个（WKPDID_D3DDebugObjectNameW）。
    // 但调试层在某些路径下也会往窄的（WKPDID_D3DDebugObjectName）
    // 里写一份 UTF-8，所以两个都试，读不到宽的就退回读窄的。
    //
    // 这样写的直接好处是：**这个函数在任何情况下都读得到东西或者
    // 明确返回空**，而不是"取决于哪个槽位有值"。
    UINT size = 0;
    if (SUCCEEDED(object->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, nullptr)) && size > 0)
    {
        std::wstring name(static_cast<size_t>(size) / sizeof(wchar_t), L'\0');
        if (SUCCEEDED(object->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, &name[0])))
        {
            // GetPrivateData 把结尾的 '\0' 也算进 size，去掉它
            while (!name.empty() && name.back() == L'\0')
            {
                name.pop_back();
            }
            if (!name.empty())
            {
                return name;
            }
        }
    }

    size = 0;
    if (SUCCEEDED(object->GetPrivateData(WKPDID_D3DDebugObjectName, &size, nullptr)) && size > 0)
    {
        std::string narrow(static_cast<size_t>(size), '\0');
        if (SUCCEEDED(object->GetPrivateData(WKPDID_D3DDebugObjectName, &size, &narrow[0])))
        {
            while (!narrow.empty() && narrow.back() == '\0')
            {
                narrow.pop_back();
            }
            return WidenDebugName(narrow.c_str());
        }
    }

    return std::wstring();
}

}  // namespace Daedalus::RHI
