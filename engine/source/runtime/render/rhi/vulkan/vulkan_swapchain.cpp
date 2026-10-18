//
// Vulkan 后端：交换链与帧生命周期
//
// 【这个文件是 M5 证伪点的真正落点】
//
// 前 18 轮里，"抽象层是中立的"与"抽象层是照 D3D12 量身的"这两种情况
// 看起来完全一样 —— 因为只有一个后端。设备创建那一步已经暴露出
// 几个能力查询的问题（见 backend_probe 的断言），但**真正的问题是
// 上层渲染代码能不能不改一行地跑在两个后端上**。
//
// 交换链 + 帧生命周期是回答那个问题的第一段：它涵盖了
//   * 窗口系统集成（surface）
//   * 呈现路径（acquire / present）
//   * 同步原语（fence / semaphore）
//   * 每帧命令缓冲的复用（N-buffering）
//
// 这几件事在 D3D12 与 Vulkan 上形状差别最大，所以也就最能暴露
// 抽象层里那些"碰巧成立"的东西。
//
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【必须有这一行，虽然看起来"用不到"】
// 本文件里的 m_command_lists 是 vector<unique_ptr<VulkanCommandList>>，
// 而构造/析构 unique_ptr 需要**完整类型** —— 否则 MSVC 报
// "can't delete an incomplete type"，且错误指向 <memory> 内部，
// 完全看不出是缺 include。
#include "runtime/render/rhi/vulkan/vulkan_command_list.hpp"
#include "runtime/render/rhi/vulkan/vulkan_translate.hpp"
#include "runtime/core/thread/thread_affinity.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
// VK_KHR_win32_surface 需要 HWND / HINSTANCE。**必须在 vulkan.h 之前**
// 定义 VK_USE_PLATFORM_WIN32_KHR，否则 vkCreateWin32SurfaceKHR
// 根本不会被声明 —— 报错是"未声明的标识符"，看不出是宏没定义。
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif

namespace Daedalus::RHI
{

namespace
{

// 【ToVkFormat 与 ToVkState 不再定义在这里】
//
// 第一版它们在本匿名 namespace 里，于是 vulkan_command_list.cpp 也需要
// 时只能自己再声明一次 —— 而两份声明会各自演化，最后得到
// "交换链按一种方式转 layout、命令列表按另一种方式转"，
// 表现为随机的布局不匹配。它们的定义已移到本文件下方（非匿名），
// 声明在 vulkan_translate.hpp。
//
// 这与 d3d12_translate.hpp 的由来完全一样：
// **翻译表是后端共用的东西，不属于任何单个实现文件。**

}  // namespace

// 抽象层的 ResourceState -> Vulkan 的 (layout, stage, access) 五元组。
//
// 【这张表就是设计文档里说的"抽象边界证伪点"的具体形态】
//
// D3D12 上 ResourceState 是 1:1 映射到 D3D12_RESOURCE_STATES（一个枚举值）。
// Vulkan 上同一个值必须**展开成五个**：
//   * layout          内存排布 —— **Vulkan 独有的概念，D3D12 没有对应物**
//   * src/dst stage   在管线的哪个阶段等待（VkPipelineStageFlags）
//   * src/dst access  访问哪一类内存（VkAccessFlags）
//
// 这个不对称是真实存在的，而抽象层依然成立 —— 因为上层表达的意图
// （"这个资源接下来要做什么"）在两个 API 上都有确定答案。
StateMapping ToVkState(ResourceState state)
{
    // 常用组合，避免下面每个 case 重复写一长串
    constexpr VkPipelineStageFlags kColorOut = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr VkAccessFlags kColorWrite = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    constexpr VkPipelineStageFlags kShader =
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    constexpr VkAccessFlags kShaderRead = VK_ACCESS_SHADER_READ_BIT;
    constexpr VkPipelineStageFlags kTransfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    constexpr VkAccessFlags kTransferRW =
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

    switch (state)
    {
        case ResourceState::Undefined:
            return {VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    static_cast<VkAccessFlags>(0),
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};

        case ResourceState::Common:
            return {VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};

        // 【缓冲区状态对图像没有意义】抽象层的 VertexBuffer / IndexBuffer /
        // ConstantBuffer 是缓冲的用途，而 VkImageLayout 只描述图像。
        // 这里映射成 GENERAL 并配 ALL_COMMANDS —— 对缓冲我们根本不走
        // image barrier（缓冲用 buffer barrier），所以这些分支实际
        // 只会被"误用在图像上"的情况命中，而那时保守的映射更安全。
        case ResourceState::VertexBuffer:
        case ResourceState::IndexBuffer:
        case ResourceState::ConstantBuffer:
            return {VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT};

        case ResourceState::ShaderResource:
            return {VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    kColorOut | kTransfer | kShader,
                    kColorWrite | kTransferRW | kShaderRead,
                    kShader,
                    kShaderRead};

        case ResourceState::UnorderedAccess:
            return {VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};

        case ResourceState::RenderTarget:
            return {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    kColorOut,
                    kColorWrite};

        case ResourceState::DepthWrite:
        case ResourceState::DepthRead:
            // 【这个显式 cast 不是多余的】三元运算符两个分支的类型不同时，
            // 结果类型会按算术转换规则提升 —— 而 | 出来的 VkFlags 在
            // MSVC 上是 unsigned，混进 int 后放进聚合初始化就触发
            // "requires a narrowing conversion"。写清类型最省事，
            // 也最不容易在换编译器时出问题。
            return {(state == ResourceState::DepthWrite) ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL
                                                         : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    static_cast<VkAccessFlags>(VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT),
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    (state == ResourceState::DepthWrite)
                        ? static_cast<VkAccessFlags>(VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                        : static_cast<VkAccessFlags>(VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT)};

        case ResourceState::CopySrc:
            return {VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_WRITE_BIT,
                    kTransfer,
                    VK_ACCESS_TRANSFER_READ_BIT};

        case ResourceState::CopyDst:
            return {VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT,
                    kTransfer,
                    VK_ACCESS_TRANSFER_WRITE_BIT};

        // 【Present 是最特别的一个】它不是"资源状态"，而是
        // "这张图像接下来交给呈现引擎"。对应 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR，
        // 而这个 layout **只能由交换链拥有的图像使用** ——
        // 普通纹理用它会被校验层直接报错。
        case ResourceState::Present:
            return {VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                    VK_ACCESS_MEMORY_READ_BIT};
    }
    return {VK_IMAGE_LAYOUT_UNDEFINED,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            static_cast<VkAccessFlags>(0),
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
}

// 抽象层的 TextureFormat -> VkFormat。
//
// 【与 D3D12 那张表的差别】Vulkan 的命名更规整
// （VK_FORMAT_B8G8R8A8_UNORM 与 DXGI_FORMAT_B8G8R8A8_UNORM 一一对应），
// 所以表格本身更像"抄一遍"。真正需要想清楚的是
// **sRGB 与 UNORM 的取舍** —— 那属于材质系统
// （见 d3d12_pipeline.cpp 里 SRV 格式那段说明），不在这里。
VkFormat ToVkFormat(TextureFormat format)
{
    switch (format)
    {
        case TextureFormat::Unknown: return VK_FORMAT_UNDEFINED;
        case TextureFormat::R8_UNORM: return VK_FORMAT_R8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case TextureFormat::R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
        case TextureFormat::B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
        case TextureFormat::B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
        case TextureFormat::R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
        case TextureFormat::R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
        case TextureFormat::R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case TextureFormat::R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case TextureFormat::R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case TextureFormat::R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
        case TextureFormat::R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case TextureFormat::D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
    }
    return VK_FORMAT_UNDEFINED;
}

// VkImageLayout -> ResourceState。见头文件的说明：
// 这个函数存在的理由是"这个映射原本有两份手写副本"。
ResourceState ToResourceState(VkImageLayout layout)
{
    switch (layout)
    {
        case VK_IMAGE_LAYOUT_UNDEFINED: return ResourceState::Undefined;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return ResourceState::Present;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return ResourceState::RenderTarget;
        case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL: return ResourceState::DepthWrite;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL: return ResourceState::DepthRead;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return ResourceState::ShaderResource;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return ResourceState::CopySrc;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return ResourceState::CopyDst;
        // 【有损的那一支】VertexBuffer / IndexBuffer / ConstantBuffer 三个
        // 正向都映射到 GENERAL（见 ToVkState 的说明），反向只能回到其中之一。
        // 对图像而言这个分支不该被命中；真被命中了说明有人把缓冲状态
        // 用在图像上，那时返回 UnorderedAccess 是"最接近 GENERAL 语义"
        // 的选择，而且它同样映射回 GENERAL —— 反向再正向是自洽的。
        case VK_IMAGE_LAYOUT_GENERAL: return ResourceState::UnorderedAccess;
        // 尚未见过的布局：返回 Undefined 会让调用者的 before 必然不匹配，
        // 于是问题在第一次转换时就暴露出来，而不是被悄悄放行。
        default: return ResourceState::Undefined;
    }
}

namespace
{

const char* VkResultName(VkResult r)
{
    switch (r)
    {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        default: return "VK_ERROR_<other>";
    }
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 设备空闲
//
// 【为什么这个必须真实现，不能报 NotImplemented】
// 它与"渲染功能"无关，而是**所有销毁路径的前提**：
// 释放任何可能被 GPU 引用的对象之前都必须先等 GPU 停下。
// 原来的存根会让 Destroy* 系列在 GPU 还在跑的时候直接释放 ——
// 那是未定义行为，而表现往往是随机的崩溃或花屏。
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::WaitIdle()
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "WaitIdle"))
    {
        return;
    }
    if (m_device == VK_NULL_HANDLE)
    {
        return;
    }
    const VkResult r = vkDeviceWaitIdle(m_device);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkDeviceWaitIdle: %s\n", VkResultName(r));
    }
}

// ─────────────────────────────────────────────────────────────────────
// 交换链创建
//
// 【与 D3D12 侧最大的结构差异：多了 Surface 与"呈现能力查询"】
//
// D3D12：CreateSwapChainForHwnd(hwnd, desc) —— 格式、尺寸、缓冲数
//        由你决定，驱动配合。
// Vulkan：必须先建 VkSurfaceKHR，然后**问设备支持什么**
//        （vkGetPhysicalDeviceSurfaceCapabilitiesKHR /
//          vkGetPhysicalDeviceSurfaceFormatsKHR /
//          vkGetPhysicalDeviceSurfacePresentModesKHR），
//        再从支持的范围里挑。
//
// 这个差异是"抽象层站在 D3D12 一侧"这个取舍的直接后果：
// SwapChainDesc 里你直接给格式与尺寸，而 Vulkan 后端必须
// **把它们当成请求而不是命令**，在不被支持时协商并**明确报出来** ——
// 静默改成别的格式会让上层的像素格式假设失效，而那种错误
// 表现为"颜色不对"，很难追到这里。
// ─────────────────────────────────────────────────────────────────────
SwapChainHandle VulkanDevice::CreateSwapChain(const SwapChainDesc& desc)
{
    // 【D09：RenderOwner 档】两种模式下它都跑在归属线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, m_render_owner, "CreateSwapChain"))
    {
        return {};
    }
    if (desc.native_window == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] CreateSwapChain: native_window is null\n");
        return {};
    }
    if (desc.width == 0 || desc.height == 0)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] CreateSwapChain: zero extent (%ux%u)\n",
                     desc.width,
                     desc.height);
        return {};
    }

    auto chain = std::make_unique<VulkanSwapChain>();

    // ── ① Surface ────────────────────────────────────────────────
    //
    // 【抽象层的 native_window 是 void*，后端各自解释】
    // Windows 上它是 HWND。vkCreateWin32SurfaceKHR 还需要 HINSTANCE ——
    // 对 GLFW 这样的库创建的窗口，GetModuleHandle(nullptr)
    // 给出的当前进程实例就是对的。
    {
#if defined(_WIN32)
        VkWin32SurfaceCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        info.hwnd = static_cast<HWND>(desc.native_window);
        info.hinstance = GetModuleHandle(nullptr);

        const VkResult r = vkCreateWin32SurfaceKHR(m_instance, &info, nullptr, &chain->surface);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkCreateWin32SurfaceKHR: %s\n", VkResultName(r));
            return {};
        }
#else
        std::fprintf(stderr, "[RHI][Vulkan] CreateSwapChain: only Win32 surfaces are wired up\n");
        return {};
#endif
    }

    // ── ② 呈现队列族 ─────────────────────────────────────────────
    //
    // **必须逐族查 vkGetPhysicalDeviceWin32PresentationSupportKHR** ——
    // 假设"图形族就能呈现"在某些设备上是错的（尤其多 GPU 笔记本）。
    {
        uint32_t family_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(m_physical_device, &family_count, nullptr);
        for (uint32_t i = 0; i < family_count; ++i)
        {
            VkBool32 supported = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(m_physical_device, i, chain->surface, &supported);
            if (supported == VK_TRUE)
            {
                m_present_family = i;
                m_has_present_family = true;
                break;
            }
        }

        if (!m_has_present_family)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] no queue family supports presentation to this surface\n");
            vkDestroySurfaceKHR(m_instance, chain->surface, nullptr);
            return {};
        }

        // 【呈现族与图形族不同时的真实风险】
        // 那意味着命令要在图形族提交、然后在呈现族提交一次呈现 ——
        // 两个队列之间需要**所有权转移**（VK_SHARING_MODE_CONCURRENT 或
        // 显式的 queue family ownership transfer barrier）。
        // 本阶段明确不支持，而不是假装它可以工作。
        if (m_present_family != m_graphics_family)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] graphics family (%u) != present family (%u). "
                         "Cross-family presentation needs ownership transfer, which is not "
                         "implemented yet. Swap chain creation aborted.\n",
                         m_graphics_family,
                         m_present_family);
            vkDestroySurfaceKHR(m_instance, chain->surface, nullptr);
            return {};
        }
    }

    // ── ③ 查询能力并协商 ─────────────────────────────────────────
    VkSurfaceCapabilitiesKHR caps{};
    {
        const VkResult r =
            vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physical_device, chain->surface, &caps);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkGetPhysicalDeviceSurfaceCapabilitiesKHR: %s\n",
                         VkResultName(r));
            vkDestroySurfaceKHR(m_instance, chain->surface, nullptr);
            return {};
        }
    }

    // 交换链尺寸。
    //
    // 【currentExtent 是 0xFFFFFFFF 时的含义】那表示"尺寸由窗口系统决定，
    // 我们无法给一个固定值"——必须用当前 framebuffer 尺寸，而且
    // 每次 resize 都要重新问。这是 Vulkan 与 D3D12 的一处真实差别：
    // D3D12 的尺寸永远由你给，Vulkan 可能在拒绝你的值。
    VkExtent2D extent{desc.width, desc.height};
    if (caps.currentExtent.width != 0xFFFFFFFFu)
    {
        if (extent.width != caps.currentExtent.width || extent.height != caps.currentExtent.height)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] requested %ux%u but the surface requires %ux%u "
                         "(currentExtent); using the surface's value.\n",
                         extent.width,
                         extent.height,
                         caps.currentExtent.width,
                         caps.currentExtent.height);
            extent = caps.currentExtent;
        }
    }
    extent.width =
        (std::max)(caps.minImageExtent.width, (std::min)(caps.maxImageExtent.width, extent.width));
    extent.height = (std::max)(caps.minImageExtent.height,
                               (std::min)(caps.maxImageExtent.height, extent.height));

    // 格式：优先用请求的那个，否则明确改成支持的第一个并报出来。
    VkFormat format = ToVkFormat(desc.format);
    {
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical_device, chain->surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        if (count > 0)
        {
            vkGetPhysicalDeviceSurfaceFormatsKHR(
                m_physical_device, chain->surface, &count, formats.data());
        }

        bool found = false;
        for (const VkSurfaceFormatKHR& f : formats)
        {
            // VK_FORMAT_UNDEFINED 是"没有偏好"的特例 —— 这时驱动接受任意格式
            if (f.format == format)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            if (formats.empty())
            {
                std::fprintf(stderr, "[RHI][Vulkan] surface reports no formats\n");
                vkDestroySurfaceKHR(m_instance, chain->surface, nullptr);
                return {};
            }
            std::fprintf(stderr,
                         "[RHI][Vulkan] requested format is not supported by this surface; "
                         "falling back to VkFormat %d. **Upper layers that assumed a specific "
                         "pixel layout will read the wrong channels.**\n",
                         static_cast<int>(formats[0].format));
            format = formats[0].format;
        }
    }

    // 呈现模式：vsync 开 -> FIFO（**唯一保证被支持的**），
    // 关 -> 优先 MAILBOX（低延迟三缓冲），退回 IMMEDIATE。
    //
    // 【FIFO 一定可用是规范保证的】所以它不需要查询 ——
    // 而这也意味着"vsync=on"在任何设备上都能成功，
    // 是个安全的选择。
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!desc.vsync)
    {
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(
            m_physical_device, chain->surface, &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        if (count > 0)
        {
            vkGetPhysicalDeviceSurfacePresentModesKHR(
                m_physical_device, chain->surface, &count, modes.data());
        }
        const auto has_mode = [&](VkPresentModeKHR m)
        {
            return std::find(modes.begin(), modes.end(), m) != modes.end();
        };
        if (has_mode(VK_PRESENT_MODE_MAILBOX_KHR))
        {
            present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
        else if (has_mode(VK_PRESENT_MODE_IMMEDIATE_KHR))
        {
            present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vsync=off requested but neither MAILBOX nor IMMEDIATE is "
                         "supported; falling back to FIFO (vsync will be ON).\n");
        }
    }

    // 图像数：请求值夹到 caps 允许的范围内。
    // 【为什么要 +1 的余量】规范建议至少 minImageCount+1，
    // 否则驱动可能被迫在 acquire 时阻塞等待上一帧呈现完成。
    uint32_t image_count = desc.buffer_count;
    image_count = (std::max)(image_count, caps.minImageCount);
    if (caps.maxImageCount > 0)
    {
        image_count = (std::min)(image_count, caps.maxImageCount);
    }

    // ── ④ 创建交换链 ─────────────────────────────────────────────
    {
        VkSwapchainCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        info.surface = chain->surface;
        info.minImageCount = image_count;
        info.imageFormat = format;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        // 【usage 必须包含 COLOR_ATTACHMENT】否则图像不能作为渲染目标 ——
        // 而这正是交换链存在的意义。TRANSFER_SRC 留给截图/回读。
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = caps.currentTransform;
        // 【compositeAlpha 必须不是 OPAQUE 之外的值时窗口才不透明】
        // 用 OPAQUE：我们不做窗口透明。选 INHERIT 在某些平台上
        // 会得到未定义行为（规范说它只对特定平台有意义）。
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = present_mode;
        // clipped：不要渲染被其他窗口遮住的像素。这是个纯粹的优化，
        // 且在所有平台上都安全。
        info.clipped = VK_TRUE;
        info.oldSwapchain = VK_NULL_HANDLE;

        const VkResult r = vkCreateSwapchainKHR(m_device, &info, nullptr, &chain->swap_chain);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkCreateSwapchainKHR: %s\n", VkResultName(r));
            vkDestroySurfaceKHR(m_instance, chain->surface, nullptr);
            return {};
        }
    }

    chain->extent = extent;
    chain->format = format;
    chain->rhi_format = desc.format;  // P1c-1b：`SwapChainInfo` 用公共枚举回报
    chain->present_mode = present_mode;
    chain->vsync = desc.vsync;
    chain->width = extent.width;
    chain->height = extent.height;

    // ── ⑤ 取回图像并建视图 ───────────────────────────────────────
    {
        uint32_t actual_count = 0;
        vkGetSwapchainImagesKHR(m_device, chain->swap_chain, &actual_count, nullptr);
        if (actual_count == 0)
        {
            std::fprintf(stderr, "[RHI][Vulkan] swap chain reports 0 images\n");
            vkDestroySwapchainKHR(m_device, chain->swap_chain, nullptr);
            vkDestroySurfaceKHR(m_instance, chain->surface, nullptr);
            return {};
        }
        std::vector<VkImage> images(actual_count);
        vkGetSwapchainImagesKHR(m_device, chain->swap_chain, &actual_count, images.data());

        chain->image_count = actual_count;
        chain->images.resize(actual_count);

        for (uint32_t i = 0; i < actual_count; ++i)
        {
            SwapChainImage& img = chain->images[i];
            img.image = images[i];
            // 交换链图像交给我们时布局是 UNDEFINED（内容无意义）——
            // 第一次用作渲染目标前必须转成 COLOR_ATTACHMENT_OPTIMAL。
            // 布局记在池条目里（见 TextureMapEntry 的说明），这里先建视图。

            VkImageViewCreateInfo view_info{};
            view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            view_info.image = img.image;
            view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view_info.format = format;
            view_info.components = {VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY};
            view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            view_info.subresourceRange.baseMipLevel = 0;
            view_info.subresourceRange.levelCount = 1;
            view_info.subresourceRange.baseArrayLayer = 0;
            view_info.subresourceRange.layerCount = 1;

            const VkResult r = vkCreateImageView(m_device, &view_info, nullptr, &img.view);
            if (r != VK_SUCCESS)
            {
                std::fprintf(
                    stderr, "[RHI][Vulkan] vkCreateImageView(%u): %s\n", i, VkResultName(r));
                return {};
            }

            // 注册进纹理表 —— 于是 GetTextureInfo 能回答它的尺寸与格式，
            // 而 SetRenderTargets 能按句柄解析到图像。
            // 【后备缓冲归交换链所有】所以 is_back_buffer = true，
            // Destroy 它们时不能销毁 VkImage（见 Destroy 路径）。
            TextureMapEntry entry;
            entry.image = img.image;
            entry.view = img.view;
            entry.layout = VK_IMAGE_LAYOUT_UNDEFINED;
            entry.info.width = extent.width;
            entry.info.height = extent.height;
            entry.info.depth = 1;
            entry.info.mip_levels = 1;
            entry.info.array_size = 1;
            entry.info.format = desc.format;
            entry.info.current_state = ResourceState::Undefined;
            entry.info.is_valid = true;
            entry.is_back_buffer = true;
            // 后备缓冲的 view 是我们创建的，销毁时要销毁；
            // VkImage 是交换链的，不能销毁。两个事实分开记。
            entry.has_view = true;
            entry.swap_chain_index = static_cast<uint32_t>(m_swap_chains.size());
            entry.image_index = i;
            img.handle = m_textures.Allocate(std::move(entry));
        }
    }

    // ── ⑥ 每张图像一个"渲染完成"信号量 ───────────────────────────
    //
    // 【为什么每张图像一个，而不是每帧一个】
    // 呈现引擎可能在"上一帧的呈现还没完成"时就接受了下一帧的信号量。
    // 复用同一个信号量会让校验层报 "semaphore is still in use" ——
    // 而这类错误只在帧率波动时才出现，很难稳定复现。
    // 按图像分配从根上避免它：同一张图像被再次渲染时，
    // 它的呈现必然已经完成。
    for (uint32_t i = 0; i < chain->image_count; ++i)
    {
        VkSemaphoreCreateInfo sem_info{};
        sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VkSemaphore sem = VK_NULL_HANDLE;
        if (vkCreateSemaphore(m_device, &sem_info, nullptr, &sem) != VK_SUCCESS)
        {
            std::fprintf(
                stderr, "[RHI][Vulkan] vkCreateSemaphore(render_finished[%u]) failed\n", i);
            return {};
        }
        chain->render_finished.push_back(sem);
    }

    m_swap_chains.push_back(std::move(chain));
    const uint32_t index = static_cast<uint32_t>(m_swap_chains.size() - 1);

    std::fprintf(stderr,
                 "[RHI][Vulkan] swap chain created: %ux%u, %u images, format=%d, presentMode=%d, "
                 "vsync=%s\n",
                 extent.width,
                 extent.height,
                 image_count,
                 static_cast<int>(format),
                 static_cast<int>(present_mode),
                 desc.vsync ? "on" : "off");

    return SwapChainHandle{index, 1};
}

// ─────────────────────────────────────────────────────────────────────
// 交换链销毁
//
// 【销毁顺序在 Vulkan 上比 D3D12 严格得多，而且顺序错了会崩】
//
// Vulkan 的父子关系是显式的：销毁一个还被引用的对象是未定义行为，
// 而校验层会直接报错。交换链的正确顺序：
//
//   ① 等设备空闲        —— 否则 GPU 可能正在用这些图像
//   ② 释放 RHI 句柄      —— 让上层再也拿不到它们
//   ③ 销毁 image view    —— 我们创建的，交换链不持有
//   ④ 销毁信号量         —— 每图像一个
//   ⑤ 销毁 swapchain     —— 图像由它拥有，随它一起释放
//   ⑥ 销毁 surface       —— 最后，因为 swapchain 引用它
//
// 【③ 与 ⑤ 的区别是最容易搞错的地方】
// VkImage 由 VkSwapchainKHR **拥有**（vkGetSwapchainImagesKHR 只是"借出"），
// 所以我们**不能** vkDestroyImage —— 销毁 swapchain 时它们自动释放。
// 而 VkImageView 是我们创建的，必须自己销毁。
// 搞反了会得到"销毁了不属于你的对象"或泄漏视图。
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::DestroySwapChainInternal(uint32_t index)
{
    if (index >= m_swap_chains.size() || !m_swap_chains[index])
    {
        return;
    }

    VulkanSwapChain& chain = *m_swap_chains[index];

    WaitIdle();

    // ② 释放 RHI 句柄
    for (SwapChainImage& img : chain.images)
    {
        TextureMapEntry released;
        m_textures.Release(img.handle, released);
        img.handle = {};
    }

    // ③ 图像视图（我们创建的）
    for (SwapChainImage& img : chain.images)
    {
        if (img.view != VK_NULL_HANDLE)
        {
            vkDestroyImageView(m_device, img.view, nullptr);
            img.view = VK_NULL_HANDLE;
        }
        // img.image 不销毁 —— 它归 swapchain 所有
        img.image = VK_NULL_HANDLE;
    }

    // ④ 信号量
    for (VkSemaphore sem : chain.render_finished)
    {
        if (sem != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(m_device, sem, nullptr);
        }
    }
    chain.render_finished.clear();

    // ⑤ 交换链（图像随之释放）
    if (chain.swap_chain != VK_NULL_HANDLE)
    {
        vkDestroySwapchainKHR(m_device, chain.swap_chain, nullptr);
        chain.swap_chain = VK_NULL_HANDLE;
    }

    // ⑥ surface
    if (chain.surface != VK_NULL_HANDLE)
    {
        vkDestroySurfaceKHR(m_instance, chain.surface, nullptr);
        chain.surface = VK_NULL_HANDLE;
    }

    m_swap_chains[index].reset();
}

void VulkanDevice::DestroySwapChain(SwapChainHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "DestroySwapChain"))
    {
        return;
    }
    if (!handle.IsValid() || handle.index >= m_swap_chains.size())
    {
        // 【无效句柄不报错】与 D3D12 侧一致：重复销毁是上层的常见写法。
        return;
    }
    DestroySwapChainInternal(handle.index);
}

// ─────────────────────────────────────────────────────────────────────
// 交换链重建（resize）
//
// 【Vulkan 的 resize 是"重建"而不是"改尺寸"】
// D3D12 有 ResizeBuffers（保留交换链对象，换掉后备缓冲）。
// Vulkan 没有对应物 —— 唯一做法是**销毁旧的、建一个新的**，
// 而这意味着：所有后备缓冲的图像视图、信号量、以及高层持有的
// TextureHandle 全部失效。
//
// 【这就是抽象层必须隐藏的一个真实差异】
// 上层看到的是"ResizeSwapChain(handle, w, h)"，它理所当然地
// 认为句柄还有效（D3D12 上确实有效）。而 Vulkan 上严格说
// 旧的后备缓冲句柄必须作废。
//
// 我们的处理：**重建后重新分配句柄**，并在文档里写清
// "resize 之后必须重新调用 GetCurrentBackBuffer"。
// 不这样做的话只有一个选择 —— 让旧的 VkImage 活着，而那不可能
// （它们随交换链一起销毁）。所以这不是设计选择，是 API 事实。
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::ResizeSwapChain(SwapChainHandle handle, uint32_t width, uint32_t height)
{
    // 【D09：RenderOwner 档】两种模式下它都跑在归属线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, m_render_owner, "ResizeSwapChain"))
    {
        return;
    }
    if (!handle.IsValid() || handle.index >= m_swap_chains.size() || !m_swap_chains[handle.index])
    {
        return;
    }
    if (width == 0 || height == 0)
    {
        // 窗口最小化时尺寸会是 0。交换链不允许 0 尺寸，直接跳过。
        return;
    }

    VulkanSwapChain& chain = *m_swap_chains[handle.index];

    // 把旧链的配置记下来 —— 重建时要用同样的 format / present mode /
    // vsync，否则 resize 会悄悄改变颜色空间或延迟特性。
    const VkFormat format = chain.format;
    const VkPresentModeKHR present_mode = chain.present_mode;
    const bool vsync = chain.vsync;
    const void* native_window = nullptr;
    {
        // Surface 也一起重建 —— 它在 Vulkan 上属于交换链的一部分。
        // 但重建 surface 需要 HWND，而 chain 里没存它。
        // 【为什么不重建 surface】规范允许复用同一个 surface 重建交换链，
        // 而且那样更省事、更不容易出错。所以这里保留 surface，
        // 只重建 swapchain 与图像 —— 见下面。
        (void)native_window;
    }

    WaitIdle();

    // 释放旧的图像相关对象，但**保留 surface**。
    for (SwapChainImage& img : chain.images)
    {
        TextureMapEntry released;
        m_textures.Release(img.handle, released);
        img.handle = {};
        if (img.view != VK_NULL_HANDLE)
        {
            vkDestroyImageView(m_device, img.view, nullptr);
            img.view = VK_NULL_HANDLE;
        }
        img.image = VK_NULL_HANDLE;  // 随旧 swapchain 释放
    }
    chain.images.clear();

    for (VkSemaphore sem : chain.render_finished)
    {
        vkDestroySemaphore(m_device, sem, nullptr);
    }
    chain.render_finished.clear();

    const VkSwapchainKHR old_swap_chain = chain.swap_chain;

    // 重新查询能力 —— resize 之后 min/max extent 可能变了
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physical_device, chain.surface, &caps);

    VkExtent2D extent{width, height};
    if (caps.currentExtent.width != 0xFFFFFFFFu)
    {
        extent = caps.currentExtent;
    }
    extent.width =
        (std::max)(caps.minImageExtent.width, (std::min)(caps.maxImageExtent.width, extent.width));
    extent.height = (std::max)(caps.minImageExtent.height,
                               (std::min)(caps.maxImageExtent.height, extent.height));

    uint32_t image_count = chain.image_count;
    image_count = (std::max)(image_count, caps.minImageCount);
    if (caps.maxImageCount > 0)
    {
        image_count = (std::min)(image_count, caps.maxImageCount);
    }

    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = chain.surface;
    info.minImageCount = image_count;
    info.imageFormat = format;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = present_mode;
    info.clipped = VK_TRUE;
    // 【oldSwapchain 的用法】把它交给新交换链，驱动会等旧链的
    // 呈现全部完成后才真正回收它的图像 —— 比"先销毁再创建"更平滑，
    // 而且规范推荐这么做。旧链仍然要显式销毁。
    info.oldSwapchain = old_swap_chain;

    VkSwapchainKHR new_swap_chain = VK_NULL_HANDLE;
    const VkResult r = vkCreateSwapchainKHR(m_device, &info, nullptr, &new_swap_chain);
    if (r != VK_SUCCESS)
    {
        std::fprintf(
            stderr, "[RHI][Vulkan] ResizeSwapChain: vkCreateSwapchainKHR: %s\n", VkResultName(r));
        return;
    }

    if (old_swap_chain != VK_NULL_HANDLE)
    {
        vkDestroySwapchainKHR(m_device, old_swap_chain, nullptr);
    }
    chain.swap_chain = new_swap_chain;
    chain.extent = extent;
    chain.width = extent.width;
    chain.height = extent.height;

    // 重新取回图像、建视图、分配句柄 —— 与创建路径同一套逻辑。
    {
        uint32_t actual_count = 0;
        vkGetSwapchainImagesKHR(m_device, chain.swap_chain, &actual_count, nullptr);
        std::vector<VkImage> images(actual_count);
        vkGetSwapchainImagesKHR(m_device, chain.swap_chain, &actual_count, images.data());

        chain.image_count = actual_count;
        chain.images.resize(actual_count);

        for (uint32_t i = 0; i < actual_count; ++i)
        {
            SwapChainImage& img = chain.images[i];
            img.image = images[i];

            VkImageViewCreateInfo view_info{};
            view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            view_info.image = img.image;
            view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view_info.format = format;
            view_info.components = {VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY};
            view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            view_info.subresourceRange.levelCount = 1;
            view_info.subresourceRange.layerCount = 1;

            if (vkCreateImageView(m_device, &view_info, nullptr, &img.view) != VK_SUCCESS)
            {
                std::fprintf(
                    stderr, "[RHI][Vulkan] ResizeSwapChain: vkCreateImageView(%u) failed\n", i);
                return;
            }

            TextureMapEntry entry;
            entry.image = img.image;
            entry.view = img.view;
            entry.layout = VK_IMAGE_LAYOUT_UNDEFINED;
            entry.info.width = extent.width;
            entry.info.height = extent.height;
            entry.info.depth = 1;
            entry.info.mip_levels = 1;
            entry.info.array_size = 1;
            entry.info.format = TextureFormat::B8G8R8A8_UNORM;  // 见下
            entry.info.current_state = ResourceState::Undefined;
            entry.info.is_valid = true;
            entry.is_back_buffer = true;
            entry.has_view = true;
            entry.swap_chain_index = handle.index;
            entry.image_index = i;
            img.handle = m_textures.Allocate(std::move(entry));
        }

        for (uint32_t i = 0; i < chain.image_count; ++i)
        {
            VkSemaphoreCreateInfo sem_info{};
            sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            VkSemaphore sem = VK_NULL_HANDLE;
            vkCreateSemaphore(m_device, &sem_info, nullptr, &sem);
            chain.render_finished.push_back(sem);
        }
    }

    if (extent.width != width || extent.height != height)
    {
        // 【这条日志很重要，因为"请求 800x450 却得到 640x360"看起来像 bug】
        // Vulkan 的交换链尺寸由 surface 的 currentExtent 决定，而那由
        // **窗口系统**给出 —— 你请求的尺寸只是一个愿望。
        // D3D12 相反：CreateSwapChainForHwnd 接受你给的尺寸。
        //
        // 所以"resize 之后尺寸没变"通常不是后端的问题，而是窗口本身
        // 没变（隐藏窗口、或者窗口管理器还没处理 resize 请求）。
        // 写清楚这一点，免得后来者去查一个不存在的问题。
        std::fprintf(stderr,
                     "[RHI][Vulkan] ResizeSwapChain: requested %ux%u but the surface's "
                     "currentExtent is %ux%u -- using the surface's value. On Vulkan the "
                     "window system owns the swap chain size (D3D12 does not work this way).\n",
                     width,
                     height,
                     extent.width,
                     extent.height);
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] swap chain (re)built: %ux%u, %u images\n",
                 extent.width,
                 extent.height,
                 chain.image_count);
}

// ─────────────────────────────────────────────────────────────────────
// 帧槽的创建 / 销毁
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::CreateFrameSlots()
{
    m_frames_in_flight = (std::max)(1u, m_frames_in_flight);
    m_frame_slots.resize(m_frames_in_flight);

    for (uint32_t i = 0; i < m_frames_in_flight; ++i)
    {
        FrameSlot& slot = m_frame_slots[i];

        VkCommandPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        // 【TRANSIENT 表示"缓冲寿命很短"】这是给驱动的提示，允许它
        // 用更激进的内存策略。对每帧重录的命令缓冲正好适用。
        pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool_info.queueFamilyIndex = m_graphics_family;

        if (vkCreateCommandPool(m_device, &pool_info, nullptr, &slot.command_pool) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkCreateCommandPool(slot %u) failed\n", i);
            return false;
        }

        VkCommandBufferAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        alloc.commandPool = slot.command_pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;

        if (vkAllocateCommandBuffers(m_device, &alloc, &slot.command_buffer) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkAllocateCommandBuffers(slot %u) failed\n", i);
            return false;
        }

        // fence 初始为**已发信号**：这样第一帧的 wait 会立刻返回。
        // 若初始为未发信号，第一帧会永久阻塞 —— 一个很常见的初学陷阱，
        // 而且表现是"程序卡住不报错"，很难归因。
        VkFenceCreateInfo fence_info{};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(m_device, &fence_info, nullptr, &slot.in_flight) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkCreateFence(slot %u) failed\n", i);
            return false;
        }

        VkSemaphoreCreateInfo sem_info{};
        sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkCreateSemaphore(m_device, &sem_info, nullptr, &slot.image_available) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[RHI][Vulkan] vkCreateSemaphore(slot %u) failed\n", i);
            return false;
        }
    }

    std::fprintf(stderr, "[RHI][Vulkan] frame slots created: %u\n", m_frames_in_flight);
    return true;
}

void VulkanDevice::DestroyFrameSlots()
{
    for (FrameSlot& slot : m_frame_slots)
    {
        if (slot.command_pool != VK_NULL_HANDLE)
        {
            // 命令缓冲随池一起释放 —— 不需要逐个 vkFreeCommandBuffers
            vkDestroyCommandPool(m_device, slot.command_pool, nullptr);
            slot.command_pool = VK_NULL_HANDLE;
            slot.command_buffer = VK_NULL_HANDLE;
        }
        if (slot.in_flight != VK_NULL_HANDLE)
        {
            vkDestroyFence(m_device, slot.in_flight, nullptr);
            slot.in_flight = VK_NULL_HANDLE;
        }
        if (slot.image_available != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(m_device, slot.image_available, nullptr);
            slot.image_available = VK_NULL_HANDLE;
        }
    }
    m_frame_slots.clear();
}

// ─────────────────────────────────────────────────────────────────────
// 获取交换链图像
//
// 【这是 Vulkan 与 D3D12 在呈现路径上最大的差异】
//
// D3D12：GetCurrentBackBufferIndex() 是一个**纯查询** —— 它告诉你
//        "现在该画哪一张"，没有副作用，可以随便调。
// Vulkan：vkAcquireNextImageKHR 是**有副作用的操作** —— 它从交换链
//        取走一张图像交给你，并让一个信号量在"呈现引擎不再用它时"发信号。
//        每张图像每次使用都要获取一次，而且**可能失败**。
//
// 抽象层只暴露 GetCurrentBackBuffer(handle) -> TextureHandle，
// 所以后端必须决定"什么时候 acquire"。
//
// 【我们的选择：在 BeginFrame 里 acquire】
// 理由：抽象层的帧生命周期是 BeginFrame -> 录制 -> EndFrame，
// 而 acquire 必须发生在录制之前（录制时要知道目标是谁）。
// 放在 BeginFrame 里让"每帧恰好一次"成为结构性保证，
// 而不是"希望调用方记得调"。
//
// 【失败时怎么办】规范给了两个非致命返回值：
//   VK_SUBOPTIMAL_KHR          仍然可用，但该重建了
//   VK_ERROR_OUT_OF_DATE_KHR   必须重建才能继续
// 抽象层没有"这一帧作废"的概念（D3D12 上不存在这种情况），
// 所以这里的选择是：**报出来，并继续用当前交换链** ——
// 因为窗口尺寸变化后上层迟早会调 ResizeSwapChain（它知道尺寸变了）。
// 这个收敛是刻意的，理由写在下面。
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::AcquireNextImage()
{
    if (m_swap_chains.empty() || !m_swap_chains.back())
    {
        return false;
    }

    VulkanSwapChain& chain = *m_swap_chains.back();
    FrameSlot& slot = m_frame_slots[m_frame_index];

    uint32_t image_index = 0;
    const VkResult r =
        vkAcquireNextImageKHR(m_device,
                              chain.swap_chain,
                              UINT64_MAX,
                              // 【用本 slot 的 image_available 信号量】它在上一次"本 slot 的
                              // 提交"里被消费（wait）过了，所以现在是空闲的。
                              // 复用同一个而不按图像分配是安全的，因为 slot 与提交一一对应。
                              slot.image_available,
                              VK_NULL_HANDLE,
                              &image_index);

    if (r == VK_ERROR_OUT_OF_DATE_KHR)
    {
        // 【P1c/C1：状态要能被上层读到】继续用当前链渲染是旧行为，
        // 但状态必须如实上报，让上层决定是否重建。
        m_status = DeviceStatus::SwapChainOutOfDate;
        static bool s_reported = false;
        if (!s_reported)
        {
            s_reported = true;
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkAcquireNextImageKHR: VK_ERROR_OUT_OF_DATE_KHR -- the "
                         "swap chain is out of date. Rendering continues with the current chain; "
                         "call ResizeSwapChain to rebuild it.\n");
        }
        return false;
    }
    if (r == VK_SUBOPTIMAL_KHR)
    {
        // 成功了，只是不最优 —— 继续用
        static bool s_reported = false;
        if (!s_reported)
        {
            s_reported = true;
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkAcquireNextImageKHR: VK_SUBOPTIMAL_KHR -- usable but "
                         "the swap chain should be rebuilt.\n");
        }
    }
    else if (r != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkAcquireNextImageKHR: %s\n", VkResultName(r));
        // 【P1c/C1】设备丢失/表面丢失必须变成公共状态，而不是只打印一行。
        if (r == VK_ERROR_DEVICE_LOST)
        {
            m_status = DeviceStatus::DeviceLost;
        }
        return false;
    }

    chain.current_index = image_index;
    return true;
}

VkSemaphore VulkanDevice::GetRenderFinishedSemaphore() const
{
    if (m_swap_chains.empty() || !m_swap_chains.back())
    {
        return VK_NULL_HANDLE;
    }
    const VulkanSwapChain& chain = *m_swap_chains.back();
    if (chain.current_index >= chain.render_finished.size())
    {
        return VK_NULL_HANDLE;
    }
    return chain.render_finished[chain.current_index];
}

// ─────────────────────────────────────────────────────────────────────
// 帧生命周期
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::BeginFrame()
{
    // 线程归属（T1）：与 D3D12 侧同一个入口、同一句话。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(
            ThreadAffinity::RenderOwner, m_render_owner, "BeginFrame"))
    {
        return;
    }

    if (m_device == VK_NULL_HANDLE || m_frame_slots.empty())
    {
        return;
    }

    FrameSlot& slot = m_frame_slots[m_frame_index];

    // ① 等这个 slot 上一次提交完成。
    //
    // 【为什么要等】这个 slot 的命令池要 Reset，而 Reset 一个
    // "还有命令缓冲在执行"的池是无效操作。等待 fence 是唯一
    // 能确认"GPU 已用完这个 slot"的手段。
    //
    // 【与 D3D12 侧同构】那边也是 BeginFrame 等本 slot 的 fence 值。
    // N-buffering 的形状在两个 API 上完全一样 —— 这也是为什么
    // 抽象层的 frames_in_flight 概念能原样落地。
    //
    // UINT64_MAX 表示"无限等"。**这里无限等是刻意的**：
    // 单队列阶段没有别的工作可以插进来，超时只会把
    // "GPU 卡住了"伪装成"帧超时"。
    if (slot.submitted)
    {
        const VkResult r = vkWaitForFences(m_device, 1, &slot.in_flight, VK_TRUE, UINT64_MAX);
        if (r != VK_SUCCESS)
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] vkWaitForFences(slot %u): %s\n",
                         m_frame_index,
                         VkResultName(r));
            return;
        }
        vkResetFences(m_device, 1, &slot.in_flight);
        slot.submitted = false;
    }

    // ② 重置命令池 —— 一次性回收该 slot 的全部命令缓冲。
    //    这比逐个 vkFreeCommandBuffers 更快，也是官方推荐的做法。
    vkResetCommandPool(m_device, slot.command_pool, 0);

    // ③ 本帧的两个标记归零
    m_frame_has_commands = false;
    m_image_acquired = false;

    // ④ 打开帧窗口 —— GetCommandList 会检查这个标记。
    //    【为什么必须有它】命令池在 BeginFrame 里被 Reset，而
    //    Reset 的前提是 GPU 已用完它（上面的 fence 等待保证了这点）。
    //    在帧窗口之外调 GetCommandList 拿到的缓冲，其命令池可能
    //    正被 GPU 使用 —— 而那在 Vulkan 上不只是"报错"，是
    //    未定义行为。
    m_frame_open = true;

    // ⑤ 获取本帧要渲染的图像
    //
    // 【为什么必须在 BeginFrame 而不是 GetCurrentBackBuffer 里】
    // 因为"每帧恰好获取一次"是规范要求（同一张图像不能连续获取两次
    // 而不呈现）。放在 BeginFrame 里让它成为结构性保证；
    // 放在 GetCurrentBackBuffer 里则会依赖"调用方每帧只调一次"。
    m_image_acquired = AcquireNextImage();
}

FrameResult VulkanDevice::EndFrame()
{
    // 线程归属（T1）：提交与呈现都必须在所有者线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(ThreadAffinity::RenderOwner, m_render_owner, "EndFrame"))
    {
        FrameResult refused;
        refused.status = GetStatus();
        refused.presented = false;
        refused.submitted_frame_count = m_absolute_frame;
        return refused;
    }

    if (m_device == VK_NULL_HANDLE || m_frame_slots.empty())
    {
        FrameResult not_initialized;
        not_initialized.status = GetStatus();
        not_initialized.presented = false;
        not_initialized.submitted_frame_count = m_absolute_frame;
        return not_initialized;
    }

    FrameResult result;
    result.submitted_frame_count = m_absolute_frame;

    // ── 【P1c/C1 的可证伪注入】────────────────────────────────────
    // 默认 false；改 true 重编后，threaded 场景必须"渲染线程停止 + exit≠0"。
    // 与 D3D12 侧同名同义（见 d3d12_device.cpp 的说明）。
    {
        constexpr bool kInjectDeviceLost = false;
        if (kInjectDeviceLost)
        {
            m_status = DeviceStatus::DeviceLost;
            FrameResult lost;
            lost.status = DeviceStatus::DeviceLost;
            lost.presented = false;
            lost.submitted_frame_count = m_absolute_frame;
            return lost;
        }
    }

    FrameSlot& slot = m_frame_slots[m_frame_index];

    // ── ① 提交 ───────────────────────────────────────────────────
    //
    // 【这里有一段必须显式处理的同步，而它是 Vulkan 独有的】
    //
    //   image_available  由 vkAcquireNextImageKHR 在**获取图像时**发出信号，
    //                    这里等它 —— 表示"交换链已经不再使用这张图像"
    //   render_finished  我们提交完成后发信号，由 vkQueuePresentKHR 等待 ——
    //                    表示"渲染已经写完，可以呈现了"
    //
    // D3D12 完全没有这一对：Present 与绘制之间的同步由驱动内部处理。
    // 这是 Vulkan"显式一切"的代价，也是它更难用错（因为你会被迫想清楚）。
    //
    // 【wait stage 的选择】COLOR_ATTACHMENT_OUTPUT 是标准做法：
    // 提交里的顶点/几何阶段可以立刻开始，只有真正写颜色时才等 ——
    // 用 TOP_OF_PIPE 会让整条管线都等，损失并行度。
    // ── ① 提交 ───────────────────────────────────────────────────
    //
    // 【这里有一段必须显式处理的同步，而它是 Vulkan 独有的】
    //
    //   image_available  由 vkAcquireNextImageKHR 在**获取图像时**发出信号，
    //                    这里等它 —— 表示"交换链已经不再使用这张图像"
    //   render_finished  我们提交完成后发信号，由 vkQueuePresentKHR 等待 ——
    //                    表示"渲染已经写完，可以呈现了"
    //
    // D3D12 完全没有这一对：Present 与绘制之间的同步由驱动内部处理。
    //
    // 【本函数在这一轮修过三个校验层错误，它们有同一个根因】
    //
    // 第一版我写了 `has_work = m_frame_has_commands && m_image_acquired`，
    // 在没有录制命令时跳过 waitSemaphore 与 signalSemaphore。
    // 那个优化看起来合理（"空提交不需要同步"），实际制造了三个错误：
    //
    //   VUID-vkQueueSubmit-fence-00063      fence 处于 signaled 状态就提交
    //   VUID-vkAcquireNextImageKHR-semaphore-01286
    //                                       信号量仍处于 signaled 就再次 acquire
    //   VUID-vkAcquireNextImageKHR-surface-07783
    //                                       图像获取了却从不呈现，最终耗尽
    //
    // 根因是**同一件事**：获取图像这个动作本身就要求"这一帧最终会
    // 提交并呈现"。跳过提交不会省下什么，只会让同步原语的计数失衡。
    //
    // 教训：**同步原语的"消费"不能条件化。** 一个信号量被 acquire
    // 发出信号，就必须在某次提交里被等待 —— 否则它永远保持 signaled，
    // 而下一个 acquire 会直接失败。这类错误在开发机上可能被驱动
    // 容忍（我们看到它"跑通了"），但在别的驱动上就是黑屏或崩溃。
    //
    // 所以现在无条件提交：命令缓冲可以是空的（规范完全允许），
    // 但 fence 与信号量的配对必须完整。
    (void)m_frame_has_commands;

    // 【这一对信号量必须跟着"本帧有没有获取到图像"走，而不是无条件带】
    //
    // 从前的写法是无条件等 slot.image_available、无条件发
    // render_finished。那在**有交换链**时是对的（上一段注释解释了
    // 为什么不能因为"没录制命令"就跳过）。但它默认了一件事：
    // **这一帧一定有交换链。**
    //
    // 没有交换链时（纯传输/计算工作、无窗口的工具、或像
    // --backend-probe 那样只建缓冲不建交换链的用法）：
    //   * image_available 从来没有被 acquire 发过信号 ——
    //     等它就是等一个"永远不会被 signal 的信号量"
    //   * render_finished 取不到（没有交换链 -> 没有那个数组）-> 空句柄
    // 校验层直接报两条：
    //   VUID-VkSubmitInfo-pSignalSemaphores-parameter   invalid VkSemaphore 0x0
    //   VUID-vkQueueSubmit-pWaitSemaphores-03238        no way to be signaled
    // 而在 D3D12 上同样的上层代码**完全正常** —— 那边提交不需要
    // 交换链参与。于是这成了一条"只在 Vulkan 上崩"的中立性缺口。
    //
    // 【为什么判据是 m_image_acquired 而不是别的】
    // 它恰好就是"acquire 有没有发出过信号"这个事实本身。
    // 上一段注释的教训是"同步原语的消费不能条件化"——
    // 那句话针对的是**已经 acquire 了却跳过提交**。
    // 现在的条件是"有没有 acquire 过"：acquire 了就一定提交并呈现
    // （条件为真，两个信号量都带），没 acquire 就没有信号量需要消费。
    // **条件摆在"获取"这一侧，而不是"有没有命令"那一侧。**
    const bool acquired_this_frame =
        m_image_acquired && GetRenderFinishedSemaphore() != VK_NULL_HANDLE;

    VkSemaphore wait_semaphores[] = {slot.image_available};
    VkPipelineStageFlags wait_stages[] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSemaphore signal_semaphores[] = {GetRenderFinishedSemaphore()};
    VkCommandBuffer command_buffers[] = {slot.command_buffer};

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = command_buffers;
    if (acquired_this_frame)
    {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = wait_semaphores;
        submit.pWaitDstStageMask = wait_stages;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = signal_semaphores;
    }
    else
    {
        // 没有交换链参与：同步全部由 slot.in_flight fence 承担。
        // "提交之后等它完成"就是全部时序要求（与一次性提交那条路径同构，
        // 见 vulkan_upload.cpp 的 EndOneTime）。
        submit.waitSemaphoreCount = 0;
        submit.signalSemaphoreCount = 0;
    }

    // 【必须先重置 fence 再提交】BeginFrame 里只在"上一帧提交过"时
    // 才 ResetFences，而初始状态是 SIGNALED（为了第一帧不阻塞）。
    // 于是第一次提交时 fence 还是 signaled —— 校验层直接报
    // VUID-vkQueueSubmit-fence-00063。
    //
    // 无条件重置是安全的：走到这里说明本 slot 的上一帧已经等过了
    // （或者从未提交过）。
    vkResetFences(m_device, 1, &slot.in_flight);

    const VkResult submit_result = vkQueueSubmit(m_graphics_queue, 1, &submit, slot.in_flight);
    if (submit_result != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkQueueSubmit: %s\n", VkResultName(submit_result));
        if (submit_result == VK_ERROR_DEVICE_LOST)
        {
            m_status = DeviceStatus::DeviceLost;
        }
        m_frame_open = false;
        result.status = GetStatus();
        result.presented = false;
        return result;
    }
    slot.submitted = true;

    // 帧窗口关闭 —— GetCommandList 之后会拒绝
    m_frame_open = false;

    // ── ② 呈现 ───────────────────────────────────────────────────
    result.presented = PresentSwapChainInternal();
    result.status = GetStatus();

    // ── ③ 推进 frame slot ────────────────────────────────────────
    m_frame_index = (m_frame_index + 1) % m_frames_in_flight;
    ++m_absolute_frame;
    return result;
}

DeviceStatus VulkanDevice::GetStatus() const
{
    // DeviceLost 是 sticky；SwapChainOutOfDate 在 ResizeSwapChain 成功时清回。
    if (m_status == DeviceStatus::DeviceLost)
    {
        return DeviceStatus::DeviceLost;
    }
    return m_status;
}

// ─────────────────────────────────────────────────────────────────────
// 呈现
//
// 【vkQueuePresentKHR 的返回值必须逐个处理，这是与 D3D12 最不一样的地方】
//
//   VK_SUCCESS             正常
//   VK_SUBOPTIMAL_KHR      **呈现成功了**，但交换链的配置不再最优
//                          （例如窗口尺寸变了但还没重建交换链）。
//                          规范明确说这不算失败 —— 可以继续用，
//                          但应该尽快重建。报成错误会让程序在
//                          拖窗口时疯狂刷错误信息。
//   VK_ERROR_OUT_OF_DATE_KHR 交换链必须重建才能继续呈现。
//                          这时**不能**再提交，而应该重建。
//
// D3D12 的 Present 只有成功/失败，窗口尺寸变化由 ResizeBuffers 显式处理，
// 而且 DXGI 内部会帮你扛过一些状态不一致。
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::PresentSwapChainInternal()
{
    if (m_swap_chains.empty() || !m_swap_chains.back())
    {
        return true;  // 没有交换链（只跑探针）：没有可呈现的东西，不算失败
    }

    VulkanSwapChain& chain = *m_swap_chains.back();

    // 【判据只有"获取到图像了吗"】
    //
    // 第一版还要求 m_frame_has_commands —— 那会制造
    // VUID-vkAcquireNextImageKHR-surface-07783：图像获取了却不呈现，
    // 于是它永远不会回到交换链，几帧之后就没图像可取了。
    //
    // **获取与呈现在 Vulkan 上是一对，不能拆。** D3D12 没有这个问题
    // （没有"获取"这个动作），所以这个约束在抽象层里看不见 ——
    // 它只能由后端自己保证。
    if (!m_image_acquired)
    {
        return true;  // 本帧没有获取图像 → 没有可呈现的东西
    }

    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &chain.render_finished[chain.current_index];
    present.swapchainCount = 1;
    present.pSwapchains = &chain.swap_chain;
    present.pImageIndices = &chain.current_index;

    const VkResult r = vkQueuePresentKHR(m_graphics_queue, &present);

    if (r == VK_SUBOPTIMAL_KHR)
    {
        // 不是错误 —— 见上面的说明。只在第一次报，避免刷屏。
        static bool s_reported = false;
        if (!s_reported)
        {
            s_reported = true;
            std::fprintf(stderr,
                         "[RHI][Vulkan] present returned VK_SUBOPTIMAL_KHR -- the swap chain is "
                         "still usable but should be recreated (window resized?).\n");
        }
        return true;
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR)
    {
        // 【P1c/C1】out-of-date 是公共状态，不只是日志。
        m_status = DeviceStatus::SwapChainOutOfDate;
        std::fprintf(stderr,
                     "[RHI][Vulkan] present returned VK_ERROR_OUT_OF_DATE_KHR -- the swap chain "
                     "must be recreated before the next frame. See ResizeSwapChain.\n");
        return false;
    }
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkQueuePresentKHR: %s\n", VkResultName(r));
        if (r == VK_ERROR_DEVICE_LOST)
        {
            m_status = DeviceStatus::DeviceLost;
        }
        return false;
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 后备缓冲查询
//
// 【这个方法在 Vulkan 上必须"零副作用"，而这是设计约束逼出来的】
//
// D3D12 上 GetCurrentBackBufferIndex() 是纯查询，所以
// GetCurrentBackBuffer 随手调多少次都行。
// Vulkan 上"获取图像"有副作用且每帧只能做一次 —— 所以这个函数
// **不能**去调 acquire，它只能读 BeginFrame 已经缓存好的结果。
//
// 这个约束暴露了抽象层的一条隐含假设：**"查询当前后备缓冲"是幂等的**。
// 两个后端都能满足它（Vulkan 靠缓存），但满足的方式不同 ——
// 而如果当初把接口写成 GetCurrentBackBuffer 里隐含 acquire，
// Vulkan 后端就会被迫每调一次获取一次，直接违反规范。
//
// 这就是"抽象边界定死"的价值：接口的形状（一个幂等查询）
// 逼着后端想清楚副作用放在哪里。
// ─────────────────────────────────────────────────────────────────────
TextureHandle VulkanDevice::GetCurrentBackBuffer(SwapChainHandle handle)
{
    // 线程归属（T1）。这一条在 Vulkan 侧**恰好就是** `vkAcquireNextImageKHR`
    // 的结果（见上面那段"幂等查询 vs 副作用"的说明），而它会发出
    // image_available 信号量 —— 与帧的等待顺序强耦合。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(
            ThreadAffinity::RenderOwner, m_render_owner, "GetCurrentBackBuffer"))
    {
        return {};
    }

    if (!handle.IsValid() || handle.index >= m_swap_chains.size() || !m_swap_chains[handle.index])
    {
        return {};
    }

    VulkanSwapChain& chain = *m_swap_chains[handle.index];
    if (chain.current_index >= chain.images.size())
    {
        return {};
    }
    return chain.images[chain.current_index].handle;
}

SwapChainInfo VulkanDevice::GetSwapChainInfo(SwapChainHandle handle) const
{
    // 【P1c-1b：纯查询】返回的是**实际**状态：Vulkan 的交换链尺寸归
    // surface 所有，`ResizeSwapChain(800x450)` 之后实际可能是 640x360 ——
    // 这个函数存在的意义就是把"实际"暴露出来（见 diagnostics.hpp 的说明）。
    SwapChainInfo info;
    if (!handle.IsValid() || handle.index >= m_swap_chains.size() || !m_swap_chains[handle.index])
    {
        return info;
    }
    const VulkanSwapChain& chain = *m_swap_chains[handle.index];
    info.width = chain.width;
    info.height = chain.height;
    info.buffer_count = chain.image_count;
    info.format = chain.rhi_format;
    info.is_valid = chain.swap_chain != VK_NULL_HANDLE && chain.width > 0 && chain.height > 0;
    return info;
}

Device::TextureInfo VulkanDevice::GetTextureInfo(TextureHandle handle) const
{
    TextureInfo info;
    const TextureMapEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return info;
    }
    info = entry->info;

    // 【状态永远从 layout 推，不用 info 里的快照】
    //
    // 纪律：**凡是会变的状态，取值时都要走权威来源，不要用快照。**
    // 与 D3D12 侧踩过的那个坑同类（info.current_state 是创建时填的）。
    //
    // 【从前这里有一段 if-else，现在没有了】
    // 它读的是 chain->images[i].layout 并内联了六个分支 ——
    // 与 VulkanCommandList::Transition 里那份是同一组分支的两份副本。
    // 两份手写映射在加入新状态时只会改一份，症状是
    // "Transition 认为状态是 X，而这里说是 Y"。
    // 现在两边都调 ToResourceState，只有一张表。
    //
    // 【为什么不再需要 if (entry->is_back_buffer)】
    // 因为 layout 现在住在池条目里，后备缓冲与离屏纹理都在同一个字段上。
    info.current_state = ToResourceState(entry->layout);
    return info;
}

void VulkanDevice::SetResourceState(TextureHandle handle, ResourceState state)
{
    // 与 D3D12 侧同义：只更新记账，不插屏障。
    // 【为什么不插】这个方法的前提是"资源刚创建、GPU 还没碰过"，
    // 所以不需要同步 —— 而真正的转换必须走 CommandList 的
    // 显式路径（那里才有"在哪个阶段插屏障"的信息）。
    //
    // 【现在只有一行，因为没有第二个事实来源了】
    // 从前这里要同时写 info.current_state **和** chain->images[i].layout，
    // 而 GetTextureInfo 只读后者 —— 前者是死字段加一个容易忘记同步的副本。
    // layout 成为唯一权威之后，这个函数退化成一次赋值。
    TextureMapEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return;
    }
    entry->layout = ToVkState(state).layout;
}

// ─────────────────────────────────────────────────────────────────────
// 句柄解析（命令列表用）
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::ResolveImage(TextureHandle handle, ResolvedImage& out) const
{
    const TextureMapEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return false;
    }

    // 【后备缓冲与离屏纹理现在走同一条路径】
    //
    // 从前这里有一段 `if (!entry->is_back_buffer) { 报错; return false; }`，
    // 因为那时只有后备缓冲有 VkImage。加入离屏纹理之后那段必须消失 ——
    // 留着它会让"离屏纹理当渲染目标"这条**本该正常**的路报错。
    //
    // 两个概念确实有一个真实差异（后备缓冲的 VkImage 归交换链所有），
    // 但那个差异只影响**销毁**，不影响解析。所以它由 is_back_buffer
    // 这一个标记承担，而不是在这里分叉。
    out.image = entry->image;
    out.view = entry->view;
    out.layout = entry->layout;
    out.is_back_buffer = entry->is_back_buffer;
    out.width = entry->info.width;
    out.height = entry->info.height;
    out.swap_chain_index = entry->swap_chain_index;
    out.image_index = entry->image_index;
    return true;
}

void VulkanDevice::CommitImageLayout(TextureHandle handle, VkImageLayout layout)
{
    // 【一条路径，没有分支】布局住在池条目里，后备缓冲与离屏纹理一样。
    // 这是把 layout 从 SwapChainImage 搬过来的直接回报：
    // 从前这里要绕到 chain->images[i].layout，而且要处理
    // "交换链已被销毁但句柄还在"这种情况。
    TextureMapEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        return;
    }
    entry->layout = layout;
}

// ─────────────────────────────────────────────────────────────────────
// 命令列表
//
// 【单队列阶段三类 queue 返回同一个列表 —— 与 D3D12 侧同一个决定】
// 这不是偷懒：引入多队列时这里改成按 type 索引，上面的接口不用动。
// 那正是「抽象边界定死、抽象机制后定」的意义。
//
// 【为什么包装对象是"每 slot 一个"而不是"每帧新建"】
// 命令缓冲本身每 slot 一个（帧槽里），所以包装对象与它一一对应。
// 每帧新建包装对象只会产生无意义的分配 —— 而 D3D12 侧之所以
// 每帧重建命令列表，是因为那边的分配器 Reset 有额外约束
// （见 D3D12Device::GetCommandList 的说明），Vulkan 没有那个约束。
// ─────────────────────────────────────────────────────────────────────
CommandList* VulkanDevice::GetCommandList()
{
    // 线程归属（T1）：与 D3D12 侧同一个入口。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(
            ThreadAffinity::RenderOwner, m_render_owner, "GetCommandList"))
    {
        return nullptr;
    }

    if (m_device == VK_NULL_HANDLE || m_frame_slots.empty())
    {
        std::fprintf(stderr, "[RHI][Vulkan] GetCommandList: device not initialised\n");
        return nullptr;
    }
    if (!m_frame_open)
    {
        // 【这个报错很重要】命令列表只在 BeginFrame 与 EndFrame 之间有效。
        // 在这之外拿到的缓冲，其命令池可能正被 GPU 使用 ——
        // 而向它录制命令是未定义行为。D3D12 侧靠"frame slot 的命令列表
        // 每帧重建"来隐式防止这件事，Vulkan 这边必须显式检查。
        std::fprintf(stderr,
                     "[RHI][Vulkan] GetCommandList called outside BeginFrame/EndFrame. "
                     "The command pool for this slot may still be in use by the GPU.\n");
        return nullptr;
    }

    // 首次调用时创建包装对象（每 slot 一个）
    if (m_command_lists.size() != m_frame_slots.size())
    {
        m_command_lists.clear();
        m_command_lists.reserve(m_frame_slots.size());
        for (uint32_t i = 0; i < m_frame_slots.size(); ++i)
        {
            m_command_lists.push_back(
                std::make_unique<VulkanCommandList>(this, m_frame_slots[i].command_buffer));
        }
    }

    return m_command_lists[m_frame_index].get();
}

}  // namespace Daedalus::RHI
