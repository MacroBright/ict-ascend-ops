# CtcLossV2 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：24 组 dtype 混用 + 0D/1D/2D/空张量 21/21 对抗矩阵 PASS | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |
| TPipe-R2 | 2026-12-09 @lead | `67426ae0e3b0` | TPipe 移至 kernel 入口；因官网回执分数下降而撤回 | 本地 suite Geomean +2.56%，但官网 `28.61 -> 27.85` | PASS / 0错 | Pass / `27.85` (Rank 448; 17:06:56) | `REVERTED` |
| P 前基线 | 2026-12-09 @lead | 工作树（临时回退 P1/P2） | — | `t_10x1x5_s8` 13.72 / 14.20；`t_10x1x5_s2` **12.88 / 12.92**；`m_50x4x20_s16` 96.66；`l_100x8x50_s32` 522.74 | — | — | `BASELINE` |
| P1+P2 | 2026-12-09 @lead | 未提交（已回退） | P1 两个长度张量并入同一 MTE2 波前；P2 `t=0` 整行搬入取 blank/target0 | `t_10x1x5_s8` 13.79/13.83/13.99/13.59；`t_10x1x5_s2` 13.64/13.15；`m_50x4x20_s16` 96.38；`l_100x8x50_s32` 519.44 | `opdev test` PASS（nll 0/1、log_alpha 0/170）；mssanitizer idx 0/1/3/4 与官方样例 0 error | 未提交 | `REVERTED`（同 harness idx1 +3.9%，见 §七） |
| A 消融 | 2026-12-09 @lead | —（诊断，未入库） | 前导 4 个 copy 短路 + `t_i/s_i` 写死 | `t_10x1x5_s8` 12.81 ⇒ 前导残余 ≈1.0us | — | — | `DIAGNOSTIC` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- `[DEAD-END-05] 对现有 bitmask 做 stateBase 偏移切片` —— 首版在 U=193 窄窗 case 触发 VEC 未对齐访问；不要用非对齐字节偏移切片 mask。改为从 32B 对齐的 tile 输入重新生成局部 mask。
- `[DEAD-END-06] Route 0 复用未初始化的 la1Buf_` —— 后续出现 AICore scalar 内部 buffer 越界；Route 0 原先未 InitBuffer(la1Buf_)。复用前必须分配该缓冲，并同步计入 Host Route 0 UB 预算。
- `[DEAD-END-07] TPipe 移至 kernel 入口未带来官网泛化收益` —— 本地 5-case Geomean 两次约 +2.56%，只有 U=61 单例超过 jitter；官网 Pass 得分从 `28.61` 降至 `27.85`（-0.76 分 / -2.66%）。已恢复 TPipe 类成员布局；没有新的 hidden-case 证据前不要再次提交此变更。
- `[DEAD-END-08] 按样本切分多核（1 sample / core）` —— **禁止重试，除非官网判题语义变更**。三条证据链：
  1. `code/samples/reference.py` 第 2 条（逐位模拟官方 TIK 实现、50 条用例 bin 实测）确认官方 `log_alpha` 每样本基址是 `n * T * align8(2*s_max+1)`，行内步长是 `2*s_max+1`；s_max≥1 时 `align8` 恒大于 `2s_max+1`，故 **N≥2 时第 2 个样本起整体后移并写飞**，输出不确定。该文件明确写明「用例设计上必须 N=1 且 input_lengths=T」。
  2. 本算子 `log_alpha` 基址用 `n * T * U`（[op_kernel/ctc_loss_v2.h:697-698](code/op_kernel/ctc_loss_v2.h#L697-L698)、[:1043-1044](code/op_kernel/ctc_loss_v2.h#L1043-L1044)），N≥2 时与官方布局不等价。
  3. 当前官网 `AC` ⇒ 计分集不含 N≥2 ⇒ **多核样本并行在计分集上收益为 0**；`usedCores = min(40, ceil(N/8), …)` 只用到 1 核是必然，不是缺陷。
  - 推论兼正确性边界：若判题将来加入 N≥2 用例，本算子会直接 WA；届时必须先改基址为 `n*T*align8(U)` 才能谈多核。
  - 计分代表形状 = `case.json` 量级（T=10, N=1, C=5, s=8），**本地代理判据锁定 `t_10x1x5_s8`（case idx 0）**，不要再拿 `m_50x4x20_s16`（N=4）当主判据。
- `[DEAD-END-09] DP 内层每行 V→S 标量同步换 Exp 数` —— **禁止重试（除非同步也一并去掉）**。行标量 max 快路径（`ReduceMax/ReduceMin` → `SyncVToS` → 标量门控 → `exp(x-m)` 单数组复用）把每 t 的 Exp 从 3 条降到 1 条，但每行多一次 V→S 排空：`t_10x1x5_s8` 13.72/14.20→14.63（+4.8%）、`t_10x1x5_s2` 12.90→14.46（+12%）、`m_50x4x20_s16` 96.66→108.22（+12%）、`l_100x8x50_s32` 522.74→595.63（+14%）。按 idx4 折算 ≈0.74us/行。**结论：DP t 循环内一次 V→S 同步的代价大于 2~8 条向量指令的收益；任何"先求标量再分支"的方案都不要放在 t 循环内。**

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

- **基线采样待办**：
  - [ ] 采集小 / 中 / 大 Shape 的 `msprof op` 基线（记录 `Task Duration`、主导流水线、`imbalance`）。
  - [ ] 补录当前 AC 版本的官网评测基准分到 [SCOREBOARD.md](../SCOREBOARD.md)。

---

## 四、 首轮基线（2026-12-05，@lead，接替 PReluGradUpdate）

**环境**：910B3 + CANN 9.1.0，单 case 采集（`opdev record CtcLossV2 0`）。

| 项 | 值 |
| :--- | :--- |
| kernel Task Duration | **16.18 us**（BlockDim=1，imbalance 1.0） |
| 主导流水 | **Scalar 0.52**（MTE2 0.16 / MTE3 0.08 / V 0.23） |
| 数据量 | GM→UB 2.0KB、UB→GM 2.0KB（MBU 0.08%） |
| 等待 | `wait_ib_max=5.31us`、`vec_stall_max=1.43us`、`scalar_wait_max=1.40us` |
| 官网 | AC `27.25`；可见 5 例 `14.11/10.41/10.15/12.29/12.18us`；Top `81.31`（`4.87/4.13/4.06/4.44/4.54`），TBest `3.70~4.06` |

**初步归因（待验证）**：
1. 数据量只有 2KB 却要 16us ⇒ 纯延迟/固定开销主导，和 PRelu 一样是 prologue 型问题；
2. `Init()` 内共 **43 处 `pipe_.InitBuffer`**（按 PRelu 实测 ≈0.1us/次，若小 shape 实际执行 ~25 次即 ≈2.5us）；
3. kernel 内 **10 组 SetFlag/WaitFlag**，`wait_ib_max=5.31us` 说明有长串行等待链；
4. DP 主体 T=10/S≈16，计算量极小，怀疑存在逐 cell 标量读写（`GetValue` 出现在 521/537/544 三处 helper）。

**下一轮候选（单变量，按优先级）**：
- **C1 按路径裁剪 InitBuffer**：只对本 shape 实际使用的 buffer 调 `InitBuffer`（当前 43 处很可能大量未用）。
- **C2 消除 DP 内逐 cell 标量往返**：把 alpha 递推改为整行向量化（若当前是逐列标量）。
- **C3 合并同步点**：把连续的 SetFlag/WaitFlag 对按依赖合并，减少 5.3us 的 wait。

---

## 五、 下一会话待办（2026-12-05 停机前留存）

**已完成**：基线 16.18us（`perf_records/20261204_160804_baseline`）、digest、官网/可见用例标尺。

**代码事实（读码，未改）**：
- `Init()` 在 `ROUTE_SMALL_S_UB_DP` 路径实际分配 **19 个 TBuf + 1 个 TQue**（`la3/shift2Off/idxVec/lossAux/lengthsChunk` 等），另有 `probInQue`；
- `ProcessSmallSUbDp()` 每 batch 先做一串**标量建表**：`for s<uPad { idxVec.SetValue / shift1Off.SetValue / shift2Off.SetValue }`（3×uPad 次标量写）、`targetsI32` 逐元素 `GetValue→SetValue`、`sInc/eInc` 逐元素条件写；随后 `SyncSToV()`；
- 每次 batch 还有 `SyncSToMTE2()`、`SyncMTE2ToS()` 成对出现；全 kernel 共 10 组 `SetFlag/WaitFlag` 封装；
- 官方可见 5 例 `14.11/10.41/10.15/12.29/12.18us`，Top `4.87/4.13/4.06/4.44/4.54`，TBest `3.70~4.06`（≈launch 地板）。

**下一轮单变量候选（按 ROI 排序）**：
1. **C1 标量建表 → 向量常量表**：`idxVec/shift1Off/shift2Off` 的 3×uPad 次 `SetValue` 可用 `ArithProgression`/`CreateVecIndex` 之类一次生成；`sInc/eInc` 的逐元素条件写可改为向量比较+Select。预计省 1~2us。
2. **C2 InitBuffer 裁剪**：只对当前 route/submode 实际引用的 buffer 调 `InitBuffer`（PRelu 实测 ≈0.1us/次，19 次 ≈1.9us，砍一半可省 ~1us）。
3. **C3 同步合并**：`SyncSToMTE2`/`SyncMTE2ToS` 与建表后的 `SyncSToV` 若依赖不冲突可合并；`wait_ib_max=5.31us` 是最大单项。

**注意**：CtcLossV2 与 PReluGradUpdate 同属 `activation_index_loss` 族，经验卡 ANTI-001/ANTI-003 同样适用；改前先跑 `opdev record CtcLossV2 0` 复现 16.18us 基线。

### 追加发现（2026-12-05 00:2x，读码，无需上板）

**全 kernel 有 83 处 `PipeBarrier<PIPE_V>()`，其中 DP 内层时间步循环（`ProcessSmallSUbDp` 的 `while (tCur < t_i)` 段，约 1040~1200 行）里就有 27 处**，
而且大多出现在「纯 Vector 依赖」之间，例如：

```cpp
Sub(dstA, srcA, maxAlpha, ...);   PipeBarrier<PIPE_V>();
Sub(la2, la2, maxAlpha, ...);     PipeBarrier<PIPE_V>();
Exp(dstA, dstA, ...);             PipeBarrier<PIPE_V>();
Exp(la2, la2, ...);               PipeBarrier<PIPE_V>();
Add(dstA, dstA, la2, ...);        PipeBarrier<PIPE_V>();
```

同一 pipe（V）上的指令本就顺序执行，这些 barrier 只是**把向量流水线整条排空**；T=10 步 × 每步 ~20 个 barrier
是 16.18us 里 52% scalar/wait 的最可疑来源（`wait_ib_max=5.31us` 与之吻合）。

**下一轮首选单变量（记为 C0，优先于 C1/C2/C3）**：
- 只删除「相邻两条 Vector 指令之间、且不跨 pipe/不涉及 `GetValue`/`SetValue`/`Sync`」的 `PipeBarrier<PIPE_V>()`；
- **必须保留**的：`Gather/Select/Compare` 之后若紧跟 UB 标量读（`sInc.GetValue`/`targetsI32.GetValue`）、
  以及 Vector → MTE2/MTE3/S 的跨 pipe 屏障；
- 验收：`record` 复测 case0（基线 16.18us），≥3% 才进 suite；精度必须逐用例 PASS + memcheck 0。

预期：DP 每步少排空 ~15 次流水线，T=10 时约 1~2us（6~12%）。

---

## 六、 消融与 C0 结果（2026-12-05 上午，真机）

| 实验 | 改动 | case0 Task Duration | 结论 |
| :--- | :--- | ---: | :--- |
| 基线 | — | **16.18us** | cv 0.0%（单次采集） |
| C0 | 删 DP 内层 33 处同-pipe `PipeBarrier<PIPE_V>` | **17.32 / 17.64**（两次） | **+7~9%，REVERTED**（去掉屏障反而更慢，说明这些屏障不是冗余排空） |
| A 消融 | 入口 `GET_TILING_DATA` 后直接 return | **4.30us** | **launch + tiling 地板 = 4.3us** |
| B 消融 | `Init()` 后 return | **5.22us** | **Init ≈ 0.92us**（19 个 TBuf，与 PRelu 的 0.1us/个吻合） |
| G 消融 | 两次 shift `Gather` 换 `Duplicate` | 17.02us | 无收益（Gather 不是主因） |
| T 消融 | 跳过 3×uPad 标量建表 | 16.64us | 无收益（标量建表不是主因） |
| S 消融 | 跳过每步 `sInc/eInc.GetValue` | 17.48us | 无收益（UB 标量读不是主因） |
| 1BR 消融 | 只保留 FP32/INT32 一个模板分支（缩代码体） | 17.60us | 无收益（**ICache/代码体积假设也未证实**） |

**结论**：`Process ≈ 11us`（16.18−5.22）但**四个方向的局部消融都打不动**，且单次采集噪声约 ±1us（6%）。
结合 digest 的 `wait_ib_max = 5.31us`（指令缓冲/ICache 等待），最可能的解释是**大 kernel 的 ICache 抖动**占主导：

- 6 个 dtype×idx 模板实例化在同一个 `.o` 里，热点代码路径跨多个分支；
- 与 PRelu 的 launch 地板不同，这里的 4.3us 地板之上还有 ~5us 级别的取指等待。

**下一步要动就动结构**（不是微调）：
1. 按 route 拆 tilingKey / 抽小 kernel，降低单 kernel 代码体积（对标 ConcatD 的双 tilingKey 做法）；
2. 或针对 SMALL_S 单 batch 场景写一条"专用单趟"kernel（无循环、无路由分支）；
3. 在此之前不要再做局部 barrier/标量/Gather 的微调——本表已证伪。

---

## 四、结构重构轮 R-STRUCT（2026-12-09）

先用 `scripts/swarm/floor_ablation.sh` 把 V2 拆成三段（first5 口径）：

| case | 纯 launch | +Init | 全量 | Init | 主体 | 主体占比 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `t_10x1x5_s8` | 2.92 | 4.10 | **14.58** | 1.18 | 10.48 | 71.9% |
| `m_50x4x20_s16` | 2.82 | 3.90 | **114.33** | 1.08 | 110.43 | 96.6% |

**成本结构定量**（这一节比结论更重要，避免后续再猜）：

| 测点 | 结果 | 含义 |
| :--- | :--- | :--- |
| 跳过逐 t 的 `WriteAlphaRowToGm`（仅测时，精度必然 WA） | `14.58→14.24`、`114.33→111.36` | alpha 写回**只占 2.4~2.6%**，不是瓶颈 |
| 每 DP 格成本 | 小 case 62ns / 16KB case 16.7ns | 16.7ns ≈ 33 周期 / 33 个状态 → **指令发射受支配** |
| 每 t 指令数 | 22 条向量指令（3 Exp + 1 Ln + 3 Gather 是贵的那 7 条） | 便宜的 Compare/Select 只值 ~1.2%/条 |

### R1：窗口左边界用区间 Duplicate 取代 Compare+Select（**KEEP**）

`ProcessSmallSUbDp` 的 `[start, effEnd)` 剪枝掩码原是 `2×CompareScalar(idxVec)+2×Select`。
左边界 `[0,start)` 是起始于 0 的连续区间，可等价换成一条区间 `Duplicate`。

- **实测**：`t_10x1x5_s8` `14.58→14.23（−2.4%）`；`m_50x4x20_s16` `114.33→105.79（−7.5%）`；
  `opdev test` PASS（`neg_log_likelihood 0/1`、`log_alpha 0/170`）。
- **右边界没动，且必须不动**：`effEnd` 不是 32B 对齐，`Duplicate(dstA[effEnd], …)` 会让
  `Duplicate` 的起始地址非对齐 → kernel 异常 `ACL error 507035`（已实测踩到）。
- 决策：**本地 KEEP，未提交**（−2.4% 在官网 ±1.8 分噪声内，与其它题合并提交）。

### 已证伪/已定界（本轮新增）

- `[DEAD-END-03] 逐 t alpha 写回是瓶颈` —— 假设"T 次小 GM 写吃掉大头，应合并成一次突发搬运"。
  实测把写回整个删掉只快 2.4~2.6%，**该假设不成立**，不要为此重写 output 搬运。
- `[DEAD-END-04] 靠删便宜指令换大幅提速` —— Compare/Select/Duplicate 这类每条只值 ~1.2%，
  22 条里能安全删的合计 ≤4 条；真正的成本在 3×Exp + Ln + 3×Gather 这 7 条贵指令上，
  而它们由 logsumexp 语义决定，删不掉。
- **结论修正**：本题"主体占 72%"≠"72% 可优化"。按指令发射成本算，当前算法下的可压缩空间约 **5%**。

### 4.2 R2：logsumexp 全 -inf 保护改为「有限地板夹取」（**KEEP，官网 +0.90**）

原序列（每时间步）：
```cpp
CompareScalar(notNegInfMask, maxAlpha, negInf, NE);   // ①
Select(maxAlpha, notNegInfMask, maxAlpha, 0.0f);      // ② 把 -inf 夹到 0 防 NaN
... Sub/Exp/Ln/Add ...
Select(dstA, notNegInfMask, dstA, negInf);            // ③ 再还原成 -inf
```
改为：
```cpp
Maxs(maxAlpha, maxAlpha, FINITE_FLOOR);               // 一条替代 ①②，-3e38 为有限地板
... （③ 可删除：Sub(-inf-(-3e38))=-inf → Exp=0 → Ln(0)=-inf → 加回仍 -inf）...
```
**净省 2 条/t**（22 → 20），且不引入任何数据依赖分支。

**本地**（直调，单核 DP 路径——这是本地测量可信的场景）：

| case | R0 | R1 | **R1+R2** |
| :--- | ---: | ---: | ---: |
| `t_10x1x5_s8` | 14.58 | 14.23 | **13.44（−7.8%）** |
| `m_50x4x20_s16`（16KB） | 114.33 | 105.79 | **89.21（−22%）** |

`opdev test`：`log_alpha 0/170` PASS。

**线上（官网）**：

| 版本 | 分数 | 5 个可见用例 |
| :--- | ---: | :--- |
| R0（线上原版） | 27.25 | 14.11 / 10.41 / 10.15 / 12.29 / 12.18 |
| **R1+R2** | **28.15（+0.90）** | 12.80 / 10.04 / 9.69 / 11.59 / 11.51 |

**+0.90 超出同码噪声 ±0.22 ⇒ 真实收益。** 这是本轮唯一一个通过线上验证的正向改动。

**为什么它成功而前面的都失败**：CTC 的 DP 是**单核**路径，本地能直调、能测准；
MML 的多核在本地必崩（msprof 掩盖），PRelu 的提升只作用在不计分的展示用例上。
**⇒ 判据：只有当"本地直调可跑通 + 改动作用在计分量级"时，本地的百分比才可信。**

### 4.3 R3：删除冗余的右边界掩码（**KEEP，官网 +0.46**）

每个时间步原本还有 `CompareScalar(winEndMask, idxVec, effEnd, LT)` + `Select(dstA, winEndMask, ...)`。
但**[effEnd, activeAlign) 的状态不可达，且恒为 -inf**（`prevAlpha` 初始全 -inf；-inf 加有限 emit 仍 -inf；
shift 的越界槽本身就是 -inf 填充槽）——所以这两条是冗余的。

- 本地：`t_10x1x5_s8` 13.44→**13.17**；16KB case 89.21→**80.18（−10%）**；
- `opdev test`：`log_alpha 0/170` PASS；
- **线上：28.15 → 28.61（+0.46，超噪声）**。

### 4.4 CTC 三步累计（线上）

| 版本 | 官网分 | 每 t 向量指令数 |
| :--- | ---: | :--- |
| R0 | 27.25 | ~22 |
| R1（左边界区间 Duplicate） | —（与 R2 同批提交） | 21 |
| **R1+R2**（有限地板夹取） | **28.15（+0.90）** | 19 |
| **R1+R2+R3**（删右边界掩码） | **28.61（+1.36）** | **17** |

### 4.5 已实测：内层 `PipeBarrier<PIPE_V>` 不值（2026-12-09）

把内层 14 个 `PipeBarrier<PIPE_V>` 全部删除：`13.17→13.03`（−1.1%）、16KB `80.18→79.94`（−0.3%）。
**屏障本身很便宜**（与 MML 历史结论"少屏障 −1%"一致）。
⇒ 不要再在屏障上做文章；而且删屏障有正确性风险（已回退）。
## [20261209_070300_active_window_baseline] active_window_baseline `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T07:03:14Z`
- **代码版本**: git=`b12fa7f` | 7-file sha256=`6e3b20c84f65`
- **调优假说 / 单变量改动**: U193 narrow-window baseline before active-window tiling
- **输入用例**: `case_idx=8` (case_8)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `MIXED-OR-OVERHEAD`, MBU=0.12% (1.9/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 8" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_070300_active_window_baseline/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `64.9424` (min=62.94, max=68.16, cv=2.75%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `62.409` / `64.4104` / `67.649` (imbalance=`1.0503x`) | — |
| Dominant Pipe & Ratios | `Vector` (Scalar=`0.5776`, MTE2=`0.0344`, MTE3=`0.3007`, Vec=`0.6096`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- diagnosis=MIXED-OR-OVERHEAD, MBU=0.12% [1.9/1600.0 GB/s, shape_estimated] -> 混合或启动调度开销主导: 检查 blockDim 收敛、多核并行与流水重叠
- dominant_pipe=Vector (ratio=0.6096, Scalar=0.5776, MTE2=0.0344, MTE3=0.3007, Vec=0.6096)
- core_imbalance=1.0503x (balanced; AIV min/avg/max=62.409/64.4104/67.649 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_073048_active_window_candidate] active_window_candidate `[ACCEPTED]`

- **时间 (UTC)**: `2026-12-09T07:34:42Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Route 0 processes only 64-state tiles intersecting the reachable window
- **输入用例**: `case_idx=8` (case_8)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.1/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 8" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_073048_active_window_candidate/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `59.0` (min=56.82, max=63.62, cv=3.25%) | -9.15% (-5.9424 us, 1.1007x vs `20261209_070300_active_window_baseline`, effective_improvement) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `56.287` / `58.4602` / `63.066` (imbalance=`1.0788x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6712`, MTE2=`0.0384`, MTE3=`0.3303`, Vec=`0.5416`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:11.53%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.1/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6712): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6712, Scalar=0.6712, MTE2=0.0384, MTE3=0.3303, Vec=0.5416)
- core_imbalance=1.0788x (balanced; AIV min/avg/max=56.287/58.4602/63.066 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:11.53%>10.0%)`
- 决策状态 (`decision`): `ACCEPTED`

---

### 本轮裁决：U193 active-window 64-state tiles

- **根因修复**：Route 0 为 `la1Buf_` 分配 skipFlags，并在 `ComputeRoute0StateBytes` 中计入额外 `U_pad * sizeof(float)`；按 `[start, effEnd)` 仅处理命中的 64-state tile。
- **正确性 / 安全**：`opdev test CtcLossV2` 官方样例 PASS（NLL `0/1`、log_alpha `0/170` mismatch）；官方样例 memcheck 与自定义 U=193 case memcheck 均无错误。自定义 case golden `PREC_OK`，相对误差 `6.815e-05`。
- **UT 限制**：`opdev ut CtcLossV2` 因远端缺少 `nlohmann/json.hpp` 配置失败，未执行 UT；本轮 Host tiling 已通过远端编译并由 U=193 真机用例实际覆盖。
- **同口径性能**：基线 `64.9424 us`；候选两次为 `59.000 us`、`58.932 us`，分别改善 `9.15%`、`9.25%`；第二次采集为 `VALID`，CV `3.20%`。
- **决策**：保留为本专项 case 的有效候选；尚未完成隐藏/全量用例矩阵及官网复测，不据此宣称官网分数提升，也不更新 SCOREBOARD。
## [20261209_073552_active_window_candidate_repeat] active_window_candidate_repeat `[ACCEPTED]`

- **时间 (UTC)**: `2026-12-09T07:39:45Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Route 0 processes only 64-state tiles intersecting the reachable window (repeat capture)
- **输入用例**: `case_idx=8` (case_8)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.1/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 8" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_073552_active_window_candidate_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `58.932` (min=56.8, max=62.52, cv=3.2%) | -9.25% (-6.0104 us, 1.102x vs `20261209_070300_active_window_baseline`, effective_improvement) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `56.272` / `58.3984` / `62.038` (imbalance=`1.0623x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6731`, MTE2=`0.0386`, MTE3=`0.3321`, Vec=`0.5422`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.1/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6731): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6731, Scalar=0.6731, MTE2=0.0386, MTE3=0.3321, Vec=0.5422)
- core_imbalance=1.0623x (balanced; AIV min/avg/max=56.272/58.3984/62.038 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1`
- 决策状态 (`decision`): `ACCEPTED`

---
## [20261209_080138_active_window_suite_base] active_window_suite_base `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:01:54Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=0` (case_0)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.67/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 0" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080138_active_window_suite_base/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `22.5976` (min=21.04, max=27.38, cv=6.8%) | +39.66% (+6.4176 us, 0.716x vs `20261204_160804_baseline`, effective_regression) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `20.489` / `22.0748` / `26.823` (imbalance=`1.2151x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.641`, MTE2=`0.0621`, MTE3=`0.2684`, Vec=`0.4362`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:28.06%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.67/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.641): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.641, Scalar=0.641, MTE2=0.0621, MTE3=0.2684, Vec=0.4362)
- core_imbalance=1.2151x (skewed>=1.20; AIV min/avg/max=20.489/22.0748/26.823 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:28.06%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080154_active_window_suite_base] active_window_suite_base `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:02:10Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=1` (case_1)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.67/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 1" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080154_active_window_suite_base/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `24.9264` (min=23.3, max=29.78, cv=6.42%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `22.769` / `24.3974` / `29.235` (imbalance=`1.1983x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6585`, MTE2=`0.0558`, MTE3=`0.2677`, Vec=`0.4253`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:26.0%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.67/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6585): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6585, Scalar=0.6585, MTE2=0.0558, MTE3=0.2677, Vec=0.4253)
- core_imbalance=1.1983x (balanced; AIV min/avg/max=22.769/24.3974/29.235 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:26.0%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080210_active_window_suite_base] active_window_suite_base `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:02:26Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=2` (case_2)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.09% (1.42/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 2" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080210_active_window_suite_base/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `39.8776` (min=38.18, max=44.34, cv=4.06%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `37.661` / `39.3447` / `43.849` (imbalance=`1.1145x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6534`, MTE2=`0.0414`, MTE3=`0.336`, Vec=`0.5238`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:15.45%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.09% [1.42/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6534): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6534, Scalar=0.6534, MTE2=0.0414, MTE3=0.336, Vec=0.5238)
- core_imbalance=1.1145x (balanced; AIV min/avg/max=37.661/39.3447/43.849 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:15.45%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080710_active_window_suite_base_r2] active_window_suite_base_r2 `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:07:25Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=0` (case_0)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.66/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 0" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080710_active_window_suite_base_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `22.7784` (min=21.16, max=26.82, cv=6.46%) | +40.78% (+6.5984 us, 0.7103x vs `20261204_160804_baseline`, effective_regression) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `20.668` / `22.2446` / `26.294` (imbalance=`1.182x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.636`, MTE2=`0.0612`, MTE3=`0.2684`, Vec=`0.4327`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:24.85%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.66/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.636): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.636, Scalar=0.636, MTE2=0.0612, MTE3=0.2684, Vec=0.4327)
- core_imbalance=1.182x (balanced; AIV min/avg/max=20.668/22.2446/26.294 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:24.85%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080725_active_window_suite_base_r2] active_window_suite_base_r2 `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:07:39Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=1` (case_1)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.66/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 1" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080725_active_window_suite_base_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `25.224` (min=23.54, max=29.5, cv=6.16%) | +1.19% (+0.2976 us, 0.9882x vs `20261209_080154_active_window_suite_base`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `22.972` / `24.6885` / `29.021` (imbalance=`1.1755x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6519`, MTE2=`0.055`, MTE3=`0.2641`, Vec=`0.4202`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:23.63%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.66/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6519): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6519, Scalar=0.6519, MTE2=0.055, MTE3=0.2641, Vec=0.4202)
- core_imbalance=1.1755x (balanced; AIV min/avg/max=22.972/24.6885/29.021 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:23.63%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080739_active_window_suite_base_r2] active_window_suite_base_r2 `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:07:55Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=2` (case_2)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.09% (1.41/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 2" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080739_active_window_suite_base_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `39.924` (min=38.16, max=44.28, cv=4.1%) | +0.12% (+0.0464 us, 0.9988x vs `20261209_080210_active_window_suite_base`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `37.634` / `39.4104` / `43.804` (imbalance=`1.1115x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6539`, MTE2=`0.0409`, MTE3=`0.3368`, Vec=`0.523`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:15.33%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.09% [1.41/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6539): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6539, Scalar=0.6539, MTE2=0.0409, MTE3=0.3368, Vec=0.523)
- core_imbalance=1.1115x (balanced; AIV min/avg/max=37.634/39.4104/43.804 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:15.33%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080755_active_window_suite_base_r2] active_window_suite_base_r2 `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:08:09Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=3` (case_3)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.1% (1.59/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 3" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080755_active_window_suite_base_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `54.4712` (min=52.6, max=59.14, cv=3.22%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `52.063` / `53.9342` / `58.604` (imbalance=`1.0866x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6543`, MTE2=`0.0359`, MTE3=`0.3468`, Vec=`0.582`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:12.01%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.1% [1.59/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6543): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6543, Scalar=0.6543, MTE2=0.0359, MTE3=0.3468, Vec=0.582)
- core_imbalance=1.0866x (balanced; AIV min/avg/max=52.063/53.9342/58.604 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:12.01%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_080809_active_window_suite_base_r2] active_window_suite_base_r2 `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:08:25Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=4` (case_4)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.11/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 4" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_080809_active_window_suite_base_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `58.7392` (min=56.64, max=62.96, cv=3.15%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `56.146` / `58.2118` / `62.384` (imbalance=`1.0717x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6719`, MTE2=`0.0376`, MTE3=`0.3344`, Vec=`0.5439`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:10.76%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.11/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6719): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6719, Scalar=0.6719, MTE2=0.0376, MTE3=0.3344, Vec=0.5439)
- core_imbalance=1.0717x (balanced; AIV min/avg/max=56.146/58.2118/62.384 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:10.76%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
### [Suite Summary: active_window_suite_base_r2] (20261209_080825 UTC)
- **用例数**: `5` (有效 `5`, 无效 `0`, 降频 `0`) | **Geomean 耗时**: `37.4225 us` | **Effective Geomean (`legacy_jitter_v1`)**: `0.7103x` (`eff=1`, `jitter=2`, `+0/-1`) | **全集 Geomean**: `0.8884x` | **最差波动**: `40.78%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `0` | `case_0` | `22.7784` | `40.78%` | `0.7103x` | `effective_regression` | `SCALAR-BOUND (0.04%)` | `1.182x` |
| `1` | `case_1` | `25.224` | `1.19%` | `0.9882x` | `jitter_no_effect` | `SCALAR-BOUND (0.04%)` | `1.1755x` |
| `2` | `case_2` | `39.924` | `0.12%` | `0.9988x` | `jitter_no_effect` | `SCALAR-BOUND (0.09%)` | `1.1115x` |
| `3` | `case_3` | `54.4712` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.1%)` | `1.0866x` |
| `4` | `case_4` | `58.7392` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.13%)` | `1.0717x` |

---

> **[DECISION: INVALID]** runs=`20261209_080138_active_window_suite_base, 20261209_080154_active_window_suite_base, 20261209_080210_active_window_suite_base` | label=`active_window_suite_base` | hypothesis=`N/A` | reason=`Incomplete suite: SSH tunnel closed after cases 0-2; legacy case indices overlap other shapes.`

> **[DECISION: INVALID]** runs=`20261209_080710_active_window_suite_base_r2, 20261209_080725_active_window_suite_base_r2, 20261209_080739_active_window_suite_base_r2, 20261209_080755_active_window_suite_base_r2, 20261209_080809_active_window_suite_base_r2` | label=`active_window_suite_base_r2` | hypothesis=`N/A` | reason=`Durations are real, but case indices 0-4 reused legacy sample indices with different shapes; suite deltas are not comparable.`
## [20261209_081310_active_window_suite_baseline] active_window_suite_baseline `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:13:24Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=100` (case_100)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.66/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 100" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081310_active_window_suite_baseline/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `23.0808` (min=21.5, max=27.18, cv=6.38%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `20.996` / `22.5527` / `26.606` (imbalance=`1.1797x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.629`, MTE2=`0.0608`, MTE3=`0.2662`, Vec=`0.4266`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:24.61%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.66/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.629): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.629, Scalar=0.629, MTE2=0.0608, MTE3=0.2662, Vec=0.4266)
- core_imbalance=1.1797x (balanced; AIV min/avg/max=20.996/22.5527/26.606 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:24.61%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_081324_active_window_suite_baseline] active_window_suite_baseline `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:13:39Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=101` (case_101)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.66/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 101" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081324_active_window_suite_baseline/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `25.0568` (min=23.4, max=29.42, cv=6.3%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `22.863` / `24.5231` / `28.936` (imbalance=`1.1799x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6534`, MTE2=`0.0555`, MTE3=`0.2654`, Vec=`0.4232`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:24.03%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.66/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6534): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6534, Scalar=0.6534, MTE2=0.0555, MTE3=0.2654, Vec=0.4232)
- core_imbalance=1.1799x (balanced; AIV min/avg/max=22.863/24.5231/28.936 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:24.03%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_081339_active_window_suite_baseline] active_window_suite_baseline `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:13:54Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=102` (case_102)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.09% (1.42/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 102" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081339_active_window_suite_baseline/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `39.7432` (min=37.88, max=43.74, cv=4.05%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `37.359` / `39.219` / `43.208` (imbalance=`1.1017x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6568`, MTE2=`0.041`, MTE3=`0.3395`, Vec=`0.5256`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:14.74%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.09% [1.42/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6568): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6568, Scalar=0.6568, MTE2=0.041, MTE3=0.3395, Vec=0.5256)
- core_imbalance=1.1017x (balanced; AIV min/avg/max=37.359/39.219/43.208 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:14.74%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_081354_active_window_suite_baseline] active_window_suite_baseline `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:14:09Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=103` (case_103)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.1% (1.58/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 103" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081354_active_window_suite_baseline/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `54.6952` (min=52.82, max=58.96, cv=3.06%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `52.346` / `54.1578` / `58.432` (imbalance=`1.0789x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6529`, MTE2=`0.0353`, MTE3=`0.3449`, Vec=`0.5798`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:11.23%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.1% [1.58/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6529): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6529, Scalar=0.6529, MTE2=0.0353, MTE3=0.3449, Vec=0.5798)
- core_imbalance=1.0789x (balanced; AIV min/avg/max=52.346/54.1578/58.432 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:11.23%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
## [20261209_081409_active_window_suite_baseline] active_window_suite_baseline `[BASELINE]`

- **时间 (UTC)**: `2026-12-09T08:14:24Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: N/A
- **输入用例**: `case_idx=104` (case_104)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.09/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 104" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081409_active_window_suite_baseline/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `59.06` (min=56.88, max=63.04, cv=3.17%) | N/A (baseline) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `56.364` / `58.5218` / `62.514` (imbalance=`1.0682x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6695`, MTE2=`0.0392`, MTE3=`0.3323`, Vec=`0.5411`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:10.43%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.09/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6695): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6695, Scalar=0.6695, MTE2=0.0392, MTE3=0.3323, Vec=0.5411)
- core_imbalance=1.0682x (balanced; AIV min/avg/max=56.364/58.5218/62.514 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:10.43%>10.0%)`
- 决策状态 (`decision`): `BASELINE`

---
### [Suite Summary: active_window_suite_baseline] (20261209_081424 UTC)
- **用例数**: `5` (有效 `5`, 无效 `0`, 降频 `0`) | **Geomean 耗时**: `37.5091 us` | **Effective Geomean (`legacy_jitter_v1`)**: `Nonex` (`eff=0`, `jitter=0`, `+0/-0`) | **全集 Geomean**: `Nonex` | **最差波动**: `None%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `100` | `case_100` | `23.0808` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.04%)` | `1.1797x` |
| `101` | `case_101` | `25.0568` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.04%)` | `1.1799x` |
| `102` | `case_102` | `39.7432` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.09%)` | `1.1017x` |
| `103` | `case_103` | `54.6952` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.1%)` | `1.0789x` |
| `104` | `case_104` | `59.06` | `None%` | `Nonex` | `invalid` | `SCALAR-BOUND (0.13%)` | `1.0682x` |

---
## [20261209_081937_active_window_suite_repeat] active_window_suite_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:19:54Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Same-code repeat to validate baseline stability
- **输入用例**: `case_idx=100` (case_100)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.66/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 100" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081937_active_window_suite_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `22.812` (min=21.26, max=26.92, cv=6.62%) | -1.16% (-0.2688 us, 1.0118x vs `20261209_081310_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `20.731` / `22.2912` / `26.437` (imbalance=`1.186x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6342`, MTE2=`0.0617`, MTE3=`0.2701`, Vec=`0.4318`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:24.81%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.66/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6342): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6342, Scalar=0.6342, MTE2=0.0617, MTE3=0.2701, Vec=0.4318)
- core_imbalance=1.186x (balanced; AIV min/avg/max=20.731/22.2912/26.437 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:24.81%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_081954_active_window_suite_repeat] active_window_suite_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:20:09Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Same-code repeat to validate baseline stability
- **输入用例**: `case_idx=101` (case_101)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.66/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 101" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_081954_active_window_suite_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `25.0736` (min=23.36, max=29.54, cv=6.4%) | +0.07% (+0.0168 us, 0.9993x vs `20261209_081324_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `22.852` / `24.5317` / `28.958` (imbalance=`1.1804x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6533`, MTE2=`0.0566`, MTE3=`0.2649`, Vec=`0.4229`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:24.65%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.66/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6533): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6533, Scalar=0.6533, MTE2=0.0566, MTE3=0.2649, Vec=0.4229)
- core_imbalance=1.1804x (balanced; AIV min/avg/max=22.852/24.5317/28.958 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:24.65%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_082009_active_window_suite_repeat] active_window_suite_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:20:25Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Same-code repeat to validate baseline stability
- **输入用例**: `case_idx=102` (case_102)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.09% (1.42/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 102" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_082009_active_window_suite_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `39.8296` (min=38.14, max=44.06, cv=4.03%) | +0.22% (+0.0864 us, 0.9978x vs `20261209_081339_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `37.587` / `39.3061` / `43.497` (imbalance=`1.1066x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6572`, MTE2=`0.0399`, MTE3=`0.3394`, Vec=`0.5243`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:14.86%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.09% [1.42/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6572): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6572, Scalar=0.6572, MTE2=0.0399, MTE3=0.3394, Vec=0.5243)
- core_imbalance=1.1066x (balanced; AIV min/avg/max=37.587/39.3061/43.497 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:14.86%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_082025_active_window_suite_repeat] active_window_suite_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:20:40Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Same-code repeat to validate baseline stability
- **输入用例**: `case_idx=103` (case_103)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.1% (1.59/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 103" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_082025_active_window_suite_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `54.5952` (min=52.84, max=59.2, cv=3.0%) | -0.18% (-0.1 us, 1.0018x vs `20261209_081354_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `52.317` / `54.0661` / `58.626` (imbalance=`1.0843x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6538`, MTE2=`0.0346`, MTE3=`0.3461`, Vec=`0.5807`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:11.65%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.1% [1.59/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6538): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6538, Scalar=0.6538, MTE2=0.0346, MTE3=0.3461, Vec=0.5807)
- core_imbalance=1.0843x (balanced; AIV min/avg/max=52.317/54.0661/58.626 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:11.65%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_082040_active_window_suite_repeat] active_window_suite_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:20:56Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`4f681ba9b056`
- **调优假说 / 单变量改动**: Same-code repeat to validate baseline stability
- **输入用例**: `case_idx=104` (case_104)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.1/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 104" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_082040_active_window_suite_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `58.8776` (min=56.76, max=63.06, cv=3.2%) | -0.31% (-0.1824 us, 1.0031x vs `20261209_081409_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `56.254` / `58.3425` / `62.569` (imbalance=`1.0724x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6709`, MTE2=`0.0381`, MTE3=`0.3327`, Vec=`0.5428`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:10.7%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.1/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6709): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6709, Scalar=0.6709, MTE2=0.0381, MTE3=0.3327, Vec=0.5428)
- core_imbalance=1.0724x (balanced; AIV min/avg/max=56.254/58.3425/62.569 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pending`
- 适用范围 (`scope`): `pending`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:10.7%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
### [Suite Summary: active_window_suite_repeat] (20261209_082056 UTC)
- **用例数**: `5` (有效 `5`, 无效 `0`, 降频 `0`) | **Geomean 耗时**: `37.4057 us` | **Effective Geomean (`legacy_jitter_v1`)**: `Nonex` (`eff=0`, `jitter=5`, `+0/-0`) | **全集 Geomean**: `1.0027x` | **最差波动**: `0.22%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `100` | `case_100` | `22.812` | `-1.16%` | `1.0118x` | `jitter_no_effect` | `SCALAR-BOUND (0.04%)` | `1.186x` |
| `101` | `case_101` | `25.0736` | `0.07%` | `0.9993x` | `jitter_no_effect` | `SCALAR-BOUND (0.04%)` | `1.1804x` |
| `102` | `case_102` | `39.8296` | `0.22%` | `0.9978x` | `jitter_no_effect` | `SCALAR-BOUND (0.09%)` | `1.1066x` |
| `103` | `case_103` | `54.5952` | `-0.18%` | `1.0018x` | `jitter_no_effect` | `SCALAR-BOUND (0.1%)` | `1.0843x` |
| `104` | `case_104` | `58.8776` | `-0.31%` | `1.0031x` | `jitter_no_effect` | `SCALAR-BOUND (0.13%)` | `1.0724x` |

---
## [20261209_083741_tpipe_storage_r2] tpipe_storage_r2 `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:37:56Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Move TPipe ownership from CtcLossV2 member to kernel-entry local
- **输入用例**: `case_idx=100` (case_100)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.69/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 100" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_083741_tpipe_storage_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `22.0136` (min=20.4, max=25.74, cv=6.53%) | -4.62% (-1.0672 us, 1.0485x vs `20261209_081310_active_window_suite_baseline`, effective_improvement) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `19.878` / `21.4881` / `25.168` (imbalance=`1.1713x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6319`, MTE2=`0.0649`, MTE3=`0.2774`, Vec=`0.4478`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:24.26%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.69/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6319): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6319, Scalar=0.6319, MTE2=0.0649, MTE3=0.2774, Vec=0.4478)
- core_imbalance=1.1713x (balanced; AIV min/avg/max=19.878/21.4881/25.168 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:24.26%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_083756_tpipe_storage_r2] tpipe_storage_r2 `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:38:10Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Move TPipe ownership from CtcLossV2 member to kernel-entry local
- **输入用例**: `case_idx=101` (case_101)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.67/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 101" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_083756_tpipe_storage_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `24.6784` (min=23.08, max=27.8, cv=5.71%) | -1.51% (-0.3784 us, 1.0153x vs `20261209_081324_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `22.585` / `24.1456` / `27.317` (imbalance=`1.1313x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6459`, MTE2=`0.0564`, MTE3=`0.2752`, Vec=`0.4294`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:19.13%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.67/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6459): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6459, Scalar=0.6459, MTE2=0.0564, MTE3=0.2752, Vec=0.4294)
- core_imbalance=1.1313x (balanced; AIV min/avg/max=22.585/24.1456/27.317 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:19.13%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_083810_tpipe_storage_r2] tpipe_storage_r2 `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:38:25Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Move TPipe ownership from CtcLossV2 member to kernel-entry local
- **输入用例**: `case_idx=102` (case_102)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.09% (1.44/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 102" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_083810_tpipe_storage_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `39.108` (min=37.38, max=42.82, cv=4.07%) | -1.6% (-0.6352 us, 1.0162x vs `20261209_081339_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `36.907` / `38.5825` / `42.297` (imbalance=`1.0963x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6376`, MTE2=`0.0421`, MTE3=`0.342`, Vec=`0.534`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:13.91%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.09% [1.44/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6376): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6376, Scalar=0.6376, MTE2=0.0421, MTE3=0.342, Vec=0.534)
- core_imbalance=1.0963x (balanced; AIV min/avg/max=36.907/38.5825/42.297 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:13.91%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_083825_tpipe_storage_r2] tpipe_storage_r2 `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:38:41Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Move TPipe ownership from CtcLossV2 member to kernel-entry local
- **输入用例**: `case_idx=103` (case_103)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.1% (1.62/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 103" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_083825_tpipe_storage_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `53.532` (min=51.58, max=57.2, cv=3.16%) | -2.13% (-1.1632 us, 1.0217x vs `20261209_081354_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `51.096` / `53.0004` / `56.685` (imbalance=`1.0695x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6383`, MTE2=`0.036`, MTE3=`0.3515`, Vec=`0.5924`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:10.5%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.1% [1.62/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6383): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6383, Scalar=0.6383, MTE2=0.036, MTE3=0.3515, Vec=0.5924)
- core_imbalance=1.0695x (balanced; AIV min/avg/max=51.096/53.0004/56.685 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:10.5%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_083841_tpipe_storage_r2] tpipe_storage_r2 `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:38:56Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Move TPipe ownership from CtcLossV2 member to kernel-entry local
- **输入用例**: `case_idx=104` (case_104)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.15/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 104" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_083841_tpipe_storage_r2/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `57.4888` (min=55.36, max=61.66, cv=3.22%) | -2.66% (-1.5712 us, 1.0273x vs `20261209_081409_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `54.861` / `56.9505` / `61.129` (imbalance=`1.0734x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6549`, MTE2=`0.0388`, MTE3=`0.3404`, Vec=`0.5561`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:10.96%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.15/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6549): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6549, Scalar=0.6549, MTE2=0.0388, MTE3=0.3404, Vec=0.5561)
- core_imbalance=1.0734x (balanced; AIV min/avg/max=54.861/56.9505/61.129 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:10.96%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
### [Suite Summary: tpipe_storage_r2] (20261209_083856 UTC)
- **用例数**: `5` (有效 `5`, 无效 `0`, 降频 `0`) | **Geomean 耗时**: `36.5674 us` | **Effective Geomean (`legacy_jitter_v1`)**: `1.0485x` (`eff=1`, `jitter=4`, `+1/-0`) | **全集 Geomean**: `1.0257x` | **最差波动**: `-1.51%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `100` | `case_100` | `22.0136` | `-4.62%` | `1.0485x` | `effective_improvement` | `SCALAR-BOUND (0.04%)` | `1.1713x` |
| `101` | `case_101` | `24.6784` | `-1.51%` | `1.0153x` | `jitter_no_effect` | `SCALAR-BOUND (0.04%)` | `1.1313x` |
| `102` | `case_102` | `39.108` | `-1.6%` | `1.0162x` | `jitter_no_effect` | `SCALAR-BOUND (0.09%)` | `1.0963x` |
| `103` | `case_103` | `53.532` | `-2.13%` | `1.0217x` | `jitter_no_effect` | `SCALAR-BOUND (0.1%)` | `1.0695x` |
| `104` | `case_104` | `57.4888` | `-2.66%` | `1.0273x` | `jitter_no_effect` | `SCALAR-BOUND (0.13%)` | `1.0734x` |

---
## [20261209_084244_tpipe_storage_r2_repeat] tpipe_storage_r2_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:42:59Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Repeat unchanged TPipe ownership experiment to test reproducibility
- **输入用例**: `case_idx=100` (case_100)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.68/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 100" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_084244_tpipe_storage_r2_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `22.112` (min=20.44, max=25.56, cv=6.3%) | -4.2% (-0.9688 us, 1.0438x vs `20261209_081310_active_window_suite_baseline`, effective_improvement) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `19.917` / `21.5737` / `25.072` (imbalance=`1.1622x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6312`, MTE2=`0.0642`, MTE3=`0.2732`, Vec=`0.4459`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:23.15%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.68/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6312): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6312, Scalar=0.6312, MTE2=0.0642, MTE3=0.2732, Vec=0.4459)
- core_imbalance=1.1622x (balanced; AIV min/avg/max=19.917/21.5737/25.072 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:23.15%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_084259_tpipe_storage_r2_repeat] tpipe_storage_r2_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:43:14Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Repeat unchanged TPipe ownership experiment to test reproducibility
- **输入用例**: `case_idx=101` (case_101)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.04% (0.68/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 101" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_084259_tpipe_storage_r2_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `24.6696` (min=22.92, max=28.0, cv=5.94%) | -1.55% (-0.3872 us, 1.0157x vs `20261209_081324_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `22.452` / `24.1426` / `27.461` (imbalance=`1.1374x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6454`, MTE2=`0.0561`, MTE3=`0.2691`, Vec=`0.4296`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:20.59%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.04% [0.68/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6454): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6454, Scalar=0.6454, MTE2=0.0561, MTE3=0.2691, Vec=0.4296)
- core_imbalance=1.1374x (balanced; AIV min/avg/max=22.452/24.1426/27.461 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:20.59%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_084314_tpipe_storage_r2_repeat] tpipe_storage_r2_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:43:29Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Repeat unchanged TPipe ownership experiment to test reproducibility
- **输入用例**: `case_idx=102` (case_102)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.09% (1.45/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 102" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_084314_tpipe_storage_r2_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `38.9224` (min=37.26, max=42.44, cv=3.99%) | -2.07% (-0.8208 us, 1.0211x vs `20261209_081339_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `36.762` / `38.3898` / `41.917` (imbalance=`1.0919x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.638`, MTE2=`0.0422`, MTE3=`0.3445`, Vec=`0.5367`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:13.31%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.09% [1.45/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.638): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.638, Scalar=0.638, MTE2=0.0422, MTE3=0.3445, Vec=0.5367)
- core_imbalance=1.0919x (balanced; AIV min/avg/max=36.762/38.3898/41.917 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:13.31%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_084329_tpipe_storage_r2_repeat] tpipe_storage_r2_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:43:44Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Repeat unchanged TPipe ownership experiment to test reproducibility
- **输入用例**: `case_idx=103` (case_103)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.1% (1.62/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 103" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_084329_tpipe_storage_r2_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `53.6344` (min=51.86, max=57.42, cv=3.07%) | -1.94% (-1.0608 us, 1.0198x vs `20261209_081354_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `51.378` / `53.1119` / `56.942` (imbalance=`1.0721x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6371`, MTE2=`0.0354`, MTE3=`0.3513`, Vec=`0.5911`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:10.37%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.1% [1.62/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6371): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6371, Scalar=0.6371, MTE2=0.0354, MTE3=0.3513, Vec=0.5911)
- core_imbalance=1.0721x (balanced; AIV min/avg/max=51.378/53.1119/56.942 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:10.37%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
## [20261209_084344_tpipe_storage_r2_repeat] tpipe_storage_r2_repeat `[EXPERIMENT]`

- **时间 (UTC)**: `2026-12-09T08:43:59Z`
- **代码版本**: git=`b12fa7f-dirty` | 7-file sha256=`67426ae0e3b0`
- **调优假说 / 单变量改动**: Repeat unchanged TPipe ownership experiment to test reproducibility
- **输入用例**: `case_idx=104` (case_104)
- **软硬件环境**: SoC=`910B3` | CANN=`9.1.0` | Freq=`None`/`None` MHz
- **预热 / 测量次数**: warmup=`5` | launch_count=`1` (samples=`25`)
- **理论 Roofline 对齐**: N/A | **自动诊断**: `SCALAR-BOUND`, MBU=0.13% (2.15/1600.0 GB/s)
- **编译命令**: `bash build.sh -c ascend910b -j8`
- **运行命令**: `msprof --output=/tmp/opdev_rec_CtcLossV2 --application="/tmp/opdev_bench_CtcLossV2/bench 0 104" --aic-metrics=PipeUtilization`
- **关键性能文件**:
  - `record.json`: `/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend/CtcLossV2/perf_records/20261209_084344_tpipe_storage_r2_repeat/record.json`
  - `OpBasicInfo.csv`: `None`
  - `PipeUtilization.csv`: `None`
  - `Memory.csv`: `None`

| 指标 | 实测值 | 基线对比 |
| :--- | :--- | :--- |
| Task Duration (us) | `57.4664` (min=55.22, max=62.56, cv=3.51%) | -2.7% (-1.5936 us, 1.0277x vs `20261209_081409_active_window_suite_baseline`, jitter_no_effect) |
| Block Dim | `1` | — |
| AIV Time min / avg / max (us) | `54.699` / `56.9334` / `61.986` (imbalance=`1.0887x`) | — |
| Dominant Pipe & Ratios | `Scalar` (Scalar=`0.6539`, MTE2=`0.0392`, MTE3=`0.3411`, Vec=`0.5563`) | — |
| Wait / Stall Intervals (us) | scalar_wait_max=`None`, mte2_stall_max=`None`, mte3_stall_max=`None`, vec_stall_max=`None` | — |
| Data Volume (KB) & BW (GB/s) | GM->UB=`None` (`None` GB/s), UB->GM=`None` (`None` GB/s), Main R/W=`None`/`None` | — |

**瓶颈证据**:
- capture_gate=WARN (high_spread:12.77%>10.0%)
- diagnosis=SCALAR-BOUND, MBU=0.13% [2.15/1600.0 GB/s, shape_estimated] -> Scalar 主导 (ratio=0.6539): 消除循环除法/取模与栈清零，按 tilingKey 拆冷热路径或收敛小 Shape blockDim
- dominant_pipe=Scalar (ratio=0.6539, Scalar=0.6539, MTE2=0.0392, MTE3=0.3411, Vec=0.5563)
- core_imbalance=1.0887x (balanced; AIV min/avg/max=54.699/56.9334/61.986 us across 25 rows, block_dim=1)

**零退化门禁 (Zero-Regression Gate)**:
- 精度 (`accuracy`): `pass`
- 适用范围 (`scope`): `pass`
- 性能稳定性 (`stability`): `warmup=5,launches=1; WARN(high_spread:12.77%>10.0%)`
- 决策状态 (`decision`): `EXPERIMENT`

---
### [Suite Summary: tpipe_storage_r2_repeat] (20261209_084400 UTC)
- **用例数**: `5` (有效 `5`, 无效 `0`, 降频 `0`) | **Geomean 耗时**: `36.5737 us` | **Effective Geomean (`legacy_jitter_v1`)**: `1.0438x` (`eff=1`, `jitter=4`, `+1/-0`) | **全集 Geomean**: `1.0256x` | **最差波动**: `-1.55%`

| Case | 描述 | Duration (us) | Delta% | Speedup | Effect | Diag (MBU%) | Imbalance |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `100` | `case_100` | `22.112` | `-4.2%` | `1.0438x` | `effective_improvement` | `SCALAR-BOUND (0.04%)` | `1.1622x` |
| `101` | `case_101` | `24.6696` | `-1.55%` | `1.0157x` | `jitter_no_effect` | `SCALAR-BOUND (0.04%)` | `1.1374x` |
| `102` | `case_102` | `38.9224` | `-2.07%` | `1.0211x` | `jitter_no_effect` | `SCALAR-BOUND (0.09%)` | `1.0919x` |
| `103` | `case_103` | `53.6344` | `-1.94%` | `1.0198x` | `jitter_no_effect` | `SCALAR-BOUND (0.1%)` | `1.0721x` |
| `104` | `case_104` | `57.4664` | `-2.7%` | `1.0277x` | `jitter_no_effect` | `SCALAR-BOUND (0.13%)` | `1.0887x` |

---

### TPipe ownership experiment — `20261209T162404_tpipe-storage-r2`

- **单变量**：将 `TPipe` 从 `CtcLossV2` 成员移至 kernel 入口；递推、Tiling、缓冲大小与同步均未改。
- **正确性 / 安全**：官方样例 PASS；5 个 oracle case 全部 `PREC_OK`；官方样例和 5 个自定义 case 的 `mssanitizer memcheck` 均无错误。
- **性能复测**：两次相同索引 suite 均为 5/5 有效、0 退化。U=61 分别改善 `4.62%` / `4.20%`，超过 3% 抖动阈值；其余 4/5 case 均在 jitter 内。全集 Geomean 改善 `2.56%–2.57%`。
- **采集限制**：两次 suite 均有 `high_spread` 警告；保留为有限候选，不据此宣称广泛提速或官网得分提升。
- **决策**：本地复测后曾暂记 `KEEP`；官网回执后更正为 `REVERTED`。仅撤回 TPipe 所有权变更，恢复至本轮开始前的实现；此前 active-window 与 Route 0 `la1Buf_` 修正保留。

### 官网反馈 — TPipe-R2（2026-12-09 17:06:56）

- **判题**：Pass，Rank `448`，得分 `27.85`；此前 `28.61`（2026-12-09 06:12:02），下降 `0.76` 分（`-2.66%`）。
- **展示用例耗时**：`12.97 / 9.90 / 10.02 / 11.56 / 11.50 us`；截图中的 TBest 为 `4.13 / 3.82 / 3.70 / 4.12 / 4.00 us`。
- **处置**：已撤回 TPipe 单变量并保留既有 active-window 代码。官网得分说明本地 suite 的小幅收益没有泛化到隐藏用例；当前 SCOREBOARD 仍保留历史最高 `28.61`，新提交记录见 `.swarm/scores.jsonl`。

---

## 七、P 组同口径 A/B 与 B（行标量 max）实测（2026-12-09 晚）

> 方法：同一 harness（`.swarm/bench_src/bench_ctc.cpp`，`first5` = 前 5 次 launch 均值），同一次开机内做单变量回退/加入，每版 ≥2 次采集。
> 采集器缺陷（已修）：`scripts/swarm/matrix_bench_run.sh` 原先在远端 `tar` 失败时会静默 `scp` 上一次的旧 tgz，导致第一次 A/B 拿到过期数据；现改为「先删旧包 + 打包失败即退出」。

### 7.1 P1+P2（双长度合并搬运 / t=0 整行搬入）→ REVERTED

| 版本 | idx0 `t_10x1x5_s8` | idx1 `t_10x1x5_s2` | idx3 `m_50x4x20_s16` | idx4 `l_100x8x50_s32` |
| :--- | ---: | ---: | ---: | ---: |
| P 前基线 | 13.72 / 14.20 | **12.88 / 12.92** | 96.66 | 522.74 |
| P1+P2 | 13.79 / 13.83 / 13.99 / 13.59 | 13.64 / 13.15 | 96.38 | 519.44 |
| Δ | ≈0（噪声） | **+3.9%** | −0.3% | −0.6% |

- 交接里的「−5%」以历史 R0 `14.58` 为分母，不是同 harness 对照；同口径下无收益且 idx1 变慢。
- 正确性证据（回退前已全绿）：`opdev test` PASS（`nll 0/1`、`log_alpha 0/170`）；`mssanitizer --tool=memcheck` 在 idx 0/1/3/4（各 25 launch）与官方样例均 `No error detected`。
- 未覆盖：`ProcessLargeSGmChunk`（Route 1）需 `S>1024 且 T≥S`，bench 形状不可达；P1 该调用点已一并回退，无遗留。

### 7.2 A 消融：前导残余 ≈1.0us

| 版本 | idx0 |
| :--- | ---: |
| P1+P2（含前导） | 13.79–13.99 |
| A 消融（4 个前导 copy 短路 + `t_i/s_i` 写死） | **12.81** |

⇒ 前导总成本 ≈1.0us；P1/P2 只覆盖其中两次搬运，未触及主因（启动顺序/同步链）。

### 7.3 B：行标量 max 快路径 → DEAD-END-09

| 版本 | idx0 | idx1 | idx3 | idx4 |
| :--- | ---: | ---: | ---: | ---: |
| P 前基线 | 13.72 / 14.20 | 12.88 / 12.92 | 96.66 | 522.74 |
| B | **14.63** | **14.46** | **108.22** | **595.63** |
| Δ | +4.8% | +12.0% | +12.0% | +14.0% |

实现（已回退）：每行 `ReduceMax`/`ReduceMin`（`-inf` 车道用 `Select→3e38` 排除）→ `SyncVToS` 取两个标量 → `rowMax-rowMin ≤ 70` 门控 → 快路径 `exp(x-m)` 1 条 + 位移复用，skip 用 `Mul`；超界/全 -inf/NaN 回退原路径。精度 PASS，但 **V→S 同步 ≈0.74us/行**，吃掉 Exp 3→1 的全部收益。

**Backlog（未做，需新证据再上）**：同步-free 变体——`ReduceMax→Broadcast` 得行向量 m（不读标量、不跨 pipe），`Sub+Exp` 后对「三个源都低于 m-87」的车道用 `Compare+Select` 回退到 `max3+emit`；估算每 tile 15 条 vs 19 条，但引入 3~4 条掩码指令，收益不确定。

### 7.4 回退后终验（工作树 = HEAD + active-window）

- `opdev test`（最终文件）：PASS（`nll 0/1`、`log_alpha 0/170`）。
- `mssanitizer --tool=memcheck`（最终包）：官方样例 1/1 + bench idx 0/1/3/4 各 25/25 launch，全部 `No error detected`。
- 性能回到 P 前基线：idx0 13.72/14.20、idx1 12.88/12.92、idx3 96.66、idx4 522.74（`perf_records/20261209_194314_benchmatrix_real`，旧采集器）。
- 注：`scripts/swarm/matrix_bench_run.sh` 在 20:17 被并行会话改版（新增直调校验/device gate），最终文件用新版复测 idx0 13.91、idx1 13.20，与基线同量级；两版 `first5` 定义一致（msprof CSV 前 5 次 launch 均值）。
- 建议：暂不提交本轮任何 kernel 变更（P 与 B 均无正收益）；下一轮若要再冲，优先做「同步-free」方向或 Route 0 前导的启动顺序剖析，而不是继续在 Exp 条数上做文章。
