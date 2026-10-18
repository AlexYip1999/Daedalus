# P0–P6 完成度审计（目标体系落地核对）

> 这份文件是"目标是否达成"的一次性核对记录，不是排期真源。
> 目标真源：`docs/engine-architecture-blueprint.md`；排期真源：`docs/roadmap.md`。
> 核对时间：2026-10-17。工作树对应提交见每阶段的 commit 列。

## 0. 结论

**P0–P6 全部执行完毕，阶段门禁全绿。** 按蓝图 §11 的默认建议采纳了全部
8 组决策（D1–D8）。唯一的结构性未做项是"acceptance 物理拆分"，已用
CI 超时 + 22 条相位标记解决其两个可观测问题，并在
`docs/p6-closure.md` 记录理由与后续路径。

**基线说明（重要）**：目标描述里的四组合签名 `43699/877901/0/6` 是
P2 之前的基线；P2c/M6b（D6 **甲**，蓝图 §11 已批准）有意把
geometry 改为 **43688**（tint 亮度微调，clear/hues 不变），并在同一批
提交中同步 `engine/test/baseline.json` 与 `check_docs_numbers.ps1`。
因此当前硬门禁是 **`43688/877901/0/6`**，这是"有意变更 + 同提交记录"
的合规基线，而不是漂移。

## 1. 八个决策（蓝图 §11）

| 决策 | 采纳 | 落地证据 |
|---|---|---|
| D1 体系范围 | 甲：渲染纵轴 + 完整骨架 | P0–P6 全部执行（本文件） |
| D2 延迟预算 | 甲：`MaxReady=1` + GPU FIF=2 | `frame/frame_queue.hpp` 模板默认 `MaxReady=1`；`FrameQueue` 不变式/计数在 `--scene` 结果行 |
| D3 RHI 加厚范围 | 甲：最小包；C2 放 P6 可选 | api-budget 63/66；C1/C1b/C3/C4/C5/C6 落地（commits `7b2f7ca`/`c732115`/`4f8585f`/`c3acb75`）；C2 按 §6.1 可选不做（`p6-closure.md` §3.3） |
| D4 后端 target 拆分 | 乙：先补边界盲区，拆分延后 | 边界 v2 + layering 落地；拆分按决定延后（`p6-closure.md` §3.2） |
| D5 窗口归属 + input | 甲：Engine 拥有 WindowSystem + 做 input | P5a/P5b（`3d19d18`/`b2c1cec`）：`frame/engine_runtime_context.hpp`、`Engine::Tick`、`input/input_system.*` |
| D6 M6b 有意改基线 | 甲：16 实例 / 2–3 PSO 并同步基线 | P2c/M6b（`e33815d`）：`instances=16 pso_created=3 distinct=3`；baseline 同批更新 |
| D7 bindless / M7 / glTF | bindless 不做；M7 做完再定；glTF 最小子集 | M7a+M7b（`fdd74c4`/`61aff66`）；glTF 最小子集（`8b9d1d6`/`1ef300d`） |
| D8 文档接线 | 甲：蓝图=目标真源、roadmap=排期真源 | `check_docs_numbers.ps1` 机械校验；本文件只做核对，不写排期 |

## 2. 阶段核对表

| 阶段 | 目标 | 交付（commit） | 门禁证据 |
|---|---|---|---|
| **P0** | 判据与文档收口：结果行协议、单一基线、文档数字自动校验 | `631d59a`、`9d3a11f` | `DAEDALUS_RESULT schema=1` 全探针；`baseline.json` 单一数字源；`check_docs_numbers.ps1` exit 0 |
| **P1a** | Frame/RHI 体系骨架：队列模板化、边界 v2、层方向 | `2545f1b`、`0bc1c84`、`fa769bc` | boundary 37/16/6（当时 27→…）；layering 94 文件 + **0 条待迁移边**（P5b 后） |
| **P1c** | RHI 最小包：DeviceStatus/FrameResult/适配器枚举/着色器格式/接口预算 | `7b2f7ca`、`c732115`、`4f8585f`、`c3acb75` | `--contract` 71/0；api-budget 63/66；`--backend-probe` 两后端逐字段 |
| **P1d** | 等待与失败显式传播：RenderFence/WaitResult/ContextState | `372e3d3` | 场景结果行 `fence_timeouts/frame_violations`；注入必红 |
| **P2** | 渲染器成型：pass 列表、depth prepass、材质实例、PSO KPI | `b7b91d5`、`43e403a`、`e33815d` | `passes=2 draws=32 switches=3 distinct=3 barriers=5 instances=16 pso_created=3`；M6b 注入必红 |
| **P3** | RDG-lite：声明式自动屏障 + 死 pass 剔除 | `fdd74c4`、`61aff66` | `--contract` +6 条 headless RenderGraph 检查（65→71）；`culled=0 dead_output=0 mismatched=0`；两注入必红 |
| **P4** | 内容管线：glTF 最小子集 + 场景实例列表 | `8b9d1d6`、`1ef300d` | `--content-probe` 19 Step；`--scene-asset-probe` 两后端 `objects=2 geometry=128272`；注入必红 |
| **P5** | 宿主/输入：窗口/输入归属反转 + input 快照 + resize 单通道 | `3d19d18`、`b2c1cec` | `--input-probe` 30 Step + 两注入；`Engine::Tick` 单边界；layering **0 deferred edge**；resize 断言注入必红 |
| **P6** | 工程化收口：unit-probe、CI、超时、失败定位 | `77659ae` + 本批 | `--unit-probe subchecks=3`（注入必红）；`run_ci.ps1` 五相位 + 超时；acceptance 22 相位标记 + CI 定位；`p6-closure.md` |

## 3. 最终硬门禁（2026-10-17 实测）

| 判据 | 结果 |
|---|---|
| 四组合签名（有意基线） | `43688/877901/0/6` × 4；`barriers=5 culled=0 dead_output=0 mismatched=0` |
| `--unit-probe` | exit 0，`subchecks=3 failed=0` |
| `--contract` | 71 checks / 0 failures；api-budget 63/66 |
| 全部探针 | `--input-probe`/`--content-probe`/`--scene-asset-probe`/cube/triangle/texture/format/swapchain/backend/affinity/suspend-shutdown 全部 exit 0 |
| `--test-all` | D3D12 17 / Vulkan 26，failed=0 |
| selftest / doc-numbers | 16/16；exit 0 |
| 构建期检查 | boundary 37/16/6；layering 94 文件 + 0 条待迁移边 |
| acceptance | 97 OK / 2 已知 Vulkan 校验层环境失败（默认严格；CI 开关才容忍） |
| CI | `-HeadlessOnly` PASS；`-SkipBuild -SkipAcceptance` PASS；全量（含 acceptance 容忍）PASS |

## 4. 注入矩阵（每一阶段的"注入必红"证据）

| 阶段 | 注入 | 观测 |
|---|---|---|
| P1d | `kInjectFrameIdentityViolation` / `kInjectContextStateViolation` | 场景结果行计数 + exit≠0（commit `372e3d3`） |
| P2 | `kInjectExtraPass` / `kInjectSkipDepthPrepass` / `kInjectMaterialInstanceCollapse` / `kInjectPsoDistinctUnderreport` | pass/KPI 断言 FAIL + exit≠0（`b7b91d5`/`43e403a`/`e33815d`） |
| P3 | `kInjectReadOnlyPass` / `kInjectDeadOutputPass` / `kInjectWrongBarrierBefore` | `culled`/`dead_output`/`mismatched` 断言 FAIL + exit≠0（`fdd74c4`/`61aff66`） |
| P4 | `kInjectDropIndices` / `kInjectSkipAssetNode` | content/asset 断言 FAIL + exit≠0（`8b9d1d6`/`1ef300d`） |
| P5 | `kInjectStaleSnapshot` / `kInjectFocusLostKeepsKeys` / `kInjectDropResizeIntent` | input/resize 断言 FAIL + exit≠0（`3d19d18`/`b2c1cec`） |
| P6 | `kInjectUnitProbeSkipCheck` | `subchecks=2` + exit=1（`77659ae`） |

## 5. 已知未做项（显式，不藏在正文里）

| 项 | 状态 | 依据/后续 |
|---|---|---|
| acceptance 物理拆分（1700 行 → 独立相位脚本） | 未做 | 已用超时 + 22 条相位标记解决可观测问题；拆分需先补"每段产物清单/依赖段"，见 `p6-closure.md` §3.1 |
| 后端 target 拆分 | 按 D4 乙延后 | 蓝图 §11 D4 的决定本身 |
| C2 上传批 | 按 D3/§6.1 可选不做 | `p6-closure.md` §3.3 |
| P2d 可选增强（布局工厂命名、Debug 反射探针） | 未做 | 蓝图 §3 P2d 标注 optional；不影响 P2 门禁 |
| CI 自动跑"注入配置"（B1 的 CI 矩阵） | 未做 | 每条注入已在各阶段手工验证并写入 commit/本文件；自动矩阵需独立构建目录 + 常量替换，列入后续 |

## 6. 回退方式

每个阶段一个提交，工作树在每批结束时 clean。回退到任一阶段：

```bat
git log --oneline            :: 找到阶段提交
git checkout <commit> -- .   :: 或 git revert <commit>
```

基线变更（仅 M6b/D6 甲一次）记录在 `e33815d` 的提交信息与
`docs/roadmap.md` 对应行；回退它需要同时回退 `baseline.json` 与
`check_docs_numbers.ps1`（同一提交内已保证）。
