# PReluGradUpdate 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.1.0，40 AIV）
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。
> **代理压测口径**：`BENCH_BIN=/tmp/opdev_bench_PReluGradUpdate/bench`（12 个代理 case，覆盖 Route 0/1/2A/2B/3 与 fp32/fp16，含逐 case 精度负向校验），指标取 `msprof` 的 kernel `Task Duration`。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | 7-File SHA256 | 单变量核心改动 | 代表用例实测（kernel us） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-12-04 @lead | `77617be08679` | 首轮通关基线（广播梯度更新，192 组合 + 9/9 泛化 PASS） | 192B/S=8 小例 `6.26`；1×4096 `6.42`；8×64×1024 `14.76`；4M 1D `21.23`；Route3 广播 `18.77`；**1 元素 `5.42`（prologue 地板）** | PASS / 待补 `sanitize` | AC / `40.99`（PUB, Rank 120） | `BASELINE` |
| R1 | 2026-12-04 @lead | `(已回退)` | 行对齐路径把 task 粒度由 1 行提升到整批行（Route 2A_SPLIT_N + 2B 同一变量） | 2B `6.26→6.39`；**2A_SPLIT_N `6.07→8.65`**（+42.4%）；2A_C `6.42→6.49`；R1 其他 1M/4M 持平或 +7% | 逐 case bit-exact PASS | 未提交 | **`REVERTED`** |
| R2 | 2026-12-04 @lead | `775dcfbb78a8` | **`MIN_BYTES_PER_CORE` 16 KB → 4 KB**（host-only 单常量，kernel `.o` 经 sha256 证明 bit-identical） | 9 例 suite **geomean `10.498 → 9.204 us`（`1.1432x`, +14.3%）**；Route3 广播 `18.77→7.57`（**-59.7%**, blk 1→4）；2A_C `6.42→4.93`（-23.2%, blk 1→4）；2A_N `6.07→6.01`；2B `6.26→6.27`、1D192 `5.29→5.25`、R1/fp16 `14.76/14.77`、1M `13.81` 全部持平；worst_delta **+0.3%** | 12/12 代理 case bit-exact PASS / memcheck **0 错** | 官网 **AC / `42.93`（Rank 395, 2026-12-04 22:33）**，较 40.99 **+4.7%** | **`KEEP`** |
| R3 | 2026-12-04 @lead | `(见 submit_bundle)` | **分层核粒度**：`totalBytes<=16KB` 用 2KB、`>16KB` 用 4KB（避免 64KB 档 32 核过切分） | 代理 suite（8 有效例）geomean `9.204→8.82 us`（vs R2 `1.043x`）；Route3 广播 `7.57→5.69`（-25%）、2A_C `4.93→4.62`（-6.3%）、2A_N `6.01→5.96`、其余持平；直测 32KB 档 32 核时曾 `6.01→8.17(+36%)` 已用分层规避 | 12/12 精度 PASS / memcheck 0 错 | 官网 **AC / `43.31`（Rank 386）**，较 R2 `+0.9%` | **`KEEP`** |
| **R7** | 2026-12-07 @lead | `771d0e528805` | **≤4KB 档 256B 核粒度**（`ChooseUsedCores` 单行） | 1D×192 `block 1→3`：cold10 6.66 / **warm10 2.54**（对照 R3 为 6.10/6.10）；4×6×8 warm **2.90**（对照 7.30）；64KB 档不变 | `opdev test` PASS 0/192 / memcheck 0 错 | 官网 **AC / `41.97`（Rank 426）**，较 41.49 **+1.2%（噪声内）**；但展示用例 3/5 明显退化（5.85/5.67/5.71 → 7.30/7.42/7.31），隐藏用例拉回 | `KEEP（暂留，标记为噪声内）` |

| **R8** | 2026-12-09 @lead | `(本地 KEEP，未提交)` | **≤4KB 档核粒度 256B → 单核**（`ChooseUsedCores` 单行，`granularity = totalBytes`；4~16KB 的 2KB 粒度与 >16KB 的 4KB 粒度不动） | 三点消融先证明机制：同一 kernel 判分用例 block=3 时纯 launch 地板 **3.66us**，block=1 时 **2.7~2.9us**（差 0.87us）；改后 13 例矩阵 vs R7 同口径：1D×192 **6.81→5.77（−15.3%）**、4×6×8 **7.66→6.84（−10.7%）**、3×6×8 **7.47→6.82（−8.7%）**；>4KB 各例 block 数不变，观测到的 +8% 属跑间噪声 | `opdev test` PASS `0/192` | 未提交（与后续结构改动合并提交） | **`KEEP（本地）`** |
---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

- **`[DEAD-END-01]` 小 Shape 靠“行批处理”压迭代数（R1，2026-12-04）**
  - **原假设**：2A_SPLIT_N/2B 每轮只处理 1 行（`splitGroupSize=1`），24 轮/16 轮的循环标量开销是主因，合并成整批行即可提速。
  - **实测现象**：`4×6×8` 6.26→6.39（持平），`64×256` 6.07→**8.65（+42.4%）**，其余 case 都在噪声带内。
  - **根因**：迭代数不是瓶颈——1 元素用例的 kernel 已是 `5.42us`，即 **prologue 地板 ≈5.3us 占掉小 Shape 的 85%**；同时整批行放大了 `ProcessRoute2ASplitN` 的权重广播 `DataCopy`（`maxRowsUsed-1` 次 1KB UB→UB 拷贝，15 次/核），净效应为负。
  - **禁止重犯**：未先解决 prologue 与权重复制放大前，不要再做“单纯加大 task 行宽”的改动；若后续重试，**必须同时**把权重展开从逐行 `DataCopy` 改为一次性 pattern 复用。

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

**🎯 官网 ↔ 本地校准（2026-12-07，首次拿到，最重要的一条）**

| 版本 | 本地 cold10 | 本地 warm10 | 官网 5 个展示用例 | 官网得分 |
| :--- | ---: | ---: | :--- | ---: |
| R3 champion | 6.06 / 7.26 | 6.10 / 7.30 | 5.85 / 5.67 / 5.71 / 5.59 / 5.67 | **41.49**（Rank 436） |
| R7 (256B 粒度) | 6.66 / 7.26 | 2.66 / 2.90 | 7.30 / 7.42 / 7.31 / 5.72 / 5.74 | **41.97**（Rank 426） |

三条结论：

1. **官方 ≈ 本地 `cold10`**（误差 <10%），**不是** `warm10`。
   本地 warm 段那个 2.5us 平台在官网上**完全没有出现** —— 它是本地 msprof replay 的假象，不是真实提速。
   → 判定口径已改为 `cold10`（`perf_aggregate.py` 的 `duration_us` 现在等于 cold10）。
2. **官网同码噪声 ≈ ±1.8 分**（同代码两次提交 41.49 / 43.31，本次 41.97 亦在带内）。
   所以 **任何 <5% 的本地 Δ 都不值得占用一次提交**。
3. R7 的 +0.48 分（+1.2%）在噪声内，**不能算有效提升**；且 3/5 展示用例退化 25%，
   说明小 Shape 上多核切分反而更慢，是隐藏用例（更大 shape）把总分拉回来的。
   决策：暂留（官网 41.97 > 41.49），但**不要把它当作已验证经验推广到其他算子**。



**⚠️ 测量口径重大发现（2026-12-07）：同一 kernel 的 25 次 launch 呈双峰分布**

以 R7 候选（block=3）为例，`msprof` 逐 launch 的 `Task Duration`：

```
8.98 6.32 6.88 6.38 6.66 6.26 6.72 6.22 6.26 6.30 6.80 6.44 6.50 | 3.92 2.46 2.50 2.42 2.50 2.54 2.54 2.56 2.44 2.44 2.54 2.40
                       ↑ 前 13 次 ~6.5us                                    ↑ 后 12 次稳定 ~2.5us
```

对照 R3（block=1）**没有**这个平台：cold10 6.06 / warm10 6.10 / min 4.00。
结论：**取 25 次的中位数会同时混入冷段与热段，掩盖 2.5 倍的真实差异。**
今后本地判定必须同时记录 `cold10 / warm10`，并以 **warm10** 作为稳态口径；中位数仅供参考。

- **[DEAD-END-03] 用 `Duplicate` 预填整个 UB tile 的成本可忽略（2026-12-07）**
  - 假设：`Init()` 里 `Duplicate(zeroFp32, 0.0f, ubTile)`（ubTile≈4416 元素 ≈17.6KB）是 prologue 的主要开销。
  - 实测：把填充长度从 `ubTile` 改成 `64`，四个小 case 中位数 6.06/7.00/5.98/4.90 → 6.02/6.96/5.94/5.38，**全部在噪声内**。
  - 结论：UB 填充不是瓶颈，不要再往这个方向投轮次。



**证据（msprof，2026-12-04；R2 后括号内为新值）**

| 代理 case | kernel us | BlockDim | 主导流水 | scalar | mte2 | vec | icache miss |
| :--- | ---: | ---: | :--- | ---: | ---: | ---: | ---: |
| 1 elem（prologue 地板） | **5.42** | 1 | Scalar | 0.61 | 0.12 | 0.04 | 0.169 |
| 1D × 192 | 5.29（5.25） | 1 | Scalar | 0.62 | 0.11 | 0.04 | 0.15 |
| 2B `4×6×8` | 6.26（6.27） | 1 | Scalar | 0.59 | 0.16 | 0.12 | 0 |
| 2A_N `64×256` | 6.07（6.01） | 4→16 | Scalar | 0.67 | 0.32 | 0.18 | 0.04 |
| 2A_C `1×4096` | 6.42（**4.93**） | 1→4 | Scalar | 0.54 | 0.24 | 0.11 | 0.11 |
| Route1 `8×64×1024` | 14.76 | 40 | Scalar | 0.70 | 0.47 | 0.18 | 0.00 |
| Route1 fp16 同形 | 14.78 | 40 | Scalar | 0.70 | 0.44 | 0.25 | 0.00 |
| Route3 广播 `32×128` | 18.77（**7.57**） | **1→4** | Scalar | 0.89→0.85 | 0.44 | 0.23 | 0.02 |
| 2A_N `1024×1024` | 13.81 | 40 | MTE2 | 0.52 | 0.66 | 0.26 | 0.00 |

**R2 官网回执（关键情报）**：可见 5 例 `5.81/5.57/5.69/5.58/5.77us` 与提交前 `5.63/5.66/5.76/5.69/5.81` 基本持平（均值 -0.5%），
但总分 `40.99 → 42.93`（+4.7%）。⇒ **5 个展示用例是 <4KB 的 prologue 地板型 shape，本轮 4KB 门槛改动打不到它们；增益全部来自隐藏用例里的 4~16KB 档。**

**R2 结论**：`MIN_BYTES_PER_CORE` 的 16 KB 下限把「4~16 KB 档」错误压成 1 核（Route3 广播 32 行串行 0.42 us/行），
改成 4 KB 后 4 核并行，单例 -59.7%；未受影响的 7 例全部在抖动内（worst +0.3%）。`.o` bit-identical 证明是纯 host 切分效应。

- **待验证方向（按预期收益排序）**
  1. **Prologue 地板（5.42us @1 元素，占小 Shape 85%）**：仍需按单变量拆卡（红队已判死「4 合 1 瘦身模板」）。候选：只删 `tiling_ = *tilingData` 二次拷贝 / 只把 `zeroBuf` 换 scalar `Select` / 只降 `InitBuffer` 数量；**但 cv≈20%，2~4% 量级效应不可判定**，须先锁频 + A/A ≤1% 再开轮。
  2. **Route1 非对齐 S 的 group 打包**（redteam 次选，需先验 `S=65` vs `S=64` 是否真有 >2x 悬崖）。
  3. **Route1/4M 的 1-ahead 软流水**：Route1 14.76us 对应 ~568 GB/s（35% 峰值），红队认为 tile 数按 13 片/核算得通但 `dominant=Scalar` 存疑，需先做逐 tile 时间分解。
  4. **权重缓存阈值 4096 硬跳变（C=4097 全未命中）**：保险项，取决于隐藏集是否有 dimC>4096。
### [Suite Summary: r3_tier] (20261204_152618 UTC)
- **用例数**: `9` (有效 `8`, 无效 `1`, 降频 `0`) | **Geomean 耗时**: `9.4057 us` | **Effective Geomean (`legacy_jitter_v1`)**: `1.6738x` (`eff=3`, `jitter=5`, `+3/-0`) | **全集 Geomean**: `1.2193x` | **最差波动**: `0.77%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `0` | `case_0` | `21.3928` | `0.77%` | `0.9924x` | `jitter_no_effect` | `NEAR-BANDWIDTH-CEILING (196.06%)` | `1.7578x` |
| `1` | `case_1` | `None` | `None%` | `Nonex` | `invalid` | `INVALID-CAPTURE` | `Nonex` |
| `2` | `case_2` | `6.3016` | `-1.41%` | `1.0143x` | `jitter_no_effect` | `CORE-IMBALANCE (0.03%)` | `1.5073x` |
| `3` | `case_3` | `5.9552` | `-1.92%` | `1.0196x` | `jitter_no_effect` | `CORE-IMBALANCE (2.76%)` | `2.5315x` |
| `4` | `case_4` | `4.8` | `-25.24%` | `1.3376x` | `effective_improvement` | `CORE-IMBALANCE (1.07%)` | `2.6885x` |
| `5` | `case_5` | `14.7056` | `-0.38%` | `1.0038x` | `jitter_no_effect` | `CORE-IMBALANCE (35.65%)` | `1.313x` |
| `6` | `case_6` | `14.6184` | `-1.1%` | `1.0111x` | `jitter_no_effect` | `CORE-IMBALANCE (17.93%)` | `1.6433x` |
| `7` | `case_7` | `5.7648` | `-69.29%` | `3.2567x` | `effective_improvement` | `CORE-IMBALANCE (0.54%)` | `2.2005x` |
| `8` | `case_8` | `12.8264` | `-7.1%` | `1.0764x` | `effective_improvement` | `CORE-IMBALANCE (81.77%)` | `1.6971x` |

---
### [Suite Summary: r3_tier] (20261204_152706 UTC)
- **用例数**: `10` (有效 `8`, 无效 `2`, 降频 `0`) | **Geomean 耗时**: `9.4057 us` | **Effective Geomean (`legacy_jitter_v1`)**: `1.6738x` (`eff=3`, `jitter=5`, `+3/-0`) | **全集 Geomean**: `1.2193x` | **最差波动**: `0.77%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `0` | `case_0` | `21.3928` | `0.77%` | `0.9924x` | `jitter_no_effect` | `NEAR-BANDWIDTH-CEILING (196.06%)` | `1.7578x` |
| `1` | `case_1` | `None` | `None%` | `Nonex` | `invalid` | `INVALID-CAPTURE` | `Nonex` |
| `2` | `case_2` | `6.3016` | `-1.41%` | `1.0143x` | `jitter_no_effect` | `CORE-IMBALANCE (0.03%)` | `1.5073x` |
| `3` | `case_3` | `5.9552` | `-1.92%` | `1.0196x` | `jitter_no_effect` | `CORE-IMBALANCE (2.76%)` | `2.5315x` |
| `4` | `case_4` | `4.8` | `-25.24%` | `1.3376x` | `effective_improvement` | `CORE-IMBALANCE (1.07%)` | `2.6885x` |
| `5` | `case_5` | `14.7056` | `-0.38%` | `1.0038x` | `jitter_no_effect` | `CORE-IMBALANCE (35.65%)` | `1.313x` |
| `6` | `case_6` | `14.6184` | `-1.1%` | `1.0111x` | `jitter_no_effect` | `CORE-IMBALANCE (17.93%)` | `1.6433x` |
| `7` | `case_7` | `5.7648` | `-69.29%` | `3.2567x` | `effective_improvement` | `CORE-IMBALANCE (0.54%)` | `2.2005x` |
| `8` | `case_8` | `12.8264` | `-7.1%` | `1.0764x` | `effective_improvement` | `CORE-IMBALANCE (81.77%)` | `1.6971x` |
| `1` | `case_1` | `None` | `None%` | `Nonex` | `invalid` | `INVALID-CAPTURE` | `Nonex` |

---

---

## 四、 Prologue 归因消融（2026-12-04，R3 之后）

用三个临时变体（不入提交）把 1 元素用例的 5.29us 拆开，msprof `--application` 100 次采样的中位数：

| 变体 | 内容 | case1 中位 us | case2 中位 us | 结论 |
| :--- | :--- | ---: | ---: | :--- |
| C | 入口直接 return（纯 launch） | **3.32** | 3.34 | **launch 地板 ≈3.3us，占小 shape 60%** |
| A | `GET_TILING_DATA` 后 return | 3.38 | — | tiling 取数仅 **+0.06us**（368B 结构不是问题） |
| B | `Init()` 后 return | 4.14 | 4.18 | **Init（8 次 InitBuffer + 零填充）≈0.78us** |
| 完整 | 现有 kernel | 5.29 | 6.30 | **Process ≈1.15us（case1）/ 2.1us（case2）** |

**结论**：prologue 的可优化空间只有 `Init 0.78 + Process 1.2~2.3 ≈ 2~3us`，而 launch 地板 3.3us 动不了。
即便把 Init+Process 全砍掉也只到 3.3us（-38%），对应官网分上界约 55~60；**70 分靠核内微调不可达**。
真正要上 70 需要换实现范式（例如小 shape 专用单趟 kernel：2 TBuf + 3 次矢量操作 + 无循环/无零填充），
预计 Init+Process 可压到 0.6us 量级 → 总时延 ~4.0us。

**R4 尝试（update=min(f,0)*g，去掉 zeroBuf + 一次 Select）**：12/12 精度 bit-exact PASS，case2 `6.30→6.07us`（-3.4%），
但完整 suite 因设备被队友占用连续 `INVALID-CAPTURE`，未取得可判定 geomean，按纪律**已回退**（代码回 R3）。

---

## 五、 大 Shape 方向（2026-12-05，R5/R6，均回退）

| 轮次 | 改动 | case0 4M-1D | case5 8×64×1024 | case8 1024×1024 | 决策 |
| :--- | :--- | ---: | ---: | ---: | :--- |
| 冠军 R3 | — | 21.2~21.4 | 14.7 | 12.8~13.8 | — |
| R5 | 元素/任务级均衡切分（替代 blockFormer 均分） | **31.2（+47%）** | 15.3 | 13.6 | `REVERTED` |
| R6 | `RunScalar1DRange` 1-ahead 预取（TQue depth=2） | 31.7 | 14.3（-2.7%） | — | `REVERTED` |

**关键结论（重要）**：
1. 4M-1D 的 64MB 流量在 1.6TB/s 峰值下**理论下限就是 40us**，而"冠军 21.2us" 与 R5/R6 的 31.2us 都不合物理；
   R5/R6 两次独立改动都稳定落在 ~31us 且 `imbalance≈1.05`，说明**21.2us 是旧采集口径的假象**（profiler 少计），
   真实值应在 31us 量级 → 该 case 已接近带宽墙，没有优化空间。
2. Route1（8×64×1024）实测 558 GB/s ≈ 35% 峰值，1-ahead 预取只拿到 -2.7%（噪声带内），
   说明瓶颈不是搬运延迟而是每 slice 的固定开销 + 40 核聚合时的带宽分配；继续调收益 <3%。
3. 均衡切分（R5）在 4M-1D 上把 imbalance 从 1.79 压到 1.05，但总时长反而 +47%：
   低 imbalance 只是把"少核跑满、多核闲着"的假象消除，并不产生真实加速。

**大 Shape 结论**：Route0 已贴带宽墙、Route1 的 per-slice 串行开销无法用 1-ahead 覆盖 →
**本 kernel 范式下大 shape 无 ≥3% 空间**，与 prologue 的结论一致。
