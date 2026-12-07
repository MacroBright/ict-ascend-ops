# 华为 ACT × DSH 算子调优 Swarm 工作流搭建方案 (v1)

> **定位**：在现有 Antigravity Swarm + `./scripts/opdev` 工作台之上，新增一条 **DSH 原生、可无人值守运行的调优流水线**。我（`lead`）承担 Coordinator / Strategist / Gate 2 裁决；子智能体承担采集、分析、实施、独立验收、提交与记账。
>
> **状态**：方案已拍板；Day-0 本地骨架已落地，真机/官网步骤待执行（见 §16）。所有结论均来自本仓与官方仓的实读证据，未实测的数字不写入本方案。

---

## 0. TL;DR

一句话：**保留 `opdev` 作为唯一真机执行面，把“测量”串行化、把“分析/实施/验收”并行化，用 DSH `workflow` 把调研、诊断、实施、验收、测量、记账编成一条 lane；每轮只赌一个变量，用官网分数做唯一外部奖励信号，用 `TUNING_LOG` + 经验库做长期记忆。**

四个关键判断：

1. **吞吐瓶颈不是 agent，是 910B3。** 单台 CANNLab 上 `msprof op` 必须串行（现有 `v3c` 25 用例 suite 的时间戳跨度为 **17m29s**，即约 42s/用例）。所以 Swarm 的价值在“同一份 profiling 证据上并行产出 3 组假设 + 独立复核 + 夜间连续跑”，而不是并行上板。
2. **10 道全部约 2x 落后，主因是共性的小 shape 固定开销。** 公开排行榜（无需登录）已拿到全部 10 道：你当前加权总分 **905.65**，Top-1 队伍 **2063.01**（满分 2300）；raw 分数 27~54，Top 队 75~93；展示用例耗时普遍是 `TBest` 的 **1.4~3.5x**。5 个展示用例 per-case `score=0`（只展示耗时），45 个隐藏用例决定分数 → **泛化覆盖 > 单点调优**；`TBest` 仅 3.3~5.4μs，主战场是**小 shape 延迟**，不是 16MB 带宽。
3. **榜单取“最新提交”，且按难度加权。** 从 CANNJudge 公共 API 读到本题集：`ranking_submission_mode=latest`、`scoring_rule=difficulty_weighted`、`testcases=50`（5 可见 + 45 隐藏）、`iterations=5`、`use_baseline=false`。这意味着：**提交次数越多不等于越好，一次退化提交就可能把榜单分拉下来**；同时难度 3 的 4 道题（`ConcatD` / `PadV3Grad` / `StridedSliceGrad` / `ConfusionTransposeD`）单位提升的加权收益最高。
4. **官方资产要“拆件接入”，不要整装安装。** `cannbot` 的 `ops-perf-optimize` 依赖 `spec/design/ACLNN/TTK/cases.csv` 那套 harness，与本仓「CANNJudge 7 文件 + `opdev` 远端 910B3」边界冲突；可复用的是它的**阶段契约与三个知识/检视 Skill**，不是它的编排器。整装安装还会改写 `AGENTS.md`，直接破坏现有团队契约。

---

## 1. 现状盘点（证据）

| 维度 | 事实 | 对本方案的含义 |
| :--- | :--- | :--- |
| 赛题 | 10 道算子全部 `AC` 首轮通关（`.agent/PROGRESS.md`） | 调优阶段无“从零开发”负担，可全部投入性能 |
| 官网分数 | 仅 `ConcatD 53.45`、`PadV3Grad 40.50 (Rank 113)` 有记录；其余 8 道 `SCOREBOARD.md` 为“待补录” | **最大盲区**：8 道缺官网基线，无法排 ROI；优先从账号历史拉取，而不是盲目重交（`latest` 规则下重交有降分风险） |
| 赛题元数据 | CANNJudge 公共 API 中最匹配的是「第十一届华为ICT大赛｜昇腾AI算子开发赛道（决赛）」：10 题与仓库 10 算子逐一对应，`end_time=2026-12-28T15:59Z`；`difficulty`：`ConcatD/PadV3Grad/StridedSliceGrad/ConfusionTransposeD=3`，`CTCLossV2/LayerNormV3/MultilabelMarginLoss/QuantUpdateScatter/SyncBatchNormGatherStats=2`，`PReluGradUpdate=1`；`testcases=50`；`iterations=5`；`ranking_submission_mode=latest`；`scoring_rule=difficulty_weighted`；`use_baseline=false` | 战略重心放到难度 3 的 4 道；提交要“少而准”；本地代理必须覆盖 50 例的分布，5 例快环只作方向判断 |
| 本地记录 | 仅 `PadV3Grad` 有 26 个 suite；其余算子 `perf_records/suites` 为空 | 需要统一 baseline，否则每轮 `compare` 无锚点 |
| 遥测质量 | `opdev digest` 已输出：`dominant_pipe`、`MBU`、`core_imbalance`、`diag_tag`、逐 case `delta/cv`、suite `geomean`、`worst_delta`、Top-5 经验卡 | 分析 agent 可只读 ~1.5KB digest，不必读原始 CSV；零上下文爆炸 |
| 真机 | CANNLab 当前 **不可达**：`127.0.0.1:40405` 未监听；`bootstrap.log` 于 2026-12-04 08:07 报 `timeout waiting for refreshed connect_url`；`.opdev.conf` 指向 `de91…`，而 `PROGRESS.md` 记录的是 `6cca…` | **Day-0 阻塞项**：先修隧道/核对 devEnv，再谈调优 |
| 官网 | `cannjudge.cn` 可达（HTTP 200），是 SPA + 同源 REST（`/api/submissions/...`、`/api/contests/{id}/my-submission-quota`），Cookie 会话 | 提交可自动化，但需一次人工登录；见 §8 |
| DSH 编制 | 子智能体拥有完整 `bash` 与 `ego_*` 工具；但**委派深度为 0**，子体不能再派子体 | Swarm 只能一层 fan-out：由 `workflow` 脚本编排叶子 agent，不能嵌套 swarm |
| 模型 | 当前仅 `baiduqianfan/deepseek-v4.1-flash-1017` 一条可用子体路由 | 无法做“贵策略 / 便宜执行”双模型分层；策略质量靠**结构化 rubric + 红队 + 我做 Gate**兜底 |
| 纪律 | `AGENTS.md` 已定 7 文件边界、单变量、双门禁、黑名单、`memcheck` 0、无 `.bl_uninit` 可变全局 | 新流水线必须逐条继承，不能另起一套 |

### 1.1 公开排行榜证据（2026-12-04，`scripts/swarm/leaderboard.py` + `q=<team>` 可复采）

| 算子 | 难度 | Top-1 | 你当前 | raw 差距 | 加权差距 | 你的 5 个展示用例耗时 | TBest |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- | :--- |
| `StridedSliceGrad` | 3 | 91.36 | 38.04 | 53.32 | **159.96** | 7.27 / 6.86 / 5.95 / 6.76 / 6.15 | 3.72 / 3.54 / 3.38 / 3.50 / 3.49 |
| `PadV3Grad` | 3 | 86.55 | 40.50 | 46.05 | **138.15** | 6.28 / 6.01 / 6.10 / 6.12 / 5.90 | 3.59 / 3.54 / 3.53 / 3.61 / 3.60 |
| `ConfusionTransposeD` | 3 | 84.97 | 40.81 | 44.16 | **132.48** | 6.71 / 5.39 / 4.73 / 6.86 / 4.73 | 3.58 / 3.37 / 3.38 / 3.47 / 3.29 |
| `CtcLossV2` | 2 | 81.31 | 27.25 | 54.06 | 108.12 | 14.11 / 10.41 / 10.15 / 12.29 / 12.18 | 4.06 / 3.73 / 3.70 / 4.03 / 3.95 |
| `SyncBatchNormGatherStats` | 2 | 90.85 | 39.27 | 51.58 | 103.16 | 6.48 / 6.45 / 6.50 / 5.76 / 5.75 | 3.68 / 3.64 / 3.56 / 3.61 / 3.65 |
| `LayerNormV3` | 2 | 82.40 | 31.87 | 50.53 | 101.06 | 7.56 / 7.65 / 17.69 / 7.29 / 17.94 | 3.69 / 3.65 / 5.39 / 3.69 / 5.44 |
| `MultilabelMarginLoss` | 2 | 75.45 | 27.91 | 47.54 | 95.08 | 7.43 / 6.96 / 8.59 / 8.25 / 9.45 | 3.85 / 3.70 / 3.97 / 3.99 / 4.05 |
| `QuantUpdateScatter` | 2 | 93.47 | 46.02 | 47.45 | 94.90 | 5.09 / 5.45 / 5.76 / 5.11 / 7.01 | 3.48 / 3.72 / 3.68 / 3.58 / 3.80 |
| `ConcatD` | 3 | 85.49 | 53.99 | 31.50 | 94.50 | 4.67 / 4.71 / 5.08 / 4.69 / 4.64 | 3.45 / 3.49 / 3.69 / 3.59 / 3.48 |
| `PReluGradUpdate` | 1 | 90.67 | 40.99 | 49.68 | 49.68 | 5.63 / 5.66 / 5.76 / 5.69 / 5.81 | 3.53 / 3.54 / 3.56 / 3.57 / 3.58 |

- **加权总分**：当前 `905.65`，Top-1 队伍 `2063.01`，满分（100×23 权重）`2300`。当前只到 Top 的 **43.9%**，剩余加权空间 `1077`。
- **每题都有 ~2x 的 raw 差距**：不是某一道特别差，而是 **10 道全部落在 27~54 分**；Top 队 75~93。说明存在**跨算子共性瓶颈**（小 shape 固定开销），而非单题算法问题。
- **你的展示用例耗时普遍是 TBest 的 1.4~3.5x**：`LayerNormV3` 的两个 17.7μs 用例、`CtcLossV2` 的 10~14μs、`MultilabelMarginLoss` 的 7~9μs 是最大的可见差距。
- **数据来源**：`/api/problems/<id>/ranking?q=MacroBright`（公开排行榜，无需登录；账号昵称 `MacroBright`，队伍 `三傻大闹Ascend`（已由 12-03 V3-C 提交时间与 40.50 分确认））。45 个隐藏用例被平台掩码，只取分数，不绕过。

由此得到三条硬结论：

1. **总分 = Σ(raw_score × difficulty)**：Top 队伍 2063 / 满分 2300 = 89.7%，与 4×3+5×2+1×1=23 个权重单位吻合。**难度 3 的 1 分 = 总分 3 分**。
2. **5 个展示用例不计分**：API 里 Top 队伍的 `result[0..4].score` 全为 0，`status=Hidden` 的 45 个用例无耗时/无分数。分数来自隐藏用例 → **泛化覆盖 > 单点调优**。
3. **共性瓶颈是小 shape 固定开销**：10 道全部慢 1.4~3.5x，且差距集中在 3~18μs 区间；先把跨算子共性（blockDim 收敛、去 64 位除法/栈清零、tilingKey 拆分、启动开销）洗一遍，再对单题深挖。

**展示用例倍率（你 / TBest，5 例均值）**：

| 算子 | 倍率 | 算子 | 倍率 |
| :--- | :---: | :--- | :---: |
| `CtcLossV2` | **3.03x** | `StridedSliceGrad` | 1.87x |
| `LayerNormV3` | **2.54x** | `PadV3Grad` | 1.70x |
| `MultilabelMarginLoss` | **2.08x** | `SyncBatchNormGatherStats` | 1.71x |
| `ConfusionTransposeD` | 1.66x | `PReluGradUpdate` | 1.61x |
| `QuantUpdateScatter` | 1.55x | `ConcatD` | **1.34x**（最接近） |

> 倍率与 raw 分高度相关但不完全一致：`CtcLossV2` 3.03x 只有 27.25 分，`Multi` 2.08x 只有 27.91 分，说明这两题的低分不是单纯小 shape 开销，可能还有隐藏用例上的分支/边界退化。先把可见倍率压到 ≤1.4x，再排查隐藏边界。

## 2. 目标与验收口径

### 2.1 赛程目标（到 2026-12-28）

- 10/10 保持 `AC`，无 `WA` / `TLE` 回退。
- 难度 3 的 4 道（`ConcatD` / `PadV3Grad` / `StridedSliceGrad` / `ConfusionTransposeD`）为第一优先级，各完成 **4~5 轮**；难度 2 各 ≥2 轮；`PReluGradUpdate`（难度 1）最后补。
- 官网分数目标（raw / 0~100）：
  - 第一梯队（加权差距 ≥130）：`StridedSliceGrad` 38 → **≥ 80**；`PadV3Grad` 40.5 → **≥ 78**；`ConfusionTransposeD` 40.8 → **≥ 78**；
  - 第二梯队（加权差距 90~110）：`CtcLossV2` 27 → ≥ 65；`SyncBatchNormGatherStats` 39 → ≥ 72；`LayerNormV3` 32 → ≥ 70；`MultilabelMarginLoss` 28 → ≥ 65；`QuantUpdateScatter` 46 → ≥ 75；`ConcatD` 54 → ≥ 75；
  - `PReluGradUpdate`（难度 1）40.99 → ≥ 60（权重 1，最后做）。
  - 若 10 道都到上述下限，加权总分约 **1580**（Top-10 区间 1595）；再冲 Top-4 的 85+。
- 隐藏用例不退化：每次提交前过泛化代理矩阵（§7），因为官网固定 **50 例（5 展示 + 45 隐藏），且 5 个展示用例不计分**。

### 2.2 工作流自身的验收

| 指标 | 目标 |
| :--- | :--- |
| 单轮 turnaround | 从 digest 到“保留/回滚”结论 ≤ 45 min（不含人工闸门等待） |
| 人工步骤 | 仅“首次登录 + Gate 2 提交确认”；其余全自动 |
| 可追溯 | 每个结论都能追到 `run_id + 7 文件 SHA + suite JSON + digest` |
| 零伪造 | 所有数字来自 `opdev` 产物或官网页面；agent 自报数字一律不复用 |
| 零污染 | 7 文件之外零改动；`examples/`、`samples/`、`CMakeLists.txt` 不改 |

---

## 3. Swarm 编制：角色、权限、产物

### 3.1 组织图

```text
                         ┌──────────────────────────────┐
                         │ lead (我)                    │
                         │ Coordinator / Strategist     │
                         │ Gate 2 裁决 / 提交批准 / 路由 │
                         └──────────────┬───────────────┘
        ┌───────────────┬───────────────┼───────────────┬────────────────┐
        ▼               ▼               ▼               ▼                ▼
  scout(调研)     analyst×3(诊断)   redteam(证伪)   implementer(实施)  verifier(独立验收)
  只读            只读              只读            仅 7 文件          只读+跑测试
        └───────────────┴───────────────┴───────────────┴────────────────┘
                                        │
                              profiler(唯一上板窗口, 持锁)
                                        │
                              registrar(导出/提交/记账)
                                        │
                              curator(台账/经验蒸馏)
```

### 3.2 角色卡

| 角色 | 数量 | 可写范围 | 核心职责 | 交付物（磁盘/结构化） |
| :--- | :---: | :--- | :--- | :--- |
| **lead** | 1 | 全局（但只在 Gate 处动） | 选 lane、下 `TuneDirective`、Keep/Revert、提交批准、Score 路由 | `directive.json`、`verdict.json`、`plan.json` |
| **scout** | 1/lane | 无 | 读官方参考实现、`cannbot` 知识、黑名单；给 1~3 条“结构级”候选 | `recon.json`（证据 + 参考路径） |
| **analyst ×3** | 3/轮 | 无 | 分别从 **流水/带宽**、**Tiling/负载均衡**、**边界/回归风险** 三个视角出假设卡 | `hypotheses.jsonl`（每条含证据、预期 Δ、风险） |
| **redteam** | 1/轮 | 无 | 对照黑名单与前置条件，枪毙不可证伪/已证伪/高回归风险项 | `shortlist.json` |
| **implementer** | 1/活跃算子 | `<Op>/code/` 7 文件 | 按 directive 单变量实现；自愈 ≤3 次；跑 `test` | 7 文件 diff + `impl_report.json` |
| **verifier** | 1/轮 | 无 | **独立**重跑 `test`/`sanitize`/符号检查/7 文件 diff 审计 | `verify.json`（pass/fail + 证据路径） |
| **profiler** | 1（全局） | 无 | 持 910B3 测量锁；建 baseline、复测、出 digest | `suite JSON` + `digest` + `measure.json` |
| **registrar** | 1 | `submit_bundle/`、`scores.jsonl` | `export`、bundle manifest、浏览器提交、抓分数 | `bundle_manifest.json`、`score.json`、截图 |
| **curator** | 1/批 | `TUNING_LOG.md`、`SCOREBOARD.md`、`playbook.jsonl` | 台账追加、经验蒸馏、排名刷新 | 更新后的三份台账 |

> **写作权唯一性**：同一时刻只有一个 implementer 能写某算子的 7 文件；`registrar` 只读 7 文件。`lead` 不做日常编码，保留“救火/最后 10%”权限。

### 3.3 模型与上下文纪律

- 所有子体同一模型（flash）：**不靠模型分层，靠输入裁剪**。每个 agent 只拿 digest / 指定源码文件 / 指定 reference，禁止整仓通读。
- 分析 agent 的 prompt 上限：digest ≤2.4KB、源码 ≤2 个文件、经验卡 ≤5 条、黑名单 ≤10 条。
- 所有 agent 返回 **JSON schema**（见 §12），`lead` 只读结构化结果，不读过程日志。

---

## 4. 拓扑与并发模型

### 4.1 Lane（泳道）

- 10 道算子 = 10 条 lane；同时活跃 **2 条**（上限 3），由 `plan.json` 控制。
- 选 lane 规则（每波开波时重算）：
  1. **加权差距优先**：`scripts/swarm/leaderboard.py gap` 输出 `(top - 你的分数) × difficulty`；当前排序：`StridedSliceGrad`(160) > `PadV3Grad`(138) > `ConfusionTransposeD`(132) > `CtcLossV2`(108) > `SyncBatchNormGatherStats`(103) > `LayerNormV3`(101) > `MultilabelMarginLoss`(95) > `QuantUpdateScatter`(95) > `ConcatD`(94.5) > `PReluGradUpdate`(50)。
  2. **难度权重优先**：难度 3 的 4 道先跑；难度 1 的 `PReluGradUpdate` 最后。
  3. 无官网分数但本地 `dominant_pipe` 明确、`imbalance>1.2` 或 `MBU<10%` 的优先；
  4. 上一轮刚 `REVERTED` 的降权；
  5. 距上次提交 >3 天的优先（避免分数饿死）。

### 4.2 三类锁

| 锁 | 粒度 | 实现 | 作用 |
| :--- | :--- | :--- | :--- |
| 测量锁 | 全局（跨算子/跨工具） | 远端 `flock /mnt/workspace/.swarm/measure.lock`（由 `opdev` 的 `record/suite-record/profile` 入口包裹） | 保证 `msprof` 独占，数据不互染 |
| 算子写锁 | 每算子 | `.swarm/locks/<Op>.lock`（`flock`） | 防止 Antigravity 与 DSH 同时改同一 7 文件 |
| 共享文件锁 | 全局 | `SCOREBOARD.md` / `playbook.jsonl` 追加时 `flock` | 防止台账写坏 |

> 远端测量锁必须放在**远端**，因为 Antigravity 会话也走同一台 CANNLab；本地 `flock` 管不住它。需要给 `scripts/opdev` 增加 `MEASURE_LOCK` 支持（只改工具脚本，不动 7 文件）。

### 4.3 为什么 v1 不用 git worktree

- 并行 lane 写的是**不同算子的不同文件**，天然隔离；共享文件用锁串行。
- 并发 `git commit` 会抢 index；v1 规定：**agent 不 commit**，由 `lead` 在波次结束统一提交，提交信息带 `run_id`。
- 若后续需要“同算子 A/B 双候选并行”，再引入 worktree；当前不值得为它增加复杂度。

### 4.4 消息板（Antigravity 的 `share` + message board 的 DSH 等价物）

```text
.swarm/
├── plan.json                 # lane 名单、认领人、当前轮、状态、预算
├── board/events.jsonl        # append-only：claim / round_start / hypothesis / verdict / measure / submit / score / revert
├── locks/<Op>.lock
├── rounds/<Op>/<round_id>/
│   ├── recon.json
│   ├── hypotheses.jsonl
│   ├── directive.json        # 单变量处方（lead 签发）
│   ├── impl_report.json
│   ├── verify.json
│   ├── measure.json
│   └── verdict.json
├── scores.jsonl              # 官网分数台账（唯一外部奖励）
└── cache/<Op>_digest.md      # 最近一次 digest（供 agent 读，免重跑）
```

`board/events.jsonl` 每行一个事件，字段：`ts, op, round, actor, event, status, ref, note`。`scripts/swarm/board.py tail/status` 渲染人读视图。

---

## 5. 单轮协议（核心闭环）

> 记号：`R` = 调优轮次；`S` = 提交批次。每轮只允许 **1 个主变量**；允许 2 个正交变量仅在 directive 中显式声明“正交对”，且必须能分别归因。

| 步 | 责任 | 命令 / 动作 | 产物 | 通过条件 |
| :--- | :--- | :--- | :--- | :--- |
| **S0 预检** | profiler + lead | `scripts/swarm/preflight.py <Op>`；`ssh` 探活；远端 `npu-smi`；`opdev probe`；读 `TUNING_LOG` 黑名单；确认 baseline 存在 | `preflight.json` | 远端可用、CANN env 正常、7 文件干净、无他人认领 |
| **S1 基线** | profiler | `STATUS=BASELINE ./scripts/opdev suite-record <Op> baseline`（首次）；后续用已有 `ACCEPTED` 快照 | suite JSON + digest | `geomean` 可复现（同 sha 两次差 <3%） |
| **S2 侦察+诊断** | scout + analyst×3 | 读 digest、源码、PRC 静态清单、Top-5 经验；各出 2~4 张假设卡 | `recon.json`、`hypotheses.jsonl` | 每卡有：机制、触达文件、预期 Δ、置信度、验证方式、回滚点、`ref_exp_id` |
| **S3 红队+选型** | redteam + lead | 枪毙黑名单/前置不满足/不可证伪项；按 `预期Δ × 置信度 / (风险+成本)` 排序；lead 签发 `directive.json` | `shortlist.json`、`directive.json` | 仅 1 主变量；明确“不改什么”；明确回滚命令 |
| **S4 实施** | implementer | 只改 7 文件；`./scripts/opdev test <Op>` 自愈 ≤3；记录 diff | `impl_report.json` | 编译过、功能全绿、无 7 文件外改动 |
| **S5 独立验收** | verifier | 重跑 `test`、`sanitize`（含边界 idx）、7 文件 diff 审计、`.bl_uninit` 符号检查 | `verify.json` | 全绿 + memcheck 0 + 零可变全局 + 边界未缩水 |
| **S6 同口径复测** | profiler（持锁） | `REF_EXP=<id> STATUS=ACCEPTED HYPOTHESIS="..." ACC=pass SCOPE=pass ./scripts/opdev suite-record <Op> <label>`；用例集与 S1 完全一致 | `measure.json` + digest | 采集 valid、无 throttle、jitter 记录在案 |
| **S7 裁决** | lead | `./scripts/opdev compare <Op>`；看 `effective_geomean_speedup`、`worst_delta`、逐梯队；决定 KEEP/REVERT | `verdict.json` | KEEP：geomean ≥3% 且无 >5% 单点退化且最差尾部在抖动内；否则 REVERT |
| **S8 回写** | curator | KEEP → `exp-feedback ACCEPTED`；REVERT → `opdev revert` + `exp-feedback REVERTED`；追加 `TUNING_LOG` | 台账更新 | `SCOREBOARD` 认领人/摘要同步 |
| **S9 提交（仅在发布点）** | registrar + lead | `opdev export` → `bundle_manifest.json` → 浏览器提交 → 抓分数 | `score.json` + 截图 | 只提交“本地 ≥3% 提升 + 全门禁绿 + 泛化矩阵过”的候选 |
| **S10 反馈路由** | lead | 按 §6 状态机派下一轮或换 lane | `route.json` | 2 轮 <3% 或官网平台期 → 停损 |

### 5.1 每轮的时间盒

| 阶段 | 预算 | 超时动作 |
| :--- | :--- | :--- |
| S2 诊断 fan-out | 8 min | 取已有卡片，不无限扩写 |
| S4 实施 | 20 min | 失败即回滚，不带病测量 |
| S5 验收 | 15 min | 失败即停，不“先测了再说” |
| S6 测量 | 10~30 min（视用例数） | 锁等待 >20 min 则让出，换 lane |

---

## 6. 官网反馈路由（分数状态机）

### 6.1 判据来源

- 官网页面：`状态（AC/WA/TLE/RE）/ score / rank / 提交时间 / 失败日志`；公开排行榜 Top 分数与 5 个展示用例 TBest。
- 本地代理：`suite geomean`、`worst_delta`、`dominant_pipe`、`MBU`、`imbalance`、泛化矩阵。

### 6.2 路由表

| 官网结果 | 首要动作 | 下一轮 Swarm |
| :--- | :--- | :--- |
| **AC，score ≥ best + 3%** | 更新 champion、记录 sha/score；校准“本地 Δ → 官网 Δ” | 同 lane 继续下一假设；若连续 2 次提升 <3% → 停损转下一题 |
| **AC，score 持平/下降** | 对比 champion 的 7 文件 diff；检查是否只优化了本地采样 shape | 回滚到 champion；换“结构级”假设（tiling 路由/模板拆分/核数收敛）；禁止同一机制微调 |
| **WA / 精度失败** | 冻结 perf 工作；用失败 shape 在 910B3 复现；查 31 项边界（dtype 混用、0 维、负轴、非 32B 对齐、空张量） | correctness lane：verifier + challenger 先跑红再修；修完必须全量 + 对抗矩阵 |
| **TLE** | 与上一 AC 版本 diff；优先查 `TQueBind`/双槽、跨核同步、单核长尾、任务切分过细 | 回滚高风险改动；本地加长时压测；再提交前至少 3 次重复采集 |
| **运行报错（16xxx）** | 抓 plog / 错误码；核对 tiling 参数与 workspace | runtime-debug lane；禁止盲改 kernel |
| **高分 / 平台期** | 冻结 champion；写 `TUNING_LOG` 与 `SCOREBOARD`；蒸馏经验 | lane 转移；该题进入“守榜”状态，只接受 ≥5% 候选 |

### 6.3 提交纪律（`latest` 语义）

- 官网 `ranking_submission_mode=latest`：榜单/排名取**最新一次提交**，不是历史最好。因此**绝不提交没有把握的候选**。
- 每题维护 champion：只有“本地发布环通过 + 预估官网分 ≥ best + 3%”才允许提交；否则只留在本地分支。
- 同一题两次提交间隔 ≥1 天；连续 2 次无提升即当日封盘。
- 提交前确认 `bundle_manifest.json` 的 7 个 SHA 与 champion 不同，避免“同码重交”被采集抖动拉低。
- 若提交后出现 `WA` / `TLE`：先验证“失败提交是否覆盖历史最好分、重交 champion 能否恢复”，再决定恢复动作；这条必须在 Day-0 的提交 spike 中用一次真实提交确认。

### 6.4 分数台账

` .swarm/scores.jsonl` 每行：

```json
{"ts":"2026-12-05T14:22:00+08:00","op":"ConcatD","round":"R5","sha":"ab12cd34ef56","bundle_sha":"...","status":"AC","score":57.8,"rank":45,"local_geomean_us":13.9,"local_effective_speedup":1.12,"source":"browser|manual","evidence":"screenshots/20261205_concatd_r5.png","note":"hidden-case 提升，尾部 -1.2%"}
```

用途：
1. 渲染 `SCOREBOARD.md`；
2. 拟合每道题的 `score ≈ f(local_geomean, shape 覆盖)` 单调曲线，判断“再挤 5% 本地”是否值得一次提交；
3. 计算 `Δscore / 轮次成本`，给 lane 排 ROI。

> 跨题不可比：`ConcatD` 53.45（代表用例 4.23x）与 `PadV3Grad` 40.50（25 用例 Geomean 29.45x）说明官网分数量纲不是本地加速比。**只做同题内的相对判断 + 同题历史拟合**。

---

## 7. 度量口径：快环 vs 发布环

| 环 | 用例集 | 目的 | 成本 | 触发 |
| :--- | :--- | :--- | :--- | :--- |
| **快环** | `opdev suite-record` 默认采样（`sample.py` 可识别时取 5 例；当前多数算子识别为 0，只跑 case 0） | 单轮方向判断 | 编译 + ~3~5 min 采集 | 每轮 S6 |
| **发布环** | `/tmp/opdev_bench_<Op>/bench` 代理矩阵，12~20 个 shape（小/中/大 + 边界） | 防隐藏用例过拟合、提交前门禁 | 15~30 min | 每次提交前 |
| **诊断环** | `opdev profile <Op> <idx>` 单例深挖 | 定位具体 stall / 指令热点 | 3~6 min/例 | 假设需要证据时 |
| **官网回放环** | 登录后拉自己的提交结果：5 个展示用例逐例耗时 vs `TBest` | 判断“小 shape 是否落后”；隐藏 45 例只看总分 | 1 次 API/页面 | 每次提交后 |

**代理矩阵设计原则**（按算子族）：
- 搬运/视图类：`1D/2D/3D` × {32B 对齐, 非对齐} × {小 48KB, 中 1MB, 大 8/16MB} × {FP32/FP16/INT64}。
- 规约类：`inner` 连续/非连续、`N` 跨核边界（39/40/41 核）、`reduce` 长度 1/32/4K/64K。
- 索引/散射类：重复索引、乱序、越界边界（合法内最大）、INT32/INT64 混用。
- 损失类：空张量、单元素、`C=1`、极大 `C`、`T=1/T=1000`。

> `suite-record` 支持 `BENCH_BIN` 驱动外部 harness；harness 一律放 `/tmp`，**禁止入库**（`AGENTS.md` 冻结 `examples/samples/tests`）。

**抖动纪律**：任何 <3% 的“提升”必须重复 3 次同 sha 采集；以中位数判定；`worst_delta` 超过抖动阈值即视为退化，不看 geomean 好看。

---

## 8. 提交与分数回传（闭环的最后一公里）

### 8.1 现状

`opdev export` 只把 7 文件拷到 `submit_bundle/` 并打印 SHA，**不生成 manifest、不提交**。当前流程是“人打开 cannjudge.cn 上传、人把分数贴回”。这是闭环里唯一未自动化的环节。

已核对的提交上下文（公共 API 可读）：

```text
contest:  6a9e2d04bf41025d60f21804  (第十一届华为ICT大赛｜昇腾AI算子开发赛道 决赛)
problems: 2322 ConcatD / 2323 ConfusionTransposeD / 2325 CTCLossV2 / 2326 LayerNormV3 /
          2327 MultilabelMarginLoss / 2328 PadV3Grad / 2329 PReluGradUpdate /
          2330 QuantUpdateScatter / 2331 StridedSliceGrad / 2332 SyncBatchNormGatherStats
判题:     50 testcases (5 展示不计分 + 45 隐藏计分), iterations=5, use_baseline=false
榜单:     ranking_submission_mode=latest
Top-1:    ConcatD 85.49 / PadV3Grad 86.55 / StridedSliceGrad 91.36 / ConfusionTransposeD 84.97
列表接口: /api/problems/contest/<contestId>
提交统计: /api/submissions/contest/<contestId>/stats
个人配额: /api/contests/<contestId>/my-submission-quota
```

### 8.2 三档方案

| 档 | 机制 | 优点 | 风险 | 建议 |
| :--- | :--- | :--- | :--- | :--- |
| **A. 人工回传** | 人贴模板，`score.py` 解析入库 | 0 风险、当天可用 | 依赖人 | **兜底，始终保留** |
| **B. 同源 API 提交** | 浏览器会话内 `POST /api/submissions/submit`，payload 由本地 7 文件构建 | 真闭环、无需 Monaco/上传控件 | 站点契约变更 | **推荐，Day-1 spike** |
| **C. 编辑器 UI** | Monaco 逐文件写入 + 点“提交代码” | 不需要逆接口 | 7 文件、易脏、慢 | 仅 B 失效时 |

### 8.3 API 提交流程（B，已确认接口）

提交页不是文件上传，而是**在线 IDE（Monaco）**：`下载空工程` + 工程目录 + `提交代码`。模板 `GET /api/problems/<problemId>/template` 返回 **38 个文件，其中 7 个 editable**（正是 CANNJudge 的 7 文件）。提交按钮实际调用：

```text
POST /api/submissions/submit      (same-origin, Cookie 会话)
{
  "problemId": "<problemObjectId>",
  "files": [ {"path": "op_host/concat_d_def.cpp", "content": "..."}, ... 7 个 editable 文件 ],
  "tiling_h": "<op_kernel/*_tiling*.h 的 legacy 字段>",
  "tiling_key_h": "<op_kernel/*_tiling_key.h>",
  "host_cpp": "<op_host/*.cpp 首个匹配>",
  "kernel_cpp": "<op_kernel/*.cpp 首个匹配>",
  "userId": "<state.user._id>"
}
```

落地方式（推荐，避免 Cookie 出浏览器 / 避免超大 tool 参数）：

```text
1. 本地脚本把 7 文件 + template paths 构建成 payload.json，用带 CORS 的 127.0.0.1 临时 server 暴露
2. ego_js: fetch('http://127.0.0.1:<port>/payload.json') → fetch('/api/submissions/submit', POST)
3. 返回 submissionId → ego_navigate 到 /submission/<id> 读 status/score/逐用例
4. score.py record --source browser-api；关闭临时 server
```

前置：登录态有效（`ego_js` 能读 `localStorage.cannjudge_user`）；`POST` 前确认 payload 的 7 个 path 与模板一致；提交前 `bundle_manifest.py verify` 通过。

### 8.4 人工回传模板（A）

```text
[提交回执]
op=ConcatD round=R5 sha=ab12cd34ef56
status=AC score=57.8 rank=45
judge_time=2026-12-05 14:22
note=hidden-case 提升；尾部 -1.2%
```

`scripts/swarm/score.py` 解析 `key=value`，写 `scores.jsonl`，追加 `SCOREBOARD.md` 与 `TUNING_LOG.md`，并输出下一动作建议。

---

## 9. 官方资产接入矩阵（cannbot-skills / cannbot）

### 9.1 结论

| 资产 | 路径（克隆后） | 用途 | 决策 | 理由 |
| :--- | :--- | :--- | :---: | :--- |
| **PRC 静态性能检视** | `cannbot/plugins-official/ops-perf-optimize/skills/ascendc-performance-review/` | 每轮 S2 的只读体检；产出 `PRC-*` findings 作为待实测假设 | **接入（vendor）** | 纯只读、按检查点索引、含误报边界；与 7 文件边界零冲突 |
| **性能最佳实践库** | `cannbot-skills/ops/ascendc-performance-best-practices/` | 按算子族/代际查参考实现与优化模式（arch22 部分） | **接入（vendor，只读引用）** | 910B3 属 arch22；避免 agent 凭空造模式 |
| **上板采集方法** | `cannbot-skills/ops/ops-profiling/` | `msprof` 口径、瓶颈判读、`compute_efficiency` 思路 | **参考接入** | 本仓 `opdev` 已封装采集；只借“口径与判读”，不换执行面 |
| **五阶段编排契约** | `cannbot/plugins-official/ops-perf-optimize/skills/ops-perf-optimize-workflow/` | 借“基线冻结 → 分析 ↔ 实施 → 后处理”的阶段划分与门禁语义 | **只借语义，不装编排器** | 它依赖 `spec/design/ACLNN/TTK/cases.csv`，与本仓工程结构不兼容；整装会改写 `AGENTS.md` |
| **验收判据** | `.../skills/ops-perf-acceptance-criteria/` | 借 jitter / net-benefit / 逐 case 防退化口径 | **选择性引用** | `opdev` 已实现 `effective_geomean`、`worst_delta`；冲突处以本仓为准 |
| **`ops-perf-optimize` 插件** | `plugins-official/ops-perf-optimize/` | 端到端调优 | **不安装** | 会写 `.cannbot/`、改 `AGENTS.md`、要求 ACLNN 工程；且其 `init.sh` DSH 支持不完整 |
| **CANNBot DSH 桌面插件** | `cannbot/dsh/` (`@cannbot-plugin/cannbot-dsh`) | 远程开发工作台 + workflow | **不安装** | 与本仓 `opdev` 双轨冲突；会引入另一套工作流运行时与远端管理 |
| **直调/注册/模型插件** | `ops-direct-invoke*`、`ops-registry-invoke`、`model-infer-*` | — | **不接入** | 当前赛题是 CANNJudge 7 文件自定义算子，非 ACLNN 工程/模型推理 |

### 9.2 接入方式（可复现）

1. 浅克隆并锁定 commit：
   ```bash
   git clone --depth 1 https://gitcode.com/cann/cannbot-skills.git /tmp/cannbot-skills
   git clone --depth 1 https://gitcode.com/cann/cannbot.git /tmp/cannbot
   ```
2. 只拷贝需要的目录到 `.agents/skills/vendor/<name>/`，并写 `VENDOR.json`：
   ```json
   {"source":"https://gitcode.com/cann/cannbot","commit":"<sha>","path":"plugins-official/ops-perf-optimize/skills/ascendc-performance-review","license":"CANN OSL v2.0","vendored_at":"2026-12-04"}
   ```
3. 不修改 vendor 内容；本仓的“适配层”写在 `.agents/skills/act-swarm-tune/`，引用 vendor 的相对路径。
4. 升级只走“人工确认 + 更新 commit + 回归一次”的流程，禁止自动跟随 upstream。

> 为什么不 `npx skills add`：它会按“目标工具”自动铺开到 `.agents/skills/`，版本与来源不可控，且可能带入不需要的 25 个 skill。vendor 拷贝更符合“可审计 + 不污染”。

---

## 10. 防退化红线（继承并强化 `AGENTS.md`）

1. **7 文件边界**：任何 agent 的写操作前后都跑 `scripts/swarm/guard.py`（校验 diff 路径集合 ⊆ 7 文件；冻结目录哈希不变）。
2. **单变量**：`directive.json` 只允许一个 `primary_variable`；实现 diff 若触及 >2 个机制，verifier 直接拒收。
3. **先读黑名单**：S2 强制注入该算子 `TUNING_LOG` 的“已证伪路线”与 `playbook.jsonl` 的 `ANTI-*`；命中即降权/枪毙。
4. **零可变全局**：提交前用 `readelf/nm` 检查 `.o` 的 `.bl_uninit`；任何可变全局符号 → 阻断提交。
5. **memcheck 0**：`sanitize` 至少覆盖 3 个代表性 idx（小/大/边界），任一报错即失败。
6. **禁 `TQueBind` 双槽**：已证伪（本地 PASS、官网 TLE），黑名单常驻。
7. **不碰 `examples/samples/tests/CMakeLists.txt/build.sh`**；压测 harness 只放 `/tmp`。
8. **不伪造**：agent 不得在报告中写未产生的数字；verifier 只认 `perf_records/` 里的 JSON。
9. **不并发写共享文件**：`SCOREBOARD.md`、`playbook.jsonl` 必须持锁追加。
10. **提交节制**：每题每天最多 1 次提交；连续 2 次无提升即停止该题当日提交。
11. **latest 防呆**：任何 agent 不得在未通过发布环时调用提交；提交动作只有 `registrar` 在 `lead` 批准后执行；每次提交前打印 champion/候选 SHA 对照。

---

## 11. 实施排期（2026-12-04 → 12-28）

### Phase 0：Day-0（12-04 / 12-05）— 打通与校准

| # | 任务 | 产物 | 备注 |
| :--- | :--- | :--- | :--- |
| 0.1 | 修 CANNLab：核对 `.opdev.conf` 的 devEnv 与 `PROGRESS.md` 是否同一实例；恢复端口转发；`ssh + npu-smi` 验证 | `preflight.json` | 当前隧道挂；可能需要人在 AtomGit 控制台重启环境 |
| 0.2 | 提交页 spike：`ego` 登录一次，走一遍 7 文件上传，抓 DOM/接口；确认配额接口 | `docs/SUBMIT_AUTOMATION.md` | 决定 B 档能否落地 |
| 0.3 | 建 `.swarm/` 骨架 + 5 个脚本（board / lock / preflight / score / guard） | 可运行 CLI | 见 §12 |
| 0.4 | 修 `suite-record` 采样器：多数算子当前识别为 0、只跑 case 0；按 `case.json`/`sample.py` 结构统一取 ≥5 个代表 idx | 采样器补丁 + 口径说明 | 只改 `scripts/`，不动 7 文件与 `examples/` |
| 0.5 | 10 道算子统一 baseline：`suite-record` + `digest`（无记录的 8 道） | 10 份 baseline digest | 远端约 2~3h |
| 0.6 | 登录后拉取 8 道的历史提交与官网分数；**确无记录才补交**（`latest` 规则下重交有降分风险） | `scores.jsonl` ≥2 行 | 用 `ego_http` 调 `/api/submissions/...` 或页面历史 |
| 0.7 | 采集公开排行榜基线（`leaderboard.py fetch`），按加权差距排 lane | `leaderboard.json` + `plan.json` | 见 §4.1；当前 `PadV3Grad` 第 1 |
| 0.8 | 把官网逐用例数据接入 S1：展示用例 TBest + 自己提交的 5 个可见耗时对照 | `WebsiteGap` 段落 | 隐藏用例只看分数，不绕过掩码 |

### Phase 1：Week 1（12-06 → 12-12）— 闭环跑通

- 2 条 lane 并行：先 `StridedSliceGrad`（加权差距 +160，Top-1 91.36 易对标）与 `PadV3Grad`（+138），每日 2 轮。
- 目标：`StridedSliceGrad` raw 38 → ≥60；`PadV3Grad` 40.5 → ≥60；各完成 3 轮。
- **跨算子共性 sweep**：把 `blockDim 收敛 / 去 64 位除法 / 去栈清零 / tilingKey 拆分 / 启动开销` 做成模板，逐题套用并测量（一题一个 PR，防串味）。
- 建立快环/发布环两套用例；完成 1 次 WA/TLE 演练（用历史失败 shape 复现）。
- 固化 `directive` / `verdict` / `score` 三个 JSON schema。

### Phase 2：Week 2（12-13 → 12-19）— 扩面与蒸馏

- lane 扩到 4 道；每道 ≥2 轮；沉淀 3~5 张跨算子经验卡。
- 引入代理矩阵作为提交门禁；完成 2 次“官网低分 → 归因 → 再提升”的完整回路。
- 评估是否需要 worktree 做同题 A/B。

### Phase 3：Week 3（12-20 → 12-26）— 冲榜与守榜

- Top-4 各 1~2 轮精调；其余守榜。
- 每次提交前跑发布环；分数平台期即冻结。
- 12-25 代码冻结；12-26 最终全量回归 + 提交。

### Phase 4：收尾（12-27 / 12-28）

- 全量 `test + sanitize + 符号检查` 复跑；`SCOREBOARD` / `PROGRESS` 收口；经验库结案蒸馏。

---

## 12. 要落地的文件与接口

### 12.1 新增文件（Phase 0）

```text
.agents/skills/act-swarm-tune/SKILL.md        # 本工作流入口（角色 prompt + 纪律）
.agents/skills/vendor/...                      # 3 个官方 skill + VENDOR.json
scripts/swarm/board.py                         # 事件板 post/tail/status
scripts/swarm/lock.sh                          # flock 包装（本地/远端）
scripts/swarm/preflight.py                     # ssh/远端/env/认领/黑名单/基线检查
scripts/swarm/round.py                         # 创建 round 目录、快照 7 文件 SHA、写 directive/verdict
scripts/swarm/guard.py                         # 7 文件边界 + 冻结目录哈希 + 单变量 diff 审计
scripts/swarm/symbol_check.py                  # .bl_uninit / 可变全局符号检查（远端 .o）
scripts/swarm/score.py                         # 分数入库 + 台账追加 + 路由建议
scripts/swarm/leaderboard.py                   # 公开排行榜（Top 分数 + 展示用例 TBest + 加权差距）
scripts/swarm/bench_matrix.py                  # 代理矩阵生成/驱动（输出 /tmp harness）
scripts/swarm/workflows/round.js               # DSH workflow 模板（§12.3）
docs/SUBMIT_AUTOMATION.md                      # 提交自动化 SOP 与回退
```

### 12.2 `.swarm/plan.json` 结构

```json
{
  "updated_at": "2026-12-05T10:00:00+08:00",
  "active_lanes": ["ConcatD", "PadV3Grad"],
  "lanes": {
    "ConcatD": {"owner": "lead", "status": "tuning", "round": 5, "best_score": 53.45,
                 "best_sha": "…", "last_submit": "2026-12-05", "stop_reason": null},
    "LayerNormV3": {"owner": "lead", "status": "queued", "round": 0, "best_score": null}
  }
}
```

### 12.3 DSH workflow 模板（诊断 fan-out + 串行实施/验收/测量）

```js
// scripts/swarm/workflows/round.js —— 由 lead 用 workflow 工具执行
// args = { op, round, digest, blacklist, caseIdxs, label, directive? }
phase("recon");
const recon = await agent(
  `你是 scout。只读 ${args.op} 的 digest/源码/官方参考，输出结构级候选。禁止改文件。`,
  { schema: { type:"object", properties:{ notes:{type:"string"}, candidates:{type:"array", items:{type:"string"}} }, required:["notes","candidates"] }, label:"scout" }
);

phase("diagnose");
const lenses = ["pipe", "tiling", "risk"];
const cards = await parallel(lenses.map(l => () => agent(
  `你是 analyst(${l})。基于给定 digest 与源码，出 2~4 张假设卡；每张必须含机制/文件/预期Δ/置信度/验证方式/回滚点/ref_exp_id。禁止改文件。`,
  { schema: HYPOTHESIS_SCHEMA, label:`analyst-${l}`, phase:"diagnose" }
)));

// lead 在两次 workflow 调用之间签发 directive（保留人的判断权）

phase("implement");
const impl = await agent(`按 directive 只改 7 文件并跑 opdev test，自愈≤3。`, { schema: IMPL_SCHEMA, label:"impl" });

phase("verify");
const verify = await agent(`独立复核：重跑 test/sanitize/符号检查/diff 边界。禁止改文件。`, { schema: VERIFY_SCHEMA, label:"verify" });

if (verify.pass) {
  phase("measure");
  const meas = await agent(`持锁跑 suite-record（同用例集），返回 digest 与 JSON 路径。`, { schema: MEASURE_SCHEMA, label:"profiler" });
  return { op: args.op, cards, impl, verify, meas };
}
return { op: args.op, cards, impl, verify, aborted: true };
```

> 说明：`select` 不放进 workflow，而由 `lead` 在两次调用之间做——这是 Gate 2 之前唯一必须保留的人类/主控判断。若夜间无人值守，则用 `strategist` agent 按 rubric 代签，次日 `lead` 审计。

### 12.4 结构化 schema（节选）

```json
// directive.json
{"op":"ConcatD","round":5,"primary_variable":"host_tiling_32B_aligned_fastpath",
 "mechanism":"...","touch_files":["op_host/concat_d_tiling.cpp"],
 "expected_delta_pct":-8,"confidence":0.6,"ref_exp_id":"EXP-002",
 "verification_plan":"5-case suite + 12-shape matrix","rollback":"opdev revert ConcatD R5 'regression'",
 "forbidden":["TQueBind","examples/"]}
```

---

## 13. 风险与对策

| 风险 | 概率 | 影响 | 对策 |
| :--- | :---: | :--- | :--- |
| CANNLab 隧道/环境失效 | 高 | 全停 | S0 预检 + 自动重连 + 人工唤醒 SOP；310B 只做编译冒烟，不做性能结论 |
| 官网提交自动化被页面改版打断 | 中 | 闭环断 | A 档人工回传常备；B 档失败自动降级并留截图 |
| 隐藏用例与本地采样分布不一致 | 高 | 提交掉分 | 发布环代理矩阵 + 禁止 shape 特判 + 提交前最差尾部检查 |
| agent 编造指标/跳过门禁 | 中 | 结论污染 | verifier 独立重跑；只信 `perf_records/*.json`；guard 审计 diff |
| 多 lane 并发写坏台账 | 中 | 记录丢失 | 共享文件锁 + append-only + 波次结束统一提交 |
| 单模型策略能力不足 | 中 | 轮次浪费 | 结构化 rubric + 红队 + lead 终审；每轮预算硬上限 |
| 配额/时间不够 | 中 | 漏题 | lane ROI 排序 + 停损（2 轮 <3% / 官网平台期 2 次） |
| `latest` 提交被抖动拉低 | 中 | 榜单降分 | 只在发布环通过后提交；同码不重交；保留 champion 可回滚 |
| 赛题/提交入口判定错误 | 低 | 全错 | Day-0 用一次真实提交确认入口与 `submit_enabled` 语义 |
| 与 Antigravity 会话抢同一算子 | 中 | 冲突 | `.swarm/locks/<Op>.lock` + `SCOREBOARD` 认领 + 远端测量锁 |

---

## 14. 需要你拍板的四件事

1. **赛题归属**：我按公共 API 匹配到「第十一届华为ICT大赛｜昇腾AI算子开发赛道（决赛）」的 10 题与仓库逐一对应（截止 `2026-12-28`）。你实际提交的是这个 contest，还是另一个私有题集？这决定分数/配额/历史记录怎么拉。
2. **提交方式**：先 A（人贴）+ 同步做 B（浏览器自动化）spike，是否可以？B 需要你在 `ego` 浏览器里登录一次 cannjudge.cn。
3. **首波 lane**：我建议先拉 8 道历史分数（不盲目重交），再按“难度权重 × 离天花板距离”开 `StridedSliceGrad` / `ConfusionTransposeD`（难度 3、无分数）与 `ConcatD` / `PadV3Grad` 的补强；是否同意？
4. **CANNLab 恢复**：当前隧道挂且 `.opdev.conf` 与 `PROGRESS.md` 的 devEnv 不一致。你在 AtomGit 控制台重启环境，还是授权我尝试用现有 bootstrap 脚本自动重连？

---

## 15. Day-0 可执行清单（拍板后我直接跑）

```bash
# 0) 远端探活（当前预期失败，先修）
ssh cannlab_act.de91d23d49cf49e59259ef12568af304.atomgit.0 'echo OK; npu-smi info -l | head'

# 1) 建骨架
mkdir -p .swarm/{board,locks,rounds,cache} .agents/skills/act-swarm-tune

# 2) 统一基线（示例：先跑 2 道，确认口径与耗时）
STATUS=BASELINE ./scripts/opdev suite-record ConcatD baseline
STATUS=BASELINE ./scripts/opdev suite-record LayerNormV3 baseline
./scripts/opdev digest ConcatD
./scripts/opdev digest LayerNormV3

# 3) 导出 champion（不盲目提交；先登录拉历史分）
./scripts/opdev export ConcatD
./scripts/opdev export StridedSliceGrad
# → 登录后拉 /api/submissions/user/... 历史；确无记录才提交 → scripts/swarm/score.py

# 4) 建板
python3 scripts/swarm/board.py post --op ConcatD --event claim --actor lead
python3 scripts/swarm/board.py status
```

---

## 附录 A：Gate 检查单（每次提交前逐条打勾）

- [ ] 7 文件 diff 审计通过，冻结目录哈希未变
- [ ] `opdev test` 全量 PASS（用例数与上版一致，未缩水）
- [ ] `mssanitizer` ≥3 个代表性 idx，0 报错
- [ ] `.bl_uninit` / 可变全局符号 0
- [ ] 5-case 快环 + 12-shape 发布环均无 >5% 单点退化
- [ ] 最差尾部在抖动阈值内（3 次重复中位数）
- [ ] `TUNING_LOG.md` 已记录本轮假设/证据/决策
- [ ] `bundle_manifest.json` 7 个 SHA 与台账一致
- [ ] 配额 >0，且今日该题未提交过
- [ ] 提交后截图 + `scores.jsonl` 入库

## 附录 B：官方仓库选择依据（速查）

- `cannbot-skills`：技能粒度细、可单装；`ops/ascendc-performance-best-practices`、`ops/ops-profiling`、`ops/ascendc-perf-optimize` 是知识源。
- `cannbot`：应用/编排层；`plugins-official/ops-perf-optimize` 的五阶段与 9 个 stage skill 是最接近本任务的编排参考，但其 harness 假设与本仓不同，只可拆件。
- `cannbot` 的 `dsh/` 是完整桌面工作台（含远程开发、workflow 运行时），与本仓 `opdev` 双轨冲突，不装。
---

## 16. Day-0 落地状态（2026-12-04）

| 项 | 状态 | 产物 / 说明 |
| :--- | :---: | :--- |
| 10 lane 计划 | ✅ | `.swarm/plan.json`（difficulty / family / owner / round / best_score） |
| 事件板与认领 | ✅ | `scripts/swarm/board.py`（init/post/claim/release/tail/status） |
| 分数台账 | ✅ | `scripts/swarm/score.py`（回执解析、scores.jsonl、SCOREBOARD 定点更新、路由建议）；已回填 `ConcatD 53.45`、`PadV3Grad 40.50` |
| 7 文件边界守卫 | ✅ | `scripts/swarm/guard.py`（冻结哈希、diff 审计、快照）；`ConcatD`/`PadV3Grad` 已建基线，`PadV3Grad` 历史脏文件已登记为 legacy |
| 提交包清单 | ✅ | `scripts/swarm/bundle_manifest.py`（7 文件 SHA + 与当前源码一致性 + fingerprint） |
| 预检 | ✅ | `scripts/swarm/preflight.py`（ssh/隧道/远端/CANN/msprof 占用；当前精确报出 `127.0.0.1:40405` 未监听） |
| 符号检查 | ✅ 离线 / ⏳ 远端 | `scripts/swarm/symbol_check.py`（解析 `objdump -t` 的 `.bl_uninit` OBJECT；离线正反用例已过，真实 `.o` 待主机） |
| 轮次管理 | ✅ | `scripts/swarm/round.py`（new/directive/verdict/list） |
| 测量互斥 | ✅ | `scripts/swarm/lock.sh`（run/try/hold/status；`measure` 锁已实测） |
| Swarm 模板 | ✅ | `scripts/swarm/workflows/diagnose.js`（scout+3 analyst+redteam）、`execute.js`（implement→verify→measure） |
| 官方静态检视 | ✅ | `.agents/skills/vendor/ascendc-performance-review`（commit `edf0f79` + VENDOR.json + LICENSE） |
| 运行手册 | ✅ | `.agents/skills/act-swarm-tune/SKILL.md`；提交 SOP 见 [SUBMIT_AUTOMATION.md](SUBMIT_AUTOMATION.md) |
| CANNLab 恢复 | ⏳ | 等待在 AtomGit 控制台启动主机并建立 SSH 转发 |
| 10 道官网分 | ✅ | 公开排行榜 API `q=MacroBright` 回填：raw 27.25~53.99，加权总分 905.65（scores.jsonl + SCOREBOARD 已更新；账号昵称 MacroBright / 队伍 三傻大闹Ascend（已确认）） |
| 10 道 baseline suite | ⏳ | 真机就绪后按 lane 优先级跑 |
| 排行榜采集 | ✅ | `scripts/swarm/leaderboard.py` 已采 5 题（Top 分数 + 5 个展示用例 TBest + 加权差距） |
| 浏览器提交 spike | ⏳ | 已确认：提交页 `/public/ictcompetition/<problem>/submit` 需登录；登录页支持邮箱/GitCode/华为账号；待人工登录后抓上传控件（9 项中已确认 URL/登录墙/结果字段） |
