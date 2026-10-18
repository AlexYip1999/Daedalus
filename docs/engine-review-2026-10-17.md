# Daedalus 引擎整体审查（2026-10-17）

> **审查对象**：`E:\ProgramSource\Daedalus`，HEAD = `f71ac29`（175 次提交，工作树干净）。
> **审查方式**：5 条独立审查线并行（文档一致性 / RHI 抽象 / 帧同步 / 渲染器与广度 / 基线实测），
> 交叉核对后由 Lead 汇总。每条结论标注 **【实测】**、**【代码】**、**【推断】** 或 **【文档】**。
> **证据文件**（会话内临时目录，未入库）：`build/review-2026-10-17/` 下的
> `docs-findings.md`、`rhi-findings.md`、`sync-findings.md`、`renderer-findings.md`、`baseline.md`。
> **本文性质**：只审查、不修复。文中所有"可做项"都给了验收判据；没有改动任何源码。

---

## 0. 结论摘要

**一句话判断**：引擎本体（渲染层与验证文化）质量相当高，**当前的主要问题不是"缺功能"，
而是三件事：文档与代码出现断裂带、"判据的覆盖范围"反复漏、以及下一轮该做什么出现两个真源。**
这三件事都不大，但它们是所有后续工作的放大器——先把它们收口，比再写一个新特性划算得多。

七条核心结论：

1. **实测基线成立，代码没有回归。** 探针全绿、`--scene` 四组合签名 `43699/877901/0/6` 全部一致、
   threaded 压测两后端 10/10 通过。本会话 acceptance 唯一失败的 2 条已定位为
   **沙箱阻断 `G:\ToolChain` → Vulkan 校验层不可用**，是环境限制，不是代码问题（§1.4）。
2. **文档整体冻结在 10-07 第 20 轮，代码已到第 22 轮，D24 缺陷已修复但登记表仍写"未解决"。**
   这是最危险的一类问题：`architecture-defect-registry.md` 自称"已知缺陷唯一真源"，而它
   把已结案的 D24 ② 停在第八轮；两份 known-issue 文档互相矛盾（§2.2）。
3. **"下一步"又变成两处了：** `roadmap.md` §4.2 说"回到 M6 余下部分"，而 10-07 新写的
   `architecture-refactor-plan.md` §16 说"下一件该做的事是 FIFO 环"；后者还没有进入 roadmap 的文档地图。
   **这正是 roadmap 当初创建时要消灭的问题，三个月后原样复发**（§2.3）。
4. **帧同步的三个"判据级"缺陷（S01–S03）比 FIFO 环本身更重要：**
   不变式检查的返回值无人看/无计数器/验收不 grep（可证伪断言目前只对人眼有效）；
   第 19 轮用 `wait_count` 判 FIFO 环在本场景下**理论上不可能下降**；
   第 20 轮 `INV=1200` 更可能是"旧不变式没随环更新"而非双游标分叉（§3.3）。
5. **FIFO 环按当前动机不该做。** 实测确认：环只会把"最大领先 1 帧 → 2 帧"，
   稳态等待次数/时长不变，吞吐不变，代价是 +1 帧延迟，且与 `render-thread-design.md` §3.3
   自己写的"领先 > 1 是净损失"冲突。**需要用户按延迟预算裁决**（§3.3、§4.6）。
6. **渲染器下一步首选多 pass（深度预通道 + 主通道）。** 它是 M6 剩余四项里价值最高的，
   也是 M7 的唯一前置；但 pass 列表必须进 `FramePacket` 数据结构，不能写成两个硬编码 pass。
   PSO KPI 可小规模并行做；glTF 次之；**bindless 建议明确"最后做或不做"**（§3.4）。
7. **本次新发现 3 个未登记缺陷**（都带证据）：resize 后相机 aspect 不更新（现有 D15 验收测不出）、
   Threaded 下 resize 状态跨线程无同步、Vulkan 的 `GetFrameIndex()` 恒返回 0 却正被上层用来索引
   per-slot 数据（§3.2、§3.4）。另有若干"空判据/假检查"需要清理（§3.5）。

**如果你只想做一件事**：花 1–2 天做 **"判据收口"**（§4.1 的 A1–A3 + §4.2 的文档止血），
它会把上面第 2、4、7 条同时按住，而且不改变任何产品行为。

---

## 1. 审查方法与事实基线

### 1.1 方法

| 审查线 | 范围 | 产出 |
|---|---|---|
| 文档一致性 | `docs/` 18 篇（11,905 行）+ 4 个 README（1,155 行） | 34 条发现（P0×4/P1×16/P2×14） |
| RHI 抽象 | `render/rhi/` 公共层 + D3D12/Vulkan 后端 + 边界检查脚本 | 15 条缺陷 + 11 条加厚候选 |
| 帧同步 | `runtime/frame/` + `EngineRenderContext` + `core/thread/` | 20 条风险（S01–S20）+ FIFO 环设计草案 |
| 渲染器/广度 | `renderer/`、`scene/`、`resource/`、window/core/context、测试形态 | 能力快照 + M6/M7 缺口 + 8 条新发现 |
| 基线实测 | 21 个探针/脚本入口 + acceptance + 压测 | 24 条判据核对结果 + 环境限制定位 |

**证据纪律**：本次沿用仓库自己的规则——每条结论给 `文件:行号`；区分"实测"与"推断"；
测试台/环境问题必须单列（不得把"没验证"写成"通过"）。

### 1.2 实测基线（HEAD `f71ac29`，2026-10-17 18:10–18:23）

| 判据 | 文档声称 | 实测 | 结论 |
|---|---|---|---|
| `--contract` | 64/0 | 64 checks / 0 failures | ✅ |
| `--thread-probe` | 4/4 | 4/4 | ✅ |
| `--help` 开关 | 15（README:98）/ 17（README:148） | **22 个选项 / 23 种拼写** | ❌ 两处均过期 |
| `--affinity-probe` | 16/16 refused | 16/16 × 两后端 | ✅ |
| `--triangle-probe` | `173952/52004` | 两后端相同 | ✅ |
| `--cube-probe` | `173756/56644` | 两后端相同 | ✅ |
| `--texture-probe` | 两后端同纹素 | 相同 | ✅ |
| `--swapchain-probe` | 6 条断言 | 6 条 × 两后端，resize 无泄漏 | ✅ |
| `--backend-probe` | 34 步 | 34 条 ok | ✅ |
| `--scene` 四组合 | `43699/877901/0/6` | 4/4 逐字节相同；默认模式 = **immediate** | ✅ |
| `pipeline_switches` / draw | 2 / 16 | 2 / 16（submit 12 → emitted 1） | ✅ |
| `--test-all` | 22 runs | D3D12 **14** runs / Vulkan **22** runs，均 0 not-ok | ✅（"22"仅指 Vulkan） |
| `run_selftest.ps1` | 12 条（README）/16 条（registry） | **16 条**（11 正 + 4 禁 + 1 退出码） | README ❌ |
| 边界检查 | 27+12 / 23+11 / 16+11 | **27 公共 + 13 探针** | ❌ 全部过期 |
| acceptance | 99 OK / 0 FAIL | **97 OK / 2 FAIL**（环境，见 §1.4） | ⚠ 需无沙箱复跑 |
| threaded 压测 | 间歇失败存在 | D3D12 10/10、Vulkan 10/10 全绿 | ✅ 本次 0 复现 |

### 1.3 规模与结构快照（非空行口径，与仓库既有文档同口径）

```
engine/source/runtime/         33,661 行 / 87 文件
├── render/                    31,099 行  92.4%
│   ├── rhi/                   19,842 行
│   │   ├── 公共层（8 文件）      1,949 行   ← 抽象
│   │   ├── d3d12/（14 文件）     9,002 行   ← 实现
│   │   └── vulkan/（12 文件）    8,891 行   ← 实现
│   ├── probe/                  6,463 行  19.2%（测试代码）
│   ├── renderer/               3,140 行
│   ├── scene/                  1,533 行
│   └── resource/                 121 行
├── frame/（第 21 轮提层）        1,353 行
├── core/                         610 行   thread 507 / log 50 / timer 53
├── window/                       327 行
├── context/                       42 行
├── input/                          1 行   ← 空壳
└── engine.cpp/hpp                229 行
engine/test/                    2,427 行 / 6 文件
```

**抽象 : 实现 = 1 : 9.18**（1,949 : 17,893；物理行口径 1:9.04，纯代码口径 1:9.51）。
**两个后端合计 17,893 行**，而公共设备接口只有 41 个纯虚方法（`Device` 42 virtual / 41 纯虚，
`CommandList` 22 virtual / 20 纯虚）。**"渲染层占 97%"的旧说法已不准确**：提层后是 92.4%。

### 1.4 本会话的环境限制（必须与"代码结论"分开看）

- acceptance **确定性失败** 97/2（连跑 2 次逐字相同）；根因：本会话沙箱**拒绝访问 `G:\ToolChain`**
  → Vulkan loader 读不到校验层 manifest → `VK_LAYER_KHRONOS_validation` 未启用
  → `VK_EXT_debug_utils` 未启用 → debug label 深度不计数 → Vulkan 侧 stray-EndEvent=3 / unclosed=0
  （D3D12 侧同一检查 1/1 通过）。**不是代码回归，也不是间歇失败。**
- 由此产生的连带结论：本会话所有 `[VK][ERROR]=0` 类断言都是**空断言**——它们在"校验层没开"时
  天然为真。**建议在无沙箱终端复跑一次 acceptance（约 1 分钟）确认 99/0。**
- `cmake` 在不可读的 `G:` 盘上、shell 沙箱禁止写 `build/` 子目录 → **本会话无法重建**；
  但二进制（22:27:07）比全部源码（22:27:02）新 5 秒，且工作树 = HEAD，**产物不过期**，实测有效。
- 因此"HEAD 的 no-D3D12 构建"未能验证（只有 10-06 的旧产物）；`build-nod3d12` 的旧二进制
  `--contract` 可跑（registered backends: Vulkan）。

---

## 2. 文档体系审查

### 2.1 总体评价：文档是资产，但状态信息腐烂了

**优点（实测确认，不要重写掉）**：

- **"机制与教训"部分质量很高**，且大多仍然成立：per-frame 退役、handle+generation、
  PSO 与布局分离、寄存器空间约定、D3D12 陷阱、D24 的十七轮排查方法学……
- **相对链接 0 失效**、**25 个真实 commit 短哈希全部存在**（无悬空提交引用）；
  `docs/` 与 4 个 README 的交叉引用在"符号级"是干净的（坏的只是行号，见 §2.3）。
- **纪律本身设计得好**：单一真源、验证必须可证伪、"检查在骗人"清单、
  "能自动生成的就别手写"——这些规则完全正确，问题只是**没有全部执行**。

**问题概况**：34 条发现中 **P0×4、P1×16、P2×14**。根因不是文笔，而是三类：
(a) 一轮工作结束后没有回填状态；(b) 手写具体数字；(c) 状态表散落在 `docs/` 之外。

### 2.2 四个 P0（会把人直接带错方向）

| # | 问题 | 证据 |
|---|---|---|
| **D-1** | `architecture-defect-registry.md` 自称"已知缺陷唯一真源"，但 **D24 ② 冻结在第 8 轮"未解决"**；实际第 17 轮（`f41b6c0`）已用"显式四态 + 全局谓词"修复，`refactor-plan` §14 已记 0/20 失败、本会话 `--suspend-shutdown-probe` 5/5 通过。**第 9–20 轮与结案结论全部缺失**。 | registry:496-1712；`git log` 最后触碰 registry 的提交（`f66b683`, 10-07 16:38）早于修复提交 |
| **D-2** | `known-issue-dxgi-teardown.md` **头尾矛盾**：开头"已解决"，文末"当前能力"仍写 resize ❌ 崩溃、干净退出 ❌（快 2173）、默认跳过 resize、acceptance 把 2173 当 `[KNOWN]`——与代码、验收脚本（2173 容差已删、命中即 FAIL）全部相反。 | 头 :1-5 vs 尾 :322-348；`run_m2_acceptance.ps1` 已无 2173 容差 |
| **D-3** | `known-issue-d3d12-resize.md` 仍标"**未解决**"，复现命令用已失效的 `Daedalus_RESIZE=1`（该变量现在只被读取后丢弃；resize 默认就跑）。与 README 把 `known-issue-*` 全部描述为"已解决的坑"直接冲突。 | :1-6, :93-101；`swapchain_probe.cpp:362` |
| **D-4** | 根 `README.md` 的"当前进度"落后一个时代：只写 R1/R3、T0 完成（实际 R1–R4、T0–T5 全完成）；文档表漏掉 10-07 新增的 3 篇（审计登记表、重构计划、材质判据）；`M6 与 R4 是同一件事`没有"材质部分已完成"的限定。 | README:110-125, 174-198 |

### 2.3 系统性问题（P1，按主题）

**(1) 第 21–22 轮完全没有入档。** git 已有 `ef2008d`（不变式可证伪注入 + 帧同步提成 `runtime/frame/`
+ 边界检查纳入 `frame/`）、`92187f8`/`f71ac29`（删调试遗留/死代码、一次"全等待加超时+丢帧"失败回退），
而 `architecture-refactor-plan.md` 止于第 20 轮（:1097），docs 全文 **0 次**出现这些内容。

**(2) 具体数字大面积过期**（手写 + 无来源，违反 roadmap §6.1 规则 5）：

| 数字 | 文档 | 实测 |
|---|---|---|
| 开关数 | 15 / 17 | 22 个选项 / 23 拼写 |
| selftest 断言 | 12 | 16 |
| 边界检查 | 27+12 / 23+11 / 16+11 | **27+13** |
| `Device` virtual | 40 / 41 | **42**（41 纯虚） |
| `runtime/` LOC | 32,752 | **33,661**（非空行） |
| 审计文档 | 1,596 行 / "15 条缺陷逐条关闭" | **3,338 行 / 54 条编号缺陷（26 批）**，缺陷 5 ⏳、缺陷 54 待接口决策 |
| 探针数 | 11 | 12 个 `.cpp` + 1 公共头 |
| `renderer/` | 3,997 行 / "只有 Mesh" | 3,140 行（提层后）/ Renderer/Material/Camera 齐全 |

**(3) 状态表散落在 `docs/` 之外，且部分自相矛盾。**
`render/README.md` 一处说"材质还没有（R4）是下一个"，另一处自己的状态表写 R4 ✅；
同一文件的边界检查数字写 16（实际 27）。`ue-critique` 写"renderer/ 现在 303 行、只有一个 MeshPool"，
`ue-and-modern-api-correspondence` 写"Renderer 层尚未落地"——全部过期。

**(4) 新提的 `runtime/frame/` 层没有文档。**
第 21 轮把 `frame_packet.{hpp,cpp}` 从 `render/renderer/` 提到 `runtime/frame/`，
并给边界脚本加了 `frame/` 覆盖与"目录缺失要报错"，但：
`engine/source/runtime/frame/README.md` 不存在；`render/README` 目录树没有它；
`engine/cmake/README` 的规则仍写"只查 rhi 公共层 + renderer/"。**"存在但没文档"正是 D10 的形状。**

**(5) "下一步"纪律再次失守（本次审查最重要的一条文档发现）。**
`roadmap.md` §6.1 规则 3 明令"'下一步'只在 §4.2 出现"，但：

- `architecture-refactor-plan.md:412` 写"这是这份计划里**下一件该做的事**"（指 §6 的采样判据），
  `:1065` 写"下一轮的正确形状"（FIFO 环）——**与 roadmap §4.2 的"M6 余下部分"并列存在**；
- `roadmap.md` §5 文档地图**没有收录** `architecture-refactor-plan.md`（grep 全文 0 命中）；
- `rendering-pipeline-design.md` §7 "下一条命令"仍在布置早已完成的 M1 任务（:1177-1186）。

**这不是笔误，是同一个结构性问题的复发**：新文档在旧纪律之外生长，而没人负责把它并入单一真源。
`refactor-plan` 本身也没有声明"我是技术债台账，不是排期"——它用了"下一步/下一轮"这类排期词。

**(6) 行号引用漂移**：roadmap 引 `renderer-layer-proposal.md:525`（现为空行，内容在 :563）；
该 proposal §7.2 引 `d3d12_resources.cpp:406–441`（实际 :501）；registry D19 的 4 个行号全部指错内容。
**建议：文档引用改成符号（函数名/小节名），不要追行号。**

**(7) 目录与归属**：`theforge-research/`（含两个 168 KB 未加工头文件）实际被 `.gitignore:61`
**忽略、根本没入库**——roadmap §6.2 把它当"目录结构调整"问题是低估了它；真正要决定的是
"要不要入库、入到哪"。`docs/research/` 只有 3 篇（README 描述基本成立）。

### 2.4 文档可信度分级（给下一次阅读用）

| 可作权威引用 | 需先修再用 | 历史文档（勿当现状） |
|---|---|---|
| `rendering-pipeline-design.md` §2–§4（设计决策 + M0–M7 定义） | `roadmap.md` §3–§4（进度与"下一步"） | `M2-getting-started.md` |
| `render-thread-design.md` §2–§3（UE 对照与我们的形态） | `architecture-defect-registry.md`（D24 部分） | `ue-and-modern-api-correspondence.md` §10 |
| `engine/shader/README.md`（寄存器空间约定） | `architecture-refactor-plan.md`（§1/§2/§3/§4 过期，缺 21–22 轮） | `ue-critique-and-our-roadmap.md` §3 状态表 |
| `known-issue-m4-readback-zero.md` | 两份 `known-issue-*`（teardown / d3d12-resize） | `docs/research/*`（外部资料，非本仓库设计） |
| `engine/cmake/README.md` 的"检查在骗人"清单 | `render/README.md`（状态表 / 目录树 / 计数） | `the-forge-rhi-report.md` |

### 2.5 文档工作项（W1–W8，详见证据文件 §3）

| # | 工作项 | 规模 | 验收判据 |
|---|---|---|---|
| W1 | known-issue 两篇状态收口（标历史 + 当前一行状态 + 复跑命令） | S | `grep "❌ 崩溃\|Daedalus_RESIZE=1\|\[KNOWN\]"` 不再以"当前态"出现 |
| W2 | 重建两个唯一真源：README"当前进度"摘要 + roadmap §3.2/§4.2；删 `rendering-pipeline-design` §7 | M | README 每行都能在 roadmap §3 找到同状态；"下一步"只剩 §4.2 与显式历史段 |
| W3 | registry §4 批次表修平（D03 误报/D09 已修/D14 潜伏；删重复"第 4 批"）+ 审计文档改 54 条/3,338 行 | S | §4 每行状态与 §1 一致；无重复批次 |
| W4 | 新增 `engine/source/runtime/frame/README.md`；同步 render README 层树/文件表与 cmake README 边界规则（含 frame/scene/resource 与"缺失目录不静默"） | S | 边界实跑 27+13 与文档一致；层树与 `ls runtime` 对应 |
| W5 | 把第 21–22 轮追加进 refactor-plan（含失败回退记录与数字） | S | 最后小节不再是"第 20 轮"；三个提交的判据都可检索 |
| W6 | 数字治理：要么删具体数、要么写"快照日期 + 复跑命令"；把 `--help-probe` 拼写数/边界文件数接入自动检查 | M | 文档数字均有来源；`--help-probe` 计数可脚本校验 |
| W7 | `theforge-research/` 归位（入库到 `docs/research/` 或删除两个 `.h`）——**需用户决定** | S | `git grep theforge-research` 只剩历史记录 |
| W8 | 状态表纪律落地：非 `docs/` 状态表统一加"摘要 + 权威链接"或标"历史快照" | S | 逐表可检索到权威头 |

---

## 3. 代码结构审查

### 3.1 分层与规模

分层方向**干净**：`renderer/` 不依赖平台层；`scene/` 只向下依赖 `renderer/` 与 `resource/`；
`rhi/d3d12` 与 `rhi/vulkan` 零互相依赖；`core/` 不依赖 `render/`（边界检查 27 文件 + 审计 A 已证）。
`probe/` 已移出产品库（P0-a），`DaedalusRuntime.lib` 25.7 → 21.0 MB。

但 **`runtime/frame/` 的提层宣称不成立**：`frame_packet.hpp:48-50` include 了
`render_object.hpp` / `scene_frame.hpp`（渲染层类型），而 `render/renderer/engine_render_context.hpp`
又 include `frame_packet.hpp` → **目录级双向依赖**。第 21 轮提交说"独立于 renderer/"是不准确的；
边界脚本只查"后端类型 token"，不查层间方向，所以它不是"检查通过"，是"没检查"。
（若长期要 frame 独立，应把队列原语与包载荷拆开：`frame_packet_queue` 无载荷、可进 core。）

### 3.2 RHI 抽象与双后端

**结论：1:9 的"抽象太薄"属实，但薄的位置和直觉不同，分三种形态：**

| 形态 | 内容 | 例证 |
|---|---|---|
| **(a) 真薄** | 两个后端都维护、上层却读不到的**状态与生命周期**：设备丢失/交换链 out-of-date、present 结果、帧结果、帧外一次性提交/上传批、适配器枚举、buffer 状态写回、回读偏移对齐 | `d3d12_device.cpp:695-696` 注释写"上层应通过 EndFrame 返回值停下来"，而 `EndFrame` 返回 `void` |
| **(b) 虚胖** | 公共层声明了但两头都没有可用实现：`FenceHandle`、`TextureViewHandle`、`Compute` 词汇（无 `Dispatch`） | 两后端 `CreateFence` 均 NotImplemented |
| **(c) 违约** | 公共纯虚函数的契约被单个后端破坏 | **`VulkanDevice::GetFrameIndex()` 恒返回 0**（`vulkan_device.cpp:1208-1213`，注释自认"给它一个真值没有坏处"），而 `device.hpp:98` 契约是 `[0, frames_in_flight)`；上层 `engine_render_context.cpp:1261` 正拿它索引 per-slot 数组，`renderer.cpp:205` 也用它 |

**最该加厚三处（按收益/风险排序，均需用户决定）**：
1. **设备状态与帧结果**（device lost / out-of-date / present / frame index）——今天上层无路可走；
2. **帧外一次性提交 / 上传批**——D3D12（≈405 行）与 Vulkan（614 行）各写一套，上层无法表达"不属于某一帧的 GPU 工作"；
3. **已存在能力的对称化最小集**——适配器枚举、`SetBufferState`、`TextureCopyRequirements::dst_offset_alignment`、
   shader 字节码格式查询（上层不再按后端手填 `.dxil/.spv`）。

**唯一不需要用户决定的修复**：`VulkanDevice::GetFrameIndex()` 返回 `m_frame_index`（1 行 + 加"越界"断言）。
这是实现 bug，不是接口设计。

**边界检查的盲区（实测复现 4 类）**：
① `engine/test/*.cpp` **完全不在检查范围**（而 `rhi_probe.cpp` 恰恰是后端条件编译最密集的文件）；
② 项目相对路径 include 后端私有头会漏检；③ 缺失子目录曾经静默跳过（第 21 轮已加告警）；
④ 块注释可能误报；探针层的 cast 可绕过规则。

**编译期后端隔离**：D20 已兑现"可关掉 D3D12"（实测 `DaedalusRuntime.lib` 22.0 → 17.8 MB，
`rhi_probe.exe` 2.23 → 1.68 MB，Vulkan-only 的 vcxproj 中 D3D12 条目 0）。**但拆成两个 target 的
编译时间收益 ≈ 0**（每 TU 有 ≈2.3 s 固定成本，19/37 TU 是后端；D20 的 GLOB 过滤已拿到省 TU 的收益）。
拆 target 的剩余价值是**链接级强制、依赖卫生、开关对称**（Vulkan 还没有对称 option；
`HAS_VULKAN` 是 PRIVATE，探针读不到）。**建议暂不做，先把边界检查盲区补上**。

**`DeviceCaps` 的 7 个字段不对称**（binding tier / bindless / descriptor 容量 / max sets /
push constant / UBO 对齐 / gpu_validation），且除 `frames_in_flight` 外 caps 在 rhi 外只有打印消费。
**建议收敛而不是加厚**：能统一语义的统一，不能统一的标"后端相关，上层不得假定"。

### 3.3 帧同步 / 渲染线程（最近 22 轮的主战场）

**当前实现（以代码为准）**：显式四态 `SlotState{Free,Producing,Ready,Reading}` + `kSlotCount=3`
+ **单个 `m_ready_index` 指针**（不是 FIFO 环）。生产者等待谓词 =
`state[m_produce_index]==Free && !m_has_ready`；`wait_count/wait_micros/frames_behind` 可观测；
`kInjectSlotInvariantViolation` 编译期常量可注入。

**实测（threaded，600 帧）**：签名恒 `43699/877901/0/6`；回读前恒 `published=600/consumed=599`；
D3D12 `wait_count≈598` / avg ≈8.24 ms，Vulkan `wait_count≈595` / avg ≈4.3 ms；两后端各 10/10 全绿。

**三个 P0 级"判据"问题（比 FIFO 环更该先做）：**

- **S01（判据错）**：第 19 轮把"`wait_count` 应降到接近 0"当作 FIFO 环的验收判据。
  在有界队列下，消费者取包节拍 = 渲染节拍，生产者稳态每帧必然等一次；
  **环只把最大领先 1→2，不改变稳态等待**。按此判据做了环，wait 仍是 599 附近
  → 会再次把**正确实现判红**（第 20 轮已经发生一次）。
  正确判据：新增累计式 `MaxFramesBehind()`，期望 1 → 2。
- **S02（归因可疑）**：第 20 轮 `INV=1200 = 2×600`。文档自己标注"推理，未验证"（双游标分叉）。
  但"每帧 4 次检查 × 600 帧 = 2400 上限"下，**旧不变式（Ready≤1）没随环更新**恰好给出 ≤1200。
  下一轮必须先改不变式再实现环；否则分不清"产品错"与"判据错"。
- **S03（可证伪性只对人眼有效）**：`CheckSlotInvariant` 的返回值被 4 个调用点全部忽略，
  无计数器，验收脚本不 grep 该字符串，注入后也不改变退出码；P0-b 自己给出的正确交叉判据
  `published - consumed == ReadyCount()` **至今没有落地**。→ 真实状态破坏时，正常构建里**静默**。

**信用体系已死但还在生产路径（S04，实测 TRACE_TAKE）**：`Acquire()` 第 22 轮删除后，
`Release()` 仍被调 3 处 → `Available` 从 2 涨到 601；文档不变式
`Available+(Published−Consumed)==2` 第二次消费起即假；`PRODUCER BLOCKING` 诊断永不触发；
`m_credit_return_pending` 只写不读。**建议随环一起整块删除（约 120 行死代码 + 一个已无收益的竞态面）。**

**FIFO 环裁决（需用户拍板）**：

| 你若想的是 | 环能不能满足 | 结论 |
|---|---|---|
| "让 wait 降下来 / 吞吐变好" | **不能**（实测吞吐不变） | **不要做**；这是有界队列的设计内背压（与 UE `FramesInFlight` 写满时游戏线程会等同理） |
| "让生产者领先 2 帧，吸收单帧抖动" | **能**（最大领先 1→2） | 可做，但代价 **+1 帧延迟**，且与 `render-thread-design.md:444` 的"领先 > 1 是净损失"冲突 → 需要你重新裁决 |

**无论做不做环，都建议先做 Step 0（判据/观测自动化）+ Step 1（删信用体系）**——这两步独立收益、
低风险，且是任何后续环的前置。环的设计草案（单一 `head` 游标 + 全部派生、7 条不变式、
等待谓词、无死锁论证、7 条注入证伪）见证据文件 `sync-findings.md` §4。

**其余风险（S05–S20，摘要）**：重复状态字段（`m_has_ready`/`m_ready_index`/… 5 个）不受不变式校验；
关停路径 `Publish()` 无前置检查（潜伏）；`ReleaseSlot()` 无 RAII/异常 → terminate + 槽位泄漏；
`WaitForRenderedFrames`/`SuspendRenderThread` 超时不传播（`void`）；`Thread::IsRunning` 语义错；
`Daedalus_TRACE_TAKE` 环境变量留在每帧热路径；诊断读接口无锁。**无"锁外 notify 丢唤醒"**（实测干净）。

### 3.4 渲染器 / 场景层（M6 现状与 M7 前置）

**当前形态 = "M6 材质刚完成"**：一帧 **1 个 pass**、16 物体、2 材质 / 2 PSO；
排序后 `pipeline_switches=2`；相机已就绪；深度/RT 纹理能力就绪；readback 判据成熟；
**无 instancing/indirect/Dispatch/视锥剔除/bindless 机制/glTF**。

**M6 剩余四项的裁决：**

| 项 | 现在做到哪 | 最小可落地版本 | 建议 |
|---|---|---|---|
| **多 pass（深度预通道 + 主通道）** | `PassDesc` 支持 8 color + depth，但 `RenderOnce` 只构造 1 个 pass；`FramePacket` 只有 3 个标量 | `FramePacket::PassDesc[]`（建议 `kMaxPasses=4`）+ `RenderOnce` 循环 pass；depth-only PSO 字段全现成；不改着色器/RHI | ✅ **首选**。验收：像素不变 + `passes_per_frame==2`/`draw_calls==32`/`pso_created==3` 可数 + 3 条注入证伪。**pass 列表必须进数据结构**，否则 M7 要重写 |
| **PSO 数量 KPI** | PSO 缓存 + `PipelineStats` 齐备；`pipeline_switches` 已有；缺"本帧不同 PSO 数" | 16 材质 / 2 PSO / 每物体 tint（`material-abstraction-layers.md` §6 未做的实验）+ `distinct_in_frame` 进输出 | ✅ 小规模并行做（S）。注意保留一条真实 PSO 切换（8/8 分组），否则切换数断言退化 |
| **glTF** | 零代码；`nlohmann/json` 是子模块但**未进构建**；顶点格式固定 POSITION+COLOR0 | 只支持 `.glb` 单 mesh、POSITION+COLOR_0、u16/u32 索引、无纹理/动画；复用现有 shader/layout | 🟡 次之（M）。先接 json 子模块；资产放 `build/assets/`；明确"不做清单"防 scope creep |
| **bindless** | 只有词汇：两后端都不消费 `is_bindless`；Vulkan 未开 `shaderSampledImageArrayDynamicIndexing`；两后端 bindless 语义不同（代码自己标注） | 可行的是 **bounded array(16)**（set 3），而非无界数组 | ❌ **建议明确"最后做或不做"**。M6 原文是"bindless（若 caps.bindless）"——读成"可选"是合理的；半吊子版本比不做更糟 |

**M7（线性 Render Graph）**：前置是 **多 pass + pass 列表进数据结构**；不是"现在就该做"。
它需要先做一条设计决断：RHI 保持显式屏障（`device.hpp:137-143` 明确拒绝隐式跟踪），
RG 在**上层**做状态记账。最小子集 = pass 列表 + 读写声明 + 自动屏障 + 死代码剔除，
线性、不重排、不做内存别名。**建议：多 pass 落地后先量每帧 pass/barrier 数，再决定是否开工**；
若只为"课程完整"而做，范围锁死并保证验收是数字（像素不变 + pass 集合可静态枚举 + 屏障数/剔除数可数）。

**待决策项（registry §2）现状**：D16/D17 窗口归属仍未定（现状是"宿主声称开窗归它、实际由内容创建"）；
D19 场景硬编码**建议不做数据驱动**（硬编码是确定性基线来源；等 glTF 后用"glTF 实例列表"自然演进）；
D14/D21 材质句柄活性校验**建议不加公共查询**（顺序契约已能保证，TOCTOU 窗口下查询也不安全）。

**本次新发现（未登记，均有代码/实测证据）：**

| ID | 问题 | 证据 | 严重度 |
|---|---|---|---|
| **N1** | **resize 后相机 aspect 不更新**（D15 的覆盖缺口）：`SetAspect` 只在启动时调一次，`ApplyResize` 不更新 | `scene_context.cpp:294` vs `:1051-1119`；指纹：800x450 与 800x600 覆盖率**都是 4.74%**（比例没变）；现有 D15 验收四组全用 16:9，测不出 | 高 |
| **N2** | **Threaded 下 resize 状态跨线程无同步**：`m_pending_*` 生产者写/消费者清，`m_desc` 消费者写、生产者读 | `scene_context.cpp:1036-1037,1148-1149,1078,1008` | 中 |
| **N3** | 默认 `--scene` 在 frame 300 请求 `0x0` resize（无实际效果但路径可疑，且与"默认值必须现在就该通过"冲突） | `rhi_probe.cpp:922-924`；`probe/scene.cpp:145`；实测输出 | 低 |
| **N4** | `--scene` 第二条断言是 **no-op**（直接复用上一条 `ok`），标签也过期 | `probe/scene.cpp:110-111` | 低 |
| **N5** | `--dump-psos` 被 4 处注释引用但**不存在** | `d3d12_*.cpp/.hpp` 4 处；`--help-probe` 无此名 | 低 |
| **N6** | `ApplyPendingResize()` 零调用点，注释与实现不符 | `scene_context.hpp:129-134` / `.cpp:1158-1181` | 低 |
| **N7** | `texture_probe.cpp` 手写了第二份顶点布局，与"布局只有一处定义"纪律冲突（glTF 会造第三份） | `texture_probe.cpp:402-418` vs `mesh.hpp:70-78` | 低 |
| **N8** | 文档/计数漂移若干（见 §2.3） | 多处 | 低 |

### 3.5 测试与工程形态

**优势（这是这个项目最好的资产，不要重做）**：
真实 GPU 判据、跨后端/跨模式逐字节相同、注入证伪文化、动画由帧号驱动（确定性）、
`--help` 由一张表生成、探针子进程隔离、构建期边界检查。

**短板（按危害排序）：**

1. **无 CI**：回归依赖"人记得跑"；构建脚本只自动跑默认探针 + selftest，acceptance 是 opt-in
   且省略 `-ProbeExe` 会**静默跳过 11 处检查**。
2. **判据覆盖缺口（本次集中暴露）**：`run_m2_acceptance.ps1` 的 **threaded 场景块不读 probe exit code、
   不扫 FAILED 行**（immediate 块读）→ 帧同步断言在 threaded 路径上**不进验收**；
   所有探针调用**无超时**（一个挂起会阻塞整套验收）；
   另有空判据：`rhi_clear` 的 `live_textures<=3` 在实测 0 时也通过（等于没验"3 张后备缓冲合法"）；
   `--scene` 的 no-op Step（N4）；Vulkan 校验层不可用时的 `[VK][ERROR]=0` 是空断言（§1.4）。
3. **无单元测试层**：纯逻辑（矩阵/相机/池世代/队列不变式）只能靠集成/像素间接覆盖；
   本次两个新发现（aspect、resize 竞争）都属 headless 单测能更快抓住的类型。
4. **单脚本巨石**：`run_m2_acceptance.ps1` 1,700 行 / UTF-16 / 混合 9 个里程碑与缺陷编号；
   新增检查要在 81 个 `[OK]` 模板里找位置；与"单一真源"哲学相反。
5. 无 CTest `add_test`、无格式化强制（`.clang-format` 存在但不跑——全仓重排会埋掉真改动，
   最多做"新增文件检查"）。

---

## 4. 可做内容清单

> 排序原则：**先让判据可信，再让文档可信，然后做功能**。每项给规模（S≈半天–2 天、
> M≈3–7 天、L≈2 周+）与验收判据。**标 ⭐ 的是"现在就能做、且立刻有收益"的。**

### 4.1 P0 —— 判据收口（建议 2–4 天，不改产品行为）

| # | 工作项 | 规模 | 验收判据 |
|---|---|---|---|
| **A1** ⭐ | **帧同步判据自动化**：加 `MaxFramesBehind()`/`InvariantViolationCount()`/`out_of_order` 累计计数；不变式加 `published-consumed==ReadyCount()` 交叉核对；注入 `kInject=true` 时进程 **exit 1**；acceptance 的 threaded 块读 exit code 并扫 `FAILED/timed out/INVARIANT` | M | 四组合签名不变；注入必须 FAIL/exit 1；正常 INV=0 且零输出 |
| **A2** ⭐ | **修 `VulkanDevice::GetFrameIndex()` 恒 0**（1 行 + 在 `FramePacket::kMaxFrameSlots` 边界处保持断言） | S | Vulkan 下 frame slot 随帧轮转（可打印/断言）；四组合像素不变 |
| **A3** ⭐ | **resize 收口**：resize 后更新相机 aspect；把 resize 请求收敛进 `FramePacket`（删 `m_pending_*`，消除跨线程竞争）；D15 验收矩阵加**非 16:9** 尺寸 | S | 800x600 与 800x450 覆盖率不同（或直接断言 projection aspect）；Threaded 四组合签名不变；注入"删 SetAspect"→ FAIL |
| **A4** | **删信用体系死代码**（`CountedSemaphore` 生产路径、假不变式、`PRODUCER BLOCKING`、`m_credit_return_pending`），同步修过期注释 | S | 四组合签名不变；全库无 `Available+(Published-Consumed)` 假式 |
| **A5** ⭐ | **清理空判据/调试遗留**：`rhi_clear` 的 `lt<=3` 改成精确判据或删；`--scene` no-op Step；`[scene] DIAG` 打印；默认 resize 0x0；`--selftest --backend vulkan` 的 `[RHI][D3D12]` 前缀；`Daedalus_TRACE_TAKE` 热路径 getenv；`--dump-psos` 悬空注释 | S | 每条都有"注入能失败"的检查；`--scene` 输出无 DIAG/0x0；grep 无悬空引用 |
| **A6** | **acceptance 拆分 + 超时**：按里程碑拆小脚本/CTest 用例，每个探针调用加超时（超时=FAIL） | M | 任意探针挂起 → 有超时 FAIL，不阻塞整套 |

### 4.2 P1 —— 文档收口（1–2 天，见 §2.5 的 W1–W8）

**最小止血组合（半天）**：W1（known-issue 两篇）+ W2（README/roadmap 唯一真源）+ W5（补 21–22 轮）
+ §2.3(5) 的"下一步"合并（把 `refactor-plan` 定性为**技术债台账**，只在 roadmap §4.2 保留排期；
给历史"下一步"段加"历史记录，非当前排期"前缀）。
**随后**：W3（registry 批次表）、W4（frame README + 边界规则）、W6（数字治理）、W8（状态表纪律）。
**需用户决定**：W7（`theforge-research/` 归位）。

### 4.3 P1 —— M6 收口（建议 1–2 周）

| # | 工作项 | 规模 | 验收判据 |
|---|---|---|---|
| **B1** ⭐ | **多 pass：深度预通道 + 主通道**（`FramePacket::PassDesc[]` + `RenderOnce` 循环 pass；`EndRenderPass` 收回 `Renderer::EndPass`） | M | 像素签名 `43699/877901/0/6` 四组合不变；`passes_per_frame==2`、`draw_calls==32`、`pso_created==3`、`mismatched_before==0` 可数；3 条注入证伪（跳过预通道/主通道 clear depth/第 2 个 pass 仍从 Present 转换） |
| **B2** | **PSO KPI + 材质实例实验**（16 材质 / 2 PSO / 每物体 tint；输出 `distinct_in_frame`） | S | 签名按预期变更并同步基线；`distinct_in_frame==2`；3 条注入（每材质一条 PSO/关缓存/切换计数错） |
| **B3** | **glTF 最小子集**（`.glb`、POSITION+COLOR_0、单 mesh、无纹理/动画；先接 json 子模块） | M | `--gltf-probe` 两后端统计逐字节相同；与硬编码立方体等价；坏 accessor/截断文件必须报错 exit≠0 |
| **B4** | **多 pass 完成后量 pass/barrier 数，决定 M7 是否开工** | S | 数字进 `--scene`；开工则范围锁死于"pass 列表 + 声明读写 + 自动屏障 + 死代码剔除" |
| **B5** | **headless unit-probe**（数学/相机/池/队列不变式；无 GPU、<1 s） | S | 至少 3 条注入可证伪；不与现有探针重复 |
| **B6** | **CI**：编译 + 边界检查 + headless 探针；明确写"CI 绿 ≠ 全绿"（托管 runner 无 D3D12 GPU） | S/M | 故意改坏边界检查 → CI 红一次 |

### 4.4 P2 —— 架构演进（需决策，2–6 周）

| # | 工作项 | 规模 | 前置/说明 |
|---|---|---|---|
| C1 | RHI 加厚①：设备状态与帧结果（device lost / out-of-date / present / frame index）公共化 | M | 需用户决定；先写设计再动 41 个纯虚的公共接口 |
| C2 | RHI 加厚②：帧外一次性提交/上传批公共化（消灭两后端各一套的 405 + 614 行） | M | 与 C1 可同批设计 |
| C3 | RHI 加厚③：已有能力对称化最小集（适配器枚举/SetBufferState/dst_offset_alignment/字节码格式） | S/M | 低风险，可分批 |
| C4 | 后端 target 拆分（`RHI_Core` → `D3D12`/`Vulkan` → Selection） | M | **编译时间收益≈0**；剩余价值=链接级强制/依赖卫生/开关对称。建议暂缓 |
| C5 | D16/D17：窗口归属 + input（一次做完） | M | 需用户选甲/乙；若做 input 选甲（Engine 拥有窗口），否则选乙（写契约）。**不要停在中间态** |
| C6 | 视锥剔除 / D19 数据驱动场景 | S/M | 后置；glTF 之后再考虑，收益当前为零 |
| C7 | 边界检查盲区：把 `engine/test/`、相对路径 include、cast 绕过纳入规则 | S | 与 C4 独立；**建议先做这条**（D10 同型缺陷） |

### 4.5 明确不做 / 暂缓（写进文档，防止下一轮重复讨论）

- **M7 全量**：先做 B1 再量数字；为 2–3 个 pass 造整套图是过早抽象。
- **bindless**：要么做 bounded array(16) + 降级路径，要么写进"不做"清单；**不要半吊子**。
- **D19 自造 JSON 场景格式**：等 glTF，"场景 = glTF 实例列表"。
- **Linux / 音频 / 物理 / 脚本 / 编辑器 / UI / 通用资产系统 / Task Graph**：与当前目标无关。
- **全仓 clang-format 重排**：会埋掉真改动；最多做"新增文件检查"。
- **FIFO 环（若动机是降 wait/提吞吐）**：不要做；见 §3.3。

### 4.6 需要你决定的六件事

| # | 要决定什么 | 选项 | 建议 |
|---|---|---|---|
| **1** | **FIFO 环做不做** | 甲：不做，把"每帧等待=设计内背压"写进文档 + 只做 Step0/Step1；乙：做，接受 +1 帧延迟以换抖动吸收 | **甲**（当前证据不支持"环能改善吞吐"；乙需要你明确延迟预算并推翻 `render-thread-design.md:444`） |
| **2** | **RHI 公共接口加厚** | 甲：现在加厚三处（C1–C3）；乙：先只修 `GetFrameIndex`，加厚另立设计 | **乙**（公共接口影响 2 后端 + 全部探针 + 场景层，先设计再动） |
| **3** | **后端拆 target** | 甲：拆；乙：不拆，先补边界检查盲区 | **乙**（编译时间收益≈0；拆的价值在链接级强制，可以晚做） |
| **4** | **窗口归属 + input** | 甲：Engine 拥有窗口 + 做 input（一次改到位）；乙：保持现状写契约 + 不做 input | **取决于是否做 input**：做 → 甲；不做 → 乙。不要停在中间态 |
| **5** | **bindless** | 甲：bounded array(16) 做；乙：明确不做 | **乙**（M6 时间有限时）；要做就单独排期 |
| **6** | **文档纪律修订** | 甲：维持"下一步只在 roadmap §4.2"，把 refactor-plan 改成纯技术债台账；乙：允许历史轮次段出现"下一步"并写明例外 | **甲**（并把 `refactor-plan` 链进 roadmap §5；历史段加统一前缀） |

### 4.7 优先级总表（含依赖）

```
P0 判据收口 ── A1 帧同步判据自动化 ─┐
                 A2 Vulkan GetFrameIndex ─┤  (2–4 天，无依赖)
                 A3 resize/aspect ─────────┤
                 A4 删信用体系 ────────────┤
                 A5 空判据/调试遗留 ───────┘
P0 文档止血 ── W1 + W2 + W5 + "下一步"合并   (半天–1 天，无依赖)
P1 M6 ─────── B1 多 pass ──→ B4 量数字决定 M7
                 B2 PSO KPI（可与 B1 并行）
                 B3 glTF（与 B1 独立，可后置）
                 B5 headless unit-probe / B6 CI（与功能并行）
P2 架构 ───── C7 边界检查盲区（小，建议尽早）
                 C1–C3 RHI 加厚 / C4 拆 target / C5 窗口+input（均需决策）
```

---

## 5. 建议的下一批次（具体执行顺序）

**批次 A（2–3 天）"让判据和文档先说真话"**
1. A2（Vulkan frame index，1 行）→ 跑四组合签名确认不变；
2. A1 + A5（判据自动化与空判据清理）→ 用 `kInject` 证明"注入必红、恢复必绿"；
3. A3（aspect + resize 收敛）→ 加非 16:9 的 D15 判据；
4. 文档止血 W1 + W2 + W5 + "下一步"合并（半天）；
5. 收尾：重跑基线（四组合签名、selftest、边界、test-all），记录新基线。

**批次 B（1 周）"M6 收口的第一半"**
1. B1 多 pass（深度预通道 + 主通道，pass 列表进 `FramePacket`）；
2. B2 PSO KPI + 材质实例实验（可与 B1 并行）；
3. B5 headless unit-probe（覆盖 B1/B2 新逻辑）；
4. 文档 W3 + W4（registry 批次表 + frame README/边界规则）。

**批次 C（1 周）"内容与回归基建"**
1. B3 glTF 最小子集；
2. B6 CI（编译 + 边界 + headless + selftest）；
3. A6 acceptance 拆分/超时；
4. 量 pass/barrier 数字，给出 M7 是否开工的建议；整理 C1–C5 的设计稿供决策。

**并行决策**：§4.6 的六件事可以在批次 A 结束时一次性拍板，避免中途改接口。

---

## 6. 未验证 / 受限项（如实记录）

1. **acceptance 真实基线未确认**：本会话 97/2 的根因是沙箱阻断 Vulkan 校验层；
   真实机器上是否仍为 99/0 **本会话无法验证**（建议无沙箱终端复跑，约 1 分钟）。
2. **HEAD 的 no-D3D12 构建未验证**（只有 10-06 旧产物；本会话无 cmake/不能写 `build/`）。
3. **Vulkan 侧 `[VK][ERROR]=0` 类断言在本会话为空断言**（校验层不可用），不能作为"干净"的证据。
4. **`kInjectSlotInvariantViolation=true` 的实际 2400 次未复测**（需改源码重编，超出"只审查"边界）；
   只有"每帧 4 次 × 600 帧"的推断与提交记录一致。
5. **第 20 轮 FIFO 环实现不可还原**（未提交，`git reflog`/`fsck` 无），S02 只是强推断。
6. **N2 的竞争未在压力下复现**（代码路径推断）；建议登记后用调试断言验证。
7. **`wait_count` 的稳态分析是公式 + 实测推断**（不是对环实现的直接测量，因为环未实现）。
8. **多 pass / glTF / bindless 的规模是代码量估计**，未做实现验证。
9. **Vulkan SDK 路径与版本未能验证**（`G:` 被沙箱拒绝）；CMake 版本文档写 3.27.3、本机 VS 自带 3.31.6（可能另有安装）。

---

## 附录 A：证据索引与复跑

**详细证据（会话内临时目录，未入库）**：`build/review-2026-10-17/`
- `docs-findings.md`（34 条文档发现 + W1–W8）
- `rhi-findings.md`（R-01…R-15 + C1–C11 + 后端隔离四步方案）
- `sync-findings.md`（S01–S20 + FIFO 环设计草案 + 25 条文档缺口）
- `renderer-findings.md`（M6/M7 缺口 + N1–N8 + R-01…R-12）
- `baseline.md`（逐条命令 + exit + 输出原文 + 不一致清单）

**复跑基线（仓库根）**：

```bat
build\bin\rhi_probe.exe --contract
build\bin\rhi_probe.exe --selftest
build\bin\rhi_probe.exe --scene
build\bin\rhi_probe.exe --scene --render-mode threaded
build\bin\rhi_probe.exe --scene --backend vulkan
build\bin\rhi_probe.exe --scene --render-mode threaded --backend vulkan
build\bin\rhi_probe.exe --test-all
build\bin\rhi_probe.exe --test-all --backend vulkan
build\bin\rhi_probe.exe --suspend-shutdown-probe
powershell -File engine\test\run_selftest.ps1 -Probe build\bin\rhi_probe.exe
powershell -File engine\test\run_m2_acceptance.ps1 -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe
powershell -File engine\cmake\check_rhi_boundary.ps1 -RenderDir engine\source\runtime\render
powershell -File engine\cmake\check_rhi_boundary.ps1 -RenderDir engine\source\runtime\render -Layer probe
```

**速记判据**：四组合签名 `43699/877901/0/6`；triangle `173952/52004`；cube `173756/56644`；
backend-probe 34 步；边界 27 + 13；selftest 16；`--test-all` D3D12 14 / Vulkan 22；
threaded wait D3D12 avg ≈8.24 ms、Vulkan ≈4.3 ms（**这是背压，不是缺陷**）。

## 附录 B：关键数字速查（文档声称 vs 实测）

| 指标 | 文档声称 | 实测（HEAD f71ac29） |
|---|---|---|
| 开关数 | 15 / 17 | 22 个选项 / 23 拼写 |
| selftest 断言 | 12 | 16 |
| 边界检查 | 27+12 / 23+11 / 16+11 | 27 + 13 |
| `Device` virtual | 40 / 41 | 42（41 纯虚） |
| `CommandList` virtual | 21 / 22 | 22（20 纯虚） |
| runtime LOC（非空行） | 32,752 | 33,661 |
| 抽象 : 实现 | 1 : 9.2 | 1 : 9.18（物理行 1:9.04） |
| 审计文档 | 1,596 行 / 15 条 | 3,338 行 / 54 条（26 批） |
| 包大小 | 344,104 B | 106,688 B/块；共 4 块（含 immediate） |
| --scene 签名 | 43699/877901/0/6 | 相同（四组合） |
| pipeline_switches | 13 → 2 | 2（16 draws） |
| acceptance | 99 OK / 0 FAIL | 97 OK / 2 FAIL（沙箱环境，见 §1.4） |

---

*本报告是审查产物，不是排期。按仓库自己的纪律：**"下一步做什么"应只以 `docs/roadmap.md` §4.2 为准**
——若采纳本报告，请先把 §4 的 P0/P1 项落进 roadmap，再开工。*
