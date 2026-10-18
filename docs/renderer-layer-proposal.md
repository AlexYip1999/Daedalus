# `renderer/` 层接口草案（待 review）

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
> **本提案的第 1 步就是那条路线的第 1 步。**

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
| 材质系统（`Material` / `MaterialInstance`） | 它是 M6 的主体，而它决定 `RenderObject` 里放什么。**先有 Renderer 骨架，再让它长出来** |
| 相机 / 视图 | 现在矩阵是探针自己算的。相机的形状取决于材质怎么组织 |
| 每帧常量环缓冲（避免 16 份 CB） | 现在每物体每 slot 一份 CB。环缓冲是优化，而且会改 `RenderObject` 的字段 |
| 多线程收集 | 单人学习项目不需要 |
| 视锥剔除 | 需要相机，相机的形状还没定 |

---

## 6. 我建议的落地顺序

如果你认可上面的形状，我会按这个顺序做，**每一步都能单独验证**：

| 步 | 做什么 | 怎么验证 |
|---|---|---|
| 1 | `Renderer` 骨架 + `RenderObject`，**不加排序** | 把 `scene.cpp` 的循环换成它，两个后端像素不变 |
| 2 | 加 `EndPass` 的排序 + `FrameStats` | `pipeline_switches` 在单 PSO 场景下恒为 0；构造两种材质验证它 > 0 |
| 3 | 加 `EndFrame` 的"未结束 pass"断言 | 注入：故意不调 `EndPass`，必须当帧报错 |
| 4 | 材质系统 | `--scene` 用两种材质，`sort_key` 真的起作用 |

---

## 7. 需要你回答的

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
