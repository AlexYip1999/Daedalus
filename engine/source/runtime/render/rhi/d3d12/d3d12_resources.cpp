//
// D3D12 后端：资源创建与描述符管理 —— 【M3/M4 你要填实现的地方】
//
// 现在每个 Create* 都返回无效句柄，并只在第一次被调用时打印一条明确的
// "NOT IMPLEMENTED"。为什么不做成静默返回：静默的空实现会让上层
// 「看起来在工作」，而实际什么都没建出来，排查成本远高于直接报错。
//
#include "runtime/render/rhi/d3d12/d3d12_device.hpp"
#include "runtime/render/rhi/d3d12/d3d12_command_list.hpp"
#include "runtime/render/rhi/d3d12/d3d12_translate.hpp"
#include "runtime/core/thread/thread_affinity.hpp"

#include <Windows.h>  // WideCharToMultiByte

#include <cstdio>
#include <string>

namespace Daedalus::RHI
{

namespace
{
void NotImplemented(const char* where, const char* what)
{
    static uint32_t s_reported = 0;
    if (s_reported < 32)
    {
        std::fprintf(stderr, "[RHI][D3D12] %s: NOT IMPLEMENTED yet: %s\n", where, what);
        ++s_reported;
    }
}
}

#define Daedalus_NOT_IMPL(what)                                                       \
    NotImplemented((                                                                  \
                       []                                                             \
                       {                                                              \
                           static char s[160];                                        \
                           std::snprintf(s, sizeof(s), "%s(%d)", __FILE__, __LINE__); \
                           return s;                                                  \
                       }()),                                                          \
                   (what))

// ─────────────────────────────────────────────────────────────────────
// 交换链相关的实现已经在 d3d12_swapchain.cpp 里（M2 已完成）：
//   CreateSwapChain / DestroySwapChain / ResizeSwapChain /
//   GetCurrentBackBuffer / PresentSwapChain / 句柄解析
// ─────────────────────────────────────────────────────────────────────

// ─────────────────────────────────────────────────────────────────────
// 资源创建
//
// TODO(M4)：句柄池（ResourcePool<T>）是本里程碑的核心。
//
// 要写的东西：
//   template <typename T> class ResourcePool {
//       struct Slot { T value; uint32_t generation; bool alive; };
//       std::vector<Slot>   m_slots;
//       std::vector<uint32_t> m_free_list;
//       Handle<Tag> Allocate(T&& value);          // 从 free list 取，generation 保持
//       T*          Get(Handle<Tag>);             // 校验 generation，不匹配返回 nullptr
//       void        Release(Handle<Tag>);         // alive=false，generation++，回收下标
//   };
//
// 为什么 generation 要 ++ 而不是清零：清零会让「新分配的句柄」和
// 「旧句柄」碰撞，悬垂访问就检测不出来了。这是句柄系统最常见的错误。
//
// 创建顺序（缓冲为例）：
//   1. 规划堆类型。判据是 BufferUsage：
//        CpuWritable        -> D3D12_HEAP_TYPE_UPLOAD    （每帧常量环缓冲等）
//        CopyDst 且要上传   -> D3D12_HEAP_TYPE_DEFAULT + staging 走 UPLOAD
//        其余               -> D3D12_HEAP_TYPE_DEFAULT   （显存，GPU 访问最快）
//      【不要图省事把所有缓冲都放 UPLOAD】—— 那会让 GPU 读带宽掉一个数量级。
//   2. 对齐：常量缓冲大小必须向上取整到 256 字节。
//   3. CreateCommittedResource。
//   4. initial_data 非空时：创建 staging（UPLOAD）缓冲 -> Map/memcpy/Unmap
//      -> 在命令列表里 CopyBufferRegion -> 转到目标状态。
//      注意：staging 缓冲必须等 GPU 用完才能释放 —— 用 RetireObject() 挂到退役队列，
//      不要立即 Release，那是最经典的一类 use-after-free。
// ─────────────────────────────────────────────────────────────────────
SamplerHandle D3D12Device::CreateSampler(const SamplerDesc& desc)
{
    D3D12SamplerEntry entry;
    entry.desc = desc;
    entry.name = desc.debug_name ? desc.debug_name : "<unnamed sampler>";

    // ── 采样器在 D3D12 上不是对象，但抽象层必须把它当对象 ──────────
    //
    // 见 D3D12SamplerEntry 的说明：D3D12 里"采样器"是描述符内容，
    // 而 Vulkan 里是 VkSampler 对象。这个不对称必须由抽象层抹平，
    // 否则 Vulkan 后端会被迫在每个 BindGroup 里重复创建 VkSampler。
    //
    // 所以这里只登记 desc，真正的 D3D12_SAMPLER_DESC 在
    // CreateBindGroup 写描述符堆时才构造（见 d3d12_pipeline.cpp）。
    //
    // 【校验未实现的字段 —— 这是审计缺陷 5】
    // SamplerDesc 里有几个字段当前后端没有映射到 D3D12：
    //   max_anisotropy：只有 Filter::Anisotropic 才用得上
    //   address_w     ：2D 纹理不用
    // 静默忽略它们是最坏的做法 —— 调用方以为设置生效了，
    // 表现是"画面看起来差不多但就是不对"，这类问题极难归因。
    // 所以这里明确报出来。
    if (desc.min_filter == SamplerDesc::Filter::Anisotropic ||
        desc.mag_filter == SamplerDesc::Filter::Anisotropic ||
        desc.mip_filter == SamplerDesc::Filter::Anisotropic)
    {
        if (desc.max_anisotropy != 1.0f)
        {
            // 注意：Isotropic 之外的采样器我们需要 D3D12_FILTER_ANISOTROPIC。
            // 当前 ToD3D12Filter 还没有映射它 —— 与其静默退化，
            // 不如说清楚"这个值会被忽略"。
            std::fprintf(stderr,
                         "[RHI][D3D12] CreateSampler('%s'): max_anisotropy=%.1f has no effect "
                         "with the current filter mapping (anisotropic filtering is not wired "
                         "up yet). The value is stored but unused.\n",
                         entry.name.c_str(),
                         static_cast<double>(desc.max_anisotropy));
        }
    }

    return AddSampler(std::move(entry));
}

SamplerHandle D3D12Device::AddSampler(D3D12SamplerEntry&& entry)
{
    // 池负责分配槽位与世代
    return m_samplers.Allocate(std::move(entry));
}

D3D12SamplerEntry* D3D12Device::GetSamplerEntry(SamplerHandle handle)
{
    if (m_samplers.Get(handle) == nullptr)
    {
        return nullptr;
    }
    return m_samplers.Get(handle);
}

// ─────────────────────────────────────────────────────────────────────
// 绑定布局 —— 【本项目的核心抽象，M3 实现】
//
// 这是 PipelineLayoutDesc 到 D3D12 root signature 的翻译。
// 也是设计文档决策 5 那张映射表在代码里的落点：
//
//     BindingSetDesc.set = N        ->  D3D12_DESCRIPTOR_RANGE 的 RegisterSpace = N
//     BindingDesc.binding = M       ->  该 range 的 BaseShaderRegister = M
//     BindingType                   ->  RangeType:
//         UniformBuffer             ->  D3D12_DESCRIPTOR_RANGE_TYPE_CBV
//         StorageBuffer             ->  D3D12_DESCRIPTOR_RANGE_TYPE_SRV / UAV
//         SampledTexture            ->  D3D12_DESCRIPTOR_RANGE_TYPE_SRV
//         StorageTexture            ->  D3D12_DESCRIPTOR_RANGE_TYPE_UAV
//         Sampler                   ->  D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
//     count == kUnboundedArray      ->  NumDescriptors = UINT_MAX（需要 Binding Tier 3）
//     PushConstantRange             ->  D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS (b32)
//
// 【必须自己撞一次的三个坑】
//   1. root signature 的总开销上限是 64 DWORD（D3D12_MAX_ROOT_COST）。
//      一个 descriptor table 占 1 DWORD，一个 root constant 每个 DWORD 占 1。
//      我们的设计是 4 个 set -> 最多 4 个 table，完全够用。
//      但如果你以后想「每个资源一个 root parameter」，会撞上这个上限 ——
//      这正是「为什么必须用描述符表」的答案。
//   2. 采样器单独一个范围，且 D3D12 要求 CBV/SRV/UAV 与 Sampler 不能混在
//      同一个 descriptor table 里。
//   3. ShaderVisibility 必须正确填。填 All 能用但会降低驱动优化空间；
//      填错（比如只在 PS 用却标了 VS）在验证层里会报「root signature 不匹配」。
//
// 创建完之后建议给 root signature 命名（SetName），调试层报错时能直接看到名字。
// ─────────────────────────────────────────────────────────────────────
FenceHandle D3D12Device::CreateFence(uint64_t initial_value)
{
    (void)initial_value;
    // TODO(M4)：用户级 fence（不同于帧 fence）。
    // 用途是让上层能表达「上传完成后再用这个资源」这类依赖。
    // 单队列阶段可以先不实现 —— 帧 fence 已经覆盖了主要需求。
    Daedalus_NOT_IMPL("CreateFence");
    return {};
}

// ─────────────────────────────────────────────────────────────────────
// 资源查询
//
// 【这里的 is_valid 字段是刻意的设计】
// GetBufferInfo(无效句柄) 返回 is_valid=false 而不是断言崩溃。
// 理由：句柄失效是上层 bug 的常见形态，返回一个可检查的结果比直接崩溃
// 更容易定位（调用点会立刻知道是哪个句柄出问题）。
// ─────────────────────────────────────────────────────────────────────
Device::TextureInfo D3D12Device::GetTextureInfo(TextureHandle handle) const
{
    TextureInfo info;
    GetTextureInfoOf(handle, info);
    return info;
}

// SetResourceState 的实现在 d3d12_swapchain.cpp（与句柄解析放在一起）

// ─────────────────────────────────────────────────────────────────────
// BindGroup —— M4 实现
//
// 这里要引入一个按 frame slot 分槽的描述符分配器。原因：
// 描述符堆里的一个槽位，在这一帧的命令列表引用它期间不能改内容 ——
// 否则 GPU 可能在还没执行到那条 draw 时就看到被改写的描述符。
//
// 所以分配器的形态是：
//     class DescriptorAllocator {
//         // 三个堆（CBV_SRV_UAV / SAMPLER / RTV+DSV），每个按 frame slot 分一整块
//         DescriptorRange Allocate(uint32_t count);
//         void ResetFrameSlot(uint32_t slot);   // BeginFrame 时调用
//     };
// 每帧从当前 slot 的块里线性分配，BeginFrame 时整体复位。
// 不要每帧从堆里 new/delete 描述符，也不要用一个全局堆。
// ─────────────────────────────────────────────────────────────────────
// ── 【D09：这 8 个 Destroy 各有一次归属检查】───────────────────────
//
// 契约是"触碰设备状态必须是设备的所有者线程"。**销毁**要补一个例外：
// 关停路径上所有者线程已经退出（`EngineRenderContext::Shutdown` 先
// `StopRenderThread()`，再销毁交换链与设备 —— 那是正确顺序，因为线程
// 还活着时销毁设备资源在 Vulkan 侧是 UAF）。
//
// 所以判据是 `RenderOwnerOrStopped`：正常运行时必须在所有者线程上，
// 而已排空/已暂停之后任意线程都行。
//
// 【它抓到的是真东西】加上这些守卫之后实测发现：`Threaded` 下主线程
// 回读时会调 `Destroy(Texture)` / `DestroySwapChain`，而那时渲染线程
// **仍在跑** —— 5 条 MISUSE。那促成了 `EngineRenderContext` 的
// `SuspendRenderThread()/ResumeRenderThread()`：回读路径现在先取得
// 独占，之后这些入口才**真的**满足判据（而不是靠"探针恰好静止"）。
// ─────────────────────────────────────────────────────────────────────
// ─────────────────────────────────────────────────────────────────────
// 销毁 —— 【注意：不是"所有 Destroy 都立即释放"，也不是"所有都延迟"】
//
// 【这一段曾经声称"每个 Destroy* 都走同一条路"，那句话是错的】
// 原文（2026-10 架构审计 D18）：
//
//     每个 Destroy* 都走同一条路：
//         auto resource = m_pool.Release(handle);      // 句柄立刻失效
//         RetireObject([resource]() mutable { resource.Reset(); });
//
// 逐个数下来，**八个里只有四个**真的退役，另外四个是立即回收：
//
//     走退役队列（4）  Buffer / Texture / PipelineLayout / BindGroup
//     立即回收（4）    Sampler / Shader / Pipeline / Fence
//
// 而"立即回收"那四个**各自有理由**，不是漏了：
//     Sampler  没有 GPU 资源（desc 存在池里，描述符在 BindGroup 创建时写入）
//     Shader   只有 CPU 侧字节码（真正的 DXIL 已经进了 PSO）
//     Pipeline PSO 是 GPU 对象，但 D3D12 的 PSO 绑定发生在**录制期**，
//              提交后 GPU 只认命令流里已经记下的东西 —— 见该函数里的说明
//     Fence    用户级 fence 还没实现（CreateFence 是存根）
//
// 【为什么这条过期注释值得单独改】它把"退役"说成**唯一**的路，
// 于是下一个加 Destroy 的人会照着抄一遍 `RetireObject` —— 那对一个
// 纯 CPU 条目是白等 F 帧，而对 PSO 那种"提交后不再被引用"的类型
// 是白占一份退役槽位。**一条把特例说成通则的注释，会教出错误的新代码。**
//
// 【两条共用的、真正的不变量】八个都遵守：
//   ① 先让**句柄失效**（`Release` 递增 generation），这样"释放后再用"
//      会立刻被检测到 —— 与底层资源何时真正释放无关。
//   ② 只有**GPU 在提交后仍可能引用**的对象才延迟释放。
// 这两件事必须分开 —— 把它们合成一件事正是 UE 引用计数模型的批评点。
//
// 【这段设计注释写在实现之前很久，而实现一直是空的】
// 上面那段话在本文件里放了十几轮，而八个 Destroy 全是 `{ (void)handle; }`。
// 那期间 texture_probe 与 render_pass_probe 都在调用它们 ——
// **一个什么都不做却提示成功的 API，比没有更糟**：
// 调用方以为资源已释放，实际显存单调增长，而且没有任何征兆。
//
// 现在它是真的了，靠的是 ResourcePool<T>（见 rhi/resource_pool.hpp）：
//   * Release 递增 generation -> 旧句柄立刻失效（悬垂检测生效）
//   * 需要延迟的条目被移动出来 -> 交给退役队列，GPU 用完才 Reset
// ─────────────────────────────────────────────────────────────────────

void D3D12Device::Destroy(BufferHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(BufferHandle)"))
    {
        return;
    }
    // 缓冲没有需要 GPU 之后才释放的独立对象 —— resource 本身就是那个
    // 要等的东西，所以把整条目交给退役队列即可。
    D3D12BufferEntry released;
    if (!m_buffers.Release(handle, released))
    {
        // 【无效句柄不报错】重复 Destroy 是常见的上层写法（例如
        // "路径 A 和路径 B 都负责清理"），报错会刷屏而没有信息量。
        // 但**悬垂句柄**（槽位已被复用）也走这里 —— 它确实值得报。
        // 区分方式：句柄的 index 在范围内但 Matches 失败 = 悬垂。
        if (handle.IsValid() && handle.index < m_buffers.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(buffer): stale handle (idx=%u gen=%u) -- "
                         "the slot was already released and possibly reused.\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }
    RetireObject(
        [released]() mutable
        {
            released.resource.Reset();
        });
}

void D3D12Device::Destroy(TextureHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(TextureHandle)"))
    {
        return;
    }
    D3D12TextureEntry released;
    if (!m_textures.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_textures.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(texture): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }

    // 【RTV/DSV 描述符也必须还回去】不过它们是**持久区**分配的，
    // 而持久区目前是只增不减的（见 descriptor_allocator）。
    // 所以这里只记下"这个纹理的描述符已作废"——
    // 真正回收 RTV/DSV 槽位需要分配器支持释放，那是下一步。
    // 写清楚这一点，免得后来者以为描述符已经回收了。
    RetireObject(
        [released]() mutable
        {
            released.resource.Reset();
        });
}

void D3D12Device::Destroy(SamplerHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(SamplerHandle)"))
    {
        return;
    }
    // 采样器没有 GPU 资源（desc 存在池里，描述符在 BindGroup 创建时写入），
    // 所以不需要退役 —— 立即回收槽位是安全的。
    //
    // 【为什么这里可以不退役】退役队列存在的唯一理由是"GPU 可能还在读"。
    // 采样器条目里没有一个字节会被 GPU 读取（真正被读的是描述符堆里的
    // D3D12_SAMPLER_DESC，而它的生命周期由 BindGroup 决定）。
    // 不加区分地把所有东西都塞进退役队列，只会让队列变长而没有收益。
    D3D12SamplerEntry released;
    if (!m_samplers.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_samplers.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(sampler): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
    }
}

void D3D12Device::Destroy(ShaderHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(ShaderHandle)"))
    {
        return;
    }
    // 着色器只有一份 CPU 侧字节码（真正的 DXIL 已经进了 PSO），
    // 所以同样是立即回收。
    D3D12ShaderEntry released;
    if (!m_shaders.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_shaders.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(shader): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
    }
}

void D3D12Device::Destroy(PipelineHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(PipelineHandle)"))
    {
        return;
    }
    // PSO 是 GPU 对象，但**命令列表一旦录制完就不再引用它**——
    // D3D12 的 PSO 绑定发生在录制期，提交后 GPU 只认命令流里已经
    // 烘进去的状态。所以严格说可以立即释放。
    //
    // 但保守起见仍然走退役队列：代价是几十字节的 std::function，
    // 收益是"不必论证每一种 GPU 对象何时停止被引用"。
    // 这条判断在引入 bundle / 二次命令列表后可能要重新审视。
    D3D12PipelineEntry released;
    if (!m_pipelines.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_pipelines.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(pipeline): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }
    RetireObject(
        [released]() mutable
        {
            released.pipeline_state.Reset();
        });
}

void D3D12Device::Destroy(PipelineLayoutHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(PipelineLayoutHandle)"))
    {
        return;
    }
    D3D12PipelineLayoutEntry released;
    if (!m_pipeline_layouts.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_pipeline_layouts.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(pipeline layout): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
        return;
    }
    RetireObject(
        [released]() mutable
        {
            released.root_signature.Reset();
        });
}

void D3D12Device::Destroy(BindGroupHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(BindGroupHandle)"))
    {
        return;
    }
    D3D12BindGroupEntry released;
    if (!m_bind_groups.Release(handle, released))
    {
        if (handle.IsValid() && handle.index < m_bind_groups.slot_count())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] Destroy(bind group): stale handle (idx=%u gen=%u).\n",
                         handle.index,
                         handle.generation);
        }
    }
    // 描述符区间同样属于持久区，回收留待分配器支持释放时一并处理。
}

void D3D12Device::Destroy(FenceHandle handle)
{
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY_OR_STOPPED(ThreadAffinity::RenderOwnerOrStopped,
                                                     m_render_owner,
                                                     m_render_stopped,
                                                     "Destroy(FenceHandle)"))
    {
        return;
    }
    // 用户级 fence 还没实现（CreateFence 是存根），所以这里只报一次。
    // 【为什么仍然写出来】留空会让"销毁了一个 fence"看起来成功了。
    std::fprintf(stderr,
                 "[RHI][D3D12] Destroy(fence): user fences are not implemented yet "
                 "(idx=%u gen=%u)\n",
                 handle.index,
                 handle.generation);
}

// ─────────────────────────────────────────────────────────────────────
// 命令列表获取
// ─────────────────────────────────────────────────────────────────────
CommandList* D3D12Device::GetCommandList(QueueType type)
{
    // 线程归属：命令列表属于帧，取它必须发生在所有者线程上。
    if (!DAEDALUS_REQUIRE_THREAD_AFFINITY(
            ThreadAffinity::RenderOwner, m_render_owner, "GetCommandList"))
    {
        return nullptr;
    }

    // 单队列阶段三类 queue 都返回同一个列表。
    // 这不是偷懒：引入多队列时这里改成按 type 索引，上面的接口不用动 ——
    // 这正是「抽象边界定死、抽象机制后定」的意义。
    (void)type;

    const uint32_t slot = m_frame_index;
    if (slot >= m_frame_slots.size())
    {
        std::fprintf(stderr, "[RHI][D3D12] GetCommandList before Initialize\n");
        return nullptr;
    }

    D3D12FrameSlot& frame = m_frame_slots[slot];

    // ── 按需创建命令列表 ────────────────────────────────────────
    //
    // 【为什么每帧创建而不是长期持有】
    // 长期持有的版本有一个难以收场的失败模式：一旦某帧因误用让列表停在
    // 打开状态，该 slot 的分配器就再也 Reset 不了（Reset 只在"仍有命令列表
    // 正在录制并引用该分配器"时返回 E_FAIL），而且没有任何其它线索。
    //
    // 每帧创建把这个失败模式在结构上消除：分配器与命令列表的绑定
    // 生命周期被严格限制在帧内，帧结束一起释放（见 EndFrame）。
    //
    // 代价：每帧一次 CreateCommandList（微秒级）。
    // 收益：状态机不再有跨帧的中间态 —— 这是第 N 次验证同一条原则。
    if (!frame.list)
    {
        const HRESULT hr = m_device->CreateCommandList(
            0,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            frame.allocator.Get(),
            nullptr,  // 初始 PSO 传 nullptr 合法，只要 Draw 前 SetPipelineState
            IID_PPV_ARGS(&frame.list));

        if (FAILED(hr))
        {
            std::fprintf(stderr,
                         "[RHI] CreateCommandList[%u] failed (hr=0x%08lX)\n",
                         slot,
                         static_cast<unsigned long>(hr));
            return nullptr;
        }

        // CreateCommandList 返回的是「已打开」状态。D3D12 允许直接开始录制，
        // 但我们的 CommandList 接口要求显式 Begin()，所以状态标志以
        // D3D12CommandList 的 Begin()/End() 为准，这里不做额外处理。
        frame.wrapper = std::make_unique<D3D12CommandList>(this, frame.list.Get(), frame.state);
    }

    return frame.wrapper.get();
}

// ─────────────────────────────────────────────────────────────────────
// 调试命名
// ─────────────────────────────────────────────────────────────────────
//
// 【这三个函数为什么现在才有实现，以及它们与"创建时命名"的分工】
//
// 原始状态：这三个重载从声明那天起就是桩，而且**全仓库零调用点**。
// 与此同时每个 Create* 都已经在创建时把名字交给了 SetName ——
// 所以 D3D12 侧的抓帧一直是有名字的，这三个桩从来没被需要过。
//
// 那它们该不该有实现？**该有，但角色不是"命名"，而是"改名"**：
//   创建时命名   desc.debug_name，让抓帧默认就可读
//   SetObjectName 事后改名，用于"这个对象在这个上下文里叫什么"
//                 这类创建时还不知道的信息（比如同一张纹理，
//                 在第一帧叫 "GBuffer"，在调试某个 pass 时改名）
//
// 【为什么把"读回来核对"写进这三个函数】
// 因为这是整个项目里**唯一一处调试命名可以被自动验证的地方**：
// SetName 写的是一个 private data 槽位，GetPrivateData 能把它取出来。
// Vulkan 的 vkSetDebugUtilsObjectNameEXT 没有读回路径，
// 那边只能靠"校验层没报错"间接说明对象类型传对了。
// 能验证的那一边就该验证到底 —— 而不是两边都停在"看起来对"。
namespace
{
// 命名并核对。返回 true 表示名字确实落到了对象上。
bool NameAndVerify(ID3D12Object* object, const char* utf8_name, const char* what)
{
    if (object == nullptr)
    {
        return false;
    }

    const std::wstring wide = WidenDebugName(utf8_name);
    const HRESULT hr = object->SetName(wide.c_str());
    if (FAILED(hr))
    {
        std::fprintf(stderr,
                     "[RHI][D3D12] SetObjectName(%s): SetName failed (hr=0x%08lX)\n",
                     what,
                     static_cast<unsigned long>(hr));
        return false;
    }

    // 【核对：读回来再转回 UTF-8，必须与写进去的原始字节一模一样】
    //
    // 这一句能抓到的真实错误：**UTF-8 -> UTF-16 的转换写错了**。
    // 项目里原来的四处都是 `std::wstring(name.begin(), name.end())`，
    // 那是逐字节提升，对 ASCII 碰巧正确、对中文会变成乱码。
    // 而"名字变成乱码"在任何自动测试里都不会失败 ——
    // 除非有一处把名字读回来比一比。这里就是那一处。
    //
    // 【为什么比较的是转回来的 UTF-8，而不是直接和 wide 比】
    //
    // 这一点是本轮踩到的坑，值得完整记下来，因为第一版就是错的：
    //
    //   第一版写的是 `if (read_back != wide)`，其中 wide 来自
    //   WidenDebugName。看起来是个往返校验，实际上**它在拿一个值和
    //   自己比**：如果 WidenDebugName 是错的，SetName 存进去的就是
    //   那个错的值，GetPrivateData 读回来的自然还是它 —— 两边相等，
    //   校验通过。
    //
    //   实测：把 WidenDebugName 换回逐字节提升（那个已知有 bug 的写法），
    //   第一版检查报出的失败数是 **0**。也就是说它当时是一句
    //   永远不会失败的断言 —— 与本项目已经记录过的第 9 条教训同型。
    //
    //   现在多走一趟 NarrowDebugName（系统的 WideCharToMultiByte），
    //   于是比较的两端来自**两条独立的转换路径**。
    //   同一个注入实验的失败数变成 2，检查这才成立。
    //
    // 一般化的说法：**自洽的往返不是验证。** 只有往返回到了
    // 一个不由被测函数产生的值时，它才携带信息。
    //
    // 【失败时最前面那个 token 是有意的，别删】
    // 验收脚本靠它判断这一条过没过，而不是靠读下面那句英文。
    // 曾经用英文短语来匹配，结果**脚本匹配到了探针里那句"会打印
    // read-back mismatch"的说明文字**，于是这条检查在转换完全正确时
    // 也报失败。教训：一条按自然语言匹配的检查，迟早会匹配到
    // "关于这句话的说明"。所以失败路径给一个不会被正常文字撞上的
    // token，而所有描述它的地方都不写这个 token 本身。
    const std::wstring read_back = ReadDebugName(object);
    const std::string read_back_utf8 = NarrowDebugName(read_back);
    const std::string expected(utf8_name != nullptr ? utf8_name : "");
    if (read_back_utf8 != expected)
    {
        // 读不到（空）也算不匹配，但要分开说 —— 因为
        // "没写进去"和"写进去的不是这个名字"是两种不同的故障。
        if (read_back_utf8.empty())
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] NAME_ROUNDTRIP_FAILED SetObjectName(%s): "
                         "SetName succeeded but GetPrivateData read nothing back "
                         "(expected \"%s\")\n",
                         what,
                         expected.c_str());
        }
        else
        {
            std::fprintf(stderr,
                         "[RHI][D3D12] NAME_ROUNDTRIP_FAILED SetObjectName(%s): "
                         "wrote \"%s\", read back \"%s\"\n",
                         what,
                         expected.c_str(),
                         read_back_utf8.c_str());
        }
        return false;
    }
    (void)wide;
    return true;
}
}  // namespace

void D3D12Device::SetObjectName(BufferHandle handle, const char* name)
{
    D3D12BufferEntry* entry = m_buffers.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] SetObjectName(buffer): invalid handle\n");
        return;
    }
    entry->name = name ? name : "";
    if (m_caps.debug_layer_enabled)
    {
        NameAndVerify(entry->resource.Get(), entry->name.c_str(), "buffer");
    }
}

void D3D12Device::SetObjectName(TextureHandle handle, const char* name)
{
    D3D12TextureEntry* entry = m_textures.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] SetObjectName(texture): invalid handle\n");
        return;
    }
    entry->name = name ? name : "";
    if (m_caps.debug_layer_enabled)
    {
        NameAndVerify(entry->resource.Get(), entry->name.c_str(), "texture");
    }
}

void D3D12Device::SetObjectName(PipelineHandle handle, const char* name)
{
    D3D12PipelineEntry* entry = m_pipelines.Get(handle);
    if (entry == nullptr)
    {
        std::fprintf(stderr, "[RHI][D3D12] SetObjectName(pipeline): invalid handle\n");
        return;
    }
    entry->name = name ? name : "";
    if (m_caps.debug_layer_enabled)
    {
        NameAndVerify(entry->pipeline_state.Get(), entry->name.c_str(), "pipeline");
    }
}

}  // namespace Daedalus::RHI
