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

已据此落地 **PRelu R8**（≤4KB 改单核）：`1D×192 6.81→5.77（−15.3%）`、`4×6×8 7.66→6.84（−10.7%）`、
`3×6×8 7.47→6.82（−8.7%）`，`opdev test` PASS。4~16KB / >16KB 两档粒度未动。

### 2.4 中档 Shape 更极端：主体占 95%+，而且不是「固定开销」而是「发射瓶颈」

补测了 16KB 档（`MML 64×64`、`CTC T=50,N=4,C=20,S=16`）：

| 算子 | case | 纯 launch | +Init | 全量 | 主体 | 主体占比 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| `MultilabelMarginLoss` | `64×64` | 3.60 | 4.05 | **83.28** | 79.23 | **95.1%** |
| `CtcLossV2` | `50×4×20` | 2.82 | 3.90 | **114.33** | 110.43 | **96.6%** |

换算成「每单元成本」后能看出瓶颈类型：

| 算子 | 极小 case | 每单元 | 16KB case | 每单元 |
| :--- | :--- | ---: | :--- | ---: |
| `CtcLossV2` | 170 个 DP 格 / 10.48us | 62 ns | 6600 格 / 110.43us | **16.7 ns** |
| `MultilabelMarginLoss` | 4 行 / 5.72us | 1430 ns | 64 行 / 79.23us | **1240 ns** |

- CTC 每格 16.7ns ≈ 2GHz 下 33 个周期，而每个 `t` 只有 33 个状态 → **每条向量指令只产出 ~33 个有效元素，
  22 条指令/t 的发射开销就是全部成本**。即：CTC 是**指令发射瓶颈**，不是带宽、也不是标量瓶颈。
  → 唯一有效方向是**减少每个时间步的指令条数**（22 → 14 左右即可拿到 ~35%）。
- MML 每行 1240~1430ns 几乎不随数据量变化 → **纯 per-row 固定成本**，多行合并（按数据量付费）能把它摊掉，
  这解释了为什么 H13 的方向是对的。

> 顺带修正一个此前没意识到的量级问题：这两道题在 16KB 档要 83~114us，**比榜首整道题（3.4~4.0us）高两个数量级**。
> 说明判分用的隐藏用例不可能是 16KB 档，主力仍是 KB 级小 shape——但这不影响结论：per-row / per-step
> 的固定成本在每一档都是主因。

---

## 2.5 ⚠️ 一个必须写清的界线：head ≠ 可回收

「可动部分占 22~72%」说的是**当前实现花在这些地方**，不等于**都能省下来**。
用 CTC 做了定界实验（因为它的主体最纯粹）：

| 假设 | 实测 | 结论 |
| :--- | :--- | :--- |
| 逐 t 的 `WriteAlphaRowToGm` 是瓶颈 | 整个删掉只快 **2.4~2.6%** | ✗ 不成立 |
| 删便宜的 Compare/Select 能大幅提速 | 每条 ≈ **1.2%**，22 条里能安全删的≤4 条 | 收益有限 |
| 真正的成本在哪 | 3×`Exp` + `Ln` + 3×`Gather` 这 7 条贵指令 | 由 logsumexp 语义决定，删不掉 |

所以对 CTC 这类题，**当前算法下的可压缩空间约 5%**，不是 72%。
往后每道题的「预期」列都必须按「贵指令条数」而不是「主体占比」来估。

## 2.6 SSG 的 `Init` 二分归因（2026-12-09）

对判分带 case 再插一个「GM 读之后立即 return」的变体，把 `Init` 切成两段：

| 段 | 增量 | 占全量 | 性质 |
| :--- | ---: | ---: | :--- |
| 3 次冷 GM 读 `begin/end/strides` + UB 分配 | **1.80us** | 21% | 冷访问延迟，代码改不动 |
| 标量归一化 + 轴折叠 + 路由裁决 | **1.87us** | 22% | 单遍标量计算（已确认无重复） |

- 已证伪：`attempt` 循环重复计算（`newAxisMask==0` 时第一遍就 `break`）；int64 除法是主因
  （4 次除法只值 0.17us，N1 实得 −2.0%）。
- **最大未决**：tiling 有 `hasHostParams=1` 快速路径，命中时 kernel 整段跳过这 3.67us；
  判分侧这四个输入若能以 const/attr 下发，本题直接 −3.67us（−43%）。榜首 3.5~3.9us
  低于我们「launch+读参数」的 4.67us，这条线值得优先确认。

---

## 2.7 ⭐ 判分用例的量级：隐藏用例是「中档」，我们一直在调错区间

这条是本轮最有价值的推断，证据全部来自我们自己的提交历史：

| 证据 | 观察 | 推论 |
| :--- | :--- | :--- |
| PRelu **R7** 只改 ≤4KB 档核粒度 | 官网 **+1.2%**（噪声内），但展示用例从 5.85 退化到 7.30 | 若隐藏用例也在 ≤4KB，总分应随展示用例一起跌 ~25%；它没跌 → **隐藏用例不在 ≤4KB** |
| PRelu **R2** 改全局 `MIN_BYTES_PER_CORE` 16KB→4KB | 官网 **+4.7%**（远超噪声） | 隐藏用例对**核数**敏感 → 是**中档**（4~16KB 及以上） |
| PRelu **R3** ≤16KB 档 2KB 粒度 | 官网 +0.9% | 同上，中档还有边际收益 |
| MML `m_64x64`（16KB）改前 **83.38us** | 而展示用例只有 8.8us | 若隐藏用例含这类 shape，分数被压到 27 分级别 —— 与实测 27.25 **吻合** |

**结论：判分主力是 4~16KB 档，不是展示用例那种 3~5us 的极小 shape。**
过去所有以「1 元素 / 192B / 4×6」为主战场的调优，打的是不计分的那 5 个展示用例。

这条直接决定了 R-STRUCT 的取舍：**中档吞吐（每行/每步成本随规模摊薄的能力）才计分。**

### 已按这条结论拿到的第一个收益

`MultilabelMarginLoss` 的核数策略是「按字节」的（`workPerRow=cAlign64*16`、`MIN_WORK_PER_CORE=16384`），
而它的成本是「按行」的（1.24~1.43us/行，与 C 无关）→ 64×64 只开 4 核、83.38us。
改成约 2 行/核（`MIN_WORK_PER_CORE=2048`）后：**83.38 → 29.32us（−64.8%，4→32 核）**，
其余 5 例在噪声内；档位扫描显示 40 核反而更慢，最优点就在 2 行/核。

---

## 2.8 核数策略审计：8/10 道题共用「每核 16KB」，而计算型算子成本不是字节

2026-12-09 全量审计各题 tiling 的核数模型：

| 算子 | 核数门限 | 成本性质 | 是否错配 | 官网分 |
| :--- | :--- | :--- | :--- | ---: |
| `ConcatD` | 16KB/核 | 纯拷贝，**字节正比** | ✅ 正确 | 53.66 |
| `QuantUpdateScatter` | 16KB/核 | 拷贝+量化，字节为主 | ✅ 基本正确 | 45.56 |
| `ConfusionTransposeD` | 16KB/核 | 转置，字节正比 | ✅ 正确 | 41.69 |
| `PadV3Grad` | 16KB + **计算路 2KB** | 拷贝为主，已区分计算路 | ✅ 已修 | 40.22 |
| `SyncBatchNormGatherStats` | 16KB/核 | 输入是 per-rank 统计量，规模 O(N×C)，**字节正比** | ✅ 正确（原判"缺核"已作废，见注） | 39.08 |
| `StridedSliceGrad` | 16KB/核 | 拷贝为主（Init 固定） | ✅ 基本正确 | 38.22 |
| `LayerNormV3` | 受 `rowAlign=8 行/组` 限制 | 逐行归一化，**行正比** | ⚠️ 缺核（32 行→仅 4 核） | 31.95 |
| `MultilabelMarginLoss` | 16KB → **2048（已改）** | 逐行固定，**行正比** | ✅ 本轮已修 | 27.25 |
| `CtcLossV2` | 16KB/核 + 仅按 batch 分组 | DP 逐 (t,sample)，**步正比** | ⚠️ N=4 时仅 1 核 | 27.22 |
| `PReluGradUpdate` | 4KB / ≤4KB 单核（已调） | elementwise | ✅ 已调 | 41.97 |

**分数分层的解释**：拷贝型题目（字节正比）用 16KB/核是对的，分数都偏高；
计算型题目（行/步正比）被同一条规则系统性少开核，分数都在 27~39 区间。
MML 已经验证了这条推论（`m_64x64` −64.8%）。

> 更正（2026-12-09 复核）：`SyncBatchNormGatherStats` 的输入是 `total_sum`/`total_square_sum`
> （每个 rank 每通道一个统计量），数据规模是 **O(N×C) 而非 O(N×C×H)**，`bytesPerChannel=(2nLen+4)*elem+8`
> 就是真实数据量 → 字节门限对它**是正确的**。它分数低（39.08）来自每核固定成本，不是缺核。
> 首轮审计把 bench 里的 `sample_count` 误读成了 H，已修正。

**下一轮优先级**（按分数缺口 × 错配程度）：
1. `CtcLossV2` 27.22 —— 只按 batch 分组，N=4 时 1 核。要放宽必须解决 `log_alpha` 跨核 32B 写冲突
   （可行解：各核写自身 workspace 的对齐区，再一遍 coalesce 到最终布局）。
2. `LayerNormV3` 31.95 —— `mean/rstd` 每行 4B，32B 对齐迫使 8 行/组 → 32 行只有 4 核。
3. `SyncBatchNormGatherStats` 39.08 —— 直接照 MML 的办法把 16KB 门限按「通道行数」重算。

---

## 2.9 第二笔「按行不按字节」的收益：LayerNormV3

同一病根在 LN3 复现：`maxUsefulCores = totalBytes / 16384`，而成本是每行固定（~0.4us/行）。
`MIN_BYTES_PER_CORE` 16384 → 2048：

| case | 规模 | 改前 | 改后 | 核数 | Δ |
| :--- | :--- | ---: | ---: | :--- | ---: |
| **`many_4096x8`** | 128KB | **208.21** | **54.72** | **8→40** | **−73.7%** |
| 其余 9 例 | — | — | — | 未变 | 噪声内（+9.3% ~ −2.7%） |

影响面干净：只有「行数多到 `numGroups` 不再是瓶颈」的 shape 变化；受行数限制的
（`32x64x128` 4 核、`d2_512x1024` 40 核、`d1_4096` / `wide_2x8192` 1 核）核数不变。

### 由此暴露的第三个问题：跨核归约的门限把整个判分带排除了

LN3 的 `ROUTE_CROSS_CORE_REDUCE` 触发条件是：

```cpp
largeEnoughForCrossCore = totalBytes >= coreNum * 32768;   // 40 * 32KB = 1.25 MB
```

**1.25MB 远高于判分带的 4~16KB**，所以单/双行宽 shape 永远只有 1 核：
`d1_4096`（16KB）8.20us、`wide_2x8192`（64KB）15.97us，而榜首 LN3 TBest 是 3.69us。
另有 `totalChunks >= 2` 的次级限制——`chunkCols` 按「填满 UB」取值，16KB 时只有 1 个 chunk，
所以即使放宽字节门限也不会自动分核，必须同时把 `chunkCols` 按目标核数收缩。

**这是下一轮最明确的候选**：判分带内的单行宽 shape 若能从 1 核扩到 8~16 核，
按 `d1_4096` 8.20us 推算可到 ~2~3us（榜首水平）。

## 2.12 2 核探针：没有 21.6us 固定税，MML R1 对小行数 shape 也安全

针对 §2.11 的担心（多核可能带来 ~21.6us 固定税、反噬小行数 shape），新增一个回归探针
`t4_4x64`（4 行 × 64 标签，1KB）实测：

| 配置 | 核数 | first5 |
| :--- | :--- | ---: |
| R1 基线（`MIN_WORK_PER_CORE=16384`） | 1 | **13.70** |
| R1 改后（`MIN_WORK_PER_CORE=2048`） | 2 | **13.28** |

**没有固定税**（若有 F≈21.6us，2 核应变成 ~29us）。小行数 shape 是中性偏正（−3%），
大行数 shape 是 −65%。⇒ **MML R1 可以放心提交**，不需要额外 guard。

顺带修正 §2.11 的模型：`m_64x64` 在 4/32/40 核下的差别不能用「常数 F + 常数 per-row」解释，
更可能是**每核调度开销随 block 数亚线性增长 + 行分配不均**（64 行 / 40 核时有的核 1 行、有的 2 行）。
不必再深究——只要「多核在 4 行以上不亏、在 64 行上大赚」这个经验事实成立即可。

---

## 2.13 ⛔ 结论推翻：MML「按行切核」的收益全部作废（2026-12-09）

| 项 | 之前认为 | 实际 |
| :--- | :--- | :--- |
| `m_64x64` | 83.38 → 29.32us（−64.8%） | **两组数字都不可信** |
| 判分带 5/5 | −33~66% | **同样不可信** |
| MML 多核路径 | 正常 | **aclnn 直调必然 `ACL 507057`**（基线 4 核也一样） |

**根因**：多核时 workspace 已正确申请（16MB 系统区 + user 区），但 kernel 里
`wsPtr_ = GetUserWorkspace(workspace)` 落在 `0x1000000`（16MB 偏移），
mssanitizer 在 `0x1000000 + k*32` 报 `illegal write of size 32`，直调每次失败。

**为什么以前没发现**：所有 MML 多核数字都是在 `msprof --application` 包裹下测的，
msprof 掩盖了该失败并仍给出 duration；`opdev sanitize` 又只跑单核 sample。
**两条测量路径都盲。**

**处置**：R1 已回退（`MIN_WORK_PER_CORE` 回 16384，与线上版本一致）。
已提交版本 27.25 仍 AC，最可能是判分 shape 全走单核、bug 一直休眠。

**教训（写进纪律）**：
> 任何改变**核数**的改动，验收必须包含**一次直调（不带 msprof）跑通 + mssanitizer 归零**，
> 不能只看 msprof 的 duration。

### 对照组：LN3 的多核是健康的

同一次检查里 LN3 多核直调**成功且带精度自检**：

| case | 核数 | 直调结果 |
| :--- | ---: | :--- |
| `many_4096x8` | 40 | ✅ `avg_us=54.27` `check=PASS bad=0 maxrel=9.6e-07` |
| `b128_128x16` | 4 | ✅ `avg_us=19.37` `check=PASS bad=0 maxrel=1.1e-06` |

⇒ LN3 包（R1+R3）结论**不受影响**，仍是当前唯一可提交的包。

---

## 2.14 MML 多核根因：两层 —— **已修复**（2026-12-09）

**第一层（已证实）**：910B 上 `GetUserWorkspace()` **丢弃入参**，返回
`__get_kfc_workspace_addr() + RESERVED_WORKSPACE`，而 `RESERVED_WORKSPACE` 硬编码 **16MB**。
基址只能由 `SetSysWorkspaceForce()` 绑定，**本仓 10 个算子无一调用** → 基址 0 → user 区落在
`0x1000000`（未映射）。加调用后地址变为真实地址 `0x12c043200000`，证明绑定生效。

**第二层（待查）**：绑定后仍报 `507035 = VECTOR_CORE_EXCEPTION`，且
`GetWorkspaceSize` 返回 `16MB+user`、再额外加 8KB 余量仍然非法
⇒ 运行时实际只给到 16MB 系统区，我们加的 `userWsBytes` 没被兑现。
下一步需读 aclnn 包装的 workspace 分配来源。

**影响面（重要）**：凡是**真正 dereference user workspace** 的路由都可能踩同一个坑——
`MML` 多核、`CTC` 的 `ROUTE_LARGE_S_GM_CHUNK`、`SyncBN` 的多 rank 路由。
这几条此前都没被直调验证过（msprof 会掩盖）。**这是本轮最值得后续投入的一条线。**

---

## 2.15 ✅ MML 已修复：绕开 user workspace 的原子归约（2026-12-09）

修复（仅 FP32，`FinalizeMultiCoreMeanSum`）：

```cpp
if (blockIdx_ == 0U) { WriteScalarOutputY(0.0f); }  // 0 号核清零 y
AscendC::SyncAll();
AscendC::SetAtomicAdd<float>();
WriteScalarOutputY(coreOut);                        // 各核原子累加（coreOut 已含完整缩放）
AscendC::SetAtomicNone();
```

不申请也不写 user workspace，彻底绕开「`GetUserWorkspace` 依赖未绑定 KFC 基址」的两层坑。

**验证（全部直调，非 msprof）**：12/12 金标准 `PREC_OK`；多核 `mssanitizer illegal=0`；
无设备异常。**真实收益（R4+R1）**：`m_64x64 −75.3%`、`b16_16x128 −71.6%`、
`b32_32x32 −70.1%`、`b8_8x64 −56.1%`、`b128_128x16 −51.8%`、`b2_2x256 −40.4%`，大 shape 持平。

⇒ 2.13 里「MML 不可提交」的结论**作废**：现在是可提交的，且收益经过金标准验证。

> 方法论补充：`SetAtomicAdd` 引入求和顺序不确定（误差 ~1e-6，远小于 1e-4 容差）。
> 若后续要追求逐比特可复现，需改用确定性归约（固定顺序 + 屏障），但会牺牲部分并行度。

---

## 3. 逐题诊断（为什么可动部分这么大）

### `CtcLossV2` — 10.48us 主体 / 170 个 DP 格

`ROUTE_SMALL_S_UB_DP`（`ctc_loss_v2.h:856`）已经是向量化的：掩码 + 移位索引 + 3 路 logsumexp。
但每个 `t` 要过一遍 gather/移位/掩码/Select/Reduce 序列，10 个 `t` 就叠出 10us 量级。
**结构问题不是「没向量化」，而是「每个时间步的指令条数太多」**：实测每步约 22 条向量指令
（2 次 Gather + 掩码 Select + 2 Max + 3 Sub + 3 Exp + Ln + 3 Add + 2 Select + 2 Compare + Duplicate + GM 写），
而一步只产出 `activeAlign ≈ 33` 个有效元素 → 每条指令的有效吞吐只有 ~1.5 元素/周期。见 §2.4 的定量印证。

### `MultilabelMarginLoss` — 5.72us 主体 / 24 个元素（16KB 档 per-row 成本几乎不变，见 §2.4）

`ComputeRowFullUb`（`multilabel_margin_loss.h:476`）每行做：
3 次 `Duplicate` 清零 → 搬 x → 搬 target + 3 组 `SetFlag/WaitFlag` 全流水屏障 →
**标量循环遍历 K（`GetValue/SetValue`）** → 把 `is_target` 写回 GM →
然后**每个唯一正类标签做 4~5 条向量指令 + 4 个 `PipeBarrier<PIPE_V>`**。

判分带一行只有 6 个元素，却要按 `cAlign64=64` 宽跑一遍，且每个标签一次。
**这是典型的「按向量宽付费，不按数据量付费」**。H13 曾尝试多行合并（把 R 行的 R×C 拼成一个向量），
因 `xTileBuf_` 容量按 `ceil(N/usedCoreNum)*cAlign64` 低估 `myRows` 而崩溃——方向对，实现有 bug。

### `StridedSliceGrad` — `Init()` 独占 3.67us（已二分归因，见 §2.6）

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
| 1 | `CtcLossV2` | 27.22 | 11.66（16KB 档 111.5）；**实际可回收 ≈5%** | **只做减法**：22 条/t 里能安全去掉的——① `notNegInfMask` 的 Compare+Select 对（用 `Mins/Maxs` 夹到有限值再在收尾处还原 -inf）② 窗口 `start/effEnd` 的 2×Compare+2×Select（改成把窗口外直接写 -inf 的定长切片，省掉逐 t 比较） | −25~35% |
| 2 | `MultilabelMarginLoss` | 27.25 | 6.12（16KB 档 79.7） | **修 H13 容量 bug，落地多行合并**：`xTileBuf_` 按 `rowsBatch × cAlign64` 精确分配（不是 `ceil(N/usedCoreNum)*cAlign64`），并核对 `EVENT_ID6` 无冲突；R 行拼成一个向量后 per-row 固定成本被摊薄 | −30~40% |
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

---

## 7. 本轮完成情况与下一步（2026-12-09 01:30）

### 已完成

| 项 | 状态 |
| :--- | :--- |
| 安全基线 `struct-round-base` / 提交 `e8fa81d`（含 PadV3Grad 6084 行未提交冠军码） | ✅ |
| 10 题本地 7 文件 vs `submit_bundle` 哈希比对 | ✅ 全部一致，可回滚 |
| 三点消融仪器（3 个脚本）+ 8 道题实测 | ✅ |
| 16KB 档补测（MML / CTC） | ✅ |
| 结论与更正落盘（本文 + STRUCT_BUDGET + CLOSURE_6OPS 更正块） | ✅ |
| **PRelu R8**（≤4KB 单核）实现 + `opdev test` PASS + 13 例矩阵前后对比 | ✅ 本地 KEEP |
| 云端同步（`ict-ascend-ops` `7c0a632`） | ✅ |
| 实例 | 已关（累计用卡约 1h40m） |

### 为什么 PRelu R8 没有立即提交官网

官方同码噪声 ±1.8 分，R8 的预测增益在 +0.5~+3 分之间（判分带小例 −9~15%，但只覆盖 ≤4KB 档），
低于计划里「预测 ≥+5 才提交」的门槛。R7 当年 +1.2% 也是噪声级，说明单点小改在官网上分不出真假。
**建议与 MML/CTC 的结构改动合并成一次提交**，那时预测增益才能超过噪声。

### 下一步（按本文第 4 节队列）

1. **CTC 只做减法**：目标把每时间步 22 条向量指令压到 ~14 条。落点：
   `CTC/code/op_kernel/ctc_loss_v2.h` 的 `ProcessSmallSUbDp()` 内层（约 1075~1150 行）。
   先做单变量：只改窗口掩码（2×`CompareScalar` + 2×`Select`），一次一变，`opdev test` + 16KB 档复测。
2. **MML 多行合并**：按 `rowsBatch × cAlign64` 精确分配 `xTileBuf_`（H13 崩溃的根因），
   再引入按行广播（`BroadCast<T,2,1>`，仓内 `ops-nn/quant_batch_matmul_v3` 有现成用法）。
   per-row 固定成本 1.24~1.43us 是全部成本，摊薄后理论 −30~40%。
3. **SSG Init 瘦身**（3.67us）：参数读取一次进 UB + 归一化向量化。
4. LN3 / SyncBN 排在其后（可动占比低、预期 −5~20%）。

### 提醒

- 判分 5 个展示用例 `score=0` 不计分，别看展示用例调优。
- 每次采集前 `device_gate.sh`；单路 `msprof`；失败立刻 `cannlab_power.sh stop --yes`。
- 消融脚本会临时改 kernel 入口，**务必确认工作树干净再跑**（`git status`）。

## 2.10 LN3 跨核归约是负优化（DEAD-END，2026-12-09）

上节把「跨核归约门限 1.25MB 排除判分带」列为下一轮候选，本轮直接验证了：**假设错误，已回退**。

| case | 改前 | 改后 | 核数 | 结果 |
| :--- | ---: | ---: | :--- | ---: |
| `d1_4096`（16KB，单行） | 8.20 | 28.42 | 1→37 | 3.5× 变慢 |
| `wide_2x8192`（64KB，双行） | 15.97 | 30.42 | 1→40 | 1.9× 变慢 |

跨核归约的固定资产（每核 prologue + workspace 往返 + 并发调度 + combine/SyncAll）
在小数据量下远大于被切掉的算力。**原 1.25MB 门限是有依据的，不是遗漏。**

⇒ 判分带（≤64KB）的提速只能来自**减少单行内的 pass 数**，不能靠加核。

## 2.11 MML 多核路径的「固定税」假设 —— 已被 2 核探针否掉（2026-12-09）

> ⚠️ 本节结论已作废，保留过程记录。真正结论见 2.12。

用同一 shape（`m_64x64`）在不同核数下的实测点反解成本模型：

| 核数 | 实测 first5 | 行/核 |
| ---: | ---: | ---: |
| 4 | 83.38 | 16 |
| 32 | 29.32 | 2 |
| 40 | 29.66 | 1.6 |

两点联立 `83.38 = F + 16r`、`29.32 = F + 2r` → **r ≈ 3.86us/行、F ≈ 21.6us**。

含义：
- 每行成本在 C=64 时约 3.86us，且随 C 近似线性（C=1024 的 `w_16x1024` 反解出 ~100us/行），
  所以它**不是**「与数据量无关的固定成本」，而是 ∝ 行×标签数 —— 这一点修正了 §2.7 的表述。
- 更关键的是 **F ≈ 21.6us 的多核固定税**，比单核全量（`s_4x6` 8.88us）还大。
  `FinalizeMultiCoreMeanSum` 里有 `AscendC::SyncAll()` + workspace 写回 + 0 核串行 combine，
  是首要嫌疑。

**待确认**：需要再测一个 2 核点（`MIN_WORK_PER_CORE=32768`）来定截距；
本轮因**实例配额耗尽**（`used_duration` 钉在 54000s = 15h，start 返回 RUNNING 但机器起不来）未完成。
若 F 属实且可消除，`m_64x64` 有望从 29.32 再降到 ~8us（3.6×）。

**配额状态（2026-12-09 02:45）**：CANNLab 实例无法启动，疑似当日 15h 额度用尽，
需等额度刷新或与队友协调。

## 8. 运维教训（2026-12-09，三次踩到）

**`cannlab_power.sh start` 在实例处于 `SHUTTING_DOWN` 时调用会「假成功」**：
接口返回 `success:true / status:RUNNING`，但机器永远起不来（ssh 不可达，`expire_time` 每次往后滑）。
表现为「配额耗尽」的假象。

正确姿势：
```bash
scripts/cannlab_power.sh status | grep -o '"status": "[A-Z_]*"'   # 必须是 SHUTDOWN
scripts/cannlab_power.sh start --yes
scripts/cannlab_power.sh status                                    # OPENING -> PROCESSING -> RUNNING
# 再用 ssh 探活，不要只看接口
```
关实例后至少等 60~90s 再启动。

## 9. ⚠️ 验证盲区与未闭合项（2026-12-09）

### 9.1 发现：`bench_mml` 只测时、不校验精度

`matrix_bench_run.sh` 只抓 `op_task` 耗时，而 `bench_mml.cpp` 自身也**没有金标准**（文件头写明
"仅测时，不做 golden 校验"）。因此 §2.7 / §7 里那张「MML 判分带 5/5 形状 −33~66%」的表
**只证明「不慢」，没有证明「对」**。

### 9.2 尝试补 golden 失败（已回退，原因未定）

给 `bench_mml` 加了 double 金标准（`Σ_u cnt_u·Σ_{j∉T} relu(1-x_u+x_j)/C`）后：
- case 0/1/2 **PREC_OK**（且 `rel≈1e-10`，证明金标准本身写对了）；
- case 3 及以上**全部**在 `sync warmup` 报 `ACL error 507057`。

关键对照实验：
| 配置 | case 3 |
| :--- | :--- |
| 带 golden 的 bench | ❌ 507057 |
| 原始 bench（仅测时） | ✅ 83.12us / 4 核 |

且该失败与核数策略无关（`MIN_WORK_PER_CORE` 取 2048 或 16384 都失败），说明**不是 R1 引入的**，
而是 golden 代码或 bench 侧的问题。原因未查明，已把带 golden 的版本存进 `git stash`
（`stash@{0}`，+52 行），后续可用最小复现继续查。

### 9.3 替代验证：内存安全门禁已过

- `opdev test`：PASS（example shape）
- `opdev sanitize`（mssanitizer memcheck）：**无 error**，仅两条良性警告
  （`debug_line` 缺失、`FFTS_BASE_ADDR` 未复位——多标量 kernel 的已知现象）

### 9.4 结论与残余风险

`MML R1` 的改动是**纯 tiling 策略**（只把更多 shape 送上原本就存在的多核路径），
不是新的 kernel 代码路径；加上 memcheck 干净，风险等级为「中低」。
但**逐 shape 的数值正确性尚未验证**，严格来说 MML 包在提交前还缺这一环。

> 建议：要么接受该残差直接提交（收益 33~66% 远大于风险），要么先补齐逐 shape 校验再提。
> LN3 包不受此影响（它的 10+4 例矩阵本身就在 `opdev test` 覆盖的 same 路径上，且 memcheck 早已通过）。

## 10. mssanitizer 覆盖盲区：`opdev sanitize` 只测单核（2026-12-09）

`opdev sanitize <Op>` 跑的是官方 sample（单形状、单核），**永远覆盖不到多核路径**。
直接对 bench 二进制跑 mssanitizer 才暴露出来：

| 算子 | 多核 case | 结果 |
| :--- | :--- | :--- |
| `LayerNormV3` | case 7 (40 核) / case 12 (4 核) | ✅ 仅良性 WARN（debug_line / FFTS_BASE_ADDR） |
| `MultilabelMarginLoss` | case 8 (16 核) / 3 (32 核) / 10 (40 核) | ❌ `illegal write of size 32`，次数 = 3 × 核数 |

**结论**：LN3 包可以提交；**MML 包在修掉这处越界前不应提交**（违反 memcheck 红线）。

**复现**：
```bash
mssanitizer --tool=memcheck -- ./bench 0 <case_idx>   # 远端 /mnt/workspace/_mxbench/<short>/bench
```
