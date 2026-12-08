# 结构重构轮 · 阶段 0 结论（2026-12-09）

> 目的：把「固定开销 vs 可动部分」从推断变成实测，回答一个此前一直没答的问题——
> **上一轮为什么六道题同时卡住，到底是实例地板太高，还是我们的实现结构太笨？**
>
> 答案：**主要是后者**。上一轮「已达瓶颈」的结论需要按本文修正。

---

## 1. 方法（可复现）

`scripts/swarm/floor_ablation.sh <Op> <caseIdx>`，同一 kernel 源码做三个变体、同一 bench、同一口径（`first5`）：

| 变体 | 改法 | 测到的是 |
| :--- | :--- | :--- |
| **V0** 纯 launch | `_ablate_patch.py v0`：入口函数体首行插 `return;` | 实例 + 运行时地板 |
| **V1** Init 后回 | `_ablate_patch.py v1`：`op.Process();` → `(void)0;` | + `Init()` |
| **V2** 全量 | 原样 | + 主处理 |

每次改动都用 `git checkout` 还原；变体失败自动重试一次（AtomGit 隧道会偶发 `Permission denied (publickey)`）；
`matrix.json` 为空视为失败（隧道抖动时 `matrix_bench_run.sh` 会静默产出空表）。

原始数据：`.swarm/ablation/<Op>/{V0,V1,V2}.json`；汇总：[STRUCT_BUDGET.md](STRUCT_BUDGET.md)。

---

## 2. 主结论

### 2.1 纯 launch 地板只有 2.7~2.9us，不是 3.8~4.6us

`CLOSURE_6OPS.md` 当时把「入口早退」的 3.80（LN3）/ 4.60（CTD）当成地板，但那些变体**仍然跑了 `Init()`**。
真正的纯 launch 是 **2.69~2.92us**，八道题高度一致。

### 2.2 可动部分占 22~72%，不是 30~50%

| 算子 | 纯 launch | +Init | 全量 | 可动 | 占比 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `CtcLossV2` | 2.92 | 4.10 | 14.58 | 11.66 | **72%** |
| `MultilabelMarginLoss` | 2.76 | 3.16 | 8.88 | 6.12 | **64%** |
| `StridedSliceGrad` | 2.87 | 6.54 | 8.59 | 5.72 | **67%** |
| `LayerNormV3` | 2.79 | 3.55 | 7.79 | 5.00 | **54%** |
| `SyncBatchNormGatherStats` | 2.80 | 2.85 | 6.90 | 4.10 | **59%** |
| `PReluGradUpdate` | 3.66 | 4.64 | 6.82 | 3.16 | 32% |
| `QuantUpdateScatter` | 2.69 | 3.06 | 5.60 | 2.91 | 45% |
| `ConfusionTransposeD` | 2.89 | 3.42 | 4.38 | 1.49 | 22% |

（均为判分带 case、`first5`、block=1，PRelu 除外为 block=3。）

### 2.3 核数会直接抬高地板——同实例内自然实验

八道题里只有 `PReluGradUpdate` 判分带走 3 核，它的纯 launch 是 **3.66us**，其余 block=1 的都是 **2.69~2.92us**。
差 **0.87us**，与「多核调度/等待」一致。而 R7 正是把 ≤4KB 档粒度设成 256B，使 768B 的用例被切成 3 核。

---

## 3. 逐题诊断（为什么可动部分这么大）

### `CtcLossV2` — 10.48us 主体 / 170 个 DP 格

`ROUTE_SMALL_S_UB_DP`（`ctc_loss_v2.h:856`）已经是向量化的：掩码 + 移位索引 + 3 路 logsumexp。
但每个 `t` 要过一遍 gather/移位/掩码/Select/Reduce 序列，10 个 `t` 就叠出 10us 量级。
**结构问题不是「没向量化」，而是「每个时间步的指令条数太多」**：每步 ~10 条向量指令 + 屏障，
对 17 宽的向量等于每条指令只处理 17 个元素。

### `MultilabelMarginLoss` — 5.72us 主体 / 24 个元素

`ComputeRowFullUb`（`multilabel_margin_loss.h:476`）每行做：
3 次 `Duplicate` 清零 → 搬 x → 搬 target + 3 组 `SetFlag/WaitFlag` 全流水屏障 →
**标量循环遍历 K（`GetValue/SetValue`）** → 把 `is_target` 写回 GM →
然后**每个唯一正类标签做 4~5 条向量指令 + 4 个 `PipeBarrier<PIPE_V>`**。

判分带一行只有 6 个元素，却要按 `cAlign64=64` 宽跑一遍，且每个标签一次。
**这是典型的「按向量宽付费，不按数据量付费」**。H13 曾尝试多行合并（把 R 行的 R×C 拼成一个向量），
因 `xTileBuf_` 容量按 `ceil(N/usedCoreNum)*cAlign64` 低估 `myRows` 而崩溃——方向对，实现有 bug。

### `StridedSliceGrad` — `Init()` 独占 3.67us

`hasHostParams == 0` 时走 `LoadParamsFromGmAndNormalize`：从 device 读 `shape/begin/end/strides` 四个张量
（四次冷 GM 访问）+ 归一化。冷 GM 约 0.45us/次，四次 ≈ 1.8us，余下 ~1.9us 是归一化与建表。
**结论：Init 里有近一半是可压的**。

### `LayerNormV3` — 主体 4.24us

`ProcessSingleRowFull` 每行：搬 x → `ReduceMeanSafe` 求 mean0 → 减 → **再求一次 deltaMean 再减**
（为了与 reference 的 BF16 顺序累加逐比特对齐）→ 求方差 → 乘 rstd → gamma/beta。
**两趟均值 + 每步 `PipeBarrier` 是为精度对齐付的固定成本**。FP32 容差 1e-4，不需要这样对齐；
BF16 才需要。dtype 分流就能省掉一整趟。

### `SyncBatchNormGatherStats` — 主体 4.05us，Init 只 0.05us

纯计算块：串行依赖链（上一轮已证：删 60 条指令只省 5.8%）。**可动空间最小的一类**。

---

## 4. 重构队列（按「可动 × 分数缺口」排）

| 序 | 算子 | 官网分 | 可动 | 结构动作 | 预期 |
| ---: | :--- | ---: | ---: | :--- | ---: |
| 1 | `CtcLossV2` | 27.22 | 11.66 | 每步少指令：把 4 个掩码折叠成「pad 槽填 -inf + Max/Add」，去掉多余 Select/Reduce | −25~35% |
| 2 | `MultilabelMarginLoss` | 27.25 | 6.12 | **修 H13 容量 bug，落地多行合并**（R 行拼成一个向量，按数据量付费） | −30~40% |
| 3 | `StridedSliceGrad` | 38.22 | 5.72 | Init 瘦身：参数读取一次进 UB、归一化向量化，砍掉重复建表 | −15~25% |
| 4 | `LayerNormV3` | 31.95 | 5.00 | FP32 单趟均值（dtype 分流），去掉 deltaMean 二次减与多余屏障 | −15~20% |
| 5 | `SyncBatchNormGatherStats` | 39.08 | 4.10 | 串行链压缩；预期最低，最后做 | −5~10% |
| 6 | `PReluGradUpdate` | 41.97 | 3.16 | ≤4KB 档核数 3→1（省 0.87us 地板），保留 256B 粒度 | −8~12% |
| — | `QuantUpdateScatter` / `ConfusionTransposeD` | 45.56 / 41.69 | 2.91 / 1.49 | 可动太小，本轮不动 | — |

---

## 5. 对上一轮结论的处置

| 上一轮结论 | 现在 |
| :--- | :--- |
| 「地板 3.8~4.6us，高于榜首总耗时 → 尺度不匹配」 | **撤回**。地板是 2.7~2.9us；且 `tbest` 是逐用例**最小值**，与我们的**冷态均值**不同统计量，不可直接比 |
| 「可优化部分只占 30~50%」 | **修正**为 22~72%，多数题在 54~72% |
| 「六题已达可测瓶颈」 | 改为「**当前实现范式下**已达瓶颈」；换范式（本文第 4 节）仍有 25~40% 空间 |
| 「六类假设全灭」 | 仍然成立——被证伪的都是**微调类**假设，本轮动的是**结构类** |

---

## 6. 复现

```bash
scripts/cannlab_power.sh start --yes
scripts/swarm/device_gate.sh --wait 600
scripts/swarm/floor_ablation.sh MultilabelMarginLoss 1     # 约 4 分钟
python3 scripts/swarm/ablation_report.py                   # 刷新 docs/STRUCT_BUDGET.md
scripts/cannlab_power.sh stop --yes
```
