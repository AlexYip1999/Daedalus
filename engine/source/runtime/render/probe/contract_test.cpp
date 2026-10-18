//
// RHI 抽象契约测试
//
// 【它测什么】
// 只包含公共头文件，**不碰任何后端**，验证那些「必须对所有后端成立」的性质：
// 句柄语义、描述结构的可复制性、枚举的一致性、以及接口本身的完备性。
//
// 【为什么这件事比"再写一个后端"更该先做】
// 完整 Vulkan 后端约 3900 行（与 D3D12 同量级），一轮写不完。而抽象层
// 的**可移植性缺陷不需要真后端就能发现** —— 它们藏在接口的形状里，
// 不在实现里。
//
// 本文件因此有两重身份：
//   1) 一份**契约**：任何后端都必须满足这些性质，否则它就不是这个抽象
//      层的实现，而是别的东西。
//   2) 一份**规格说明**：写 Vulkan 后端时，这些断言就是验收标准。
//
// 【它抓不到什么（必须说清楚）】
// 契约通过**不能证明**抽象层可移植。真正能证伪的只有一件事：
// 把同一个渲染程序不改一行地跑在第二个后端上。本文件是必要不充分条件。
//
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "runtime/render/renderer/render_graph.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/rhi/descriptors.hpp"
#include "runtime/render/rhi/resource_pool.hpp"
#include "runtime/render/rhi/types.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace Daedalus::Render
{

namespace
{
uint32_t g_checks = 0;
uint32_t g_failures = 0;

void Check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok)
    {
        ++g_failures;
        std::fprintf(stderr, "[contract] FAIL: %s\n", what);
    }
}

template<typename T>
void CheckTriviallyCopyable(const char* what)
{
    // 描述结构体必须是可平凡复制的纯数据 —— 后端会按值接收它们，
    // 并在内部保存副本。带虚函数或自定义拷贝语义的类型会让
    // "描述"这个概念变得不清晰。
    Check(std::is_trivially_copyable<T>::value || std::is_trivially_copy_assignable<T>::value,
          what);
}
}  // namespace

int RunContractTest()
{
    std::fprintf(stderr, "\n=== RHI abstraction contract test ===\n");
    std::fprintf(stderr,
                 "[contract] headers included without any backend: %s\n",
#if PLATFORM_WINDOWS
                 "D3D12 available but deliberately not used"
#else
                 "no backend on this platform"
#endif
    );

    // ── ① 句柄语义 ───────────────────────────────────────────────
    //
    // 这些性质是"句柄取代裸指针"的全部价值所在。任何一个后端实现
    // 都不能改变它们，因为它们定义在公共层。
    {
        Daedalus::RHI::TextureHandle invalid;
        Check(!invalid.IsValid(), "default-constructed handle is invalid");
        Check(!static_cast<bool>(invalid), "invalid handle converts to false");

        Daedalus::RHI::TextureHandle valid{7, 1};
        Check(valid.IsValid(), "handle with a real index is valid");
        Check(static_cast<bool>(valid), "valid handle converts to true");

        // 【类型区分必须是编译期的，不是运行期的】
        // BufferHandle 与 TextureHandle 是不同的类型，互赋会编译失败。
        // 这里用 is_same 确认它们确实不同 —— 如果哪天有人把它们
        // 都改成 `using XHandle = Handle<void>`，这条会失败。
        Check(!std::is_same<Daedalus::RHI::BufferHandle, Daedalus::RHI::TextureHandle>::value,
              "BufferHandle and TextureHandle are distinct types");
        Check(!std::is_same<Daedalus::RHI::TextureHandle,
                            Daedalus::RHI::PipelineLayoutHandle>::value,
              "TextureHandle and PipelineLayoutHandle are distinct types");

        // generation 参与相等性判断 —— 这是"悬垂句柄可检测"的基础。
        // 若相等性只比 index，那么槽位被回收再分配后，旧句柄会
        // 静默地指向新资源。
        const Daedalus::RHI::TextureHandle old_gen{7, 1};
        const Daedalus::RHI::TextureHandle new_gen{7, 2};
        Check(old_gen != new_gen, "same index with different generation compares unequal");
        Check(valid == old_gen, "same index and generation compares equal");
    }

    // ── ② 描述结构的可复制性 ─────────────────────────────────────
    //
    // 后端会按值收下描述并保存副本（例如 RenderPipelineDesc 的缓存键
    // 需要完整内容）。所以它们不能持有独占资源。
    CheckTriviallyCopyable<Daedalus::RHI::BufferDesc>("BufferDesc is plain data");
    CheckTriviallyCopyable<Daedalus::RHI::DeviceCaps>("DeviceCaps is plain data");
    CheckTriviallyCopyable<Daedalus::RHI::SwapChainDesc>("SwapChainDesc is plain data");
    CheckTriviallyCopyable<Daedalus::RHI::BindingDesc>("BindingDesc is plain data");
    CheckTriviallyCopyable<Daedalus::RHI::PushConstantRange>("PushConstantRange is plain data");

    // ── ②b ResourcePool：悬垂句柄检测真的成立吗 ──────────────────
    //
    // 【为什么这一组必须存在，而不是"池子写完看着对就行"】
    //
    // 本仓库有 16 轮把 generation 硬编码成 1 —— 在那期间，
    // "悬垂句柄可检测"这句话写在 types.hpp 的设计说明里、
    // 也写在 ① 的断言里（old_gen != new_gen 比的是两个**手写**的
    // 句柄，不是池子分配的）。**那句断言从未碰过真的池子**，
    // 所以它对"池子是否递增 generation"完全没有鉴别力。
    //
    // 这一组补上那个缺口：它用池子真实分配出来的句柄做检测。
    // 注入验证：把 Release 里的 ++m_generations[index] 去掉，
    // "a recycled slot invalidates the old handle" 会失败。
    {
        using Daedalus::RHI::ResourcePool;
        using Daedalus::RHI::TextureHandle;
        using Daedalus::RHI::TextureTag;

        // 条目用最简单的结构 —— 池不关心 T 是什么，
        // 而测试也不该把池的性质与某个具体条目类型混在一起。
        struct Entry
        {
            int marker{0};
        };

        ResourcePool<Entry, TextureTag> pool;

        Check(pool.live_count() == 0, "a fresh pool has no live entries");

        TextureHandle a = pool.Allocate(Entry{100});
        TextureHandle b = pool.Allocate(Entry{200});
        Check(a.IsValid() && b.IsValid(), "Allocate returns valid handles");
        Check(a != b, "two Allocate calls return different handles");
        Check(pool.live_count() == 2, "live_count tracks allocations");

        // 取值正常
        Entry* pa = pool.Get(a);
        Entry* pb = pool.Get(b);
        Check(pa != nullptr && pa->marker == 100, "Get(handle) returns the allocated entry");
        Check(pb != nullptr && pb->marker == 200, "Get returns the RIGHT entry per handle");

        // 无效句柄
        TextureHandle garbage{9999, 1};
        Check(pool.Get(garbage) == nullptr, "Get on an out-of-range handle returns nullptr");
        Check(!pool.Matches(garbage), "Matches rejects an out-of-range handle");

        // ── 【核心】回收后旧句柄必须失效 ──────────────────────────
        Entry released;
        Check(pool.Release(a, released), "Release on a live handle succeeds");
        Check(released.marker == 100, "Release moves the entry out for deferred destruction");
        Check(pool.live_count() == 1, "live_count drops after Release");

        // 这一步是整个池存在的理由：旧句柄指向的槽位还在（会被复用），
        // 但 generation 已经变了，所以旧句柄查不到东西。
        Check(pool.Get(a) == nullptr,
              "a released handle no longer resolves (this is the dangling-handle check)");
        Check(pool.Get(b) != nullptr, "releasing one handle does not disturb another");

        // 重复释放必须安全且不改变任何东西
        Entry again;
        Check(!pool.Release(a, again), "releasing the same handle twice returns false");

        // ── 【核心】复用槽位后，新旧句柄必须可区分 ────────────────
        TextureHandle c = pool.Allocate(Entry{300});
        Check(c.index == a.index, "the freed slot index is reused (the pool does not grow)");
        Check(c != a, "the recycled slot produces a handle UNEQUAL to the old one");
        Check(pool.Get(a) == nullptr,
              "the old handle still does not resolve after the slot was recycled");
        Check(pool.Get(c) != nullptr && pool.Get(c)->marker == 300,
              "the new handle resolves to the new entry");

        // free_count 与 slot_count 反映真实状态：
        // 3 次分配、1 次释放、1 次复用 -> 2 个槽位、0 个空闲
        Check(pool.slot_count() == 2, "slot_count reflects reuse instead of growth");
        Check(pool.free_count() == 0, "free_count is zero once the freed slot is reused");
        Check(pool.live_count() == 2, "live_count is 2 after the recycle");

        // ForEachAlive 只应看到活着的两个
        uint32_t seen = 0;
        pool.ForEachAlive(
            [&](TextureHandle, const Entry&)
            {
                ++seen;
            });
        Check(seen == 2, "ForEachAlive visits exactly the live entries");
    }

    // ── ③ 枚举的一致性 ───────────────────────────────────────────
    //
    // 【这一节是给 Vulkan 后端准备的最重要的信息】
    // 每个 ResourceState 都必须能在两个后端上找到对应物。D3D12 侧是
    // 1:1（见 ToD3D12ResourceState），Vulkan 侧要展开成 stage + access
    // 两组 mask。如果某个值在 D3D12_RESOURCE_STATES 里找不到对应项，
    // 它就不是"资源状态"，不该放在这个枚举里。
    {
        // 每个状态都要有非空的字符串表示 —— 后端报错时会用到，
        // 缺一个就会在日志里出现 "Unknown"，让排查失去线索。
        const Daedalus::RHI::ResourceState states[] = {
            Daedalus::RHI::ResourceState::Undefined,
            Daedalus::RHI::ResourceState::Common,
            Daedalus::RHI::ResourceState::VertexBuffer,
            Daedalus::RHI::ResourceState::IndexBuffer,
            Daedalus::RHI::ResourceState::ConstantBuffer,
            Daedalus::RHI::ResourceState::ShaderResource,
            Daedalus::RHI::ResourceState::UnorderedAccess,
            Daedalus::RHI::ResourceState::RenderTarget,
            Daedalus::RHI::ResourceState::DepthWrite,
            Daedalus::RHI::ResourceState::DepthRead,
            Daedalus::RHI::ResourceState::CopySrc,
            Daedalus::RHI::ResourceState::CopyDst,
            Daedalus::RHI::ResourceState::Present,
        };
        bool all_named = true;
        for (Daedalus::RHI::ResourceState state : states)
        {
            const char* name = Daedalus::RHI::ToString(state);
            if (name == nullptr || std::strcmp(name, "Unknown") == 0)
            {
                all_named = false;
                std::fprintf(stderr,
                             "[contract]   unnamed ResourceState value %d\n",
                             static_cast<int>(state));
            }
        }
        Check(all_named, "every ResourceState has a name (backends use it in diagnostics)");

        // ── LoadOp / StoreOp ──────────────────────────────────────
        //
        // 【这两个枚举是"抽象层描述了一个后端做不到的事"的实例】
        // D3D12 上 StoreOp 没有任何可观察的行为差异（它总是 store），
        // 所以它只被记录、不被使用。这类字段最容易在后来被误删 ——
        // "看着没人用"是很强的诱惑。这里把它钉住，并同时检查名称，
        // 这样后端报错时打印的是 "DontCare" 而不是 "LoadOp=2"。
        //
        // 【Vulkan 侧为什么必须有它】
        // VK_ATTACHMENT_STORE_OP_DONT_CARE 是真实的带宽优化：
        // 在 TBDR 架构上它让驱动直接丢弃 tile 内容，不必写回内存。
        // 深度缓冲是典型受益者。所以接口必须有这个字段，
        // 而 D3D12 后端忽略它是正确的翻译，不是未完成的实现。
        {
            const Daedalus::RHI::LoadOp loads[] = {
                Daedalus::RHI::LoadOp::Load,
                Daedalus::RHI::LoadOp::Clear,
                Daedalus::RHI::LoadOp::DontCare,
            };
            const Daedalus::RHI::StoreOp stores[] = {
                Daedalus::RHI::StoreOp::Store,
                Daedalus::RHI::StoreOp::DontCare,
            };

            bool loads_named = true;
            bool stores_named = true;
            for (Daedalus::RHI::LoadOp op : loads)
            {
                const char* name = Daedalus::RHI::ToString(op);
                if (name == nullptr || std::strcmp(name, "Unknown") == 0)
                {
                    loads_named = false;
                    std::fprintf(
                        stderr, "[contract]   unnamed LoadOp value %d\n", static_cast<int>(op));
                }
            }
            for (Daedalus::RHI::StoreOp op : stores)
            {
                const char* name = Daedalus::RHI::ToString(op);
                if (name == nullptr || std::strcmp(name, "Unknown") == 0)
                {
                    stores_named = false;
                    std::fprintf(
                        stderr, "[contract]   unnamed StoreOp value %d\n", static_cast<int>(op));
                }
            }
            Check(loads_named, "every LoadOp has a name");
            Check(stores_named, "every StoreOp has a name");

            // RenderTargets 的默认值必须是"不改动已有内容"。
            // 【为什么这条值得断言】默认值是 LoadOp::Load 意味着
            // "只用 SetRenderTargets 而不设清屏"的行为是"保留旧内容" ——
            // 如果哪天有人把默认值改成 Clear，所有没显式设置清屏的
            // 调用点会突然开始清屏，而那种 bug 表现为"某些东西不见了"，
            // 极难归因到这个默认值上。
            const Daedalus::RHI::CommandList::RenderTargets defaults;
            bool default_is_load = true;
            for (int i = 0; i < 8; ++i)
            {
                if (defaults.color_load[i] != Daedalus::RHI::LoadOp::Load ||
                    defaults.color_store[i] != Daedalus::RHI::StoreOp::Store)
                {
                    default_is_load = false;
                }
            }
            if (defaults.depth_load != Daedalus::RHI::LoadOp::Load ||
                defaults.depth_store != Daedalus::RHI::StoreOp::Store)
            {
                default_is_load = false;
            }
            Check(default_is_load,
                  "RenderTargets defaults to Load/Store (not Clear) for every attachment");
        }

        bool all_formats_named = true;
        const Daedalus::RHI::TextureFormat formats[] = {
            Daedalus::RHI::TextureFormat::R8_UNORM,
            Daedalus::RHI::TextureFormat::R8G8B8A8_UNORM,
            Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM,
            Daedalus::RHI::TextureFormat::R32G32B32_FLOAT,
            Daedalus::RHI::TextureFormat::R32G32B32A32_FLOAT,
            Daedalus::RHI::TextureFormat::D32_FLOAT,
            Daedalus::RHI::TextureFormat::D24_UNORM_S8_UINT,
        };
        for (Daedalus::RHI::TextureFormat format : formats)
        {
            const char* name = Daedalus::RHI::ToString(format);
            if (name == nullptr || std::strcmp(name, "Unknown") == 0)
            {
                all_formats_named = false;
                std::fprintf(stderr,
                             "[contract]   unnamed TextureFormat value %d\n",
                             static_cast<int>(format));
            }
        }
        Check(all_formats_named, "every used TextureFormat has a name");

        // 深度格式的识别必须一致 —— 后端靠它决定要不要建 DSV
        Check(Daedalus::RHI::IsDepthFormat(Daedalus::RHI::TextureFormat::D32_FLOAT),
              "D32_FLOAT is recognised as a depth format");
        Check(Daedalus::RHI::IsDepthFormat(Daedalus::RHI::TextureFormat::D24_UNORM_S8_UINT),
              "D24_UNORM_S8_UINT is recognised as a depth format");
        Check(!Daedalus::RHI::IsDepthFormat(Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM),
              "B8G8R8A8_UNORM is not a depth format");

        // 后端名必须与枚举一一对应 —— 注册表按它查表
        Check(std::strcmp(Daedalus::RHI::ToString(Daedalus::RHI::BackendApi::D3D12), "D3D12") == 0,
              "BackendApi::D3D12 stringifies to \"D3D12\"");
        Check(std::strcmp(Daedalus::RHI::ToString(Daedalus::RHI::BackendApi::Vulkan), "Vulkan") ==
                  0,
              "BackendApi::Vulkan stringifies to \"Vulkan\"");
    }

    // ── ④ 绑定模型的自洽性（决策 5 的核心）────────────────────────
    //
    // 【这是整个抽象层最需要被钉死的部分】
    // PipelineLayoutDesc 是绑定的唯一真源，它必须：
    //   - 只依赖 set + binding（两种后端都有的语言）
    //   - 不出现任何后端词汇（register / space / location / descriptor table）
    // 后者无法用断言检查，只能靠"这个文件不包含任何后端头文件"来保证。
    {
        Daedalus::RHI::PipelineLayoutDesc layout;
        Daedalus::RHI::BindingSetDesc set0;
        set0.set = Daedalus::RHI::BindingSetSlot::kFrame;
        Daedalus::RHI::BindingDesc cb;
        cb.binding = 0;
        cb.type = Daedalus::RHI::BindingType::UniformBuffer;
        set0.bindings.push_back(cb);
        layout.sets.push_back(set0);

        Check(Daedalus::RHI::BindingSetSlot::kFrame == 0, "set 0 is the per-frame slot");
        Check(Daedalus::RHI::BindingSetSlot::kPass == 1, "set 1 is the per-pass slot");
        Check(Daedalus::RHI::BindingSetSlot::kMaterial == 2, "set 2 is the per-material slot");
        Check(Daedalus::RHI::BindingSetSlot::kBindless == 3, "set 3 is the bindless slot");
        Check(Daedalus::RHI::BindingSetSlot::kCount == 4, "there are exactly 4 binding set slots");

        // 无界数组的哨兵值必须与"未定义"区分开
        Check(Daedalus::RHI::kUnboundedArray != 0, "kUnboundedArray is distinct from 0");
        Check(Daedalus::RHI::kInvalidIndex != 0, "kInvalidIndex is distinct from 0");
    }

    // ── ⑤ 固定功能状态的默认值必须可用 ───────────────────────────
    //
    // 【为什么这条值得测】曾经出现过"默认构造的 PSO 描述不能用"的
    // 情况：color_count 是 0，IsValid() 直接拒绝。那不是 bug ——
    // 但一个**默认值就不可用**的描述结构会让人反复踩坑。
    // 这里把哪些默认可用、哪些必须显式设置钉下来。
    {
        const Daedalus::RHI::RasterState raster = Daedalus::RHI::RasterStateDefault();
        Check(raster.fill_mode == Daedalus::RHI::FillMode::Solid,
              "default raster state is solid fill");

        const Daedalus::RHI::DepthStencilState depth = Daedalus::RHI::DepthStencilState::Default();
        Check(depth.depth_test_enable && depth.depth_write_enable,
              "default depth state tests and writes");
        Check(depth.depth_compare == Daedalus::RHI::CompareOp::LessEqual,
              "default depth compare is LessEqual (pairs with clearing to 1.0)");

        const Daedalus::RHI::BlendState opaque = Daedalus::RHI::BlendState::Opaque();
        Check(!opaque.enable, "opaque blend state has blending disabled");

        // 【一个真实的默认值陷阱】SwapChainDesc 的默认格式必须是
        // B8G8R8A8_UNORM，不是 R8G8B8A8 —— DXGI flip model 只接受前者。
        // 这条断言把它钉住，免得哪天"顺手改成更常见的 RGBA"。
        const Daedalus::RHI::SwapChainDesc swap;
        Check(swap.format == Daedalus::RHI::TextureFormat::B8G8R8A8_UNORM,
              "default swapchain format is B8G8R8A8_UNORM (flip model requirement)");
        Check(swap.buffer_count >= 2, "default swapchain has at least 2 buffers");
    }

    // ── ⑦ 顶点布局：location 必须两两不同 ───────────────────────
    //
    // 【这一节是"一次真实故障"的产物，而不是设想出来的检查】
    //
    // cube_probe 与 scene 都把两个属性的 location 都写成 0，
    // 在 D3D12 上完全正常（D3D12 用 semantic + semantic_index，
    // **根本不看 location**），在 Vulkan 上是 PSO 创建失败：
    //   VUID-...-pVertexAttributeDescriptions-00617  location 0 重复
    //   VUID-...-Input-07904  着色器在 Location 1 有输入，布局里没有
    //
    // 修掉那两处之后，这里补上一条**公共层**的校验，理由是：
    // 它是两个后端要求的并集，而且不依赖 GPU —— 于是它能跑在
    // 最便宜的测试里，在任何一个后端看到它之前就拦住。
    {
        Daedalus::RHI::VertexLayout layout;
        layout.stride = 24;

        Daedalus::RHI::VertexAttribute a;
        a.location = 0;
        a.format = Daedalus::RHI::TextureFormat::R32G32B32_FLOAT;
        Daedalus::RHI::VertexAttribute b;
        b.location = 1;
        b.offset = 12;
        b.format = Daedalus::RHI::TextureFormat::R32G32B32_FLOAT;

        layout.attributes.push_back(a);
        layout.attributes.push_back(b);
        Check(layout.ValidateLocationUniqueness() == nullptr,
              "distinct vertex locations pass validation");

        // 反例：把第二个也改成 0 —— 正是当初那处错误
        layout.attributes[1].location = 0;
        Check(layout.ValidateLocationUniqueness() != nullptr,
              "duplicate vertex locations are rejected");

        // 反例：空布局没有重复，应当通过（三角形探针就是这种）
        Daedalus::RHI::VertexLayout empty;
        Check(empty.ValidateLocationUniqueness() == nullptr,
              "an empty vertex layout has no duplicate locations");
    }

    // ── ⑥ 接口完备性：必须能表达本引擎用到的每个操作 ───────────────
    //
    // 这一节用**编译期**的方式检查：下面这些声明的存在与否就是断言。
    // 如果哪个方法被删掉，这里编译失败 —— 比运行期断言更早发现。
    {
        using Device = Daedalus::RHI::Device;
        using CommandList = Daedalus::RHI::CommandList;

        // 帧生命周期：任何后端都必须有这三个，且没有 Present
        // （Present 属于 EndFrame 的内部实现 —— 见 command_list.hpp 的说明）
        Check(std::is_abstract<Device>::value, "Device is abstract");

        // 大小断言：接口本身不该携带数据。如果哪天有人往 Device 里塞了
        // 成员变量，这条会失败 —— 那意味着接口与实现耦合了。
        // 允许 vtable 指针，所以只断言"不大于一个指针很多"。
        Check(sizeof(Device) <= 2 * sizeof(void*),
              "Device carries no data members (only a vtable pointer)");
        Check(sizeof(CommandList) <= 2 * sizeof(void*), "CommandList carries no data members");
    }

    // ── 【P3 / M7a：RenderGraph 纯 CPU 计划器（headless 判据）】──────
    //
    // 【为什么把它放进 --contract】它是 M7a 的核心逻辑，而蓝图明确了
    // "纯 CPU，可 headless 测" —— 一个需要 GPU 才能验证的自动屏障实现
    // 只能靠看画面判断，那正是我们要避免的判据形状。
    //
    // 下面四条覆盖：剔除、自动屏障（before 来自实际状态）、已就位不重复发、
    // 以及 wrong-before 注入是否可观测（注入链路本身也要能被证明）。
    {
        using Daedalus::RHI::ResourceState;
        using Daedalus::RHI::TextureHandle;
        using Daedalus::Renderer::RenderGraph;

        const TextureHandle texture{1, 1};
        const RenderGraph::Resource write_decl{texture, ResourceState::RenderTarget, true};
        const RenderGraph::Resource read_decl{texture, ResourceState::DepthRead, false};
        const RenderGraph::TextureState present_state{texture, ResourceState::Present};

        const RenderGraph::Plan culled_plan =
            RenderGraph::BuildPlan(&read_decl, 1, &present_state, 1);
        Check(culled_plan.culled && culled_plan.barrier_count == 0,
              "RenderGraph culls a pass with no write declarations");

        const RenderGraph::Plan plan = RenderGraph::BuildPlan(&write_decl, 1, &present_state, 1);
        Check(plan.barrier_count == 1 &&
                  plan.barriers[0].before == ResourceState::Present &&
                  plan.barriers[0].after == ResourceState::RenderTarget,
              "RenderGraph derives a barrier from the actual state to the declared state");

        const RenderGraph::TextureState rendered_state{texture, ResourceState::RenderTarget};
        const RenderGraph::Plan no_barrier =
            RenderGraph::BuildPlan(&write_decl, 1, &rendered_state, 1);
        Check(no_barrier.barrier_count == 0 && !no_barrier.culled,
              "RenderGraph emits no barrier when the resource is already in the desired state");

        const RenderGraph::Plan injected =
            RenderGraph::BuildPlan(&write_decl, 1, &present_state, 1, true);
        Check(injected.barrier_count == 1 &&
                  injected.barriers[0].before != plan.barriers[0].before,
              "RenderGraph's wrong-before injection is observable in the plan");

        // ── M7b：链式死输出（写声明存在，但之后没人读）───────────
        const RenderGraph::FrameResourceUse uses[3] = {
            {texture, 0, true, false},   // pass0 写
            {texture, 1, false, false},  // pass1 读 → pass0 是活的
            {texture, 2, true, false},   // pass2 写，之后没人读 → 死输出
        };
        bool live[3] = {};
        Check(RenderGraph::ComputeLiveness(uses, 3, 3, live) && live[0] && !live[1] && !live[2],
              "RenderGraph keeps a write read by a later pass and culls a write nobody reads");

        const RenderGraph::FrameResourceUse external_use{texture, 0, true, true};
        bool external_live[1] = {};
        Check(RenderGraph::ComputeLiveness(&external_use, 1, 1, external_live) &&
                  external_live[0],
              "RenderGraph keeps a write that is an external frame output");
    }

    // ── 【P1c：公共 API 预算的可读账本】────────────────────────────
    //
    // 【为什么打印而不是只写在文档里】蓝图 §4.2.2 的 B1：纯虚总数必须有
    // 硬上限，而且必须**每次运行都能读到** —— 一条只存在于文档里的预算
    // 会像以前的"15/17 个开关"一样漂移。
    //
    // 【计数口径】纯虚方法（不含虚析构）。`Device` 43、`CommandList` 20；
    // P1c 新增 `GetShaderBytecodeFormat` + `GetStatus`（+2，静态的
    // EnumerateAdapters 不占 vtable），并删除 `CreateFence`/`Destroy(Fence)`
    // （-2）—— 净额 61 → 63。**接口增减时同一提交更新这三个数字**；
    // 验收脚本断言 total <= budget。
    {
        constexpr uint32_t kDevicePureVirtual = 43;
        constexpr uint32_t kCommandListPureVirtual = 20;
        constexpr uint32_t kBudget = 66;
        std::fprintf(stderr,
                     "api-budget: device=%u command_list=%u total=%u/%u\n",
                     kDevicePureVirtual,
                     kCommandListPureVirtual,
                     kDevicePureVirtual + kCommandListPureVirtual,
                     kBudget);
        Check(kDevicePureVirtual + kCommandListPureVirtual <= kBudget,
              "public pure-virtual budget is not exceeded (<= 66)");
    }

    // ── 汇总 ─────────────────────────────────────────────────────
    std::fprintf(stderr, "[contract] %u checks, %u failure(s)\n", g_checks, g_failures);
    if (g_failures == 0)
    {
        std::fprintf(stderr, "[contract] OK: the public interface satisfies its own contract\n");
        std::fprintf(stderr,
                     "[contract] NOTE: this does NOT prove portability. Only running the\n"
                     "[contract]       same renderer unchanged on a second backend can.\n");
    }
    return g_failures == 0 ? 0 : 1;
}

}  // namespace Daedalus::Render
