#pragma once
//
// Vulkan 设备 —— 后端私有头
//
// 【这个文件属于 rhi/vulkan/，因此不受"公共层不得出现后端类型"的约束】
// 边界检查脚本把 rhi/ 下 d3d12/ 与 vulkan/ 之外的 .hpp/.cpp 当作公共层。
// 这条划分不是形式上的：它让"抽象层"与"后端实现"的边界落在
// 构建期就能强制的地方，而不是靠自觉。
//
// 【为什么这个后端先做设备创建，而不是先做画三角形】
//
// 因为"能不能创建设备并如实报告能力"是后面所有工作的地基，
// 而且它立刻能回答一个最有价值的问题：
//   **DeviceCaps 这套描述，Vulkan 能不能填满？**
//
// 如果填不满（例如 max_binding_tier 这种 D3D12 专有概念），
// 那就说明抽象层的某个字段是后端专有的 —— 那是一个必须在
// 写更多代码之前发现的接口缺陷。等画完三角形再发现，
// 改的就不只是接口，还有两个后端和所有调用点。
//
#include "runtime/core/thread/thread_id.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/resource_pool.hpp"

#include <vulkan/vulkan.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Daedalus::RHI
{

class VulkanDevice final : public Device
{
public:
    VulkanDevice() = default;
    ~VulkanDevice() override;

    // 工厂：由 RegisterVulkan() 注册进后端表。
    // 成功返回非空；失败返回 nullptr 并已打印原因（不抛异常，
    // 与 Device::Create 的约定一致：上层拿 nullptr 判断失败）。
    static Device* CreateInstance(const DeviceDesc& desc);

    BackendApi GetBackendApi() const override
    {
        return BackendApi::Vulkan;
    }
    const DeviceCaps& GetCaps() const override
    {
        return m_caps;
    }

    // ── 初始化：按 Vulkan 的规定顺序分步 ─────────────────────────
    //
    // 顺序不是随意的，每一步依赖前一步的产物：
    //   instance        （只需要 application info + 扩展列表）
    //   -> 校验层与调试回调（要 instance 才能挂）
    //   -> 物理设备枚举与挑选（要 instance）
    //   -> 队列族查询        （要物理设备）
    //   -> 逻辑设备          （要物理设备 + 队列族下标）
    //   -> 队列句柄          （要逻辑设备）
    //
    // 【为什么拆成多个小函数而不是一个巨大的 Initialize】
    // 因为失败点必须能定位。一个 500 行的 Initialize 在返回 false 时
    // 只说"设备创建失败"，而 Vulkan 有太多原因会导致这句话：
    // 没装驱动、缺扩展、缺校验层、队列族不匹配……拆开之后每个函数
    // 只可能因为一类原因失败，报错信息自然就具体了。
    //
    // 【名字里的 "Vulkan" 不是啰嗦 —— 它避免了一次真实的冲突】
    // 静态工厂按 Device::BackendFactory 的签名必须叫 CreateInstance
    // （返回 Device*）。而"创建 VkInstance"这一步如果也叫 CreateInstance，
    // 两者只差返回类型 —— C++ 不允许这样重载，报错是
    //   "cannot overload static and non-static member functions with
    //    the same parameter types"
    // 那句话不会提示"你该改个名字"。
    bool CreateVulkanInstance(const DeviceDesc& desc);
    bool SetupDebugMessenger(const DeviceDesc& desc);
    bool PickPhysicalDevice(const DeviceDesc& desc);
    bool CreateLogicalDevice(const DeviceDesc& desc);
    void FillCaps(const DeviceDesc& desc);

    // ── 尚未实现的部分：显式报错，不静默 ─────────────────────────
    //
    // 【为什么这些要有函数体，而不是留空】
    // Device 是纯抽象基类，不实现就无法实例化 —— 那是对的：
    // 一个"什么都不能做"的设备对象是个陷阱。
    //
    // 但这些函数体的存在方式很重要：**每个都打印一条明确的
    // "not implemented on Vulkan yet"**。留空的后果是上层调用后
    // 什么都没发生，而"什么都没发生"与"调用了但没效果"无法区分。
    // 这与 D3D12 侧早期用 Daedalus_NOT_IMPL 的处理是同一个判断。
    // 【两个函数，两种含义 —— 这一组措辞本身是缺陷 11 的修复】
    //   NotImplemented    这个功能还没做
    //   NotCreatedYet     功能做了，但**这个后端还没有创建过这类对象**，
    //                     所以确实没有东西可以释放 / 命名
    //
    // 混在一起说会让真正未实现的报错失去信息量。原来的症状是
    // "CreateSampler 成功了、Destroy 却打印 NOT IMPLEMENTED" ——
    // 一个自相矛盾的信号，读到它的人只能得出
    // "这个后端的销毁路径整个不可信"这个（错误的）结论。
    void NotImplemented(const char* what) const;
    void NotCreatedYet(const char* what) const;

    // ── 调试命名与调试标记 ───────────────────────────────────────
    //
    // 【给一个已经创建好的 Vulkan 对象命名】
    //
    // 抽成一个函数不是因为"少写几行"，而是因为**六个调用点要判断同一件事**：
    // vkSetDebugUtilsObjectNameEXT 的函数指针在没装校验层时是 nullptr。
    // 漏判一处的后果，是在没装校验层的机器上空指针调用 ——
    // 而那恰好是绝大多数用户的机器，也就是说这个 bug
    // **在开发机上永远不会出现**。这类"只在别人机器上崩"的缺陷
    // 靠测试是抓不到的，只能靠让判空在结构上无法被漏掉。
    //
    // 更完整的一段说明在 .cpp 的实现里。
    void ApplyObjectName(VkObjectType type, uint64_t handle, const std::string& name) const;

    // 【调试标记区为什么也放在 Device 上】
    //
    // 因为它要判断的东西与 ApplyObjectName 是同一件事：函数指针在不在。
    // 而"这个能力存不存在"是**设备级**的事实 —— 指针来自 instance 的扩展，
    // 与具体是哪个命令缓冲无关。命令列表只该说"我要在这里放一个标记"，
    // 不该在每处重复问一遍"装了调试工具吗"。
    //
    // 【返回值是 bool 而不是 void】
    // 调用方需要知道这个标记**到底有没有真的记下去**。返回 void 的话，
    // 上层无法区分"这台机器没装调试工具"和"装了但标记没生效" ——
    // 而这两种情况在排查渲染问题时意味着完全不同的下一步。
    // 返回 false 是"没做"，不是"失败"。
    bool BeginDebugLabel(VkCommandBuffer buffer, const char* name) const;
    bool EndDebugLabel(VkCommandBuffer buffer) const;

    uint32_t GetFrameIndex() const override;
    void BeginFrame() override;
    FrameResult EndFrame() override;
    DeviceStatus GetStatus() const override;
    void WaitIdle() override;

    // 线程归属（T1）。语义与 D3D12 侧**逐字相同** —— 这正是它住在
    // core/ 而不是各后端的原因：两个后端一次写成同一条规则，
    // 而不是两处各自演化。见 core/thread/thread_affinity.hpp。
    ThreadId GetRenderOwner() const override
    {
        return m_render_owner;
    }

    SwapChainHandle CreateSwapChain(const SwapChainDesc& desc) override;
    void DestroySwapChain(SwapChainHandle handle) override;
    void ResizeSwapChain(SwapChainHandle handle, uint32_t width, uint32_t height) override;
    TextureHandle GetCurrentBackBuffer(SwapChainHandle handle) override;
    SwapChainInfo GetSwapChainInfo(SwapChainHandle handle) const override;
    ShaderBytecodeFormat GetShaderBytecodeFormat() const override;

    BufferHandle CreateBuffer(const BufferDesc& desc) override;
    TextureHandle CreateTexture(const TextureDesc& desc) override;
    ShaderHandle CreateShader(const ShaderDesc& desc) override;
    PipelineLayoutHandle CreatePipelineLayout(const PipelineLayoutDesc& desc) override;
    PipelineHandle CreateRenderPipeline(const RenderPipelineDesc& desc) override;
    BindGroupHandle CreateBindGroup(const BindGroupDesc& desc) override;

    BufferInfo GetBufferInfo(BufferHandle handle) const override;
    TextureInfo GetTextureInfo(TextureHandle handle) const override;
    void SetResourceState(TextureHandle handle, ResourceState state) override;
    void SetResourceState(BufferHandle handle, ResourceState state) override;

    TextureCopyRequirements QueryTextureCopyRequirements(const TextureCopy& region) const override;

    MappedBuffer MapBuffer(BufferHandle handle) override;
    void UnmapBuffer(BufferHandle handle) override;

    void Destroy(BufferHandle handle) override;
    void Destroy(TextureHandle handle) override;
    void Destroy(SamplerHandle handle) override;
    void Destroy(ShaderHandle handle) override;
    void Destroy(PipelineHandle handle) override;
    void Destroy(PipelineLayoutHandle handle) override;
    void Destroy(BindGroupHandle handle) override;

    CommandList* GetCommandList() override;

    MemoryStats GetMemoryStats() const override;
    PipelineStats GetPipelineStats() const override;
    TransitionStats GetTransitionStats() const override;

    void SetObjectName(BufferHandle handle, const char* name) override;
    void SetObjectName(TextureHandle handle, const char* name) override;
    void SetObjectName(PipelineHandle handle, const char* name) override;

    // CreateSampler 有实现（它只登记 desc，不需要 GPU 对象）——
    // 见 .cpp。这是本文件里唯一一个"能工作"的资源创建接口。
    SamplerHandle CreateSampler(const SamplerDesc& desc) override;

    // 【为什么这不是 override】基类 Device 只有 Buffer/Texture/Pipeline
    // 三个 SetObjectName 重载 —— 采样器没有。原因大概是当初觉得
    // "采样器没有独立对象、不需要名字"，而 VK_EXT_debug_utils 的
    // 命名机制恰恰说明它需要（调试工具里分不清哪个是哪个）。
    //
    // 这里加一个**非虚**的重载，因为它不是接口契约的一部分 ——
    // 只有当某个后端真的能命名采样器时它才有意义。
    // 如果哪天两个后端都需要，那就该提进 Device。
    void SetObjectName(SamplerHandle handle, const char* name);

    // 枚举适配器（供 --list-adapters / 排查"选错显卡"）
    static void EnumerateAdapters();

    // ── 交换链与帧生命周期 ───────────────────────────────────────
    //
    // 【为什么这两个必须一起做，不能只做交换链】
    // 交换链本身只是一组图像；它"能显示"的前提是：
    //   获取图像 -> 记录命令 -> 提交 -> 呈现 -> 等待
    // 而其中每一步都需要同步原语（fence / semaphore）与命令缓冲。
    // 只创建交换链而不做帧循环，会得到一个**无法验证的东西** ——
    // 创建成功了，然后呢？没有任何可观测量。
    //
    // 【与 D3D12 侧的一处结构性差异】
    //   D3D12：交换链由 IDXGISwapChain 管理，后备缓冲通过 GetBuffer 取回，
    //          而且**驱动保证它就在那里**（你不需要确认"拿到图像了没有"）。
    //   Vulkan：vkAcquireNextImageKHR **可能失败**（VK_ERROR_OUT_OF_DATE_KHR
    //          / VK_SUBOPTIMAL_KHR），必须逐帧处理 —— 窗口尺寸变化、
    //          显示器切换都会触发。忽略它会在拖窗口时崩。
    //
    // 抽象层不暴露这个差异（GetCurrentBackBuffer 只有一个返回值），
    // 所以 Vulkan 后端内部要把"获取失败"收敛掉 —— 见 .cpp 的说明。
    //
    // 见 .cpp 的实现。

private:
    void DestroyVulkanObjects();

    // ── 一次性提交：上传与"创建后的初始布局" ─────────────────────
    //
    // 【为什么需要一条与帧无关的提交路径】
    //
    // 有两件事必须在**创建资源的时候**就做完，而它们都要求"提交命令
    // 并等它完成"：
    //   1) 把 CPU 数据搬进 DEVICE_LOCAL 内存（必须经 staging，
    //      而 staging -> 设备的拷贝本身是一条 GPU 命令）
    //   2) 把刚创建的图像从 UNDEFINED 转到它声明的初始布局
    //
    // 复用帧槽里的命令池是不行的：帧槽属于**帧循环**，而
    // CreateTexture 可以在 CreateSwapChain 之前调用
    // （cube_probe 就是这么做的），那时帧槽还不存在。
    // 更要紧的是帧槽的命令缓冲正被 GPU 使用中，借来提交会破坏
    // 帧循环自己的同步。
    //
    // 所以这里有一条独立的、**创建期专用**的提交路径。
    //
    // 【关于 2)，一个值得写下来的设计决定】
    // 创建后立刻把 layout 转过去，代价是一次小小的提交，
    // 换来的是**后端记录的 layout 永远是真实的 layout**。
    // 反面做法是"记下初始状态、但物理上留在 UNDEFINED"，
    // 那样编码更省事，但会制造一类新的不一致：调用者按
    // GetTextureInfo 的返回值写 before，而真实 layout 是 UNDEFINED，
    // 于是每一张离屏纹理的第一次转换都会被报成"before 不符" ——
    // 与后备缓冲那个"每次启动都报警"的缺陷是同一个形态。
    // 与其把那个例外再放宽一次，不如让记账成真。
    struct OneTimeCommands
    {
        VkCommandBuffer cmd{VK_NULL_HANDLE};
        bool ok{false};
    };

    bool EnsureOneTimeResources();
    OneTimeCommands BeginOneTime();
    bool EndOneTime(OneTimeCommands batch, const char* what);

    VkCommandPool m_one_time_pool{VK_NULL_HANDLE};
    VkFence m_one_time_fence{VK_NULL_HANDLE};

    // 经 staging 把数据搬进 device-local 缓冲。失败返回 false 并报出原因。
    bool UploadBufferViaStaging(
        VkBuffer dst, uint64_t dst_offset, const void* data, uint64_t size, const char* name);

    // 用一次性的提交把一张图像从 from 转到 to。
    //
    // 【为什么它需要显式的 from】Vulkan 的旧布局必须是"事实"，
    // 而"事实"只有调用者知道 —— 创建期这里是 UNDEFINED，
    // 上传完成后这里是 TRANSFER_DST_OPTIMAL。把它做成参数
    // 而不是让函数去查，是因为这个函数在**记账更新之前**被调用，
    // 那时 entry.layout 还是旧值 —— 让它查会查到"上一刻"的答案，
    // 那正是"取值时用了快照"那类错误。
    //
    // 【为什么 aspect 也是参数】颜色与深度图像的 aspectMask 不同，
    // 而**标错会被校验层直接拒绝**（VUID-VkImageMemoryBarrier-image-02902）。
    // 曾经想"两个都标"来回避这个参数 —— 那是错的：对颜色图像
    // 多标 DEPTH 同样非法。所以只能由调用者给。
    bool TransitionImageOneTime(VkImage image,
                                VkImageLayout from,
                                VkImageLayout to,
                                VkImageAspectFlags aspect,
                                const char* name);

    // 【前向声明：第三次踩同一个坑了】
    // TextureMapEntry 的**定义**在这个头文件的更下面（它依赖
    // Device::TextureInfo 与 VulkanSwapChain，那些也在下面）。
    // 而参数类型只需要"是这个名字"就够了 —— 引用不要求完整类型。
    //
    // 前两次的记录在 GetBufferEntry 与 GetBindGroupEntry 那里：
    // 症状都是 "X is not a type name" / "missing type specifier"，
    // 报错位置在**使用处**而不在定义处，所以每次都要往回找。
    // 前向声明是比"把它挪到定义之后"更好的修法 ——
    // 挪位置会让成员顺序被依赖关系牵着走，而这个头文件是按主题分组的。
    struct TextureMapEntry;

    // 把整块紧凑数据上传进图像（内部建 staging + vkCmdCopyBufferToImage）。
    // 只在 CreateTexture 的上传路径里用，所以直接收 entry ——
    // 它需要的尺寸/格式/名字全在里面，而那些与调用点上的 desc 必须一致。
    bool UploadImageViaStaging(const TextureMapEntry& entry, const void* data);

    // 命令列表需要把 TextureHandle 解析成 (VkImage, VkImageView, layout)。
    // 【为什么做成一个结构而不是三个访问器】因为三者必须一起取 ——
    // 分开取会让调用方有机会用到"图像换了但 layout 是旧的"这种组合，
    // 而那正是并行数组时代的错误形态。
    friend class VulkanCommandList;

    struct ResolvedImage
    {
        VkImage image{VK_NULL_HANDLE};
        VkImageView view{VK_NULL_HANDLE};
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
        uint32_t swap_chain_index{0xFFFFFFFFu};
        uint32_t image_index{0xFFFFFFFFu};
        uint32_t width{0};
        uint32_t height{0};
        bool is_back_buffer{false};
    };
    bool ResolveImage(TextureHandle handle, ResolvedImage& out) const;

    // 【条目查询放在这里 —— 在这三个 Entry 类型定义之后】
    //
    // 第一版我把它们写在本区块开头（紧跟 ResolveImage），编译报
    // "VulkanShaderEntry: is not a type name"。原因很朴素：
    // **类内的名字必须先声明后使用**，而我把使用写在了声明之前。
    //
    // 值得记的是报错形态：它不说"你用了一个还没定义的类型"，
    // 而是 "missing type specifier - int assumed" —— 一个看起来
    // 像语法错误、实际是声明顺序问题的报错。

    // 命令录制把 layout 改了之后要回报给设备 —— 否则下一帧的
    // Transition 会按陈旧的 layout 发屏障，而那会导致校验层报
    // "layout mismatch"，或者更糟：驱动按错误的 layout 解释内存。
    void CommitImageLayout(TextureHandle handle, VkImageLayout layout);

    // 交换链内部操作。放在一起是因为它们的正确顺序本身就是难点 ——
    // 见 .cpp 里销毁顺序那段说明（视图要销毁、图像不能销毁）。
    void DestroySwapChainInternal(uint32_t index);
    bool AcquireNextImage();
    // 【P1c/C1】返回这一帧是否真的呈现成功；失败原因写进 m_status。
    bool PresentSwapChainInternal();
    VkSemaphore GetRenderFinishedSemaphore() const;

    // 帧槽的创建与销毁。放在私有是因为它们是初始化的内部步骤：
    // 上层只看到 BeginFrame/EndFrame，不该知道有几个 slot、用什么原语。
    bool CreateFrameSlots();
    void DestroyFrameSlots();

    VkInstance m_instance{VK_NULL_HANDLE};
    VkDebugUtilsMessengerEXT m_debug_messenger{VK_NULL_HANDLE};

    // vkSetDebugUtilsObjectNameEXT 的函数指针。
    //
    // 【为什么要存下来，而不是每次 vkGetInstanceProcAddr】
    // 两个理由，第二个才是关键：
    //   1) 查一次存下来是常规做法，省一次哈希查找。
    //   2) **它在扩展没启用时会是 nullptr，而"每次现查"会让每个
    //      调用点都要判断一次** —— 判断写漏一处的后果是空指针调用。
    //      存一个可能为 null 的成员，让"有没有这个能力"变成一个
    //      可以在一处判断的事实。
    //
    // 这个模式（加载扩展函数指针并保存）是 Vulkan 里最常见的样板，
    // 而它容易出错的地方恰好是"忘记判空"。所以这里把判空的责任
    // 收进 setter，调用点只负责调。
    PFN_vkSetDebugUtilsObjectNameEXT m_set_object_name_fn{nullptr};

    // 【调试标记的两个函数指针，与上面命名那个是同一个扩展的第三、四部分】
    //
    // 全是 nullptr 时"没有标记"必须仍然能跑 —— 所以它们的判空被收进
    // BeginDebugLabel / EndDebugLabel，理由与 m_set_object_name_fn 一样。
    PFN_vkCmdBeginDebugUtilsLabelEXT m_cmd_begin_label_fn{nullptr};
    PFN_vkCmdEndDebugUtilsLabelEXT m_cmd_end_label_fn{nullptr};
    VkPhysicalDevice m_physical_device{VK_NULL_HANDLE};
    VkDevice m_device{VK_NULL_HANDLE};
    VkQueue m_graphics_queue{VK_NULL_HANDLE};
    uint32_t m_graphics_family{0};
    // 呈现队列族。**Vulkan 不保证呈现与图形是同一个族** ——
    // 有的设备把它们分开（尤其在某些 Linux 驱动上）。
    // 单队列阶段我们假设相同，但显式查一次并在不同时报出来 ——
    // 那是一个真实的平台差异，不该靠"碰巧相同"。
    uint32_t m_present_family{0};
    bool m_has_present_family{false};

    // ── 交换链 ───────────────────────────────────────────────────
    //
    // 【这里曾经有三个字段，现在只剩两个 —— 而少掉的那个是重点】
    // 原来是 image / view / layout 三者放在 SwapChainImage 里，
    // 理由是"它们必须同步"。那个理由没错，但**范围画小了**：
    // 需要同步的不是"后备缓冲的这三样"，而是"每一张图像的这三样"。
    // 加入离屏纹理之后，layout 留在交换链里就意味着
    // 离屏纹理没有地方记它的 layout —— 于是只能再开一处，
    // 而那正好是"同一个事实有两个来源"。
    //
    // 现在 image / view / layout 都在 TextureMapEntry 里（每张图像一条），
    // 交换链只留它自己独有的东西。见 TextureMapEntry 的说明。
    struct SwapChainImage
    {
        VkImage image{VK_NULL_HANDLE};  // 由交换链拥有，不要销毁
        VkImageView view{VK_NULL_HANDLE};  // 我们创建，要销毁
        TextureHandle handle{};  // RHI 句柄（池分配）
    };

    struct VulkanSwapChain
    {
        VkSwapchainKHR swap_chain{VK_NULL_HANDLE};
        VkSurfaceKHR surface{VK_NULL_HANDLE};
        VkExtent2D extent{0, 0};
        VkFormat format{VK_FORMAT_UNDEFINED};
        // 【P1c-1b】RHI 侧的格式。`VkFormat` 是后端私有类型，而
        // `SwapChainInfo` 是公共结构 —— 反向翻译表不值得造一张，
        // 创建时把调用方给的 RHI 格式记下来即可。
        TextureFormat rhi_format{TextureFormat::B8G8R8A8_UNORM};
        VkPresentModeKHR present_mode{VK_PRESENT_MODE_FIFO_KHR};
        bool vsync{true};

        std::vector<SwapChainImage> images;

        // 当前图像下标。vkAcquireNextImageKHR 的结果 ——
        // D3D12 的 GetCurrentBackBufferIndex 是一个纯查询，
        // 而 Vulkan 的获取是**有副作用**的（它把一个图像交给你用）。
        // 所以这里必须缓存，不能每次去问。
        uint32_t current_index{0};

        // 每张图像一个"渲染已完成"信号量 —— 呈现引擎要等它。
        // 【为什么每张图像一个而不是每帧一个】因为呈现引擎可能在
        // 上一帧的呈现还没完成时就接受了下一帧的信号量 ——
        // 复用同一个会在校验层报 "semaphore is still in use"。
        std::vector<VkSemaphore> render_finished;

        uint32_t width{0};
        uint32_t height{0};
        uint32_t image_count{0};
    };
    std::vector<std::unique_ptr<VulkanSwapChain>> m_swap_chains;

    // ── 帧生命周期 ───────────────────────────────────────────────
    //
    // 每个 frame slot 一套：命令池、命令缓冲、（该 slot 的）fence、
    // 以及"图像已获取"信号量。
    //
    // 【与 D3D12 侧同构 —— 这正是"抽象层中立"的证据之一】
    // D3D12 那边也是 per-slot 的分配器 / 命令列表 / fence 值。
    // 两个 API 的 N-buffering 形状是一样的，所以抽象层的
    // frames_in_flight 概念在两边都直接落地。
    struct FrameSlot
    {
        VkCommandPool command_pool{VK_NULL_HANDLE};
        VkCommandBuffer command_buffer{VK_NULL_HANDLE};
        VkFence in_flight{VK_NULL_HANDLE};
        VkSemaphore image_available{VK_NULL_HANDLE};
        bool submitted{false};
    };
    std::vector<FrameSlot> m_frame_slots;
    uint32_t m_frame_index{0};

    // 本设备归哪条线程。与 D3D12 侧同名同义 —— 见 core/thread/thread_affinity.hpp。
    //
    // 【写成默认成员初始化器，理由与 D3D12 侧逐字相同】
    // 在 `CreateInstance` 里赋值会留下"忘了赋值"的路径，而它的表现是
    // **Vulkan 侧归属检查永远放行、而所有现有探针仍然全绿** ——
    // 那正是"检查在，但不会失败"。初始化器让构造函数兜住它。
    ThreadId m_render_owner{ThisThreadId()};

    // ── "渲染已经停下"（D09）── 与 D3D12 侧逐字相同的语义。
    // 由 SetRenderStopped 置位：关停（线程退出）与暂停（取独占）两种情形。
    bool m_render_stopped{false};

public:
    void SetRenderStopped(bool stopped) override
    {
        m_render_stopped = stopped;
    }

private:

    uint32_t m_frames_in_flight{2};
    uint32_t m_absolute_frame{0};

    // ── 两个必须分开的"这一帧有没有…"标记 ────────────────────────
    //
    // 【这一对是本轮踩到的一个真实错误，值得单独写下来】
    //
    // 我一开始只写了一个 m_frame_has_commands，用它同时决定两件事：
    //   ① 提交时要不要等 image_available 信号量
    //   ② 呈现时要不要执行 vkQueuePresentKHR
    //
    // 那是错的，因为它们是**两个不同的条件**：
    //   ① 取决于"这一帧真的录了会写颜色的命令吗"——
    //      空提交没有颜色输出阶段，等一个信号量会让校验层报
    //      "semaphore waited but never signaled"
    //   ② 取决于"这一帧从交换链拿到图像了吗"——
    //      没拿到图像就呈现是非法的，与有没有命令无关
    //
    // 在探针那种"只 Begin/End、什么都不画"的帧上两者恰好都不成立，
    // 所以混用"能用"—— 又一个靠碰巧成立的东西。
    // 一旦某帧录了命令但没取图像（例如纯计算帧），它就会错。
    bool m_frame_has_commands{false};  // 本帧录制过命令
    bool m_image_acquired{false};  // 本帧已从交换链获取图像

    // BeginFrame 与 EndFrame 之间的窗口。
    // 【为什么不复用 m_frame_open 那个名字就够】因为它还承担一个
    // D3D12 那边不需要的职责：**保护命令池不被越界使用**。
    // 见 GetCommandList 里的检查。
    bool m_frame_open{false};

    // 公共设备状态（P1c/C1）。DeviceLost sticky；OutOfDate 可由
    // ResizeSwapChain 成功后清回 Ok。
    DeviceStatus m_status{DeviceStatus::Ok};

    // 命令列表包装对象。与 D3D12 侧同构：one wrapper per frame slot，
    // 每帧复用（命令缓冲本身也是每 slot 一个）。
    std::vector<std::unique_ptr<class VulkanCommandList>> m_command_lists;

    // ── 纹理表 ───────────────────────────────────────────────────
    //
    // 【为什么这个后端也需要"一张表把句柄映射到图像"】
    //
    // 因为抽象层的 TextureHandle 是**不透明**的：上层拿一个句柄，
    // 后端负责把它变成自己的东西。D3D12 那边是
    // `m_textures.Get(h) -> D3D12TextureEntry{ resource, rtvs, state }`。
    //
    // 【但这里的字段与 D3D12 的**形状不同**，而那个不同是真实的】
    //   D3D12：state 是"资源在做什么"（一个枚举）
    //   Vulkan：layout 是"内存怎么排布"，而且是**图像特有**的概念
    //          （缓冲区没有 layout）——所以 layout 放在 SwapChainImage 里，
    //          不放这里
    //
    // 目前表里只有交换链的后备缓冲（它们需要句柄才能当渲染目标）。
    // 离屏纹理等 CreateTexture 落地后再进同一张表。
    struct TextureMapEntry
    {
        // 【VkImage / VkImageView 从交换链里搬到了这里】
        //
        // 第一版只有后备缓冲有句柄，于是 image/view 就放在
        // SwapChainImage 里（"谁创建谁持有"）。加入离屏纹理之后，
        // 两类纹理需要**同一份解析路径** —— 否则 ResolveImage /
        // GetTextureInfo / SetResourceState / Destroy 每一处都要
        // 分"是不是后备缓冲"，而那正是 D3D12 侧已经修过一次的
        // FindBackBufferIndex 形态的缺陷（见缺陷 9）。
        //
        // 所以：**句柄住在池条目里，交换链只保留它自己的东西**
        // （VkSwapchainKHR、extent、信号量）。后备缓冲仍然
        // is_back_buffer = true，因为"不要销毁 VkImage"这条所有权
        // 事实不会因为它进了池而消失。
        VkImage image{VK_NULL_HANDLE};
        VkImageView view{VK_NULL_HANDLE};

        // 【离屏纹理的内存要自己管】后备缓冲没有这一项 ——
        // 它的内存归交换链，我们从 vkGetSwapchainImagesKHR 拿到的
        // VkImage 已经绑好了。这是"后备缓冲进池"之后唯一一处
        // 需要 is_back_buffer 区分的地方，而它只影响销毁。
        VkDeviceMemory memory{VK_NULL_HANDLE};

        // 当前 layout。**这是 Vulkan 独有的一等概念**：
        // D3D12 的状态是"资源在做什么"，Vulkan 的 layout 是"内存怎么排布"，
        // 两者一一对应但后者必须逐次显式转换，否则校验层会报
        // "layout mismatch"，而驱动可能直接渲染出垃圾。
        //
        // 【为什么它在这里，而不在 SwapChainImage 里】
        // 因为"每张图像恰好有一个当前布局"。放在两个地方就会有两个
        // 事实来源，而它们的更新时机不同（CommitImageLayout 只走一条路时，
        // 另一条就陈旧了）—— 这正是 GetTextureInfo 曾经用快照而不是
        // 权威来源的那个坑。一张图像一个字段，没有第二种可能。
        VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};

        Device::TextureInfo info;
        bool is_back_buffer{false};
        bool has_view{false};  // 后备缓冲的 view 也要销毁
        uint32_t swap_chain_index{0xFFFFFFFFu};
        uint32_t image_index{0xFFFFFFFFu};
        std::string name;
    };
    ResourcePool<TextureMapEntry, TextureTag> m_textures;

    // ── 着色器 / 管线布局 / 管线 ─────────────────────────────────
    //
    // 【Vulkan 与 D3D12 在这三个上的结构差异，逐个记录】
    //
    //   1) 着色器：几乎一样（都是"字节码包成对象"）。区别是
    //      VkShaderModule 需要显式销毁，而 D3D12 的 blob 由我们
    //      自己管内存。**而且 Vulkan 只吃 SPIR-V** ——
    //      把 DXIL 交给它会得到一个含糊的失败，所以 CreateShader
    //      里提前校验 magic（见 vulkan_pipeline.cpp）。
    //
    //   2) 管线布局：Vulkan 这边形状**更贴合抽象层**。
    //      抽象层的 set 号在 Vulkan 里直接就是 set 号，
    //      而 D3D12 那边要映射成 RegisterSpace 再翻译回来。
    //      这解释了为什么 set 0/1/2/3 的分区"看起来那么自然" ——
    //      它本来就是照现代 API（尤其 Vulkan）的形状设计的。
    //
    //   3) 管线：**最大的结构差异**。Vulkan 的 VkPipeline 内嵌
    //      pipeline layout，而 D3D12 的 PSO 只是持有 root signature 指针。
    //      抽象层把两者做成独立句柄（设计决策 4），于是 Vulkan 后端
    //      必须自己维持这个分离 —— 见 SetPipelineLayout 的说明。
    struct VulkanShaderEntry
    {
        VkShaderModule module{VK_NULL_HANDLE};
        ShaderStage stage{ShaderStage::None};
        // 【入口点名在 Vulkan 上是必需的，在 D3D12 上是装饰性的】
        // 见 vulkan_pipeline.cpp 里那段说明 —— 这是我泛化 triangle
        // 探针时撞到的真实错误：写死 "main" 会得到
        // VUID-VkPipelineShaderStageCreateInfo-pName-00707，
        // 因为 dxc 编 SPIR-V 时的入口名是 HLSL 函数名（VSMain/PSMain）。
        //
        // 用 std::string 而不是 const char*：ShaderDesc 里的那个指针
        // 指向的是调用方的临时缓冲（例如加载器里的 LoadedBytecode），
        // 生命周期不覆盖到这里。
        std::string entry_point{"main"};
        std::string name;
    };

    struct VulkanPipelineLayoutEntry
    {
        VkPipelineLayout layout{VK_NULL_HANDLE};
        // 每个 set 一个 layout，按 set 号索引（可能有空洞 ——
        // 空位填的是"空布局"而不是 nullptr，见 CreatePipelineLayout）。
        std::vector<VkDescriptorSetLayout> set_layouts;
        // 哪些 set 是**真的被声明过**的。与 set_layouts 的区别：
        // 后者对空洞也填了空布局对象，而这个数组记录"原本有没有"。
        // 这个区别在报错信息里很重要（"你没声明这个 set" vs
        // "你声明了但它是空的"）。
        std::vector<bool> set_present;
        uint32_t push_constant_size{0};

        // 【push constant 的 stage 掩码必须记下来】
        //
        // vkCmdPushConstants 要一个 stageFlags，而它**必须与建管线布局时
        // 声明的一致**（不一致会被校验层拒绝，而且报错落在
        // vkCmdPushConstants 上，不在布局创建处）。
        //
        // 抽象层的 SetPushConstants(data, size) **没有 stage 参数** ——
        // 那是有意的：调用方不该为"这段常量给哪个阶段用"操心，
        // 那是布局的事。所以后端必须自己记住布局声明的掩码。
        //
        // 【记成"并集"而不是数组】多个 range 各自带 stageFlags，
        // 而我们的 SetPushConstants 一次写完整段（没有 offset 参数），
        // 所以只需要一个覆盖全部的掩码。等接口出现"按 offset 分段写"
        // 的那天，这里才需要变成数组 —— 那时改的是接口，不只是实现。
        VkShaderStageFlags push_constant_stages{0};

        std::string name;
    };

    struct VulkanPipelineEntry
    {
        VkPipeline pipeline{VK_NULL_HANDLE};
        // 记下建这个 PSO 用的 layout 句柄。
        // 【为什么值得记】因为 Vulkan 的 PSO 内嵌 layout，
        // 但我们的抽象层允许"换 PSO 不换 layout"。
        // 如果调用方换了一个 layout 不同的 PSO，行为会与
        // "layout 独立"的假设不一致 —— 记下来才能检测这种情况。
        PipelineLayoutHandle layout_handle{};
        std::string name;
    };

    ResourcePool<VulkanShaderEntry, ShaderTag> m_shaders;
    ResourcePool<VulkanPipelineLayoutEntry, PipelineLayoutTag> m_pipeline_layouts;
    ResourcePool<VulkanPipelineEntry, PipelineTag> m_pipelines;

    // ── PSO 统计 ─────────────────────────────────────────────────
    //
    // 【为什么必须有，而不是"以后再说"】
    // 探针里有一条断言是"exactly one PSO was compiled (not one per frame)"，
    // 而它在 Vulkan 上失败过 —— 因为 GetPipelineStats 返回默认全 0。
    //
    // 那条断言在这里的价值与 D3D12 侧不同：**它证明两个后端的
    // PSO 复用行为一致**。PSO 数量是本项目定为一等 KPI 的指标
    // （Epic 提到按需创建可能 100ms+），如果 Vulkan 后端每帧重建
    // PSO 而 D3D12 不重建，那条 KPI 就只在其中一个后端上成立。
    //
    // 【缓存还没做】Vulkan 侧的 CreateRenderPipeline 现在不做
    // 内容 hash 缓存，所以 cache_hits 恒为 0。而探针的第二条断言
    // "identical desc reuses the cached PSO" 只在 D3D12 上跑 ——
    // 那是有意的：断言描述的是后端的**能力**，而能力可以不完整，
    // 但不能假装有。等 Vulkan 侧做缓存时再让那条断言两边都跑。
    PipelineStats m_pipeline_stats;

    // ── 状态转换自检计数 ─────────────────────────────────────────
    //
    // 【它记录的是"后端发现了调用者写错 before"这件事】
    // 放在设备上而不是命令列表上，因为命令列表每帧都会换一个
    // （每帧槽一个），放在它上面等于每帧清零，跨帧累加不了。
    //
    // 由 VulkanCommandList::Transition 累加（friend 关系已存在）。
    // 说明见 descriptors.hpp 的 TransitionStats。
    TransitionStats m_transition_stats;

    // PSO 内容 hash -> 已创建的句柄。这是"PSO 数量 KPI"的执行机制。
    //
    // 【为什么 Vulkan 侧也要有】见 CreateRenderPipeline 里的说明：
    // 如果一个后端做缓存而另一个不做，"PSO 数量两位数"这个目标
    // 就只在其中一个后端上成立 —— 而那正是探针里那条
    // "identical desc reuses the cached PSO" 断言要抓的东西。
    //
    // 【键包含所有影响 PSO 的字段，包括 D3D12 专用的那些】
    // 理由见 ComputePipelineHash 的说明：缓存键必须是两个后端
    // 语义的并集，否则同一个键在某个后端上对应两种不同的管线状态。
    std::unordered_map<uint64_t, PipelineHandle> m_pipeline_cache;

    // ── 条目查询（命令列表用）─────────────────────────────────────
    //
    // 【为什么要走设备而不是让命令列表自己持有池】
    // 与 D3D12 侧同一个理由：池属于设备（资源由设备创建与销毁），
    // 命令列表只是使用者。让命令列表拿到池的引用会打开一条
    // "录制期创建资源"的路 —— 而那正是 command_list.hpp 顶部
    // 用类型系统堵死的方向。
    //
    // 【位置必须在三个 Entry 定义之后】
    // 第一版把它们写在本区块开头，编译报
    // "VulkanShaderEntry: is not a type name" —— 因为
    // **类内的名字必须先声明后使用**。报错形态值得记：
    // 它不说"你用了一个还没定义的类型"，而是
    // "missing type specifier - int assumed"（看起来像语法错误）。
    const VulkanShaderEntry* GetShaderEntry(ShaderHandle handle) const;
    const VulkanPipelineLayoutEntry* GetPipelineLayoutEntry(PipelineLayoutHandle handle) const;
    const VulkanPipelineEntry* GetPipelineEntry(PipelineHandle handle) const;

    // 回读时后端实际使用的行距。
    //
    // 【为什么存在 Device 上而不是 Buffer 上】行距是**这次拷贝**的属性，
    // 不是缓冲的固有属性 —— 同一块缓冲可以被不同尺寸的拷贝复用。
    // 但 MapBuffer 只拿到缓冲句柄，所以把最近一次的行距记在这里。
    //
    // 局限（与 D3D12 侧同一条）：对同一块缓冲做两次不同尺寸的拷贝
    // 后再 Map，拿到的会是最后一次的行距。教学阶段够用。
    void SetReadbackRowPitch(BufferHandle handle, uint32_t row_pitch);

    DeviceCaps m_caps;
    std::string m_adapter_name;

    // ── 采样器池 ─────────────────────────────────────────────────
    //
    // 【这里是 ResourcePool<T> 放在公共层的第一个回报】
    //
    // 它是上一轮为 D3D12 写的、放在 rhi/resource_pool.hpp 的模板 ——
    // 纯粹的 slot + 空闲链表 + 世代计数，与图形 API 无关。
    // 所以 Vulkan 侧**一行都不用改**就得到了完整的能力：
    // 悬垂句柄检测、槽位回收、真实的存活计数。
    //
    // 如果当初把它写进 d3d12/ 目录（那是更自然的位置），
    // 这里就得再抄一份 —— 而两份会分叉的表现是
    // "一个后端能检测悬垂句柄、另一个不能"，这类不一致极难归因。
    //
    // 【Vulkan 的采样器与 D3D12 的一处真实差异】
    //   Vulkan：VkSampler 是**独立对象**，CreateSampler 真的创建它，
    //           不需要描述符集、不需要管线 —— 所以它是最早能落地的资源类型。
    //   D3D12 ：没有采样器对象，只有"采样器描述符"，必须写进描述符堆，
    //           所以它必须等到 BindGroup 就位。
    //
    // 这个差异意味着**同一个抽象接口在两个后端上的"可实现顺序"不同**，
    // 而抽象层不该因此改变接口形状。两份实现各自按自己的顺序落地即可。
    struct SamplerEntry
    {
        // 【VkSampler 从"以后填"变成了真对象】
        //
        // 这个字段曾经是空的，注释写着"等采样器创建路径接上之后填这里"。
        // 那是一个诚实的占位，但它的代价在 vulkan_bind_group.cpp 里
        // 表现得很清楚：CreateBindGroup 遇到 sampler 绑定只能报错，
        // 于是纹理采样这条路径在 Vulkan 上**整个走不通**。
        //
        // 【为什么它值得先做，而不是先做 push constant 之类】
        // 因为它是描述符模型的最后一块：有了 VkSampler，
        // set = 2（每材质）那组里的 texture + sampler 才能一起写进
        // 描述符集，--texture-probe 与 --scene 才可能上 Vulkan。
        VkSampler sampler{VK_NULL_HANDLE};

        SamplerDesc desc;
        std::string name;
    };
    ResourcePool<SamplerEntry, SamplerTag> m_samplers;

    // ── 设备能力：采样器各向异性 ─────────────────────────────────
    //
    // 【为什么必须记下来，而不是创建时再查】
    // samplerAnisotropy 是**可选**设备特性，而"没开这个特性"的表现是
    // 校验层报 VUID-...-anisotropyEnable-01071。CreateSampler 要在
    // 创建**之前**拒绝，所以需要一个能查的位。
    //
    // 【这是一处真实的跨后端能力差异，但暂时没有进 DeviceCaps】
    // D3D12 的各向异性过滤是核心功能，永远可用；Vulkan 这里要看设备。
    // 按本项目的纪律（"能力查询走 DeviceCaps，不要假设"），它将来
    // 应该进 DeviceCaps。现在没进的理由是：进了之后
    // --backend-probe 会断言两个后端的这一项**相等**，而它们本来
    // 就可能不等 —— 那需要先想清楚"不等时上层该怎么做"，
    // 而那是材质系统（M6）的问题。现在后端自己拒绝，信息不丢。
    bool m_sampler_anisotropy{false};

    // ── 缓冲 ─────────────────────────────────────────────────────
    //
    // 【Vulkan 的缓冲比 D3D12 多两个字段，而那两个字段不是冗余】
    //   memory        D3D12 的 committed resource 把资源与内存绑在一起，
    //                 而 Vulkan 是**两个对象**（vkCreateBuffer +
    //                 vkAllocateMemory + vkBindBufferMemory）。
    //                 多出来的这三步让"内存别名"成为可能 ——
    //                 那是 M7 render graph 的事，现在不做，
    //                 但结构上必须留下这个区分。
    //   host_visible  D3D12 靠 heap type 就能判断"能不能 Map"，
    //                 Vulkan 要靠我们记住选了哪种 memory type。
    //                 忘了记的后果是 MapBuffer 无法提前拒绝一块
    //                 DEVICE_LOCAL 内存 —— 而 Vulkan 的 vkMapMemory
    //                 在那种情况下**可能返回一个无效指针而不报错**，
    //                 比 D3D12 的 E_INVALIDARG 危险得多。
    //   coherent      不 coherent 的内存在 CPU 写完之后必须显式
    //                 vkFlushMappedMemoryRanges，否则 GPU 可能读到旧数据。
    struct VulkanBufferEntry
    {
        VkBuffer buffer{VK_NULL_HANDLE};
        VkDeviceMemory memory{VK_NULL_HANDLE};
        uint64_t size{0};
        uint32_t stride{0};
        BufferUsage usage{BufferUsage::None};
        ResourceState state{ResourceState::Common};
        bool host_visible{false};
        bool coherent{false};
        void* mapped{nullptr};
        // 最近一次回读拷贝实际使用的行距。与 D3D12 侧同义。
        uint32_t readback_row_pitch{0};
        std::string name;
    };
    ResourcePool<VulkanBufferEntry, BufferTag> m_buffers;

    // ── 缓冲查询（命令列表用）───────────────────────────────────
    //
    // 【位置必须在 VulkanBufferEntry 定义之后 —— 第二次踩同一个坑】
    // 我把它与另外三个 Get*Entry 放在一起（那三个在 VulkanPipelineEntry
    // 之后），而 VulkanBufferEntry 定义在**更后面**（采样器池附近）。
    // 编译报 "VulkanBufferEntry: is not a type name"。
    //
    // 两次都是同一个原因：**类内名字必须先声明后使用**，而这个
    // 头文件的成员顺序是"按主题分组"而不是"按依赖排序"，
    // 于是很容易把使用写在声明之前。报错形态也一样地不像顺序问题。
    const VulkanBufferEntry* GetBufferEntry(BufferHandle handle) const;

    // 【为什么需要可变版本，而不是干脆只留一个非 const 的】
    //
    // Transition(buffer) 要在发完屏障之后**更新记账状态**
    // （entry->state = after），否则下一次转换的 before 校验会拒绝
    // 合法调用 —— D3D12 侧踩过这个坑，说明写在 d3d12_buffer.cpp 里。
    //
    // 保留 const 版本作为绝大多数调用点的选择，好处是
    // **"谁可能改状态"在编译期就能看出来**：拿到 const 指针的地方
    // 一定改不了。只留非 const 版本会让这个问题失去答案 ——
    // 而那正是"一个概念两套用法"的温床。
    VulkanBufferEntry* GetBufferEntryMutable(BufferHandle handle);

    // ── 描述符池与 BindGroup ─────────────────────────────────────
    //
    // 【为什么描述符池是"一个全局的"，而 D3D12 侧是"按帧分槽的"】
    // D3D12 的描述符分配器按 frame slot 分槽，因为描述符堆里的内容
    // 在命令列表引用它期间不能改。Vulkan 的描述符集有同样的约束，
    // 但我们的 BindGroup 是**创建时写入、之后只读**的 ——
    // 所以一个全局池就够。
    //
    // 按帧分槽是"每帧重写描述符"那种模型才需要的。等 M6 的材质
    // 系统需要每帧更新描述符时再引入。
    VkDescriptorPool m_descriptor_pool{VK_NULL_HANDLE};
    bool EnsureDescriptorPool();

    struct VulkanBindGroupEntry
    {
        // 【一个 BindGroup = 一个 VkDescriptorSet】
        // D3D12 侧的 BindGroup 是"描述符堆里的两段区间"（CBV/SRV/UAV 一段、
        // 采样器一段 —— 因为 D3D12 要求它们在不同的堆里）。
        // Vulkan 没有那个约束：一个 set 里可以混放各种类型。
        //
        // 所以这里的字段比 D3D12 侧简单 —— 而那不是抽象层的简化，
        // 是后端各自的形状。
        VkDescriptorSet set_handle{VK_NULL_HANDLE};
        uint32_t set{0};
        std::string name;
    };
    ResourcePool<VulkanBindGroupEntry, BindGroupTag> m_bind_groups;

    const VulkanBindGroupEntry* GetBindGroupEntry(BindGroupHandle handle) const;
};

}  // namespace Daedalus::RHI
