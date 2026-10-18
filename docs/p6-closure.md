# P6 收口记录（工程化）

> 职责：记录 P6 交付了什么、**没做什么以及为什么**。目标真源仍是
> `docs/engine-architecture-blueprint.md`；排期真源是 `docs/roadmap.md`。
> 本文件只回答"P6 关没关、关到什么程度"。

## 1. 交付清单

| 条目 | 状态 | 证据 |
|---|---|---|
| headless unit-probe | ✅ | `rhi_probe --unit-probe`：单进程聚合 `--contract`(71) + `--input-probe`(30) + `--content-probe`(19)，输出 `check=unit-probe subchecks=3`；`subchecks` 计数本身是判据（注入 `kInjectUnitProbeSkipCheck` → exit=1） |
| CI 入口 | ✅ | `scripts/run_ci.ps1`：docs / headless / build / gpu / acceptance 五相位；每个子进程有超时（超时=124 计失败）；`-HeadlessOnly` 无 GPU 可跑；边界期望计数从 `engine/test/baseline.json` 读取（单一真源） |
| acceptance 超时 | ✅ | CI 对 `run_m2_acceptance.ps1` 用独立超时（默认 1800s），超时杀进程并计为失败；`-AllowAcceptanceEnvFailures` 才容忍已知 2 条 Vulkan 校验层环境失败 |
| acceptance 失败定位 | ✅（相位标记） | 脚本内注入 **22 条** `[acceptance-phase] <token>` 机器可读标记（纯增量、不改控制流）；CI 在失败/结束时报 `acceptance phases reached: N (last: ...)`。实测完整运行：`OK=97 / FAIL=2`，last=`6_no_live_resources_leaked_at_shutdown` |
| acceptance 物理拆分 | ⏳ **未做（已入档）** | 见 §3。当前巨石脚本仍有 1700 行，但"无超时"与"失败定位"两个**可观测**问题已解决 |
| 后端 target 拆分 | ⏸ **按 D4=乙 延后** | 蓝图 §11 D4 的决定就是"先补边界盲区，拆分延后"；边界 v2 + layering 已落地（公共层 37 / 探针 16 / 验收 6；layering 94 文件 + 0 条待迁移边） |
| `C2` 上传批 | ⏸ **按 D3 可选不做** | 蓝图 §6.1 标注"高风险，单独阶段／P6（可选）"；D3 已把 C2 从 RHI 最小包里排除。做成半套会让"上传 N 次等 N 次"这条症状继续埋着 |

## 2. CI 相位与判据

| 相位 | 判据 | 无 GPU 可跑 |
|---|---|---|
| docs | doc-numbers；boundary(renderer/probe/test)；layering | ✅ |
| headless | `--unit-probe`、`--help-probe` | ✅ |
| build | cmake configure + build `rhi_probe`（构建期自带 boundary/layering） | — |
| gpu | 10 个探针 + `--scene` 两模式/Vulkan + `--test-all` 两后端 | ❌ |
| acceptance | `run_m2_acceptance.ps1`，独立超时；默认不容忍环境失败 | ❌ |

## 3. 未做项与理由（不是遗忘）

### 3.1 acceptance 物理拆分（把 1700 行拆成独立脚本）

- **现状**：脚本是线性顺序的，后段断言依赖前段产生的文件/日志（例如
  `rhi_clear` 的输出与 scene probe 的产物）；变量集合大、跨段依赖未被
  机械检查。把它拆成可独立运行的脚本**必须重做依赖分析**，否则拆完的
  各段会单独失败或悄悄不检查。
- **已做替代**：① CI 层每段调用有超时；② 22 条相位标记让失败/超时能
  定位到段；③ 已知环境失败显式开关。
- **后续候选**：先给 acceptance 增加"产物清单"（每段写出的文件 + 依赖段），
  再用清单驱动拆分；这是一次独立工程，不应与 P6 收口混做。

### 3.2 后端 target 拆分

- 蓝图 §11 D4=乙："编译收益≈0；拆分价值是链接级强制，可推迟"。
- 当前边界由构建期脚本机械保证（零后端类型泄漏 / 零平台宏 / 层方向），
  链接级强制是增强而非缺陷修复。

### 3.3 `C2` 上传批

- 蓝图 §6.1 明确"高风险，单独阶段"；D3 采纳甲（最小包），C2 不进 RHI 包。
- 现状的可观测问题（N 次上传 N 次等待）在测试数据规模下被 CPU 侧等待
  吸收；真正需要它的场景（大资产批量上传）在 P4 最小子集里尚未出现。

## 3.4 验证耗时与分层（2026-10-17 追加）

用户反馈"测试时间太久"。实测拆分后确认瓶颈是**重复的场景渲染**：
`--scene` 单组合 600 帧约 5.5s，Vulkan `--test-all` 约 33.5s，
acceptance 约 55s；而旧 CI 在 GPU 相位里重复跑了 3 次单组合 scene，
test-all/acceptance 又各自跑场景。

改动：
1. `--scene-frames <n>`（默认 600，**默认路径与像素基线不变**）：
   fast/CI smoke 用 120 帧，单次约 1.5s（asset probe 约 0.44s）。
2. `run_ci.ps1 -Tier fast|standard|full`（默认 standard）：

| 档位 | 实测 | 内容 |
|---|---|---|
| `-Tier fast` | **~7s** | doc-numbers + unit-probe + help-probe + 8 个 GPU 探针 + asset probe(120) + 1 次 scene smoke(120) |
| `-Tier standard` | **~18s** | fast 的内容 + 构建期 boundary/layering + `--test-all` D3D12 |
| `-Tier full` | **~107s** | standard + `--test-all` Vulkan + acceptance（含相位定位；环境失败开关才容忍） |

3. 去重：GPU 相位不再单独跑 3 次 scene 组合——四组合覆盖由
   `--test-all`（standard/full）与 acceptance（full）负责。

默认路径（不带 `--scene-frames`）仍渲染 600 帧，四组合签名与
`baseline.json` 未变。
## 4. P6 门的最终实测（本机）

| 判据 | 结果 |
|---|---|
| 四组合签名 | `43688/877901/0/6` × 4（有意基线，见 M6b/D6 甲） |
| headless | `--unit-probe` exit 0（subchecks=3）；`--help-probe` 29 spellings |
| 探针 / test-all | 11 探针 exit 0；D3D12 17 / Vulkan 26 |
| contract / selftest / doc-numbers | 71/0；16/16；exit 0 |
| 构建期检查 | boundary 37/16/6；layering 94 文件 + 0 条待迁移边 |
| acceptance | 97 OK / 2 已知 Vulkan 校验层环境失败（有 CI 开关容忍，默认严格） |
| CI | `-HeadlessOnly` PASS；`-SkipBuild -SkipAcceptance` PASS；全量（含 acceptance 容忍开关）PASS |
