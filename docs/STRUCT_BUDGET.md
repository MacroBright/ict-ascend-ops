# 结构可动预算（R-STRUCT 阶段 0 实测）

> 口径：`first5` = 单进程前 5 次 launch 均值（= 官网可比口径）。
> `launch` = 入口即 return 的纯启动地板；`init` = +`Init()`；`body` = +主处理。
> 三者相加 = 现状全量。`head` = init + body 就是**重构能动的部分**。

| 算子 | case | launch | init | body | 全量 | head | head% | block |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `CtcLossV2` | 0 | 2.92 | 1.18 | 10.48 | 14.58 | 11.66 | 71.9% | 1 |
| `MultilabelMarginLoss` | 1 | 2.76 | 0.40 | 5.72 | 8.88 | 6.12 | 64.4% | 1 |
| `SyncBatchNormGatherStats` | 1 | 2.80 | 0.05 | 4.05 | 6.90 | 4.10 | 58.7% | 1 |
| `LayerNormV3` | 1 | 2.79 | 0.76 | 4.24 | 7.79 | 5.00 | 54.4% | 1 |
| `QuantUpdateScatter` | 0 | 2.69 | 0.37 | 2.54 | 5.60 | 2.91 | 45.4% | 1 |
| `PReluGradUpdate` | 1 | 3.66 | 0.98 | 2.18 | 6.82 | 3.16 | 32.0% | 3 |
| `StridedSliceGrad` | 1 | 2.87 | 3.67 | 2.05 | 8.59 | 5.72 | 23.9% | 1 |
| `ConfusionTransposeD` | 0 | 2.89 | 0.53 | 0.96 | 4.38 | 1.49 | 21.9% | 1 |

## 读数说明

- `head%` 越大，结构重构的天花板越高；`launch` 部分**不可动**（实例/运行时固有）。
- 若 `launch` 已接近判分用例总耗时，则该题的绝对分上限由实例决定，重构只能吃到 `head`。
- `body_share` 列在脚本里定义为 `body / full`，注意与 `head%`（含 init）区分。

