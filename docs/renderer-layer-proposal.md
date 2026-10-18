# `renderer/` 层接口（已定案：R1–R4 已实现，按历史记录保留）

> **2026-10-17 标注：** 本文已定案 —— `R1`–`R4` 全部实现并有验证记录
> （摘要见 `docs/roadmap.md` §3）。下面"提案 / 待 review"的行文保留为**历史语境**，
> 不代表当前状态；"下一步"只在 `docs/roadmap.md` §4.2。

> **这份文档是提案，不是决定。**
>
> 最初约定的协作方式是「我写关键接口与骨架、你填实现、我做 review」。
> `Mesh` 我直接写了，因为它的形状几乎被现有代码决定（把三处重复的
> 样板收拢），没有多少设计自由度。而 `RenderObject` 与 `Renderer`
> **有** —— 它们决定了上层怎么写渲染代码，是这一层真正的接口。
>
> 所以这一份只到"画出来给你看"为止。**你点头我再写代码。**

> **配套读一份**：`docs/ue-critique-and-our-roadmap.md`。
> UE 的渲染框架问题不在底层，而在 **L3 场景渲染器层**（2,220 行命令式
> `Render`、197 个 `if`、"代码中不存在任何描述本帧 pass 列表的数据结构"）。
> 那份文档把这条结论映射到我们的状态并给出路线。
> **本提案的 `R1` 就是那条路线的第 1 步。**

> **全局排期见 `docs/roadmap.md`。** 本文件只定义 `renderer/` 层的形状与
> 它自己的落地顺序（`R1`–`R4`），不声称自己是"下一步"。
>
> **§7 是预留设计**（多线程），**现在不实现**。它存在的唯一目的是确认
> "现在的形状不会挡住以后的路"，并记下几条零成本就能立的约束。
> 它不影响 §1–§6 的任何取舍 —— 读完 **§8 的 4 个问题**就能 review 这份提案。

---

## 0. 先看现状：`scene.cpp` 现在是怎么写的

要设计 `Renderer`，先看清它要取代什么。`--scene` 现在的主循环是：

```cpp
for (uint32_t frame = 0; frame < 600; ++frame)
{
    device->BeginFrame();
    CommandList* cmd = device->GetCommandList();
    cmd->Begin();

    const TextureHandle back_buffer = device->GetCurrentBackBuffer(swap_chain);
    cmd->Transition(back_buffer, Present, RenderTarget);

    CommandList::RenderTargets targets;
    targets.color[0]   = back_buffer;
    targets.color_count = 1;
    targets.depth      = depth_buffer;
    targets.has_depth  = true;
    targets.SetColorClear(0, ...);
    targets.SetDepthClear(1.0f, 0);
    cmd->SetRenderTargets(targets);

    cmd->SetPipelineLayout(layout);
    cmd->SetPipeline(pipeline);
    cmd->SetVertexBuffer(0, index_buffer);   // 全局一次
    cmd->SetIndexBuffer(index_buffer, 0, true);

    for (const SceneObject& object : objects)
    {
        // 每物体：写常量缓冲 → 切 BindGroup → 画
        UpdateObjectConstants(object, frame);
        cmd->SetBindGroup(BindingSetSlot::kFrame, object.bind_groups[slot]);
        cmd->DrawIndexed(36, 0, 0);
    }

    cmd->EndRenderPass();
    cmd->Transition(back_buffer, RenderTarget, CopySrc);
    cmd->CopyTextureToBuffer(readback_region);
    cmd->Transition(back_buffer, CopySrc, Present);
    cmd->End();
    device->EndFrame();
}
```

**大约 40 行，而其中与"这个场景是什么"有关的只有中间 6 行。**
其余是：帧边界、状态转换、附着点描述、pass 边界、回读。

这 34 行会**在每个新场景里被重写一遍**。`Renderer` 要收掉的就是它们。

---

## 1. `RenderObject`：一次绘制的完整描述

```cpp
// renderer/render_object.hpp
namespace Daedalus::Renderer
{

// 一次绘制需要知道的一切。**纯数据。**
struct RenderObject
{
    MeshHandle mesh{};                       // 几何（含布局）

    PipelineHandle       pipeline{};         // 用哪条管线
    PipelineLayoutHandle layout{};           // 与 pipeline 配套
    BindGroupHandle      bind_group{};       // set 0：每物体常量

    // 绘制范围（默认整块）
    uint32_t index_count{0};                 // 0 = 用 mesh 的
    uint32_t first_index{0};

    // 排序键。**先按这个排，再按 pipeline 排** —— 见第 3 节
    uint32_t sort_key{0};

    const char* debug_name{nullptr};
};

}
```

### 这里刻意**没有**的东西

| 没有 | 为什么 |
|---|---|
| `Transition` / `ResourceState` | 状态转换是 **Renderer 的职责**，不是每个物体的。让调用方写就成了现在的样子 —— 每个场景重写一遍 |
| `SetVertexBuffer` / `SetIndexBuffer` | 由 `mesh` 决定，调用方不该再写一遍 |
| 每物体的 CB 更新 | 那是**材质/常量系统**的事（M6 后半），现在写进来会把接口钉死在一个还没设计的模型上 |
| `Draw` / `DrawIndexed` 的选择 | 有索引缓冲就 `DrawIndexed`。再加"无索引网格"会让 `MeshDesc` 也变复杂，而目前没有用例 |

> **判断一个字段该不该在这里的方法**：问"两个不同的场景会不会给它不同的值"。
> 会 → 它是 RenderObject 的字段。不会 → 它是 Renderer 的配置。

---

## 2. `Renderer`：帧结构

```cpp
// renderer/renderer.hpp
namespace Daedalus::Renderer
{

struct RendererDesc
{
    RHI::Device* device{nullptr};        // 不持有，生命周期由调用方保证
    const char*  debug_name{nullptr};
};

class Renderer
{
public:
    bool Initialize(const RendererDesc& desc);
    void Shutdown();

    // ── 帧 ───────────────────────────────────────────────────────
    void BeginFrame();                    // = device->BeginFrame + 取命令列表
    void EndFrame();                      // = 提交 + Present

    // ── pass ─────────────────────────────────────────────────────
    //
    // 【为什么用"描述"而不是一串 Set* 调用】
    // 因为 pass 的边界在 Vulkan 上是**硬边界**：pass 内不能拷贝、
    // 不能独立清屏、load/store 只能在开始时定。把它做成一个对象，
    // 这些约束就在类型上，而不是靠调用方记得。
    struct PassDesc
    {
        RHI::TextureHandle  color[8];
        uint32_t            color_count{0};
        RHI::TextureHandle  depth{};
        bool                has_depth{false};

        // load / store 语义（与 RHI 的 RenderTargets 同义）
        RHI::LoadOp         color_load[8]{};
        float               color_clear[8][4]{};
        RHI::LoadOp         depth_load{RHI::LoadOp::Clear};
        float               depth_clear{1.0f};

        const char*         debug_name{nullptr};
    };

    void BeginPass(const PassDesc& pass);
    void Submit(const RenderObject& object);   // 只记录，不立即画
    void EndPass();                            // 排序 + 实际发命令

    // ── 统计（已有 RHI 侧的实现，这里只是转发 + 汇总）────────────
    struct FrameStats
    {
        uint32_t draw_calls{0};            // 上层提交了几个
        uint32_t pipeline_switches{0};     // 实际切了几次 PSO  <- 关键字
        uint32_t bind_group_switches{0};
    };
    const FrameStats& GetLastFrameStats() const;

private:
    RHI::Device* m_device{nullptr};
    // ...
};

}
```

### 三个设计点，都是"为什么这样而不是那样"

**① `Submit` 只记录，`EndPass` 才发命令。**

因为它让 Renderer 有机会做**排序**（第 3 节），而排序必须在所有物体
都知道之后才能做。代价是多一次数组拷贝 —— 几十个物体量级可以忽略。

> 这也正是 UE 的 `FMeshBatch` 收集阶段与 `FMeshDrawCommand` 提交阶段
> 分开的原因：**收集时不排序，排序时不再收集。**

**② 为什么 `PassDesc` 用 RHI 的 `LoadOp` 而不是自己再定义一套。**

因为它们是同一个概念。再定义一套就要写一张翻译表，而那张表只会在
两个枚举增加取值时分叉。**能用同一个类型就用同一个类型。**

**③ `BeginFrame` / `EndFrame` 包了 `device->` 的同名调用 —— 不是多余的转发。**

它们在帧边界上多做两件事：
* `BeginFrame`：确定本帧的 frame slot，并把它交给后面所有需要
  "每帧一份"资源的地方（现在散在 scene.cpp 里）
* `EndFrame`：**断言本帧没有未结束的 pass**。这是把"忘记 `EndPass`"
  从"下一帧行为诡异"变成"当帧立刻报错"

第二条是 `Renderer` 存在的理由之一 —— 现在 `scene.cpp` 里漏掉
`EndRenderPass()` 的后果是拷贝命令在 pass 内发出，而报错来自后端。

---

## 3. 排序：M6 的 "PSO 数量 KPI" 在这里落地

`RenderObject::sort_key` 是给**材质**用的（同类材质靠在一起）。
实际排序规则：

```
1. sort_key 升序        —— 让同类材质相邻
2. pipeline 句柄升序    —— 相邻的同类材质如果 PSO 也相同，就不用切
3. 保持提交顺序（stable）—— 否则透明物体的绘制顺序会变，画面就变了
```

**第 3 条不能省。** `std::sort` 不稳定，用它会让同一份输入产出不同顺序，
而"不透明物体可以任意顺序"这个前提在有混合时就不成立。

排序的收益是可观测的：`FrameStats::pipeline_switches`。现在 `--scene`
的场景里 16 个物体共用 1 个 PSO，所以切 0 次 —— **这个数在 M6 有了
多种材质之后才有意义**，而现在就把它做出来，是为了让那时候能看到
"加了材质之后切了多少次"。

> 一个现在看起来恒为 0 的统计，只要它是对的，就有价值 ——
> 它给出了"什么时候开始变差"的基线。

---

## 4. 与 UE 的对照（这一段是这份草案存在的另一半理由）

| 本设计 | UE 里对应什么 | UE 为什么更复杂 |
|---|---|---|
| `RenderObject` | `FMeshBatch` + `FMeshDrawCommand` | UE 拆成两个：收集期的 `FMeshBatch`（可变、带材质与顶点工厂）与提交期的 `FMeshDrawCommand`（扁平、可缓存）。拆开是为了**跨帧缓存**：静态物体的 draw command 可以只算一次 |
| `Renderer::BeginPass/EndPass` | `FSceneRenderer::Render` + `FRDGBuilder::AddPass` | UE 的 pass 由 RDG 建图，pass 的读写声明决定了屏障与资源生命周期；我们到 M7 才做 |
| `PassDesc` 里的 load/store | `ERenderTargetLoadAction` / `FAttachment` | 同一个概念 |
| `sort_key` | `FMeshDrawCommandSortKey` | UE 的 key 打包了 PSO 与材质，还分 `Default` / `VertexShader` 等几种模式 |
| `FrameStats` | `r.RHICmdBypass` 一类统计 + `FSceneRenderer` 的 mesh draw 计数 | UE 的统计体系大得多 |
| **没有 RHIThread** | `FRHICommandList` 的 immediate / deferred 两条路 | 见 README 的"本层明确不做的事" |

**最值得对照的一条**：UE 把收集与提交拆成两个阶段，是为了**跨帧缓存
draw command**。我们暂时不缓存（每帧重收集），因为物体数量在两位数 ——
但 `Submit` / `EndPass` 的分离让"以后加缓存"不需要改接口。

> **接口的形状要为未来的优化留位置，但不为它付代价。**

---

## 5. 这份草案**没有**决定的事

明确列出来，免得 review 时以为已经定了：

| 未定 | 为什么现在不定 |
|---|---|
| 材质系统（`Material` / `MaterialInstance`） | 它是 M6 的主体，而它决定 `RenderObject` 里放什么。**先有 Renderer 骨架，再让它长出来**。→ 其中"**要不要做 UE/Unity 那样的上层封装**"这一子问题已于 2026-09 单独定案，见 `material-abstraction-layers.md`（结论：四层分开判断，只有第 ④ 层现在有依据，而它不需要新概念） |
| ~~相机 / 视图~~ | ✅ **已定**（2026-09）：`renderer/camera.hpp`。look-at + 透视参数，位置是**真源**、矩阵按需算。见下 |
| 每帧常量环缓冲（避免 16 份 CB） | 现在每物体每 slot 一份 CB。环缓冲是优化，而且会改 `RenderObject` 的字段 |
| 多线程收集 | 单人学习项目不需要 |
| 视锥剔除 | ~~需要相机，相机的形状还没定~~ → **相机已经有了**，剔除本身仍未做（它是相机 + 批次收集的事） |

> **相机为什么最终这么定**（这一条与本节原先的估计不同）：
>
> 原先写的是"相机的形状**取决于材质怎么组织**"，所以等材质。落地时发现
> 反了 —— 相机有一个**独立于材质**的约束：`camera_position` 迟早要被材质读
> （高光需要视角方向），而"相机在哪"只有从位置推矩阵时才有单一答案。
> 于是相机不必等材质，而**材质反而需要相机先在那里**。
>
> 判据也现成：接入相机前后 `--scene` 的回读必须逐字节相同
> （`43699/877901/0/7`）—— 实测通过。

---

## 6. 我建议的落地顺序

> **本表的步号在跨文档引用时写作 `R1`–`R4`**（其余文档也有自己的步号，
> 而"第 2 步"曾经在三份文档里指三件不同的事）。全局排期见 `docs/roadmap.md`。

如果你认可上面的形状，我会按这个顺序做，**每一步都能单独验证**：

| 步 | 做什么 | 怎么验证 |
|---|---|---|
| **R1** | `Renderer` 骨架 + `RenderObject`，**不加排序** | 把 `scene.cpp` 的循环换成它，两个后端像素不变 ✅ |
| **R2** | 加 `EndPass` 的排序 + `FrameStats` | `pipeline_switches` 在单 PSO 场景下恒为 0；构造两种材质验证它 > 0 |
| **R3** | 加 `EndFrame` 的"未结束 pass"断言 | 注入：故意不调 `EndPass`，必须当帧报错 ✅ |
| **R4** | 材质系统 | `--scene` 用两种材质，`sort_key` 真的起作用 |

> **R3 的两条更正记录。**
>
> ① 检查**不是本轮才写的** —— `Renderer::EndFrame` 与 `Renderer::Shutdown`
> 各有一条「pass 还开着」的报告，早就存在。**缺的是证明它会报**：
> 全仓库没有一处故意不调 `EndPass`，于是那两条从没执行过。
>
> ② 判据里"必须当帧报错"要比字面松一点。当前实现是**报告**（stderr）
> 而**不中断** —— `Renderer::EndFrame` 刻意**不**自动收尾，理由是
> "自动 EndPass 会让'忘记调用'变成无症状"。所以命令列表会被
> `Device::EndFrame` 正常关闭，帧照常提交，只是那批绘制从未发出。
>
> 验证落在 `rhi_probe --selftest` 的用例 5：一个 `color_count = 0` 的 pass
> 开着不关，断言 stderr 里恰好出现 EndFrame 与 Shutdown 各一次。
> 注入（把 `m_in_pass` 改成恒 false）后**这两条 FAIL，其余 10 条全部照常 OK** ——
> 一次注入一个指纹。

---

## 7. 多线程：预留设计（**现在不实现**）

> **这一节是预留，不是计划。**
>
> 它回答的是"以后要分到多个线程去录制时，现在的形状会不会挡住路"。
> 结论是**不会** —— 但前提是现在就把几条约束写下来，并且**不为它付任何实现成本**。
>
> 本节所有"现状"描述都指到具体行号，可以逐条核对；所有"将来"的部分
> **都未实现、未验证**，读的时候请按这个区分。
>
> **它与 `docs/render-thread-design.md` 是两件事，不是两份计划。**
> 本节讲的是**并行录制**（N 条 worker，B 方案，仍然不做）；
> 那份讲的是**一条专职渲染线程**（A 方案，要做，`T0`–`T5`）。
> 两者的触发条件都在本节 §7.8。**"多线程渲染模式"≠"多线程并行录制"** ——
> 前者是"换成哪条线程做"，后者是"几条线程一起做"。

### 7.1 两条硬约束（这两条决定了后面全部）

**① 命令列表内部不能并行。** 现代 API 里"同一个命令列表同一时刻只能有一个
线程录制"是硬约束：Vulkan 的 `VkCommandBuffer` 需要 external 同步，D3D12 的
`ID3D12GraphicsCommandList` 根本不是线程安全的。

所以并行只有一种形态：**多个线程各录各的列表，然后串行提交。**

**② D3D12 里一个 `ID3D12CommandAllocator` 同时只能被一个正在录制的命令列表引用。**
这条约束本项目已经撞见过一次，写在 `d3d12_device.hpp:89–110`（当时是从
"分配器 Reset 失败"那个方向撞上的）。

> ② 才是真瓶颈：并行录制真正要乘的是**分配器数量**，不是命令列表数量。

### 7.2 现状：会被挡住的两个地方

**阻塞点 1 —— `GetCommandList()` 每帧返回同一个列表。**

`d3d12_resources.cpp:406–441` 的实现是"按 frame slot 懒创建"：

```cpp
D3D12FrameSlot& frame = m_frame_slots[slot];
if (!frame.list) { /* CreateCommandList(...) */ }   // 只在为空时创建
return frame.wrapper.get();                          // 之后每次都返回它
```

也就是说**同一帧调两次拿到同一个指针**。两个线程同时调，写的是同一个列表 ——
这是并行化的第一个、也是最硬的阻塞点。

**阻塞点 2 —— 分配器是每 slot 一个。**

```cpp
struct D3D12FrameSlot {
    ComPtr<ID3D12CommandAllocator> allocator;  // 跨帧存在，每帧 Reset
    ComPtr<ID3D12GraphicsCommandList> list;    // 帧内有效
    ...
};
```

`d3d12_device.hpp:87–123`。并行之后要变成 `frames_in_flight × 并发桶数`。

> 顺带说：现在"命令列表帧内创建、帧末释放"的做法在这里帮了忙 ——
> 列表本来就是帧内对象，**加桶不需要动生命周期策略**，只是数量变了。
> 这是"不要让状态跨越帧边界存活"那条原则的又一次回报。

### 7.3 好消息：这几乎全在后端里，公共接口不用改形状

因为当初定的是「**抽象边界现在定死，抽象机制最后再定**」。并行录制是**机制**，
而它恰好不穿过抽象边界：

| | 项 |
|---|---|
| **公共接口形状不变** | `CommandList` 的 22 个虚函数、`Device` 的 40 个虚函数 |
| **后端内部改** | D3D12：分配器池按 `frames_in_flight × 桶数` 组织 |
| **后端内部改** | Vulkan：内存模型本来就允许多线程录制（每线程一个 command pool），但必须正确处理 external 同步 —— **未验证** |

需要加进公共层的只有三样，**都不是"改形状"**：

1. **按桶取列表**的能力（形状可以等到真并行时再定，见 7.6）
2. **线程契约**要写下来 —— 见 7.4
3. **注明哪些 API 不是线程安全的**：现在全 `render/` 目录里
   `std::mutex` / `std::atomic` / `thread_local` / `std::thread`
   **出现次数是 0**，所以目前所有线程假设都是隐式的

### 7.4 线程契约（这一条建议**现在**就写，零成本）

它不涉及任何设计取舍，但它是后面全部并行工作的前提 ——
没有它，"三个月后的你"会假设 `Device::Create*` 可以随便调。

> **2026-09 更新：渲染线程已决定要做，所以这一节从"预留"升级为"前置工作"。**
> 而且**表达方式要改**：不要给每个方法标一个固定线程，而要标**允许集合**
> —— 依据是 UE 自己的断言形态（`D3D12RHI/Private/D3D12Buffer.cpp:71` 断言的是
> `IsInRHIThread() || IsInRenderingThread()`，因为允许集合随配置变化）。
> 完整设计见 `docs/render-thread-design.md` §3.4。

| 类别 | 规则 |
|---|---|
| 提交 / Present / 交换链 / 退役队列 | **必须串行** |
| `BeginFrame` / `BeginPass` / `EndPass` / `EndFrame` | **必须串行**（帧边界，且 `EndPass` 要看到全部物体） |
| 单个 `CommandList` 上的任何调用 | **单线程**，同一时刻一个线程 |
| `GetCommandList()` | 当前语义是"每帧一个、懒创建"，**并发调用会拿到同一个列表** |
| 描述符分配 | 无并发保护（`d3d12_descriptor_allocator.hpp` 里没有任何原子或锁）—— **录制期不得创建资源** |
| 资源创建 `Device::Create*` | 录制期不做；D3D12 的 `ID3D12Device` 本身是 free-threaded，但**我们的路径是否可重入未经验证** |

### 7.5 真正的代价在 Renderer 层：是数据布局，不是线程原语

**并行的第一性约束是"什么可以被切成互不相交的块"**，而这由数据结构决定。

现在的形状是"往一个扁平数组塞"：

```cpp
void Submit(const RenderObject& object);   // 只记录，不立即画
void EndPass();                            // 排序 + 实际发命令
```

要能并行，形状应该是**先分桶、再归并**：

```
① 分桶     N 个线程各写自己的桶，桶之间无共享、无锁
② 归并     按桶序串行合并 —— 结果必须与单线程逐字节相同
```

这与 §3 的排序**天然兼容**：排序本来就是"桶内排好，归并时 N 路归并"。
而且**分桶键顺手解决了稳定性的来源** —— 把桶号编进 `sort_key`，全局序就唯一确定了。

#### 按收益排序，哪些真能并行

| 阶段 | 能并行？ |
|---|---|
| 视锥剔除 / 可见性 | ✅ 收益最大，按物体数线性 |
| 每物体常量写 CPU 侧数组 | ✅ 无共享 |
| 每桶排序 | ✅ |
| **`Submit` 收集** | ✅ **但这正是要分桶的原因** |
| 发命令进命令列表 | ✅ 按桶 |
| `BeginFrame` / `BeginPass` / `EndPass` / `EndFrame` / 提交 / Present | ❌ 必须串行 |

> **`EndPass` 必须串行** —— 它要知道全部物体才能排序、才能定 pass 边界。

#### 这解释了 §2 那个设计点为什么重要

`Submit` 只记录、`EndPass` 才发命令（§2 的 ①）。原本的理由是"让排序有机会发生"。
加上多线程之后它多了一个理由：

> **`Submit` 是唯一能被并行的阶段，而它之所以能被并行，
> 正因为它是纯记录、不碰设备。**

反过来说：如果 `Submit` 里直接发命令，多线程就退化成"多个线程往同一个命令列表写" ——
直接崩。**所以 §2 的形状不用为线程改动。** 这是个好信号。

### 7.6 明确不做的（以及为什么）

| 不做 | 理由 |
|---|---|
| Job System / 线程池 | **`--scene` 现在是 16 个物体、1 个 PSO。** 线程调度开销会完全盖过收益。收益要等物体数量上三位数 |
| 现在改 `GetCommandList` 的签名 | 形状可以等到真并行时再定。现在定反而会定错 —— **桶数、桶的语义（按 pass？按材质？按物体范围？）取决于 M6 的材质设计** |
| Deferred command buffer（UE `FRHICommandList` 那条路） | 它是"录制与提交彻底分离"的另一套机制，价值在于**跨帧缓存 draw command** —— 而路线图已明确不做跨帧缓存。**代价远大于收益** |

### 7.7 两条容易踩的坑

**① 不要在每次 `Submit` 时"临时切分"。**

正确做法是桶**结构性存在**：调用方或 Renderer 预先决定 `bucket_count`，
每个物体提交时**指定**桶号（或由材质 / pass 推导）。
如果试图在提交时按需分配线程、让物体自己抢线程，会**同时**失去确定性和锁的自由。

**② 资源销毁在并行录制期间是雷。**

`Device::Destroy` 进的是**退役队列**，而"这个资源最后一次被哪一帧的 fence 用了"
这件事是**录制期**才知道的。多线程录制意味着这个元数据要被多线程写。

最省事且正确的做法：**退役登记留在主线程，在 `EndPass` 之后统一做。**
代价是这个资源多活一帧 —— 但那是**有界**的，不是状态泄漏
（对照"不要让状态跨越帧边界存活"：那条讲的是**无界**的中间态）。
这条建议现在就写进契约，因为它是"能并行"与"会出诡异 bug"的分界线。

### 7.8 什么时候回来看这一节

**触发条件（可观测，不是感觉）：**

1. `--scene` 的物体数量上三位数，**且**
2. `FrameStats` 能测出 CPU 侧录制时间已成为帧时间的主要部分

在那之前，这一节的全部内容都只是"不要挡住路"，**不是待办事项**。

**真要动手时的第一步**（纯后端改动，不动公共接口形状）：
分配器池按 `frames_in_flight × 桶数` 展开 + `GetCommandList` 带上桶参数。

### 7.9 对路线图第 0 步纪律的补充

路线图第 0 步是"**pass 的拓扑必须由数据结构决定，不能由 C++ 控制流决定**"。

多线程给这条纪律加了一条分支：

> **本帧要画的物体集合，也必须由数据结构决定，
> 不能由"哪个线程先抢到"决定。**

因为并行录制下，如果"提交顺序"依赖线程调度，同一份输入每帧会产出不同顺序 ——
而 §3 第 3 条已经写了为什么不能这样（顺序一变，透明物体的画面就变了）。
**分桶 + 按桶序归并**恰好把这件事重新确定下来。

---

## 8. 需要你回答的（**已定，见 §9**）

1. **`RenderObject` 的字段**：够不够？特别是 `index_count` 默认 0 表示
   "用 mesh 的"这个约定，还是显式必填更好？
2. **`Renderer` 要不要 `Shutdown()`**：现在 RHI 侧的资源释放是显式的
   （`MeshPool::DestroyAll(device)`）。`Renderer` 是该自己管，
   还是继续让调用方在设备销毁前显式收尾？
3. **`PassDesc` 要不要直接复用 `CommandList::RenderTargets`**：
   两者字段几乎一样。复用少一个类型，但会把"pass 描述"与
   "RHI 的附着点描述"绑在一起 —— 而后者是后端中立层的东西。
   我倾向**不**复用（层次不同），但这条我拿不准。
4. **落地顺序**认可吗？还是你想先看到材质？

回答之后我再写代码。**在那之前这一层保持现状**（只有 `Mesh`）。

> 第 7 节是**预留设计**，不参与上面 4 个问题的回答 ——
> 它的结论是"现在不用为线程改任何形状"。

---

## 9. 决策记录（已定，`R1`–`R4` 已实现）

上面 4 个问题已定。**实现与验证的结果**在 §9.3 —— 其中有一条是
写代码时才暴露的顺序约束，提案阶段不可能看出来。

### 9.1 四个问题的决定

| # | 决定 | 理由 |
|---|---|---|
| 1 | **`index_count` 必填，不给默认** | 与 `Mesh` 一致（`MeshDesc::index_count` 本就必填）；默认值会让"忘记填"零症状 —— 照常编译、照常运行、画得也对 |
| 2 | **要 `Shutdown()`，但只收自己开的** | 池的所有权仍在外层；`Renderer` 不接管别人的资源。析构时若未收尾则**打印警告**而不是假装收尾 —— 那时设备可能已经销毁，去调 `Destroy` 是在解引用悬垂指针，比泄漏更糟 |
| 3 | **不复用 `RenderTargets`** | 不是因为"层次不同"，而是更硬的理由：**字段集与默认值都已经分叉**。RHI 侧有 `color_store` / `depth_store` / `stencil_clear_value` / `SetColorClear()`，本结构体没有；而 `depth_load` 一边默认 `Load`、一边默认 `Clear` —— 复用等于加一层**静默的语义转换**（第一帧深度不清，且不报错） |
| 4 | **顺序改为 R1 → R3 → R4 → R2** | `R2`（排序）的验证依赖 `R4`（材质）：没有两种材质，`pipeline_switches` 恒为 0，任何排序断言都恒真 —— 那是一条**不会失败的检查**。所以让每步的验证条件在**做它之前**就已存在 |

### 9.2 实现时发现的两处形状张力

这两条是提案阶段没预料到的，**都出自同一个原因：`Mesh` 把 VB 与 IB 绑成对**。

**① `--scene` 需要一个索引缓冲配 16 个顶点缓冲。**

`RenderObject` 因此有了 `index_buffer_override` 字段。

**② 回调机制。**

`--scene` 每帧要为 16 个物体各写一份常量缓冲，而那需要"画到哪个物体了"。
解决方式是 `Renderer::SetPreRecordCallback()`（普通函数指针），
而回调**通过 `bind_group` 句柄把 `RenderObject` 认回它的物体** ——
不往 `RenderObject` 里加"我是第几个物体"，因为那是场景的知识、
不是绘制的属性。

**两者都是 M6 的占位。** 材质系统定下来之后，
`index_buffer_override` 与 `SetPreRecordCallback` 都该被删掉。

> **✅ 两者都已在 R4a/R4b 删除（2026-09）。**
>
> 而那个"留给 M6"的问题也有了答案：
>
> > **"一个网格"到底该不该同时拥有 VB 与 IB。**
>
> **该。** 而且落地时发现当初的前提就是错的：`--scene` 的
> `mesh_desc.indices = kCubeIndices` 让**每个 mesh 本来就自带一份 IB**，
> 而 `index_buffer_override` 指向的那份共享 IB 是**第 17 份**。
> 也就是说那个口子避免的重复**根本不存在** —— 它只是让 16 份相同的
> 索引数据里有一份被选中。删掉之后一个网格 = 一份完整几何，
> 与 `Mesh` 自己的定义一致，代价是 16 × 36 × 4 = 2304 字节的重复索引。
>
> 那一节末尾那句"共享的应该是布局，不是缓冲"仍然成立 ——
> **布局确实只有一份**（`MakeStandardVertexLayout()`），而缓冲从来不该被共享。
> `mesh.hpp` 里那句"共享的应该是布局，不是缓冲"说的是布局，
> 而缓冲这一层现在仍然绑在一起 —— 这是它第一次被真实场景顶到。

### 9.3 `R1` 的验证结果

`scene.cpp` 的主循环已换成 `Renderer`，**两个后端的像素与改之前完全一致**：

| | 改前 | 改后 |
|---|---|---|
| D3D12 | `43699 / 877901 / 0 / 7` | `43699 / 877901 / 0 / 7` |
| Vulkan | `43699 / 877901 / 0 / 7` | `43699 / 877901 / 0 / 7` |

**但"数字相同"本身不足以证明接线成功** —— 如果回调根本没被调用、
动画停在 t=0，画面同样是确定的、两后端一致的。所以另做了一次注入：

> 把 `context.time` 钉成 `0.0f`（动画冻结）后，签名变成
> `45797 / 875803 / 0 / 4` —— **变了**，于是"回调真的在驱动动画"
> 才是被证明的，而不是被假设的。改回后恢复 `43699 / ... / 7`。

**另外撞到一条提案阶段看不出来的顺序约束**：把
`GetCurrentBackBuffer` 放在 `BeginFrame()` **之前**（构造 `PassDesc` 时
顺手取，很自然的写法）会让 Vulkan 报 `VUID-VkPresentInfoKHR-pImageIndices-01430`
（`image is in VK_IMAGE_LAYOUT_UNDEFINED`），**而 D3D12 完全没有症状**。

原因是 `GetCurrentBackBuffer` 在 Vulkan 侧就是 `vkAcquireNextImageKHR`，
必须在"等待上一帧完成"（即 `BeginFrame` 内部）之后发生。
更麻烦的是后端的状态跟踪此时**自洽但错误**：`mismatched_before` 仍是 0。

我用 `git stash` 跑过改前的基线，确认那里是 0 个校验错误 ——
**所以它不是既存问题，是本层引入的**。该约束已写进 `renderer.hpp`
的 `BeginFrame` 契约。

