//
// Vulkan 后端：实例、物理设备、逻辑设备、能力查询
//
// 【这是本设计的证伪点，所以每一步都值得写清"为什么"】
//
// 整个抽象层的赌注是：**同一套上层代码可以在两个后端上跑**。
// 前 15 轮这个赌注没有被检验过 —— 只有一个后端时，"中立的接口"
// 与"为 D3D12 量身定做的接口"看起来完全一样。
//
// Vulkan 是来推翻它的。所以这个后端的写法有一条纪律：
//   **凡是需要改公共接口才能实现的地方，先记下来，不要改。**
// 那些地方就是抽象层真实的缺陷，而它们比"Vulkan 后端写完了"有价值得多。
//
#include "runtime/render/rhi/vulkan/vulkan_device.hpp"
// 【D09：归属检查需要它】
#include "runtime/core/thread/thread_affinity.hpp"
// 【必须】持有 unique_ptr<VulkanCommandList> 的类，其析构必须在
// 完整类型可见的翻译单元里实例化，否则报
// "can't delete an incomplete type"（错误指向 <memory> 内部，
// 看不出是缺 include）。
// D3D12 侧的 d3d12_device.cpp 有同样的约束，注释里写了同一条理由。
#include "runtime/render/rhi/vulkan/vulkan_command_list.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

namespace Daedalus::RHI
{

namespace
{

// ── 校验层回调 ───────────────────────────────────────────────────────
//
// 【为什么 severity 要过滤，而不是全部打印】
// 校验层在正常运行时也会输出大量 INFO/VERBOSE（扩展列表、
// 内存类型、队列族细节…）。全打出来的后果是真正的错误被淹没 ——
// 而"淹没"与"没报"对排查是一回事。
//
// 只打 Warning / Error。要看 INFO 时把下面第一个判断去掉即可。
VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                             VkDebugUtilsMessageTypeFlagsEXT /*type*/,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data,
                                             void* /*user_data*/)
{
    if (severity < VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
    {
        return VK_FALSE;  // 不是"失败"，只是"不要这个级别的消息"
    }

    const char* level = (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)   ? "ERROR"
                      : (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) ? "WARNING"
                                                                                      : "INFO";
    std::fprintf(stderr, "[VK][%s] %s\n", level, data && data->pMessage ? data->pMessage : "?");

    // 返回 VK_FALSE 表示"不中止触发这次回调的调用"。
    // 返回 VK_TRUE 会让 vkCreateInstance 之类的调用直接失败 ——
    // 那在排查阶段反而更难用（一个无关的警告就能让初始化失败）。
    return VK_FALSE;
}

VkDebugUtilsMessengerCreateInfoEXT MakeMessengerInfo()
{
    VkDebugUtilsMessengerCreateInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = DebugCallback;
    return info;
}

// 把 vkEnumerateInstanceExtensionProperties 读成字符串集合
std::vector<std::string> QueryInstanceExtensions()
{
    uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) != VK_SUCCESS ||
        count == 0)
    {
        return {};
    }
    std::vector<VkExtensionProperties> props(count);
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, props.data()) != VK_SUCCESS)
    {
        return {};
    }
    std::vector<std::string> out;
    out.reserve(count);
    for (const VkExtensionProperties& p : props)
    {
        out.emplace_back(p.extensionName);
    }
    return out;
}

bool HasExtension(const std::vector<std::string>& list, const char* name)
{
    return std::find(list.begin(), list.end(), std::string(name)) != list.end();
}

// 把 VkPhysicalDeviceType 转成可读文本。
// 【为什么值得写】"选中了 Microsoft Basic Render Driver"这类问题
// 只看名字不一定看得出来（名字可能是 "Microsoft Direct3D12 (WARP)"、
// "llvmpipe" 之类的变体）。类型字段才是权威的。
const char* DeviceTypeName(VkPhysicalDeviceType type)
{
    switch (type)
    {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "software";
        default: return "other";
    }
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────
// 实例
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::CreateVulkanInstance(const DeviceDesc& desc)
{
    const std::vector<std::string> available = QueryInstanceExtensions();
    if (available.empty())
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] no instance extensions reported. Either no Vulkan "
                     "runtime is installed, or vulkan-1.dll could not be loaded.\n");
        return false;
    }

    // ── 必需的扩展：surface ──────────────────────────────────────
    //
    // VK_KHR_surface 是所有平台的共同基础，平台相关的部分
    // （Win32SurfaceKHR / XlibSurfaceKHR / MetalSurfaceEXT…）在扩展名里。
    // 抽象层不关心是哪个平台 —— 这里按编译期平台选，与 DeviceDesc
    // 无关，因为"窗口系统"是构建目标的一部分，不是运行时选择。
    std::vector<const char*> extensions;
#if defined(_WIN32)
    constexpr const char* kPlatformSurface = "VK_KHR_win32_surface";
#else
    constexpr const char* kPlatformSurface = "VK_KHR_xlib_surface";
#endif

    if (HasExtension(available, "VK_KHR_surface"))
    {
        extensions.push_back("VK_KHR_surface");
    }
    if (HasExtension(available, kPlatformSurface))
    {
        extensions.push_back(kPlatformSurface);
    }

    if (extensions.empty())
    {
        std::fprintf(stderr, "[RHI][Vulkan] VK_KHR_surface is not available.\n");
        return false;
    }

    // ── 校验层 ───────────────────────────────────────────────────
    //
    // 【与 D3D12 侧的对照】D3D12 的调试层是 SDK 的一个组件，
    // 开关在应用里（D3D12GetDebugInterface）。Vulkan 的校验层是
    // **外层可执行文件/注册表项**，应用只能"请求"，能不能加载取决于
    // 运行环境。所以"请求了但没装上"是完全正常的情况 ——
    // 这时不应该让初始化失败，而应该如实报告 caps.debug_layer_enabled=false。
    // 这与设计文档决策 7（用 DeviceCaps 而不是 #if）是同一件事：
    // **能力是运行期事实，不是编译期假设。**
    std::vector<const char*> layers;
    bool validation_available = false;
    if (desc.enable_validation)
    {
        uint32_t layer_count = 0;
        if (vkEnumerateInstanceLayerProperties(&layer_count, nullptr) == VK_SUCCESS &&
            layer_count > 0)
        {
            std::vector<VkLayerProperties> props(layer_count);
            if (vkEnumerateInstanceLayerProperties(&layer_count, props.data()) == VK_SUCCESS)
            {
                for (const VkLayerProperties& p : props)
                {
                    if (std::strcmp(p.layerName, "VK_LAYER_KHRONOS_validation") == 0)
                    {
                        validation_available = true;
                        break;
                    }
                }
            }
        }
        if (validation_available)
        {
            layers.push_back("VK_LAYER_KHRONOS_validation");
            // 调试回调需要这个扩展。它**不是**驱动扩展，而是校验层提供的 ——
            // 所以"没装校验层就没有 VK_EXT_debug_utils"是正常现象，
            // 不是配置错误。这一点与 D3D12 很不同，值得记下来。
            if (HasExtension(available, "VK_EXT_debug_utils"))
            {
                extensions.push_back("VK_EXT_debug_utils");
            }
            else
            {
                std::fprintf(stderr,
                             "[RHI][Vulkan] validation layer present but VK_EXT_debug_utils is "
                             "missing; validation messages will go to the layer's own output.\n");
            }
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] validation requested but VK_LAYER_KHRONOS_validation is "
                         "not installed. Continuing WITHOUT validation -- see "
                         "caps.debug_layer_enabled.\n");
        }
    }

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = desc.debug_name ? desc.debug_name : "Daedalus";
    app_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
    app_info.pEngineName = "Daedalus";
    app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    // apiVersion 填 1.3：目标环境里要用 VK_KHR_dynamic_rendering
    // （它 1.3 起进核心），以及 synchronization2。
    // 【填高了会怎样】驱动的 instance 创建直接失败，报
    // VK_ERROR_INCOMPATIBLE_DRIVER —— 而错误信息不会说"你的驱动太老"。
    app_info.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo create_info{};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app_info;
    create_info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    create_info.ppEnabledExtensionNames = extensions.data();
    create_info.enabledLayerCount = static_cast<uint32_t>(layers.size());
    create_info.ppEnabledLayerNames = layers.data();

    // 【把调试回调同时挂在 instance 创建期间】
    // 否则 vkCreateInstance / vkDestroyInstance 自身产生的问题
    // 永远不会被回调看到 —— 那恰恰是最需要诊断的两处。
    VkDebugUtilsMessengerCreateInfoEXT messenger_info = MakeMessengerInfo();
    if (!layers.empty() && HasExtension(available, "VK_EXT_debug_utils"))
    {
        create_info.pNext = &messenger_info;
    }

    const VkResult result = vkCreateInstance(&create_info, nullptr, &m_instance);
    if (result != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateInstance failed (VkResult=%d)\n",
                     static_cast<int>(result));
        if (result == VK_ERROR_INCOMPATIBLE_DRIVER)
        {
            std::fprintf(stderr,
                         "             VK_ERROR_INCOMPATIBLE_DRIVER usually means the driver does "
                         "not support the requested apiVersion (%u.%u). Depending on the failure, "
                         "either lower it or update the GPU driver.\n",
                         VK_API_VERSION_MAJOR(app_info.apiVersion),
                         VK_API_VERSION_MINOR(app_info.apiVersion));
        }
        return false;
    }

    std::fprintf(stderr,
                 "[RHI][Vulkan] instance created: api=%u.%u extensions=%zu validation=%s\n",
                 VK_API_VERSION_MAJOR(app_info.apiVersion),
                 VK_API_VERSION_MINOR(app_info.apiVersion),
                 extensions.size(),
                 layers.empty() ? "off" : "on");

    m_caps.debug_layer_enabled = !layers.empty();
    return true;
}

bool VulkanDevice::SetupDebugMessenger(const DeviceDesc& desc)
{
    // 【命名函数指针的加载放在这个早退之前】
    //
    // 为什么：即使调用方关掉了校验层（m_caps.debug_layer_enabled == false），
    // 我们仍然希望"能不能给对象命名"这个问题的答案是**确定的**。
    // 放在早退之后的话，关掉校验层时这个指针永远是 nullptr，
    // 而它同时也被用来判断"要不要命名" —— 两件事就混成了一件。
    //
    // 【VK_EXT_debug_utils 的命名函数与 messenger 是同一个扩展的两个部分】
    // 它们一起被启用，所以一起加载，但它们的**可用条件不同**：
    // messenger 要校验层，命名只要有扩展就够（RenderDoc 也会读它）。
    // 现在两者都跟着 m_caps.debug_layer_enabled 走，是一个可以接受的
    // 简化 —— 但它是一处"能力被耦合"的地方，记在这里。
    m_set_object_name_fn = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
        vkGetInstanceProcAddr(m_instance, "vkSetDebugUtilsObjectNameEXT"));

    // 【同一个扩展的另外两个函数指针，一起加载】
    //
    // 它们和命名函数是同一批：VK_EXT_debug_utils 一次启用就全都可用，
    // 所以加载也放在一起 —— 分成两处加载的话，将来加一个"要用 label
    // 的场景"时很容易只想起加一处。
    //
    // **注意这三个指针在没装校验层时全是 nullptr，而那不是错误。**
    // 判空的责任在 Begin/EndDebugLabel 与 ApplyObjectName 里。
    m_cmd_begin_label_fn = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
        vkGetInstanceProcAddr(m_instance, "vkCmdBeginDebugUtilsLabelEXT"));
    m_cmd_end_label_fn = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
        vkGetInstanceProcAddr(m_instance, "vkCmdEndDebugUtilsLabelEXT"));

    if (!m_caps.debug_layer_enabled || m_instance == VK_NULL_HANDLE)
    {
        return true;  // 没开校验层就没有回调，这不是失败
    }

    // vkCreateDebugUtilsMessengerEXT 是**扩展函数**，必须用
    // vkGetInstanceProcAddr 取地址 —— 它不在 loader 的导出表里，
    // 直接链接会得到未解析符号。这是 Vulkan 扩展函数的通用模式。
    auto create_fn = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT"));
    if (create_fn == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkCreateDebugUtilsMessengerEXT not found\n");
        m_caps.debug_layer_enabled = false;
        return true;
    }

    const VkDebugUtilsMessengerCreateInfoEXT info = MakeMessengerInfo();
    const VkResult result = create_fn(m_instance, &info, nullptr, &m_debug_messenger);
    if (result != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateDebugUtilsMessengerEXT failed (%d)\n",
                     static_cast<int>(result));
        m_caps.debug_layer_enabled = false;
    }
    (void)desc;
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 物理设备
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::PickPhysicalDevice(const DeviceDesc& desc)
{
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(m_instance, &count, nullptr) != VK_SUCCESS || count == 0)
    {
        std::fprintf(stderr, "[RHI][Vulkan] no physical device found\n");
        return false;
    }

    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(m_instance, &count, devices.data()) != VK_SUCCESS)
    {
        return false;
    }

    // ── 挑选策略与 D3D12 侧保持一致：显存最大的优先 ──────────────
    //
    // 【为什么要一致】两个后端对同一个 adapter_index 应该选出
    // **同一块显卡**。如果 D3D12 选了 4080 而 Vulkan 选了核显，
    // 那么"同一个 rhi_cube 在两个后端上跑"这个验证就变成了
    // "两个后端在两种硬件上跑" —— 画面差异会无法归因。
    //
    // 用显存排序而不是"第一个 discrete GPU"，是因为多显卡机器上
    // 枚举顺序不保证（同一台机器重装驱动后顺序可能变）。
    struct Candidate
    {
        VkPhysicalDevice device{VK_NULL_HANDLE};
        VkPhysicalDeviceType type{VK_PHYSICAL_DEVICE_TYPE_OTHER};
        uint64_t vram{0};
        std::string name;
        uint32_t api_version{0};
    };

    std::vector<Candidate> candidates;
    candidates.reserve(count);

    for (VkPhysicalDevice dev : devices)
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(dev, &props);

        VkPhysicalDeviceMemoryProperties mem{};
        vkGetPhysicalDeviceMemoryProperties(dev, &mem);

        // 本设备堆里最大的那一块 —— 与 DXGI 的 DedicatedVideoMemory 语义接近
        uint64_t largest_heap = 0;
        for (uint32_t i = 0; i < mem.memoryHeapCount; ++i)
        {
            if ((mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
            {
                largest_heap = (std::max)(largest_heap, mem.memoryHeaps[i].size);
            }
        }

        Candidate c;
        c.device = dev;
        c.type = props.deviceType;
        c.vram = largest_heap;
        c.name = props.deviceName;
        c.api_version = props.apiVersion;
        candidates.push_back(std::move(c));

        std::fprintf(stderr,
                     "[RHI][Vulkan]   device: %-40s type=%-9s vram=%6.2f GiB  api=%u.%u\n",
                     candidates.back().name.c_str(),
                     DeviceTypeName(c.type),
                     static_cast<double>(c.vram) / (1024.0 * 1024.0 * 1024.0),
                     VK_API_VERSION_MAJOR(c.api_version),
                     VK_API_VERSION_MINOR(c.api_version));
    }

    // 独显优先，其次显存大者
    std::sort(candidates.begin(),
              candidates.end(),
              [](const Candidate& a, const Candidate& b)
              {
                  const bool a_discrete = (a.type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
                  const bool b_discrete = (b.type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
                  if (a_discrete != b_discrete)
                  {
                      return a_discrete;
                  }
                  return a.vram > b.vram;
              });

    // adapter_index == 0 是"自动挑选"（与 D3D12 侧同义）
    const uint32_t index = (desc.adapter_index == 0) ? 0 : (desc.adapter_index - 1);
    if (index >= candidates.size())
    {
        std::fprintf(
            stderr,
            "[RHI][Vulkan] adapter_index %u is out of range (only %zu device(s) present)\n",
            desc.adapter_index,
            candidates.size());
        return false;
    }

    m_physical_device = candidates[index].device;
    m_adapter_name = candidates[index].name;

    std::fprintf(stderr,
                 "[RHI][Vulkan] selected: %s (%s)\n",
                 m_adapter_name.c_str(),
                 DeviceTypeName(candidates[index].type));

    // ── 检查必需特性 ─────────────────────────────────────────────
    //
    // VK_KHR_dynamic_rendering 是我为 Vulkan 后端选定的 render pass 方案
    // （见 command_list.hpp 里"不引入 framebuffer 对象"的说明）。
    // 它 1.3 起进核心，但**进核心不等于驱动一定支持** ——
    // 所以要按 apiVersion 分别查。
    if (candidates[index].api_version < VK_API_VERSION_1_3)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] '%s' reports api %u.%u, but this backend requires 1.3 "
                     "(for dynamic rendering).\n",
                     m_adapter_name.c_str(),
                     VK_API_VERSION_MAJOR(candidates[index].api_version),
                     VK_API_VERSION_MINOR(candidates[index].api_version));
        return false;
    }

    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 逻辑设备
// ─────────────────────────────────────────────────────────────────────
bool VulkanDevice::CreateLogicalDevice(const DeviceDesc& desc)
{
    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical_device, &family_count, nullptr);
    if (family_count == 0)
    {
        return false;
    }
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical_device, &family_count, families.data());

    // ── 找队列族 ─────────────────────────────────────────────────
    //
    // 【这是 Vulkan 与 D3D12 的第一处结构性差异，值得看清】
    // D3D12：你创建三种队列（DIRECT / COMPUTE / COPY），驱动保证存在。
    // Vulkan：队列**由硬件与驱动决定**，你只能从设备报告的族里挑。
    //        有的设备只有一个支持图形+计算+传输的全能族；
    //        有的把传输单独分出来；有的图形与计算分开。
    //
    // 所以抽象层的 QueueType 在 Vulkan 上是一个**映射问题**：
    // 三个逻辑类型可能落到同一个族上。我们的处理是记录映射关系，
    // 而不是假设"一族一类"。
    int32_t graphics_family = -1;
    int32_t compute_family = -1;
    int32_t transfer_family = -1;

    for (uint32_t i = 0; i < family_count; ++i)
    {
        const VkQueueFamilyProperties& f = families[i];
        const bool graphics = (f.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        const bool compute = (f.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
        const bool transfer = (f.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0;

        std::fprintf(stderr,
                     "[RHI][Vulkan]   queue family %u: count=%u%s%s%s\n",
                     i,
                     f.queueCount,
                     graphics ? " graphics" : "",
                     compute ? " compute" : "",
                     transfer ? " transfer" : "");

        if (graphics && graphics_family < 0)
        {
            graphics_family = static_cast<int32_t>(i);
        }
        if (compute && compute_family < 0)
        {
            compute_family = static_cast<int32_t>(i);
        }
        if (transfer && transfer_family < 0)
        {
            transfer_family = static_cast<int32_t>(i);
        }
    }

    if (graphics_family < 0)
    {
        std::fprintf(stderr, "[RHI][Vulkan] no queue family supports graphics\n");
        return false;
    }

    m_graphics_family = static_cast<uint32_t>(graphics_family);
    // 单队列阶段：计算与传输也走图形族（几乎所有设备都支持）。
    // 多队列留到真正需要异步计算时再分。
    (void)compute_family;
    (void)transfer_family;

    // ── 设备扩展 ─────────────────────────────────────────────────
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(m_physical_device, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> ext_props(ext_count);
    if (ext_count > 0)
    {
        vkEnumerateDeviceExtensionProperties(
            m_physical_device, nullptr, &ext_count, ext_props.data());
    }
    std::vector<std::string> device_exts;
    device_exts.reserve(ext_props.size());
    for (const VkExtensionProperties& p : ext_props)
    {
        device_exts.emplace_back(p.extensionName);
    }

    std::vector<const char*> enabled_exts;
    if (HasExtension(device_exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
    {
        enabled_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    else
    {
        std::fprintf(stderr, "[RHI][Vulkan] VK_KHR_swapchain is not available\n");
        return false;
    }

    // ── 特性 ─────────────────────────────────────────────────────
    VkPhysicalDeviceFeatures features{};
    // 【为什么这里几乎什么都不开】
    // 每开一个特性就要多一处与之配套的代码路径。先只开真正需要的，
    // 等对应的功能实现时再逐个加 —— 反过来（先全开、后补实现）
    // 会让"某个特性其实没被正确使用"这类问题隐藏很久。
    features.fillModeNonSolid = VK_TRUE;  // 线框模式，RasterState::Wireframe 需要

    // 【samplerAnisotropy：本轮新增，而且必须先查再开】
    //
    // 它是**可选**特性，所以"直接写 VK_TRUE"在部分设备上会让
    // vkCreateDevice 失败（或者更糟：驱动容忍而行为未定义）。
    //
    // 抽象层的 SamplerDesc::Filter 里有 Anisotropic 这一档，
    // 所以调用方**可以合法地要求它**。后端只有两个诚实的选择：
    // 支持它，或者明确拒绝。偷偷降级成 Linear 是最坏的那个 ——
    // 调用方会以为各向异性生效了，然后去查"为什么斜视地面的
    // 纹理还是糊的"，而问题不在那里。
    //
    // 这里选"查到了就开，没查到就在 CreateSampler 里拒绝"。
    {
        VkPhysicalDeviceFeatures supported{};
        vkGetPhysicalDeviceFeatures(m_physical_device, &supported);
        m_sampler_anisotropy = (supported.samplerAnisotropy == VK_TRUE);
        if (m_sampler_anisotropy)
        {
            features.samplerAnisotropy = VK_TRUE;
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][Vulkan] NOTE: this device does not support samplerAnisotropy. "
                         "CreateSampler(Filter::Anisotropic) will be refused rather than "
                         "silently downgraded.\n");
        }
    }

    VkPhysicalDeviceVulkan13Features features_13{};
    features_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    // dynamicRendering：不引入 framebuffer 对象的前提
    features_13.dynamicRendering = VK_TRUE;
    // synchronization2：vkCmdPipelineBarrier2，语义比旧接口清晰得多
    features_13.synchronization2 = VK_TRUE;

    float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{};
    queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_info.queueFamilyIndex = m_graphics_family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &queue_priority;

    VkDeviceCreateInfo device_info{};
    device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device_info.pNext = &features_13;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    device_info.ppEnabledExtensionNames = enabled_exts.data();
    device_info.pEnabledFeatures = &features;

    const VkResult result = vkCreateDevice(m_physical_device, &device_info, nullptr, &m_device);
    if (result != VK_SUCCESS)
    {
        std::fprintf(stderr,
                     "[RHI][Vulkan] vkCreateDevice failed (%d). If this is "
                     "VK_ERROR_FEATURE_NOT_PRESENT, the device lacks dynamicRendering or "
                     "synchronization2.\n",
                     static_cast<int>(result));
        return false;
    }

    vkGetDeviceQueue(m_device, m_graphics_family, 0, &m_graphics_queue);
    if (m_graphics_queue == VK_NULL_HANDLE)
    {
        std::fprintf(stderr, "[RHI][Vulkan] vkGetDeviceQueue returned null\n");
        return false;
    }

    std::fprintf(
        stderr, "[RHI][Vulkan] logical device created (graphics family %u)\n", m_graphics_family);
    (void)desc;
    return true;
}

// ─────────────────────────────────────────────────────────────────────
// 能力查询
//
// 【这一段是本次实验真正的产出】
//
// D3D12 侧的 DeviceCaps 是在只有 D3D12 一个后端时设计的。
// 现在要在 Vulkan 上把它填满 —— 每个字段都必须能给出**有意义的**值。
//
// 填不出来的字段就是抽象层的缺陷，而且是最值得发现的那一类：
// 它们的名字看起来中立（"max_binding_tier"），实际是 D3D12 的
// 专有概念被写进了公共结构。
//
// 逐个看（结论写在每个字段旁边）：
//   adapter_name / vendor_id / device_id / 显存   -> 有对应物，好填
//   max_binding_tier / resource_binding_tier3    -> **D3D12 专有**（见下）
//   bindless                                     -> 有对应物：
//       D3D12 的"无界数组"对应 Vulkan 的运行时描述符数组
//       （VK_EXT_descriptor_indexing 的 partially bound / update after bind）
//   max_sampled_descriptors / max_cbv_srv_uav    -> 有对应物但语义不同：
//       Vulkan 是 per-stage 的，且由 maxPerStageDescriptorSampledImages 等
//       一组限制共同决定，不是单一数字
//   timeline_fence                               -> 有对应物（Vulkan 1.2 起）
//   enhanced_barriers                            -> synchronization2，有对应物
//   max_descriptor_sets                          -> 有对应物且更严格
//   min_uniform_buffer_alignment                 -> 有对应物
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::FillCaps(const DeviceDesc& desc)
{
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(m_physical_device, &props);

    std::snprintf(m_caps.adapter_name, sizeof(m_caps.adapter_name), "%s", props.deviceName);
    m_caps.vendor_id = props.vendorID;
    m_caps.device_id = props.deviceID;

    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(m_physical_device, &mem);
    for (uint32_t i = 0; i < mem.memoryHeapCount; ++i)
    {
        const bool device_local = (mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
        if (device_local)
        {
            m_caps.dedicated_video_memory =
                (std::max)(m_caps.dedicated_video_memory, mem.memoryHeaps[i].size);
        }
        else
        {
            m_caps.dedicated_system_memory += mem.memoryHeaps[i].size;
        }
    }

    // ── 【抽象缺陷 1】max_binding_tier / resource_binding_tier3 是 D3D12 专有概念
    //
    // Vulkan 没有"绑定层级"这个东西。它有的是 VK_EXT_descriptor_indexing
    // 的一组特性位（shaderSampledImageArrayNonUniformIndexing、
    // descriptorBindingVariableDescriptorCount、runtimeDescriptorArray…）。
    //
    // 现在的问题不是"填不出来"，而是**这个字段本身在抽象层里是错的**：
    // 它的名字与它表达的概念都来自 D3D12。Vulkan 侧只能填一个"大致相当"
    // 的近似值，而任何读这个字段的上层代码都会在两个后端上得到
    // 语义不同的数字。
    //
    // 【本次不改它 —— 理由】改接口的时机是"确认它是错的"之后，
    // 而不是"怀疑它是错的"之时。等 Vulkan 的 bindless 路径真正写起来，
    // 看它到底需要什么信息，再决定这个字段该长什么样。
    // 现在记下来，避免它被当成"两边都填上了，所以没问题"。
    //
    // 填一个近似值：Vulkan 的等价物是 descriptor indexing 的完整性。
    // 这里先按 0 填（表示"未知/不适用"），并让 bindless=false ——
    // **填一个看起来合理的假数字比填 0 更糟**，这一点与
    // MemoryStats::live_buffer_count 的处理是同一个判断。
    m_caps.max_binding_tier = 0;
    m_caps.resource_binding_tier3 = false;

    // ── 【抽象缺陷 2】描述符容量：Vulkan 不是一个数字
    //
    // D3D12 的说法是"堆里能放多少个描述符"（我们自己的分配器是 2048）。
    // Vulkan 的限制是按 **set × binding 类型 × stage** 给出的：
    //   maxDescriptorSetSampledImages
    //   maxDescriptorSetUniformBuffers
    //   maxPerStageDescriptorSamplers
    //   …
    // 没有一个"总量"上限可以直接对应过来。
    //
    // 同样先记下来。这里取一个保守的下界（各类型里最小的那个），
    // 让"打算分配多少描述符"的上层至少不会乐观过头。
    m_caps.max_sampled_descriptors = (std::min)(props.limits.maxDescriptorSetSampledImages,
                                                props.limits.maxPerStageDescriptorSampledImages);
    m_caps.max_cbv_srv_uav_descriptors = (std::min)(props.limits.maxDescriptorSetUniformBuffers,
                                                    props.limits.maxDescriptorSetStorageBuffers);

    // ── 【P1c：`timeline_fence` 已删除】────────────────────────────
    //
    // 这个字段曾经在两个后端上都报 true，而 `Device::CreateFence` 在两个
    // 后端上都是 NotImplemented —— 于是一条"硬件有"的能力被误当成
    // "渲染层能用"。P1c 把假能力字段与未实现接口一起删除了；
    // 将来做用户级 fence 时，按 B2 四件套（契约/两后端实现/判据/注入）
    // 一次引入，并且能力字段与接口必须同一次提交出现。

    m_caps.raytracing = false;  // 下面的扩展扫描会覆盖
    m_caps.mesh_shader = false;  // 同上

    // ── enhanced_barriers：查询，不假设 ──────────────────────────
    //
    // 【这里修过一次"一个后端查询、另一个假设"的缺陷】
    // 第一版我写的是 `m_caps.enhanced_barriers = true;`，理由充分：
    // 上面 CreateLogicalDevice 已经强制启用了 synchronization2，
    // 设备创建成功就说明它可用。
    //
    // 那个推理没错，但**与 D3D12 侧不对称**：D3D12 是用
    // CheckFeatureSupport(OPTIONS12) 查出来的。同一个字段，
    // 一个后端查询、另一个后端假设 —— 于是对照表里两个 1 看起来一致，
    // 实际上一个是探测结果、一个是写死的常量。
    //
    // 危害在于：如果哪天 Vulkan 侧的 synchronization2 变成可选
    // （比如为了兼容更老的设备），这个 true 不会跟着变，
    // 而 DeviceCaps 的整个意义就是"如实反映运行期能力"。
    // 一个写死的 true 让这个字段失去了意义，同时看起来完全正常。
    //
    // 【正确的做法】用 vkGetPhysicalDeviceFeatures2 查 synchronization2，
    // 走与 mesh_shader / raytracing 同样的"查询"路径。
    {
        VkPhysicalDeviceVulkan13Features features13{};
        features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

        VkPhysicalDeviceFeatures2 features2{};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = &features13;
        vkGetPhysicalDeviceFeatures2(m_physical_device, &features2);

        m_caps.enhanced_barriers = (features13.synchronization2 == VK_TRUE);
    }
    m_caps.max_descriptor_sets = props.limits.maxBoundDescriptorSets;
    m_caps.max_push_constant_size = props.limits.maxPushConstantsSize;
    m_caps.min_uniform_buffer_alignment = props.limits.minUniformBufferOffsetAlignment;
    m_caps.frames_in_flight = desc.frames_in_flight;

    // 设备扩展里查特性（比上面那个占位判断可靠）
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(m_physical_device, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> exts(ext_count);
    if (ext_count > 0)
    {
        vkEnumerateDeviceExtensionProperties(m_physical_device, nullptr, &ext_count, exts.data());
    }
    for (const VkExtensionProperties& e : exts)
    {
        const std::string name = e.extensionName;
        if (name == "VK_EXT_mesh_shader")
        {
            m_caps.mesh_shader = true;
        }
        if (name == "VK_KHR_ray_tracing_pipeline")
        {
            m_caps.raytracing = true;
        }
    }

    // bindless：先按驱动是否支持 descriptor indexing 判断。
    //
    // 【注意：这与 D3D12 的 Binding Tier 3 不是同一个东西，见上面的说明】
    // 所以两个后端给出的 bindless=true 含义不同 —— 上层不能假定
    // "bindless 为真就能用无界数组"在两个后端上等价。这一点是
    // 抽象层尚未解决的问题，记在这里而不是假装它不存在。
    m_caps.bindless = false;
    for (const VkExtensionProperties& e : exts)
    {
        if (std::strcmp(e.extensionName, "VK_EXT_descriptor_indexing") == 0)
        {
            m_caps.bindless = true;
            break;
        }
    }
    // Vulkan 1.2 起 descriptor indexing 的部分能力进了核心，
    // 扩展列表里可能不再出现它。
    m_caps.bindless = m_caps.bindless || (props.apiVersion >= VK_API_VERSION_1_2);

    std::fprintf(stderr,
                 "[RHI][Vulkan] caps: %s  vram=%.2f GiB  maxSets=%u  pushConst=%u  "
                 "uboAlign=%llu  bindless=%s\n",
                 m_caps.adapter_name,
                 static_cast<double>(m_caps.dedicated_video_memory) / (1024.0 * 1024.0 * 1024.0),
                 m_caps.max_descriptor_sets,
                 m_caps.max_push_constant_size,
                 static_cast<unsigned long long>(m_caps.min_uniform_buffer_alignment),
                 m_caps.bindless ? "yes" : "no");
}

// ─────────────────────────────────────────────────────────────────────
// 生命周期
// ─────────────────────────────────────────────────────────────────────
Device* VulkanDevice::CreateInstance(const DeviceDesc& desc)
{
    auto device = std::unique_ptr<VulkanDevice>(new VulkanDevice());

    // ⓪ 线程归属**不需要在这里做** —— 它是 `m_render_owner` 的默认成员
    //    初始化器，上面那行 `new` 已经跑过了。理由与 D3D12 侧逐字相同：
    //    写成初始化器是为了让"忘了记所有者"这个状态在结构上不存在。

    if (!device->CreateVulkanInstance(desc))
    {
        return nullptr;
    }
    if (!device->SetupDebugMessenger(desc))
    {
        return nullptr;
    }
    if (!device->PickPhysicalDevice(desc))
    {
        return nullptr;
    }
    if (!device->CreateLogicalDevice(desc))
    {
        return nullptr;
    }

    // 帧槽（命令池 / 命令缓冲 / fence / 信号量）在创建设备时就建好，
    // 而不是等第一次 BeginFrame —— 因为"第一次 BeginFrame 时才失败"
    // 会把一个初始化问题伪装成一个帧循环问题。
    if (!device->CreateFrameSlots())
    {
        return nullptr;
    }

    device->FillCaps(desc);

    // 【还没实现的部分要说清楚，而且措辞必须随进度更新】
    //
    // 一句过时的 NOTE 比没有更糟 —— 它会让人以为能用的东西不能用
    // （或者反过来）。所以每次新增实现都要回来改这一行。
    //
    // 这一行的历史：
    //   设备创建           -> 加交换链 + 帧生命周期
    //   加采样器           -> 加缓冲 / 着色器 / 管线 / 命令录制
    //   加 BindGroup       -> 从 NOT implemented 里去掉 bind groups
    //   加 CreateTexture   -> 去掉 textures 与 readback；
    //                         加上"顶点/索引缓冲绑定"
    //   加 Transition(buffer) + CopyBuffer
    //                      -> 去掉"buffer transitions"与"buffer-to-buffer copy"
    //   加调试命名 + 调试标记（本轮）
    //                      -> 去掉"debug markers"，**并发现它还多写了一条**
    //
    // 【上一次它就说错了一句】它把 CopyTextureToBuffer（回读）列在
    // NOT implemented 里，而那个功能早已实现并且 triangle 探针在用。
    // 一条把"能用"说成"不能用"的注释，与把"不能用"说成"能用"一样有害 ——
    // 两者都让读的人做出错误决定。
    //
    // 【而它这次又错了，错得更多 —— 这才是值得记下来的部分】
    // 本轮加完调试标记之后，这一行写着三项：
    //     user-level fences, standalone clear outside a pass, debug markers
    // 而按下面这条纪律去查，真实剩下的只有**一项**：
    //     grep NotImplemented vulkan/*.cpp   ->  只有 CreateFence 一处
    // 也就是说 "standalone clear outside a pass"（ClearRenderTarget /
    // ClearDepth，早已实现在 vulkan_command_list.cpp）与 "debug markers"
    // 都是**假的未实现项**。
    //
    // 【教训不是"下次记得改"，而是"靠自觉同步的说明必然不同步"】
    // 上面那条纪律本身是对的：唯一的事实来源是 grep 的结果，不是这段文字。
    // 但把这句话写在注释里并不能阻止它第三次出错 —— 前两次也没有。
    // 所以现在多了一条**机械检查**：验收脚本会数这一行里
    // "NOT implemented = N item" 的 N，和 vulkan 目录下
    // NotImplemented( 的真实调用点数比对，不相等就报错。
    //   **一个必须靠人记住的规矩，等于没有规矩。**
    //
    // 【因此这一行的格式是有约束的，改它的时候要连格式一起守】
    //   "NOT implemented = <N> item(s): ..." —— N 必须可以被机器读出来。
    std::fprintf(stderr,
                 "[RHI][Vulkan] NOTE: implemented = device, swapchain, frame lifecycle, command "
                 "recording (begin/end/transition for textures AND buffers/render targets/draw/"
                 "draw-indexed), buffers (incl. staging upload with a post-upload availability "
                 "barrier), buffer-to-buffer copy, vertex+index binding, textures (incl. staging "
                 "upload and creation-time layout), shaders, pipeline layouts, pipelines, bind "
                 "groups, samplers, render-target readback, standalone clear outside a pass, push "
                 "constants, debug naming, debug markers. "
                 "NOT implemented = 0 item(s).\n");
    // 【P1c：唯一那一项（用户级 fence）已随公共接口一起删除】
    // 帧内部 fence（frame slot 的 in_flight、一次性提交的 one_time_fence）
    // **两个后端都实现了**，帧循环依赖它们；被删的是"公共层没有
    // Signal/Wait、两个后端都是 NotImplemented"的那一块假接口。
    // 将来实现用户级 fence 时，这条 NOTE 的 N 会从 0 变回 1 —— 而那一次
    // 必须是"能力字段 + 接口 + 两后端实现"同一次提交。

    return device.release();
}

VulkanDevice::~VulkanDevice()
{
    DestroyVulkanObjects();
}

void VulkanDevice::DestroyVulkanObjects()
{
    // 销毁顺序与创建顺序**严格相反**。Vulkan 的父子关系比 D3D12 严格：
    // 销毁一个还被引用的对象是未定义行为，而校验层会报出来。
    //
    // ── 顺序（每一步都依赖后一步还活着）──────────────────────────
    //   ① 等设备空闲      —— 否则可能正在用即将释放的对象
    //   ② 交换链          —— 它引用 surface 与 device
    //   ③ 帧槽            —— 命令池 / fence / 信号量
    //   ④ device
    //   ⑤ debug messenger —— 它挂在 instance 上
    //   ⑥ instance
    //
    // 【① 为什么必须在最前面】vkDeviceWaitIdle 只能在 device 还活着时调。
    // 放在后面就晚了 —— 那时可能已经有对象被释放，而 GPU 还在用它们。
    if (m_device == VK_NULL_HANDLE)
    {
        // device 都没建起来，只需要清理 instance 层的东西。
        if (m_instance != VK_NULL_HANDLE)
        {
            vkDestroyInstance(m_instance, nullptr);
            m_instance = VK_NULL_HANDLE;
        }
        return;
    }

    WaitIdle();

    // 【D09：GPU 已排空 —— 从这里往下不再要求归属线程】
    // 与 D3D12 侧对应（那里在 WaitIdle/DrainQueue 之后）。
    m_render_stopped = true;

    // ② 交换链（每个都要走完整的销毁序列 —— 视图要销毁、图像不能销毁）
    for (uint32_t i = 0; i < m_swap_chains.size(); ++i)
    {
        DestroySwapChainInternal(i);
    }
    m_swap_chains.clear();

    // ③ 帧槽
    DestroyFrameSlots();

    // ④ 资源池
    //
    // 【为什么必须逐个清空，不能只 Destroy(m_device)】
    // Vulkan 的对象模型是**显式父子**的：销毁一个还有子对象的设备是
    // 未定义行为，而校验层会报 VUID-vkDestroyDevice-device-05137
    // 并逐一列出没销毁的对象。
    //
    // D3D12 那边没有这个问题（ComPtr 的引用计数会随设备一起释放），
    // 所以这一整块是 **Vulkan 特有的收尾负担** —— 而它也是最容易忘的：
    // 忘了的表现是"程序退出时报一堆对象泄漏"，在开发期很容易被当成噪音。
    //
    // 【顺序：先依赖者，后被依赖者】与创建顺序相反：
    //   缓冲 / 纹理 / 采样器  -> 不依赖别的
    //   着色器                -> 不依赖别的（PSO 建好之后就不再引用它）
    //   管线                  -> 引用 pipeline layout
    //   管线布局              -> 引用 descriptor set layout
    m_buffers.ForEachAlive(
        [this](BufferHandle h, const VulkanBufferEntry&)
        {
            Destroy(h);
        });
    m_textures.ForEachAlive(
        [this](TextureHandle h, const TextureMapEntry&)
        {
            Destroy(h);
        });
    m_samplers.ForEachAlive(
        [this](SamplerHandle h, const SamplerEntry&)
        {
            Destroy(h);
        });
    m_shaders.ForEachAlive(
        [this](ShaderHandle h, const VulkanShaderEntry&)
        {
            Destroy(h);
        });
    m_pipelines.ForEachAlive(
        [this](PipelineHandle h, const VulkanPipelineEntry&)
        {
            Destroy(h);
        });
    m_pipeline_layouts.ForEachAlive(
        [this](PipelineLayoutHandle h, const VulkanPipelineLayoutEntry&)
        {
            Destroy(h);
        });

    // 【BindGroup 之前漏在这里 —— 因为在此之前从没有探针在退出前建过它们】
    // 这一整块是"只在真正跑到那条路径时才会暴露"的收尾负担：
    // 三角形探针的管线布局是空的（0 个 set），所以从来没建过 BindGroup，
    // 于是这份清单漏了它也不会有人发现。立方体探针一建 BindGroup +
    // 走到 vkDestroyDevice，校验层立刻报 VUID-vkDestroyDevice-device-05137。
    //
    // **一张"该销毁哪些东西"的清单，如果从来没有被完整执行过，
    //   它与一张不完整的清单看起来完全一样。**
    // 顺序：描述符集 -> 描述符池（池持有集）。
    m_bind_groups.ForEachAlive(
        [this](BindGroupHandle h, const VulkanBindGroupEntry&)
        {
            Destroy(h);
        });

    m_buffers.Clear();
    m_textures.Clear();
    m_samplers.Clear();
    m_shaders.Clear();
    m_pipelines.Clear();
    m_pipeline_layouts.Clear();
    m_bind_groups.Clear();

    // 描述符池：必须在所有 BindGroup（= 描述符集）销毁之后。
    if (m_descriptor_pool != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(m_device, m_descriptor_pool, nullptr);
        m_descriptor_pool = VK_NULL_HANDLE;
    }

    // 一次性提交用的池与 fence。
    // 【它们必须在所有提交都完成之后销毁】上面第 ① 步已经 WaitIdle 过，
    // 所以这里安全。fence 与命令池都是 device 的子对象，漏掉同样是 05137。
    if (m_one_time_fence != VK_NULL_HANDLE)
    {
        vkDestroyFence(m_device, m_one_time_fence, nullptr);
        m_one_time_fence = VK_NULL_HANDLE;
    }
    if (m_one_time_pool != VK_NULL_HANDLE)
    {
        vkDestroyCommandPool(m_device, m_one_time_pool, nullptr);
        m_one_time_pool = VK_NULL_HANDLE;
    }

    // ⑤ device
    vkDestroyDevice(m_device, nullptr);
    m_device = VK_NULL_HANDLE;

    // ⑤ 调试回调（它挂在 instance 上，所以必须在 instance 之前销毁）
    if (m_debug_messenger != VK_NULL_HANDLE && m_instance != VK_NULL_HANDLE)
    {
        auto destroy_fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(m_instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy_fn != nullptr)
        {
            destroy_fn(m_instance, m_debug_messenger, nullptr);
        }
        m_debug_messenger = VK_NULL_HANDLE;
    }

    // ⑥ instance
    if (m_instance != VK_NULL_HANDLE)
    {
        vkDestroyInstance(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }
}

void VulkanDevice::EnumerateAdapters()
{
    // 建一个临时 instance 只是为了枚举 —— Vulkan 的枚举接口都挂在
    // instance（或 physical device）上，没有"无 instance 枚举"的说法。
    // 这是与 DXGI 的一处差异：DXGIFactory 可以独立创建。
    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Daedalus Adapter Enumeration";
    app_info.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo create_info{};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app_info;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] cannot enumerate: vkCreateInstance failed\n");
        return;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::fprintf(stderr, "[RHI][Vulkan] %u physical device(s):\n", count);
    if (count > 0)
    {
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(instance, &count, devices.data());
        for (uint32_t i = 0; i < count; ++i)
        {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(devices[i], &props);
            std::fprintf(stderr,
                         "    [%u] %-40s type=%-9s api=%u.%u driver=%u\n",
                         i,
                         props.deviceName,
                         DeviceTypeName(props.deviceType),
                         VK_API_VERSION_MAJOR(props.apiVersion),
                         VK_API_VERSION_MINOR(props.apiVersion),
                         props.driverVersion);
        }
    }

    vkDestroyInstance(instance, nullptr);
}

// ─────────────────────────────────────────────────────────────────────
// 尚未实现的接口
//
// 【为什么每一个都要有函数体，而不是"以后再写"】
//
// Device 是纯抽象基类 —— 不实现全部纯虚函数就无法实例化。那是**对的**：
// 一个"什么都不能做"的设备对象是个陷阱。
//
// 但函数体的内容很关键。这里每个都走 NotImplemented()：
//   * 留空（只 return {}）的后果是"调用后什么都没发生"，
//     而"什么都没发生"与"调用了但没效果"在上层看来完全一样。
//   * 报错至少让失败有一个位置。
//
// 【这与 D3D12 侧早期用 Daedalus_NOT_IMPL 是同一个判断】
// 那是这个项目最早的一条纪律：静默的空实现会让上层"看起来在工作"，
// 而那种错误比一个明确的失败难查得多。
//
// 【为什么不用抛异常】Device::Create 的约定是"失败返回 nullptr，
// 不抛异常"。渲染路径上抛异常会把错误处理的责任推给每一层调用者，
// 而这个引擎的选择是"报错 + 返回可检查的空值"（见 GetBufferInfo 的说明）。
// ─────────────────────────────────────────────────────────────────────
void VulkanDevice::NotImplemented(const char* what) const
{
    std::fprintf(stderr,
                 "[RHI][Vulkan] NOT IMPLEMENTED yet: %s (device creation + samplers work; "
                 "the rest of the backend does not)\n",
                 what);
}

// 【"没有可释放的东西"与"未实现"必须分开说】
//
// 这一节修的是一个措辞缺陷，但它反映的是**状态报告的可信度**问题：
//
//   CreateSampler 是真实现的（它登记 desc 并分配池槽位），
//   而 Destroy(SamplerHandle) 原来打印 "NOT IMPLEMENTED"。
//   于是出现"创建成功了、销毁时告诉你没实现"—— 一个自相矛盾的信号。
//   上层读到它只会得出一个结论：这个后端的销毁路径整个不可信。
//
// 而实际上"销毁采样器"确实**无事可做**（VkSampler 还没创建，
// 描述符集落地后才会有需要 vkDestroySampler 的对象）。
// "无事可做"与"没实现"是两件事，混在一起说会让真正未实现的那些
// 报错失去信息量。
void VulkanDevice::NotCreatedYet(const char* what) const
{
    std::fprintf(stderr,
                 "[RHI][Vulkan] %s: nothing to release -- this backend has not created any of "
                 "these yet (see the Create* counterpart)\n",
                 what);
}

uint32_t VulkanDevice::GetFrameIndex() const
{
    // 【为什么这里是 m_frame_index 而不是常量 0】
    // 公共契约（device.hpp）写的是 `[0, frames_in_flight)` 的轮转值，
    // 而上层 `EngineRenderContext::RenderOnce` 正拿它索引 per-slot 数组
    // （每帧常量缓冲 / BindGroup / 帧包槽）。返回 0 会让 Vulkan 上所有帧
    // 都命中 0 号槽 —— 它**看起来**能跑（槽 0 的数据每帧被重写，
    // 单线程/低负载下像素仍然正确），但"帧槽轮转"这个契约是假的，
    // 而契约是"两个后端逐字节相同"这条验收链的一环。
    //
    // 【为什么以前会写成 0】当时的理由是"纯记账值，给个真值没有坏处"，
    // 但真正发生的是：**一个后端违反了公共契约，而没有任何检查会失败**。
    // 这正是 D24 那一类"检查在骗人"的形态 —— 不返回真值不是简化，
    // 是让上层按 slot 索引的代码在 Vulkan 上静默退化。
    return m_frame_index;
}

// 【帧生命周期与交换链已移到 vulkan_swapchain.cpp】
//
// 它们不是"设备创建"的一部分，而是"呈现路径"——两者需要的
// 知识完全不同（前者是 instance/device 的选择，后者是同步与
// 窗口系统集成）。放在一个文件里会得到一份没人读得完的实现。
//
// 移走的：BeginFrame / EndFrame / WaitIdle / CreateSwapChain /
//         DestroySwapChain / ResizeSwapChain / GetCurrentBackBuffer /
//         GetTextureInfo / SetResourceState
//
// 留在本文件的：设备创建与能力查询。

// 【P1c：`CreateFence` / `Destroy(FenceHandle)` 已删除】
// 它们唯一的职责是打印 NotImplemented / NotCreatedYet —— 而公共层既没有
// SignalFence 也没有 WaitFence，拿到句柄也无法使用。按 B4 删除，
// 将来与这两个操作 + `DeviceCaps` 能力位一起按 B2 四件套引入。

// 【本文件已不再包含缓冲 / 管线 / 纹理 / BindGroup 的实现，它们分到了各自的文件】
//   vulkan_buffer.cpp     CreateBuffer / GetBufferInfo / Map / Unmap /
//                         QueryTextureCopyRequirements / Destroy(buffer)
//   vulkan_texture.cpp    CreateTexture / Destroy(texture)
//   vulkan_upload.cpp     一次性提交（staging 上传、创建期布局转换）
//   vulkan_pipeline.cpp   CreateShader / CreatePipelineLayout /
//                         CreateRenderPipeline / 对应的 Destroy
//   vulkan_bind_group.cpp CreateBindGroup / GetBindGroupEntry / Destroy
//
// 分出去的理由不是"文件太长"，而是**每一组内部有一个共同的主题**：
//   缓冲：资源与内存分开管理带来的全部后果
//   纹理：资源 + 内存 + 视图 + 初始布局四件事，比 D3D12 多三件
//   上传：不属于任何"帧"的 GPU 工作
//   管线：把抽象层的绑定模型翻译成 Vulkan 的形状
// 主题相同的代码放在一起，读的人才能一次看懂一件事。

// GetTextureInfo 与 SetResourceState 已移到 vulkan_swapchain.cpp ——
// 它们要读交换链的尺寸与呈现路径。

// 【P1c：这一组"资源销毁"已不存在】
// 它原来只有 `Destroy(FenceHandle)` 一个函数，职责是打印"没有可释放的"。
// 用户级 fence 从公共接口删除后，本文件不再有任何 Destroy 重载 ——
// 着色器/管线/布局/BindGroup/纹理的销毁都在各自的文件里（见上面清单）。
// 不要为了"对称"再在这里放一个空实现：空实现会让"销毁成功"看起来像真的。

// 【采样器的 Create / Destroy / SetObjectName 已移到 vulkan_sampler.cpp】
//
// 它不是"被挪走"，是"终于有资格单独一个文件"：在 VkSampler 真的
// 创建出来之前，这一组只有三行登记代码；现在它有四张翻译表、
// 一次设备特性检查、和一个真的 GPU 对象。主题变实了，位置就该跟着变。
//
// GetCommandList 已移到 vulkan_swapchain.cpp —— 它依赖帧槽
// （命令缓冲住在那里面），而那属于帧生命周期。

Device::MemoryStats VulkanDevice::GetMemoryStats() const
{
    MemoryStats stats;

    // 【这三个计数从前是硬编码 0，而这个注释说"确实是 0" —— 那是过期的】
    //
    // 原文写的是：
    //     stats.live_buffer_count  = 0;  // 缓冲池尚未实现，所以确实是 0
    //     stats.live_texture_count = 0;  // 同上
    //
    // 那句话在写下的当时是对的。但**缓冲池与纹理池此后都实现了**，
    // 而这两行没有跟着改 —— 于是它们变成了一条谎：句柄池里明明有活的
    // 缓冲与纹理，查询却报 0。
    //
    // 【它是被什么抓到的】--render-pass-probe 上双后端的那一次。
    // 那条探针断言 "live_*_count is non-zero while resources exist"，
    // 在 D3D12 上一直通过，在 Vulkan 上第一次跑就失败：
    //     before destroy: live_buffers=0 live_textures=0
    // 而那时池里确实有 2 个缓冲、2 张纹理。
    //
    // **探针是对的，后端是错的** —— 这正是"同一段上层代码跑第二个后端"
    // 该有的样子。
    //
    // 【口径与 D3D12 侧一致】后备缓冲也住在纹理池里，所以
    // live_texture_count 包含交换链的那 3 张。两边口径一致，
    // 探针那句"恰好剩下 3 张后备缓冲"才能同时成立。
    stats.live_buffer_count = m_buffers.live_count();
    stats.live_texture_count = m_textures.live_count();
    stats.live_sampler_count = m_samplers.live_count();

    // 【pending_retire_count 仍然是 0，而这个 0 是诚实的】
    // Vulkan 侧还没有退役队列（见 Destroy 路径里的 WaitIdle 说明），
    // 所有销毁都是立即的，所以"待回收对象数"确实是 0。
    // 这与上面两个的区别是：那两处是"该有值却写死 0"，
    // 这里是"确实没有待回收的东西"。**同样是 0，值得分开说。**
    stats.pending_retire_count = 0;
    return stats;
}

// ─────────────────────────────────────────────────────────────────────
// 调试命名
// ─────────────────────────────────────────────────────────────────────
//
// 【这一节修的是一个跨后端分歧，而不只是"补上没写的函数"】
//
// 原始状态：
//   * 公共层的 Device::SetObjectName 有三个重载，两个后端全是桩，
//     而且**全仓库零调用点**。
//   * 与此同时，每个 Create* 都已经把名字存进了池条目
//     （entry.name = desc.debug_name ? ... : "<unnamed buffer>"）。
//   * D3D12 在创建时就把 entry.name 交给 ID3D12Object::SetName 了。
//   * Vulkan **没有任何一处**把 entry.name 交给 vkSetDebugUtilsObjectNameEXT ——
//     唯一的转发点写在 SetObjectName(sampler) 里，而那个函数没人调。
//
// 净结果：同一个 desc.debug_name，在 D3D12 上是一个有名字的对象，
// 在 Vulkan 上是一个**匿名对象，而名字就躺在内存里没人用**。
// 抓一份 Vulkan 的 RenderDoc 帧，每个缓冲、纹理、管线都叫 unnamed。
//
// 【为什么这件事值得当成缺陷而不是"待办"】
// 因为它的症状是"两个后端表现不一致"，而不是"功能缺失"。
// 功能缺失会有人报错；不一致不会 —— 它只是让调试变难，
// 而"调试变难"是最不容易被归因到具体某一行代码的那类问题。

void VulkanDevice::ApplyObjectName(VkObjectType type,
                                   uint64_t handle,
                                   const std::string& name) const
{
    // 【三条早退，分别对应三种"没有名字可给"】
    // 把三条写在一起的价值在于：读这一处就能知道"名字最终没生效"
    // 一共有几种可能，而不是在六个调用点各猜一次。
    if (m_set_object_name_fn == nullptr)
    {
        // 没启用 VK_EXT_debug_utils（通常是没装校验层）。
        // **这不是错误，也不该报错** —— 名字的用途只是让人看懂抓帧。
        return;
    }
    if (handle == 0)
    {
        // 对象还没创建出来。调用点不该走到这里，但真走到了也不该崩。
        return;
    }
    if (name.empty())
    {
        return;
    }

    VkDebugUtilsObjectNameInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    info.objectType = type;
    // 【objectHandle 是 uint64_t，而不是 VkBuffer/VkImage】
    // 这是这个 API 唯一的"类型擦除"处：它靠 objectType 参数
    // 重新解释这个整数。所以**objectType 传错不会编译报错，只会
    // 让校验层报一句"Invalid VkXxx Object"** —— 而如果没装校验层，
    // 连那句话都没有，调试工具里只会看到一个匿名的别的东西。
    //
    // 非 dispatchable 句柄（VkBuffer/VkImage/VkPipeline…）在 64 位下
    // 本身就是指针，所以这个 reinterpret_cast 是标准做法。
    info.objectHandle = handle;
    info.pObjectName = name.c_str();
    m_set_object_name_fn(m_device, &info);
}

void VulkanDevice::SetObjectName(BufferHandle handle, const char* name)
{
    VulkanBufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetObjectName(buffer): invalid handle\n");
        return;
    }
    // 【先改条目，再转发】
    // 顺序反过来的话，一旦将来有人把 ApplyObjectName 改成异步的
    // （比如攒到帧末统一提交），条目里的名字和实际生效的名字就会不同步。
    // 让"记录"先于"对外生效"是一条便宜且永远成立的规则。
    entry->name = name ? name : "";
    ApplyObjectName(VK_OBJECT_TYPE_BUFFER, reinterpret_cast<uint64_t>(entry->buffer), entry->name);
}

void VulkanDevice::SetObjectName(TextureHandle handle, const char* name)
{
    TextureMapEntry* tex = m_textures.Get(handle);
    if (tex == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetObjectName(texture): invalid handle\n");
        return;
    }
    tex->name = name ? name : "";
    ApplyObjectName(VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(tex->image), tex->name);
}

void VulkanDevice::SetObjectName(PipelineHandle handle, const char* name)
{
    VulkanPipelineEntry* entry = m_pipelines.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][Vulkan] SetObjectName(pipeline): invalid handle\n");
        return;
    }
    entry->name = name ? name : "";
    ApplyObjectName(
        VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<uint64_t>(entry->pipeline), entry->name);
}

// ─────────────────────────────────────────────────────────────────────
// 调试标记
// ─────────────────────────────────────────────────────────────────────
//
// 【它与命名是同一件事的两半，值得放在一起读】
//   命名  回答"这个对象是什么"      —— 抓帧时看资源列表
//   标记  回答"这段时间在干什么"    —— 抓帧时看 pass 列表
// 两者都只在装了调试工具时有意义，两者的函数指针都可能是 nullptr，
// 所以两者都遵循"判空收在一处、调用方只表达意图"的写法。
bool VulkanDevice::BeginDebugLabel(VkCommandBuffer buffer, const char* name) const
{
    if (m_cmd_begin_label_fn == nullptr || buffer == VK_NULL_HANDLE || name == nullptr)
    {
        return false;
    }

    VkDebugUtilsLabelEXT label{};
    label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    label.pLabelName = name;
    // 颜色：RGBA。这里给一个中性的青色，只为在 RenderDoc 的
    // 时间轴上比默认灰色好认。**它不是语义信息**，
    // 所以不值得为它设计一套"按 pass 类型配色"的规则。
    label.color[0] = 0.2f;
    label.color[1] = 0.7f;
    label.color[2] = 0.9f;
    label.color[3] = 1.0f;

    m_cmd_begin_label_fn(buffer, &label);
    return true;
}

bool VulkanDevice::EndDebugLabel(VkCommandBuffer buffer) const
{
    if (m_cmd_end_label_fn == nullptr || buffer == VK_NULL_HANDLE)
    {
        return false;
    }
    m_cmd_end_label_fn(buffer);
    return true;
}

// CreateSampler 已移到 vulkan_sampler.cpp —— 见那里的说明。

// ─────────────────────────────────────────────────────────────────────
// 注册
// ─────────────────────────────────────────────────────────────────────
namespace
{
// 【P1c / C3】无设备适配器枚举。
// Vulkan 的枚举接口挂在 instance 上，所以这里临时建一个最小 instance，
// 枚举完立即销毁。与 `VulkanDevice::EnumerateAdapters()`（成员、只打印）
// 共用同一套步骤，但返回公共结构。
uint32_t EnumerateVulkanAdapterInfos(AdapterInfo* out, uint32_t capacity)
{
    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Daedalus Adapter Enumeration";
    app_info.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo create_info{};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app_info;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS)
    {
        std::fprintf(stderr, "[RHI][Vulkan] EnumerateAdapters: vkCreateInstance failed\n");
        return 0;
    }

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0)
    {
        vkDestroyInstance(instance, nullptr);
        return 0;
    }

    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(instance, &count, devices.data()) != VK_SUCCESS)
    {
        vkDestroyInstance(instance, nullptr);
        return 0;
    }

    for (uint32_t i = 0; i < count; ++i)
    {
        if (out == nullptr || i >= capacity)
        {
            continue;
        }
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(devices[i], &props);

        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(devices[i], &memory);
        uint64_t local = 0;
        for (uint32_t h = 0; h < memory.memoryHeapCount; ++h)
        {
            if ((memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
            {
                local += memory.memoryHeaps[h].size;
            }
        }

        AdapterInfo& info = out[i];
        info = AdapterInfo{};
        info.index = i;
        std::snprintf(info.name, sizeof(info.name), "%s", props.deviceName);
        info.vendor_id = props.vendorID;
        info.device_id = props.deviceID;
        info.dedicated_video_memory = local;
        info.is_software = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        info.is_valid = info.name[0] != '\0';
    }

    vkDestroyInstance(instance, nullptr);
    return count;
}
}  // namespace

void Backend::RegisterVulkan()
{
    Device::RegisterBackend(BackendApi::Vulkan, "Vulkan", &VulkanDevice::CreateInstance);
    Device::RegisterAdapterEnumerator(BackendApi::Vulkan, &EnumerateVulkanAdapterInfos);
}

ShaderBytecodeFormat VulkanDevice::GetShaderBytecodeFormat() const
{
    // 【P1c / C6】Vulkan 构建产出 SPIR-V（glslang / dxc -spirv）。
    return ShaderBytecodeFormat::SPIRV;
}

}  // namespace Daedalus::RHI
