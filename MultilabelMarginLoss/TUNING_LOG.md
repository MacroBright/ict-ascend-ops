# MultilabelMarginLoss 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：FP32/FP16/BF16 x INT32/INT64 全覆盖 + 空张量 PASS | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- *(暂无记录；如遇到负优化、WA、TLE 或编译器坑，请按 `[DEAD-END-XX]` 格式追加于此。)*

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

> **状态：已结题（2026-12-08）** —— 在「官网 iterations=5 + 当前虚拟化实例」口径下判定为已达可测瓶颈。
> 完整证据链、已证伪路线与残差清单见 [../docs/CLOSURE_6OPS.md](../docs/CLOSURE_6OPS.md)。
> 下面的内容保留为历史记录，不再继续投入。


**📊 形状代理矩阵基线（2026-12-08，first5 口径，`bench_mml`）**

| idx | case | N×C | 元素 | first5 | block |
| :-- | :--- | :--- | ---: | ---: | ---: |
| 0 | `t_1x1` | 1×1 | 1 | 5.13 | 1 |
| 1 | `s_4x6` | 4×6 | 24 | 8.82 | 1 |
| 2 | `n_1x16` | 1×16 | 16 | 6.87 | 1 |
| 3 | `m_64x64` | 64×64 | 4,096 | **83.48** | 4 |
| 4 | `w_16x1024` | 16×1024 | 16,384 | **124.78** | 16 |
| 5 | `l_1024x128` | 1024×128 | 131,072 | **252.82** | 40 |

> **这是六道题里唯一「体主导、Δ5% 可测」的算子**：case3/4/5 是 83~253us，地板仅 ~4us。
> 之前所有"测不出差异"的困境在 MML 这里不存在。

### 已完成实验

| 实验 | case3 | case4 | case5 | 判定 |
| :--- | ---: | ---: | ---: | :--- |
| 基线 | 83.48 | 124.78 | 252.82 | — |
| `noinline` ×4（`FinalizeMultiCore*`、`ComputeRowLargeCTiled`） | 83.52 | 126.80 | 257.46 | **REVERTED**：无变化，栈流量假设证伪 |
| 删 uCnt 热循环内 4 处同-pipe `PipeBarrier` | 82.46 | 124.38 | 253.28 | **REVERTED**：−1%，屏障在本平台近乎免费 |
| **P1 探针：去掉每目标的 `xRow.GetValue(l)` 标量读** | **75.66** | **114.40** | **227.34** | **−8.3~−10.1%**，确认标量读是主因 |
| **H11：`hasDup` 条件化 `isTargetOut.GetValue(l)`**（目标全唯一时跳过该读） | **78.96** | **120.66** | **241.52** | 大体 −3.3~−5.4%，**但官方形状 s_4x6 仅 −2.3%**（8.82→8.62），未达 5% |

**H11 细节**：改动是把 `const int32_t cntL = isTargetOut.GetValue(l);`
改成 `const int32_t cntL = hasDup ? isTargetOut.GetValue(l) : 1;`，
其中 `hasDup` 在目标扫描阶段（发现重复即置位）算出。零精度风险、纯减少工作量。

| case | 基线 | H11 | 变化 |
| :--- | ---: | ---: | ---: |
| `t_1x1` | 5.13 | 5.38 | +4.9%（噪声） |
| `s_4x6`（官方量级） | 8.82 | 8.62 | −2.3% |
| `n_1x16` | 6.87 | 6.82 | −0.7% |
| `m_64x64` | 83.48 | 78.96 | **−5.4%** |
| `w_16x1024` | 124.78 | 120.66 | **−3.3%** |
| `l_1024x128` | 252.82 | 241.52 | **−4.5%** |

**结论：方向正确（减少 UB 标量读确实有效），但单条不够。** 官方形状只有 −2.3%，
因为它的**体只占 3.7us**（8.82 里地板 5.13），而减少的读只作用在体上。
要跨过 5% 必须**叠加多条**：再砍掉 `posIdx.GetValue(u)` 与 `xRow.GetValue(l)`。
临时回退，补丁要点记在 H11 里，等叠加时一起提交。

**P1 结论：热循环里每去掉 1 次标量 UB 读 ≈ −9~10%；每目标有 3 次读，合计约 27~30%。**

### 待尝试（按 ROI）

- [ ] **H11（最高，已验证方向，需叠加）把 3 次标量读降到 1 次以下**
      **已验证**：`hasDup` 条件化省 1 次读 → 大体 −3~−5%、官方形状 −2.3%（见上表）。
      **继续做**：
      a) `xRow.GetValue(l)` → 用 `Gather(xTgtVec, xRow, posIdxTensor, 0, uCnt)` 一次性取到向量域（1 条向量指令），
         但**循环内仍需读 `xTgtVec.GetValue(u)`**，所以只有把 bias 也打包才算真省；
      b) `posIdx.GetValue(u)` → 若把 (bias, cnt) 打包成 64 位写入 UB，循环内只需 1 次 `GetValue<uint64_t>`，
         则可从 3 次读降到 **1 次**（预计叠加后 −18~20%，官方形状 −6~−7%，可跨过 5% 门槛）。
      c) 注意：打包需要在扫描后多一遍 uCnt 循环（3 读 + 1 写），若那一遍不能向量化就白干；：
      现有 3 处 `GetValue`：`posIdx.GetValue(u)`（目标索引）、`isTargetOut.GetValue(l)`（重复计数）、
      `xRow.GetValue(l)`（bias）。
      候选：① 把 `bias` 与 `cnt` 打包成一个 64 位槽位，用一次 `GetValue<uint64_t>` 取回再位拆；
      ② 用 `Gather` 一次性把所有 target 的 `xRow[l]` 取到 UB 向量，再按 u 读取（仍读但可在向量域广播）。
      预期 −15~−20%。
- [x] ~~H12 用 Gather 把 3 次标量读降到 1~2 次~~ → **速度快但结果错，已回退**

  实现：循环前 `Gather(biasGather, xRow, posIdxU, 0U, uCnt)` + `Gather(cntGather, isTargetOut, posIdxU, 0U, uCnt)`，
  循环内改读 `biasGather.GetValue(u)` / `cntGather.GetValue(u)`（`posIdx` 用 `ReinterpretCast<uint32_t>`，
  因为 `Gather` 的索引张量必须是 `uint32_t` —— 这是第一次编译失败的原因）。

  | case | 基线 | H12 | 变化 |
  | :--- | ---: | ---: | ---: |
  | `t_1x1` | 5.13 | 5.33 | +3.9% |
  | `s_4x6`（官方量级） | 8.82 | 8.82 | **0%** |
  | `n_1x16` | 6.87 | 6.90 | +0.4% |
  | `m_64x64` | 83.48 | **72.22** | **−13.5%** |
  | `w_16x1024` | 124.78 | **109.90** | **−11.9%** |
  | `l_1024x128` | 252.82 | **214.60** | **−15.1%** |

  **但 `opdev test` 精度失败：`Wrong Answer: y.bin, mismatched=1/1`。**
  大 Shape 拿到 12~15% 是真实的，但小 Shape 完全没动（`s_4x6` 0%），且结果错误
  → 说明 `Gather` 的偏移语义/同步有问题（`Gather(dst, src, offsets, srcBaseOffset, count)` 的
  `offsets` 是元素还是字节、以及是否需要额外 `V_S` 屏障，需单独排查）。
  **已回退。** 若要重做，先在 `s_4x6` 上把 `biasGather` 与 `1-xRow[l]` 逐元素对比验证，
  再谈性能；且即使修好，对官方量级形状的收益是 0，优先级应下调。

- [x] ~~H13 多行合并搬入（把 N 次 DataCopy 降为 1 次）~~ → **执行失败，已回退**

  实现：fp32 且本核 >1 行时，把本核全部行的 x 一次性搬入 `xTileBuf_`（x 行优先连续），
  行函数命中 tile 时跳过自身搬入。理论上把每行一次的 DataCopy+同步降为 1 次，
  且数值完全不变（同一份数据、同样 `Adds`）。

  | case | 基线 | H13 | 结果 |
  | :--- | ---: | ---: | :--- |
  | `t_1x1`（N=1，不触发 tile） | 5.13 | 5.71 | 更慢 |
  | `s_4x6`（N=4，**触发 tile**） | 8.82 | **无数据** | **kernel 未产出 op_summary，疑似崩溃/越界** |
  | `n_1x16`（N=1） | 6.87 | 7.39 | 更慢 |
  | `m_64x64` / `w_16x1024` / `l_1024x128` | 83.48/124.78/252.82 | 82.14/124.28/254.80 | 噪声内 |

  **只有 N>1 的 case1 走 tile 路径，而它恰好没有数据** → tile 路径有 bug
  （最可能是 `xTileBuf_` 容量按 `ceil(N/usedCoreNum)*cAlign64` 估算，但 `myRows` 在
  `ROUTE_ROW_FULL_UB` 下可能大于该值；或 `EVENT_ID6` 与既有事件冲突）。
  **已回退。** 该方向仍有价值（能直接砍掉 per-row 固定成本），但需要先用 `mssanitizer` 定位越界、
  并给 tile buffer 直接按 `myRows` 上界（而非估算值）分配。

- [ ] **H12（旧）算法级，需评估精度风险**O(N·uCnt·C) → O(N·C)**：
      利用 `max(0, 1-x_l+x_j) = (1-x_l+x_j) · [x_j > x_l-1]`，
      对每行先按 x 排序/分桶 + 前缀和，使每个目标 O(1) 查询。
      但 `reference.py` 用 float64 累加、kernel 用 Kahan FP32，**换序可能冲 1e-4**，必须先做数值等价性验证。
      若成立，预期 3~5 倍。
- [ ] **H13 减少每目标的向量指令数**：现在是 `Adds + Maxs + (Muls) + Add` 4 条；
      可尝试用 `Add` + `Relu` 或把 `Maxs(...,0)` 折进 `Add`，目标 4→3 条（约 −15%）。



**实测（P1 摸底，5 例 `msprof --aic-metrics=PipeUtilization`）**

| 项 | 值 |
| :--- | :--- |
| 5 例耗时 | 10.60 / 10.82 / 10.70 / 10.86 / 11.06 us（中位数 **10.82**） |
| Block Num | **1**（平台有 40 个 AIV） |
| vec / scalar / mte2 / mte3 | 0.10 / 0.48 / 0.17 / 0.07 |
| ratio 之和 | 0.81 |
| icache_miss | **0.06**（阈值 0.05） |

**指令级仿真（`./scripts/opdev sim MultilabelMarginLoss 0`，0 卡时）**

| pipe | 仿真时间(us) | 占比 | cycles |
| :--- | ---: | ---: | ---: |
| SCALAR | 24.31 | 73.8% | 45,381 |
| VECTOR | 6.16 | 18.7% | 10,810 |
| MTE2 | 1.71 | 5.2% | 3,086 |
| MTE3 | 0.64 | 1.9% | 1,155 |

| Top 指令 | pipe | 调用次数 | cycles | 占比 |
| :--- | :--- | ---: | ---: | ---: |
| `ST_XD_XN_IMM` | SCALAR | 222 | 14,694 | 24.7% |
| `STI_XN_IMM` | SCALAR | 89 | 13,526 | 22.8% |
| `STP_XI_XJ_XN` | SCALAR | 27 | 6,390 | 10.7% |
| `BAR` | VECTOR | 115 | 5,952 | 10.1% |
| `MOV_SRC_TO_DST_ALIGN` | MTE3 | 13 | 3,599 | 6.1% |

**判型：SCALAR（标量主导）**

SCALAR 占 **73.8%**，其中标量写 222+89 次合计 47.5%；向量计算仅 18.7%。数据只有 4×6，说明时间花在**逐样本/逐标签的标量循环**上，而不是向量比较与归约。

**待尝试（按顺序，单变量）**

- [ ] **H1 批量向量化**：把逐样本 `for` 循环（每样本算 margin 再 `max(0, …)`）改成一次向量化处理整块；目标标量写次数 222 → <60
- [ ] **H2 索引预取**：标签索引的地址计算前置到 tiling，kernel 内只做直线 `Gather`
- [ ] **H3 减少函数调用**：`STP_XI_XJ_XN` 27 次说明有多层函数调用未内联，逐个 `inline` 化
- [ ] 每步先用 `./scripts/opdev sim MultilabelMarginLoss 0` 验证目标指令 cycles 下降，再上真机。

> 公共背景：本机 `samples/build` 的 5 个 case 形状**完全相同**且极小（见上表 Input Shapes），
> 与官网 5 个展示用例不是同一批 shape。因此这里的判型用于「结构归因」，
> 绝对耗时不能直接与官网分对标；跨题可比的是 **pipe 占比与 Top 指令结构**。

---

## 四、结构重构轮 R-STRUCT（2026-12-09）

### 4.1 三点消融：成本在「行」，不在「字节」

| case | 纯 launch | +Init | 全量 | 主体 | 主体占比 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `s_4x6`（4 行） | 2.76 | 3.16 | 8.88 | 5.72 | 64.4% |
| `m_64x64`（64 行） | 3.60 | 4.05 | 83.28 | 79.23 | 95.1% |

换算 per-row：**1.43us/行（4 行）** vs **1.24us/行（64 行）**——几乎不随数据量变化。
说明本题是**每行固定成本**支配（约 35 条向量指令 + 6 次跨流水同步/行），不是带宽。

### 4.2 R1：核数策略从「按字节」改为「按行」——**KEEP，中档 shape −65%**

原策略 `workPerRow = cAlign64*16`、`MIN_WORK_PER_CORE = 16384`，导致 64×64 只开 **4 核**
（`65536/16384 = 4`，即 16 行/核）。而每行成本与 C 几乎无关 → 这是把「行并行」当「带宽并行」切。

把 `MIN_WORK_PER_CORE` 降到 **2048**（等价于「约 2 行/核」）：

| case | 改前 | 改后 | 核数 | Δ |
| :--- | ---: | ---: | :--- | ---: |
| `t_1x1` | 5.21 | 5.19 | 1→1 | −0.4% |
| `s_4x6` | 8.72 | 8.87 | 1→1 | +1.7%（噪声内） |
| `n_1x16` | 6.95 | 6.95 | 1→1 | 0% |
| **`m_64x64`** | **83.38** | **29.32** | **4→32** | **−64.8%** |
| `w_16x1024` | 126.62 | 124.78 | 16→16 | −1.5% |
| `l_1024x128` | 253.28 | 252.18 | 40→40 | −0.4% |

- 精度：`y.bin 0/1`、`is_target.bin 0/24` PASS；`is_target` 跨核 32B 互斥由 `rowAlignStep` 保证，未改动。
- **档位扫描**：`MIN=1024`（40 核）反而更慢（`29.66` vs `32 核 25.64~29.32`）——协调开销超过收益，
  **最优点在「约 2 行/核」**，不是越多核越好。
- 决策：**KEEP**。这一改动对「多行 × 中等 C」有效，正是隐藏用例的量级（见 `docs/STRUCT_ROUND_FINDINGS.md` §2.7）。

### 4.3 下一步

- `w_16x1024`（64KB）只用 16 核是因为只有 16 行（1 行/核已是上限），需靠 **large-C 路径内部**提速；
- 同一「按行不按字节」的核数错配值得在 LN3 / SyncBN / SSG 上复查。

### 4.4 判分带横切验证（2026-12-09，R1 提交前去风险）

新增 5 个「固定 2~8KB、改变行数×标签数配比」的形状，同口径前后对比：

| case | 形状 | 规模 | 改前（16384） | 改后（2048） | 核数 | Δ |
| :--- | :--- | :--- | ---: | ---: | :--- | ---: |
| `b8_8x64` | 8 行 × 64 | 2KB | 37.97 | **19.46** | 1→4 | **−48.7%** |
| `b16_16x128` | 16 × 128 | 8KB | 64.52 | **22.18** | 2→16 | **−65.6%** |
| `b32_32x32` | 32 × 32 | 4KB | 42.12 | **17.36** | 2→16 | **−58.8%** |
| `b128_128x16` | 128 × 16 | 8KB | 36.46 | **24.32** | 8→40 | −33.3% |
| `b2_2x256` | 2 × 256 | 2KB | 49.03 | **29.98** | 1→2 | **−38.8%** |

**5/5 全部改善（−33%~−66%），无一退化**。加上此前的 `t4_4x64` 2 核中性（13.70→13.28）
与小形状 1 核不变，R1 在判分带上**没有回退面**，可以提交。

### 4.5 ⚠️ mssanitizer 发现多核路径非法写（既有 bug，2026-12-09）

用 bench 二进制直接过 mssanitizer（`opdev sanitize` 只跑官方 sample，覆盖不到多核路径）：

```bash
mssanitizer --tool=memcheck -- ./bench 0 <case_idx>    # 远端 /mnt/workspace/_mxbench/mml/
```

| case | 核数 | `ERROR: illegal write of size 32` 次数 |
| :--- | :--- | ---: |
| `s_4x6` | 1 | 0 |
| `b2_2x256` | 2 | 0 |
| `b16_16x128` | 16 | **48**（= 3 × 16） |
| `m_64x64` | 32 | **96**（= 3 × 32） |
| `b128_128x16` | 40 | 大量 |

**特征**：次数严格随核数增长 → **每核 3 次 32B 越界写**，指向多核 workspace 槽位写入
（`FinalizeMultiCoreMeanSum` 里 `CopyUbToGm1D<float>(wsPtr_ + blockIdx*wsCoreStride, lossFp32, 8)`）。
≤2 核完全干净。

**重要**：这不是 R1 引入的——把 `MIN_WORK_PER_CORE` 改回 16384（4 核）后 case 3 仍有 96 处。
是**已提交版本就存在**的既有缺陷。

**影响**：
1. 违反 AGENTS.md 的「提交前 memcheck 必须 0 报错」红线（此前只跑官方 sample = 单核，从未覆盖到）；
2. R1 把更多 shape 送上多核路径，**暴露面变大** → 在修好之前 **MML 包不应提交**；
3. 也解释了此前 bench 加 golden 后 `case>=3` 在 `sync warmup` 报 `ACL 507057` 的现象——
   不是 golden 写错，而是这处越界在多核下踩到别的内存。

**修复方向**（下一轮）：核对 `GetUserWorkspace(workspace)` 的偏移与 `SetWorkspaceSize` 的
`sysWsSize/userWsBytes` 是否一致——怀疑系统 workspace 字节数没算进总量，导致 user 区起始偏移后
末尾 3 个 32B 槽超出分配。

### 4.6 ⛔ R1（按行切核）**必须回退**：多核在 aclnn 直调下根本跑不起来（2026-12-09）

承接 4.5 的越界发现，继续追到根因：

| case | 核数 | `WSSIZE`（GetWorkspaceSize 返回） | 直调 `./bench 0 <idx>` 结果 |
| :--- | ---: | ---: | :--- |
| `s_4x6` | 1 | 0 | ✅ `avg_us=13.8` 正常 |
| `b2_2x256` | 2 | 0 | ✅ `avg_us=51.2` 正常 |
| **`m_64x64`（基线 4 核）** | 4 | **16777344**（16MB+128） | ❌ `ACL error 507057 at sync warmup` |
| **`b16_16x128`（R1 16 核）** | 16 | 16777280 | ❌ 同上 |

**关键对照**：多核时 workspace 已正确申请（16MB 系统区 + user 区），但 kernel 里
`wsPtr_ = GetUserWorkspace(workspace)` 落在 `0x1000000`（= 16MB 偏移），mssanitizer 报
`illegal write of size 32` 于 `0x1000000 + k*32`，且**每一次直调都失败**。

也就是说：**本题的多核路径在 aclnn 直调下是坏的**，与核数策略无关（基线 4 核同样失败）。

#### 由此推翻的结论

1. **本文 4.1~4.4 里所有 MML 多核加速数据全部作废**——`m_64x64 83.38→29.32`、判分带 5/5 −33~66%
   都是在 **msprof 包裹下**测的；msprof 会掩盖这个失败，数字不可信。
2. R1（`MIN_WORK_PER_CORE` 2048）**把更多 shape 推上多核路径 = 把隐藏用例推向失败**，
   比收益更危险。**已回退到 16384**，与已提交版本保持一致。
3. 已提交版本（27.25 AC）之所以没翻车，最可能是**判分 shape 全都只用到单核**，
   这个 bug 一直休眠。

#### 下一步（必须先修 bug，再谈调优）

`GetLibApiWorkSpaceSize()` 返回 16MB，但 16MB 系统区在本 kernel 下的语义需要核实：
kernel 只用了 `SyncAll`（BATCH_MODE），是否需要完整 16MB 系统 workspace；
若不需要，应改用更小的系统区或不用 `SyncAll`（改用各核写独立槽位 + 单核汇总的无屏障方案）。
**在修好并让 `mssanitizer` 归零之前，本题不再做任何核数相关的调优。**

### 4.7 多核失败根因进一步收窄：workspace 传不到 kernel（2026-12-09）

**错误码定性**：`507057 = ACL_ERROR_RT_SUSPECT_REMOTE_ERROR`（CANN `rt_error_codes.h:147`）
= 运行时把设备侧异常上报为「疑似远端错误」，即 **kernel 在 device 上异常退出**，不是超时、不是申请量不足。

**两个排除实验**：

| 实验 | 结果 | 结论 |
| :--- | :--- | :--- |
| workspace 申请量 `+8192B` 余量 | WSSIZE 更大（16785536），仍 `507057` | **不是申请量不足** |
| 单核 case（WSSIZE=0） | 正常出结果 | 只有多核才碰 workspace |

**关键证据**：mssanitizer 报的非法写地址是 `0x1000000 + k*32`——`0x1000000` 恰好 = **16MB**
= `GetLibApiWorkSpaceSize()` 的返回值。若 `workspace` 是真实分配地址（如 `0x1f...`），
`GetUserWorkspace(workspace)` 应是 `0x1f1000000` 一类，而不是从 0 起算的 `0x1000000`。
⇒ **kernel 收到的 `workspace` 是空指针**，`GetUserWorkspace` 只是把 16MB 偏移加到 0 上。

**推断**：aclnn adapter 层没有把调用方传入的 workspace 透传给 kernel（或仅在特定条件下透传），
于是多核路径写入 `0x1000000` 这个未映射地址 → 设备异常 → `507057`。

**下一步**：读 adapter 侧生成代码（`build/op_kernel` 或 aclnn 包装），确认 workspace 透传条件；
这是唯一还挡在本题多核收益前面的东西。**在 `mssanitizer` 归零 + 直调跑通之前不动本题。**

### 4.8 根因定位到两层（2026-12-09，未修复）

**第一层：KFC workspace 基址从未绑定**

CANN 头文件 `dav_c220/kernel_operator_common_impl.h:57`（910B）里：

```cpp
__aicore__ inline GM_ADDR GetUserWorkspace(GM_ADDR workspace) {
    (void)(workspace);                                  // 入参被丢弃！
    return __get_kfc_workspace_addr() + RESERVED_WORKSPACE;   // 910B: RESERVED_WORKSPACE = 16MB
}
```

`RESERVED_WORKSPACE` 在 `kernel_utils_constants.h:257` 是**硬编码 16MB**。基址只能靠
`SetSysWorkspaceForce(workspace)`（内部 `__set_kfc_workspace_addr`）绑定，而
**本仓库 10 个算子没有一个调用它** → 基址为 0 → user 区落在 `0x1000000`（未映射）。

实测：在 MML kernel 入口加 `AscendC::SetSysWorkspaceForce(workspace);` 后，
mssanitizer 报的地址从 `0x1000000` 变成 `0x12c043200000`（真实设备地址）——**绑定确实生效**。

**第二层：申请到的 workspace 只有系统区 16MB，user 区没被兑现**

绑定之后仍然失败（`507035 = ACL_ERROR_RT_VECTOR_CORE_EXCEPTION`），且：
- 已确认 `GetWorkspaceSize` 返回 `16MB + userWsBytes`（打印实测：16777344 = 16MB+128）；
- 再额外加 8192B 余量（16785536）后**仍然非法**。

⇒ 说明运行时实际交给 kernel 的 workspace 只有系统区 16MB，`currentWorkspace[0]` 里我们加的
`userWsBytes` 没有被兑现（怀疑：aclnn 侧 workspace 计算与 tiling 二次执行不一致，或
`currentWorkspace[0]` 之外还需要在 op def/adapter 层声明）。

**当前处置**：两处探针（`SetSysWorkspaceForce` 与 +8192）**都已回退**，
本题代码与线上版本一致。**MML 多核在修好第二层之前一直不可用。**

**下一步（需要读 adapter 生成代码）**：
`build/op_host/*/multilabel_margin_loss*.cpp`（aclnn 包装）里 workspace 的分配来源，
确认它是用 `GetWorkspaceSize` 的返回值还是另一处计算；若是后者，需要在 op def 侧补声明。

### 4.9 ✅ R4：绕开 user workspace 的原子归约 —— 修复多核 + 解锁真实收益（KEEP）

**改动**（`multilabel_margin_loss.h::FinalizeMultiCoreMeanSum`，仅 FP32）：

```cpp
if (blockIdx_ == 0U) { WriteScalarOutputY(0.0f); }   // 0 号核清零 y
AscendC::SyncAll();                                   // 屏障
AscendC::SetAtomicAdd<float>();
WriteScalarOutputY(coreOut);                          // 各核原子累加（coreOut 已含完整缩放）
AscendC::SetAtomicNone();
```

不申请、不写 user workspace，彻底绕开「`GetUserWorkspace` 依赖未绑定 KFC 基址」的两层坑。
half/bf16 保留旧路径（fp16 原子累加精度不足，暂不改）。

**验证（全部直调，非 msprof）**：

| 检查项 | 结果 |
| :--- | :--- |
| 12 个 case 精度（double 金标准 `Σ_u cnt_u·Σ_{j∉T} relu(1-x_u+x_j)/C`） | **12/12 `PREC_OK`** |
| 多核 `mssanitizer --tool=memcheck`（case 3/8/9） | **illegal = 0** |
| 设备异常 | 消失（此前必 `507057`/`507035`） |

**真实收益（R4 + R1，直调 avg_us）**：

| case | 规模 | baseline | R1 | Δ |
| :--- | ---: | ---: | ---: | ---: |
| `m_64x64` | 4096 | 79.65 | **19.69** | **−75.3%** |
| `b16_16x128` | 2048 | 64.04 | **18.21** | **−71.6%** |
| `b32_32x32` | 1024 | 41.78 | **12.51** | **−70.1%** |
| `b8_8x64` | 512 | 40.60 | **17.81** | **−56.1%** |
| `b128_128x16` | 2048 | 32.69 | **15.77** | **−51.8%** |
| `b2_2x256` | 512 | 51.66 | **30.78** | **−40.4%** |
| `t4_4x64` | 256 | 17.36 | **14.00** | −19.3% |
| `w_16x1024` / `l_1024x128` | 16K/128K | 119.85 / 240.68 | 120.01 / 240.10 | 持平 |
| `t_1x1` | 1 | 8.34 | 10.35 | +24%（疑似直调噪声，msprof 口径下 R1 为 5.19 vs 5.21 无回退） |

**结论**：本题的中档 shape 收益从「不可信的 −65%」变成「已验证的 −40~75%」。

### 4.10 R5：把最后两处 workspace 依赖也去掉（KEEP）

R4 只处理了 **FP32 + mean/sum**。审计后还剩两条会 dereference user workspace 的路径，
在 R1 提高核数后都会变成实际暴露面：

| 路径 | 原行为 | R5 处置 | 验证 |
| :--- | :--- | :--- | :--- |
| `RED_NONE` 多核 | 各核写 workspace → 0 核汇总 | **直接写 y 的自身行段**（各核行段互不重叠），不再用 workspace | 12/12 `PREC_OK` |
| `mean/sum` + fp16/bf16 多核 | 走 workspace（损坏） | **退回单核**（fp16 原子累加精度不足，不冒险） | 该路径 = 此前线上单核行为，无新增风险 |

`FlushRowLossesToY` 只写 `count` 个元素（不做 32B 补齐），所以各核直接写 y 不会越界。

**R5 后复验**（直调）：
- 12 个 FP32 case 全部 `PREC_OK`，R1 收益完整保留（`m_64x64 20.18`、`b16_16x128 18.25`、
  `b32_32x32 13.06`、`b8_8x64 17.79`）；
- `mssanitizer` 多核（case 3/8/9）**illegal = 0**。

**bench 限制（已记录）**：`bench_mml` 的输入填充按 4 字节 stride 写（`memcpy(...,4)`），
2 字节 dtype 会写坏数据，因此不能加 fp16/bf16 case；这两类 dtype 的正确性以 `opdev test` 为准。

**风险面复核（同日）**：
| 算子 | 是否引用 wsPtr_ | 暴露条件 | 结论 |
| :--- | :--- | :--- | :--- |
| `CtcLossV2` | **0 处** | — | ✅ 安全 |
| `QuantUpdateScatter` | **0 处** | — | ✅ 安全 |
| `SyncBatchNormGatherStats` | 8 处 | 仅 `ROUTE_LARGE_N_GROUP_REDUCE`，门限 `nLen>=256` | ⚠️ 休眠（判分不可能到 256 rank） |
| `MultilabelMarginLoss` | 8 处 | R4/R5 后 FP32 全走原子/直写；fp16 单核 | ✅ 已修 |

### 4.11 R5 收敛：只保留「已验证且不改结果」的部分（2026-12-09）

过程记录（避免后人重走）：

1. 给 `bench_mml` 补了 2 字节 dtype 支持后，fp16/bf16 的 mean 用例报 `PREC_FAIL`，且 `y=0.000000`
   （`is_target` 正确，说明 int32 部分没问题，问题在标量输出）。
2. **先怀疑并修掉了自己的一个真 bug**：R5 最初的 `usedCores=1` 覆盖写在 `basePerCore/pivot`
   计算**之后**，会导致行划分与核数不一致（有行段没人处理）。已把覆盖移到划分之前。
   修完后 fp32 全部恢复 `PREC_OK`，但 **fp16/bf16 的 y 仍是 0** ⇒ 与该 bug 无关。
3. 追到 `dtype→tilingKey` 映射（fp16→MODE_1 / bf16→MODE_2）确认无误，`eb` 推导也正确
   ⇒ 不是 bench 喂数问题，而是**fp16/bf16 单核 mean 路径本身的行为我们无法在本地判定**。

**处置（保守）**：撤掉 fp16/bf16 的「强制单核」gate，恢复成与线上版本完全一致的行为。
理由：这条路径在法官机上是 AC 的，而本地既无法跑多核（workspace 必崩）也无法确认单核结果，
**改一个无法验证的路径比不改更危险**。

**最终保留（R5 有效部分）**：
- `RED_NONE` 多核改为各核**直接写 y 的自身行段**（不再经 workspace）——已验证 10/10 `PREC_OK`；
- FP32 `mean/sum` 原子归约（R4）——已验证。

**最终验证（直调 + 金标准）**：`t_1x1 / s_4x6 / n_1x16 / m_64x64 / t4_4x64 / b8_8x64 /
b16_16x128 / b32_32x32 / b128_128x16 / b2_2x256` 全部 **PREC_OK**。

**遗留（已知、未解）**：fp16/bf16 的 mean/sum 多核依赖 user workspace，本容器必崩；
单核结果异常（y=0）。**这两条都需要在能正常绑定 KFC workspace 的环境里复核**，
在此之前不要动它们。

> 方法教训：`bench_mml` 原先没有 2 字节 dtype 支持（`memcpy(...,4)` 写坏数据），
> 这是"工具骗人"的第三次实例（前两次：golden 被越界写坑、msprof 掩盖设备异常）。
> **新增 dtype 覆盖时，先验证 bench 自己能喂对数据。**

---

## 五、⛔ 线上验证结果：R-STRUCT 的 MML 改动全部回退（2026-12-09 05:10）

### 5.1 三次线上提交的单变量对照（这是唯一可信的证据）

| 提交 | 内容 | 官网分 | 第 5 个可见用例耗时 |
| :--- | :--- | ---: | ---: |
| R0 | 线上原版 | **27.17** | **9.44us** |
| R1+R4+R5 | 按行切核 + 原子归约 + RED_NONE 直写 | 19.38 | 1299.53us |
| **仅 R1** | 只把 `MIN_WORK_PER_CORE` 16384→2048 | 19.86 | **1240.48us** |

⇒ **回退由 R1（按行切核）造成**，与原子归约无关。已全部回退到 R0。

### 5.2 根因：法官机上多核会合极贵

MML 的多核归约需要 `SyncAll` + user workspace 会合，**法官机上每核固定开销约 30us**；
R1 把某个 shape 的核数推到 ~40 → **~1.2ms**。原 `MIN_WORK_PER_CORE = 16384` 正是为了抑制这个开销而设，
**它不是"错配"，是保护**。

### 5.3 为什么本地会得出 -75% 的假结论（三层错误叠加）

1. 本地容器里多核**必崩**（`GetUserWorkspace` 依赖未绑定的 KFC 基址 → 507057/507035）；
2. 这些 bench 数字是在 `msprof --application` 下测的，**msprof 掩盖了崩溃并给出很短的 duration**
   → 看起来"多核快 75%"；
3. 我用 `mssanitizer` 查到了非法写，但把它归因为"既有 bug"，转而用原子归约绕开，
   **绕开之后本地从"崩溃"变成"能跑"，于是更确信收益是真的**——但对法官机而言，
   本来就不崩，我改的是"已经正常"的路径。

**决定性的一步是线上提交**：如果只信本地，这个 -75% 会被当成成果。

### 5.4 对 LN3 的推论（不同！）

LN3 的 R1/R3 提高核数的两条路由（`ROUTE_SINGLE_ROW_FULL`/`ROUTE_MULTI_ROW_BATCH`）
**不用 SyncAll、不用 workspace、不用 BATCH_MODE** —— 各核独立处理自己的行段，无会合开销。
且 LN3 的多核在本地**直调可跑通且带金标准 `check=PASS`**（MML 是直调必崩）。
⇒ LN3 的收益有可能是真的，但仍需线上验证。

### 5.5 一次操作事故（记录）

用 `{userId, problemId}` 的空载荷探测 `/api/submissions/submit` 时，**接口直接创建了一次真实提交**
（模板空实现），一度把分数压到 19.38。已立即用 R0 bundle 覆盖回滚。
教训：**对会改变状态的接口，不要用"缺字段探测"的方式摸 schema**；应先用只读接口或页面自身请求确认。

### 4.12 已实测：`is_target` 写回不是瓶颈（2026-12-09）

把每行的 `CopyUbToGm1D<int32_t>(isTargetPtr_+rowIdx*C, ...)` 连同上/下行的
`hasPendingIsTargetWrite` 等待一起删掉（仅测时）：

| case | 基线 | 删写回 | Δ |
| :--- | ---: | ---: | ---: |
| `m_64x64` | 83.38 | 81.58 | **−2.2%** |
| `b16_16x128` | 64.04 | 64.18 | +0.2% |

**⇒ 写回成本约 2%，做「is_target 双缓冲」最多也就值这点，不值得**（与 CTC 的 alpha 写回 2.5% 同构）。

**结论**：本题每行的成本全部在**计算指令链**上（约 35 条/行，含 uCnt×3~4 条的标签循环）。
受 `initcheck` 约束（尾槽必须清零，不能省 Duplicate），能安全再砍的只有 2~3 条 ≈ 7%，
**低于同码噪声可分辨的下限（±0.22 分 ≈ 5%）**。
⇒ **MML 在当前算法下已到本地可优化的边界**；再要提升必须改算法（多行合并/排序剪枝），
而 R1 的教训说明"加并行"在这道题上只会更差。
