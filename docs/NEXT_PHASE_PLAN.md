# 下一阶段优化方案（对齐官方调优建议）

> 输入：官方「理解原算子 → Ascend C 实现 → 泛化测试 → 持续性能优化」四步法 + 逐算子攻关系路
> 工具底座：[PERF_TOOLING_WORKFLOW.md](PERF_TOOLING_WORKFLOW.md)（三层证据环）
> 数据来源：`.swarm/leaderboard.json`（2026-12-04 公开榜快照）

## 0. 官方四步法 → 我们的落点

| 官方步骤 | 我们是否已完成 | 本阶段怎么用 |
|---|---|---|
| 1. 理解原算子（对照 TBE 实现，梳理输入输出与计算逻辑） | ✅ 后端已通关，但**多数题只读了算子规格，没读 TBE 的算法结构** | 对未调优的 6 题，把"读 TBE"当**性能手段**：找可省的中间结果与可融合的步骤 |
| 2. 完成 Ascend C 实现（数据处理/计算/存储方案） | ✅ 10/10 已 AC | 不复用，只在需要结构性重写时参考 |
| 3. 开展泛化测试（dtype / 格式 / 合法输入） | ✅ 多数有对抗矩阵（0/120、14/14、21/21、13/13） | 每轮 KEEP 后回归；提交前必跑 |
| 4. 持续性能优化（搬运、计算并行度、资源利用） | ⚠️ 只有 4 题做过 | **本阶段主战场** |

结论：官方四步里，**第 4 步我们只覆盖了 40% 的题**，这是当前最大的结构性缺口。

## 1. 现状盘点（10 题）

- `ours` = 我们 5 个展示用例耗时的中位数；`TBest` = 榜首同用例中位数
- `x` = ours / TBest（>1 即比榜首慢）；`上限` = 若追平 TBest 的理论分（线性外推，仅作排序用）

| 算子 | 难度 | 官网分 | 榜首分 | 排名 | TBest | ours | x | 上限 | 差距 | 调优状态 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|:---|
| `CtcLossV2` | 2 | 27.25 | 81.31 | 439 | 3.95 | 12.18 | **3.08** | 84.0 | +56.7 | ⚠️ 8 轮无果，已停 |
| `StridedSliceGrad` | 3 | 38.04 | 91.36 | 326 | 3.50 | 6.76 | 1.93 | 73.4 | +35.3 | ❌ **从未调优** |
| `LayerNormV3` | 2 | 31.87 | 82.40 | 352 | 3.69 | 7.65 | 2.07 | 66.1 | +34.2 | ❌ **从未调优** |
| `SyncBatchNormGatherStats` | 2 | 39.27 | 90.85 | 278 | 3.64 | 6.45 | 1.77 | 69.6 | +30.4 | ❌ **从未调优** |
| `MultilabelMarginLoss` | 2 | 27.91 | 75.45 | 358 | 3.97 | 8.25 | 2.08 | 58.0 | +30.1 | ❌ **从未调优** |
| `PadV3Grad` | 3 | 40.50 | 86.55 | 120 | 3.59 | 6.10 | 1.70 | 68.8 | +28.3 | ✅ 已到 R11/V3-C |
| `PReluGradUpdate` | 1 | 43.31 | 90.67 | 386 | 3.56 | 5.69 | 1.60 | 65.5 | +24.5 | ✅ 已到 R3（同版本复采 41.5，噪声 ±1.5） |
| `ConfusionTransposeD` | 3 | 40.81 | 84.97 | 354 | 3.38 | 5.39 | 1.60 | 65.1 | +24.3 | ❌ **从未调优** |
| `QuantUpdateScatter` | 2 | 46.02 | 93.47 | 240 | 3.68 | 5.45 | 1.48 | 68.1 | +22.0 | ❌ **从未调优** |
| `ConcatD` | 3 | 53.99 | 85.49 | 394 | 3.49 | 4.69 | 1.34 | 72.6 | +18.6 | ✅ 已到 R4 |

**两个关键观察**：

1. **6 道题从未做过一轮性能优化**（`TUNING_LOG` 只有基线行）：
   `StridedSliceGrad`、`LayerNormV3`、`SyncBatchNormGatherStats`、`MultilabelMarginLoss`、`ConfusionTransposeD`、`QuantUpdateScatter`。
   它们的功能分是"首轮通关"的水平，性能上**完全没动过**——这是最高的边际 ROI。
2. **所有题都落在 3.4~8us 区间**，而实测"入口直接 return"的空跑地板是 **4.30us**。说明大家的分数差主要不是"启动开销"，而是**kernel 体**——7us 与 3.7us 的差别是实打实的算法/搬运结构差别。

## 2. 排序：先做哪几题

打分公式：`ROI = 上限差距 × 可达成率 ÷ 单轮成本`，其中可达成率按"从未调优 = 0.5，已深调 = 0.15"估。

| 优先级 | 算子 | 理由 | 首轮目标 |
|---|---|---|---|
| **P1** | `StridedSliceGrad` | 差距第 2、从未调优、难度 3（权重高）、映射类问题工具判型最准 | −20% 耗时 |
| **P1** | `LayerNormV3` | 差距第 3、从未调优、规约类结构清楚、易做单变量 | −20% |
| **P2** | `SyncBatchNormGatherStats` | 差距第 4、从未调优、与 LayerNorm 共用规约经验 | −15% |
| **P2** | `MultilabelMarginLoss` | 差距第 5、从未调优、典型标量主导 | −15% |
| **P3** | `ConfusionTransposeD` | 已有 `TransDataTo5HD` 经验可复用（PadV3Grad） | −12% |
| **P3** | `QuantUpdateScatter` | 分数已 46，提升空间小但成本低 | −8% |
| **P4** | `CtcLossV2` | **暂停**，见 §5 解冻条件 | — |
| 观察 | `PReluGradUpdate` / `PadV3Grad` / `ConcatD` | 已深调，边际收益 <3%，只在有结构性新想法时动 | — |

## 3. 分阶段执行

### P0 基建（✅ 2026-12-07 完成）

- [x] ~~为 6 题各写一个单 case bench~~ → **不需要**：仓内 `examples/build/sample <data> <dev> <idx>` 已支持单 case 驱动，直接作为 harness
- [x] `opdev metrics` 落地并实测（`msprof --aic-metrics` 批量 + 聚合 + 判型）
- [x] `opdev sim` 落地（`msprof op simulator` + 只拉 1 个核 + 指令级聚合）
- [x] `scripts/swarm/perf_aggregate.py` 落地（数字 → `dominant_pipe` / `verdict`）
- [x] 解决无 TF 环境的采样问题：`scripts/swarm/pystub/` 提供微型 tensorflow 兼容层，触发各题 `reference.py` 的 numpy 回落分支（`PYSTUB=0` 可关）
- [x] `opdev profile` / `record` 去掉注定失败的 `msprof op` 尝试，改直连 `msprof --application`

**顺带产出的第一个发现**（`StridedSliceGrad`，5 例实测）：`Block Num=1`（只用 1 个核）、
`scalar 41~45%`、`icache_miss 12~14%`、四 pipe 占比之和仅 0.68 → 判型 `LOW_PARALLEL + ICACHE + SCALAR`。
即：这题慢不是"某条流水没优化"，而是**并行度没用起来**。已写入 `StridedSliceGrad/TUNING_LOG.md` §三，H1 = 先做多核切分。

### P1 六题摸底（✅ 2026-12-07 完成，约 25 分钟卡时）

**结论：六道未调优题里，五道是同一个病——标量代码体过大 + 栈溢出；只有一道是屏障问题。**

| 算子 | 中位耗时 | Block | scalar | vec | icache | 仿真首要 | 判型 |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- | :--- |
| `StridedSliceGrad` | 11.42 us | 1 | 0.43 | 0.01 | 0.14 | `STP` 69.7% | SCALAR（栈溢出） |
| `LayerNormV3` | 11.14 us | 1 | 0.41 | 0.09 | 0.14 | 标量存栈 68% | SCALAR + ICACHE |
| `SyncBatchNormGatherStats` | 9.24 us | 1 | 0.34 | 0.19 | 0.17 | **`BAR` 70.8%** | **BARRIER** |
| `MultilabelMarginLoss` | 10.82 us | 1 | 0.48 | 0.10 | 0.06 | 标量写 47% | SCALAR |
| `ConfusionTransposeD` | 8.16 us | 1 | 0.43 | 0.00 | 0.07 | 标量存 68% | SCALAR（纯搬运） |
| `QuantUpdateScatter` | 7.66 us | 1 | 0.40 | 0.03 | 0.16 | 标量存 73% | SCALAR + ICACHE |

公共特征（六题全部命中）：

1. **`Block Num = 1`**——40 个 AIV 只用了 1 个。不是 tiling 算错，是样本 shape 本来就极小
   （如 LayerNorm 4×6×8、SyncBN 1×6、Multilabel 4×6）。但这恰好说明**官网 3.5~4us 的 TBest
   是在同样小的 shape 上跑出来的**——赢家在极小 shape 下的固定开销几乎为零。
2. **标量存/栈溢出主导**（五题）：`STP_XI_XJ_XN`（store pair → 栈溢出）在每题都进 Top-3，
   说明 kernel 存在大量**未内联的函数调用**与**大栈数组**，寄存器被反复写回栈。
3. **`icache_miss` 普遍超标**：0.06~0.17，阈值 0.05，最高 3.4 倍。

**由此修正 P2 的打法**：原先按"每题一个算法假设"排，现在改为**先统一做一轮"减法"**——
六题共享三条同样的动作（消栈溢出 / 标量计算下沉 tiling / 压代码体），做完再看各自还差什么。
这比逐题想算法捷径命中率高得多，也符合官方建议里"结合 NPU 硬件特点优化资源利用效率"。

### P1 原始执行计划（已完成）

对 6 题各跑：

1. `suite-record` 基线（5 例，~3 min/题）
2. `msprof --aic-metrics=PipeUtilization` × 5 例（~3 min/题）
3. 最差 case 跑一次 `op simulator`（0 卡时，20~30 min，可 6 题并行）

产出统一的 `bottleneck.json`：
`{op, worst_case, dominant_pipe, vec/scalar/mte2/mte3 ratio, icache_miss, top5_instr, 判型}`

**这是本阶段最重要的一次性投入**：它把"6 道黑盒"变成"6 道有判型的题"，之后每轮都能直接照决策树选动作。

### P2 打穿前三题（每题 2~3 轮，单轮 ≤10 min 卡时）

按 workflow 的 T5~T9 走，每题第一个假设（结合官方 hint）：

| 算子 | 官方 hint | 我们的首个假设 |
|---|---|---|
| `StridedSliceGrad` | 切片范围、步长、梯度映射 | 索引/地址计算全部前置到 tiling，kernel 内只做直线 `DataCopy`；若 SIM 显示 SCALAR 高则成立 |
| `LayerNormV3` | 均值、方差与归一化，兼顾精度与并行 | 一次遍历同时求 sum/sumSq（替换两遍扫描），砍掉一次 UB 往返 + 一次跨核同步 |
| `SyncBatchNormGatherStats` | 统计量聚合与精度 | 把二阶归约压成单次 `SyncAll` + workspace 归约，核对是否有多余 barrier |
| `MultilabelMarginLoss` | 标签索引、比较、归约 | 逐样本循环改批量向量化 + 索引预取 |
| `ConfusionTransposeD` | 维度组合下的访问效率 | 常见 4D 组合走 `TransDataTo5HD`，其余走通用路径（双 tilingKey） |
| `QuantUpdateScatter` | 索引映射与写入效率 | 重复索引排序分桶后合并写，减少串行写冲突 |

**纪律**：每轮先 SIM 验证"目标指令 cycles 下降"，再上真机；不降就换假设，不占卡时。

### P3 泛化与提交（每 KEEP 一次）

- 回归该题已有对抗矩阵（0/120、14/14、21/21、13/13 等）
- `mssanitizer` 0 报错 + 7 文件 diff 审计
- 发布环 12~20 例代理矩阵，`worst_delta` ≤5%
- 官网提交：间隔 ≥1 天，只提交"本地 ≥5% + 全门禁绿"的候选

### P4 守榜

- 每题冻结 champion，记录 sha
- 只接受 ≥5% 的新候选
- 每周用公开榜 API 复采一次，校准"本地 Δ → 官网 Δ"

## 4. 预算

| 阶段 | 卡时 | 墙钟 | 说明 |
|---|---|---|---|
| P0 基建 | ~0 | 1 天 | 编译为主 |
| P1 摸底 | ~1.5 h | 1 天 | 6 题 × 15 min |
| P2 前三题 | ~1.5 h | 3 天 | 每题 2~3 轮 × 10 min |
| P2 后三题 | ~1.0 h | 2 天 | 同上 |
| P3 提交 | ~0.5 h | — | 每次提交一次发布环 |
| **合计** | **~4.5 h** | **约 1 周** | 不含仿真（0 卡时） |

对照：剩余卡时约 63 h，预算占用 7%。**真正的瓶颈不是卡时，是每轮的假设质量**——所以 P1 的摸底必须做实。

## 5. CtcLossV2 的解冻条件

8 轮无果的根因是"没有结构级假设"。解冻必须满足其一：

1. SIM 证明 `BAR` 在 DP 内层占 >40% cycles 且**删除无效**（已观察到），且能画出新的循环结构（拆 route / 单趟 small 专用核）；
2. 找到官方 TBE 实现里我们没实现的算法捷径（例如用矩阵运算替代逐帧递推）；
3. 有同类题（Top-1 队伍 81 分，4.87/4.13/4.06/4.44/4.54us）的可见耗时做对照，证明其 kernel 体只有 4us 级 → 我们的 11us 里必有结构性冗余。

在满足之前，**不再为它投卡时**。

## 6. 验收标准

- 每道动过的题：`TUNING_LOG` 有 ≥1 条 KEEP 记录，且含 `dominant_pipe` 与 SIM 证据
- 官网分：P2 结束时期望 +25~40 分（保守，按追平 TBest 的 25~30% 估）
- 反指标：任一题出现 WA/TLE 或精度退化 → 立即回滚并停该题 24h
