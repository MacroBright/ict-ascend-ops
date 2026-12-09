# QuantUpdateScatter 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape, first5 us） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：消除 SetDeqScale 可变全局符号（`.bl_uninit=0x18`），14/14 对抗矩阵 bit-exact | 见 §三 P1 摸底（单形状 7.66us） | PASS / 0错 | AC / 45.56 | `BASELINE` |
| **QUS-R0** | 2026-12-09 @Bright | champion bundle `e97b3c19`（＝线上 45.56 同代码） | **无代码改动**：补齐 17-case 形状矩阵 + 金标准 + 三点 floor 消融（补历史欠账） | idx0=5.63 / idx2=8.10 / idx13=12.26 / idx16=59.56（3 次中位） | **17/17 金标准 PASS**；多核 Phase A 有 `mssanitizer` WARNING（见 §二 G-01） | 未提交 | `EVIDENCE` |
| **QUS-E2** | 2026-12-09 @Bright | 待 commit（仅 `tiling.cpp:41` 一行） | `MIN_BYTES_PER_CORE` **16384→8192**（单变量） | 多核中/大 **−9~13%**：idx8 12.48→10.90、idx9 14.06→12.75、idx10 17.74→15.68、idx11 16.31→14.46、idx4 14.37→13.41；小 shape 噪声内（idx1 +2%、idx3 +3.4%） | **17/17 金标准 PASS**；官方 `opdev test` **PASS（0/64）**；memcheck 0 ERROR | **45.62（+0.06，噪声内）** | `KEEP-NEUTRAL` |

> **E2 核数变化**（按预期翻倍）：idx8 2→4、idx9 3→6、idx10 24→40、idx11 8→16、idx13 6→12、idx4 32→40；
> 小 shape（idx0/1/2/5/6/7/12/14/15）核数不变。

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

- **[G-01] 多核 Phase A 的 `mssanitizer` "out of bounds" WARNING 是工具误报，不是内核越界（2026-12-09）**
  - 现象：`usedCores ≥ 6` 的 case（idx10/11/13/16）在 `--tool=memcheck` 下，`CopyVarToOut` 的每核写被报
    `WARNING: out of bounds of size N`，且仅 aiv(1..n) 报、aiv(0) 不报。
  - 反证：① 分配表显示 `var_out` 区间 `0x…32000` size 32800，告警地址 `0x…33540~38a40` **落在区间内**；
    ② 把 `var_out` 额外多分配 1MB，告警数**不变**；③ 同一运行下 **golden bit-exact PASS**；
    ④ 令 `var_out == var`（`BENCH_ALIAS`，跳过 Phase A）告警**全部消失**；⑤ 单/2 核 case 从不出现。
  - 结论：工具对「多 AIV 写同一 GM」的 Phase A 拷贝误归因（WARNING 级、非 ERROR）。**禁止据此反复"修" Phase A**；
    改核数后仍以 golden + `opdev test` 为准。

- **[ANTI-002] 热路径禁止动态选择 `DataCopy`/`DataCopyPad`**：沿用仓库红线；`canFastCopy` 为编译/运行期只读判断，不做每元素分支。
- **[ANTI-001] 禁止 `TQueBind` 双槽并发**：CANNJudge 必 TLE（ConcatD 已验证）。

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

> **2026-12-09 证据更正**：此前「仅做过 P1 单形状摸底、按同构推断 ≈0」的结论已被本节的矩阵 + 消融实测替代。
> 判型从「SCALAR 83.9%」更正为 **「拷贝 / 冷 GM 延迟受限」**：小 shape 的体耗几乎全是必要的多张量 GM 往返，
> 而非标量解包。依据见下。

### 3.1 形状矩阵（17 case，`perf_records/*_benchmatrix`，3 次中位 first5 us）

| idx | name | var | block | route(推断) | blk | med first5 | 说明 |
| --: | :--- | :--- | --: | :--- | --: | --: | :--- |
| 0 | t_1x1x32 | [1,1,32] | 1 | BS | 1 | **5.63** | 极小/地板 |
| 1 | s_1x2x32 | [1,2,32] | 1 | BS | 1 | **5.6** | 官方 sample 量级 |
| 2 | m_8x16x64 | [8,16,64] | 4 | BS | 1 | **8.10** | 8 bs |
| 3 | l_1024x64 | [1,1024,64] | 8 | BS | 4 | 9.22 | 大 var 拷贝 |
| 4 | xl_4096x128 | [1,4096,128] | 16 | BS | 32 | 14.37 | Phase A 主导 |
| 5 | a_L32_b8 | [8,16,32] | 8 | BS | 1 | 8.92 | 32B 对齐 |
| 6 | u_L30_b8 | [8,16,30] | 8 | BS | 1 | 11.74 | 非对齐 **+2.8us** |
| 7 | u_L33_s17 | [8,17,33] | 8 | BS | 1 | 12.64 | 非对齐+奇数 |
| 8 | m_bigblock | [8,32,64] | 24 | BS | 2 | 12.48 | |
| 9 | batch_big | [32,16,64] | 8 | BS | 3 | 14.06 | 大 totalBs |
| 10 | row_like | [1,1,4096,64] | 2048 | **ROW** | 24 | 17.74 | |
| 11 | large_L | [2,4,16384] | 1 | **LARGE** | 8 | 16.31 | colTiles=4 |
| 12 | tiny_L1 | [8,16,1] | 4 | BS | 1 | 8.94 | 退化 L=1 |
| 13 | multi_core | [16,16,128] | 16 | BS | 6 | 12.26 | |
| 14 | edge_idx | [8,16,64] | 4 | BS | 1 | 8.26 | 边界索引 |
| 15 | k_gt1_4d | [3,4,5,32] | 2 | BS | 1 | 8.79 | 4D |
| 16 | stream_idx | [4096,8,32] | 2 | BS | 40 | **59.56** | 流式索引/4096 bs |

### 3.2 三点 floor 消融（`first5`，us）

| idx | launch | +Init | full | Init | body | body% | blk |
| --: | --: | --: | --: | --: | --: | --: | --: |
| 0 | 2.72 | 3.03 | 5.56 | 0.31 | 2.53 | 45.5% | 1 |
| 2 | 2.70 | 3.01 | 8.08 | 0.31 | 5.07 | 62.7% | 1 |
| 11 | 4.29 | 4.95 | 17.53 | 0.66 | 12.58 | 71.8% | 8 |
| 13 | 3.94 | 4.73 | 12.27 | 0.79 | 7.54 | 61.5% | 6 |

**判读**：① 单核 launch 地板 2.7us，多核抬到 3.9~4.3us（+1.2~1.6）；② idx0 单 batch 体耗 **2.53us / 32 元素**，
idx2 每多一 bs ≈ +0.36us —— 与 LN3 的「拷贝路径 2.7~4.1us、EnQue/DeQue 不是成本」同构；
③ 故小 shape 的可压空间来自**减少/合并 GM 往返与每 bs 固定握手**，不是删向量算术。

### 3.3 E2 实测（`MIN_BYTES_PER_CORE` 16384→8192）

多核中/大 shape 稳定 −9~13%（3 次中位），小 shape 噪声内；官方 `opdev test` 0/64 通过，官网 **45.62（+0.06，噪声内）→ 官方性**。
> **注**：原本「判分大概率含中/大档」的推断，已被 §3.5 的官网逐点回读**证伪**——判分全是 5~7us 小 shape，故 E2 自然中性。

### 3.5 官网逐测试点证据（2026-12-09 提交回读，决定性；推翻 §3.3 的推断）

| 测试点 | 1 | 2 | 3 | 4 | 5（6~50 掩码） |
| :--- | --: | --: | --: | --: | --: |
| **TBest** | 3.48 | 3.72 | 3.68 | 3.57 | 3.80 |
| **我们** | 5.36 | 5.70 | 6.09 | 5.33 | 7.13 |

**结论**：① 判分点是 **5~7us 的小 shape**（与 idx0/1/2/5/14 同档），**不是** E2 改善的多核中/大档 → 解释 E2 官方中性；
② TBest ≈ 3.5~3.8us ≈ 单核 launch 地板（我们实测 2.7 ＋ Init 0.3 ≈ 3.0）→ 对手把**小 shape body 压到 ≈0.5~0.8us**，
而我们 body ≈ **2.5us**（§3.2 idx0）。**主战场是「单核小 shape 的 body」，目标 2.5us → <1us，而非继续加核。**

### 3.4 待尝试（按 ROI，单变量）

- [ ] **H-BODY 单核小 shape 体耗（最高，§3.5 定级）**：目标 idx0/1/2 的 body **2.5us → <1us**。逐条单变量、先用 bench idx0/2 直调测准：
  - 精简 `LoadQuantParamsSlice`：两次 `Duplicate` 预填 + 逐元素 `SetValue` 尾槽 + 6 组 flag → 一次 `Duplicate` + 一次带 padding 的 `DataCopyPad`；
  - 缩短向量链：`Div→Add→Maxs→Mins→Cast(RINT)→Cast(fp32)→Cast(half)→Cast(int8)` 共 9 条向量指令 + 8 个同-pipe barrier，评估 clamp 与多级 Cast 能否合并；
  - 合并 GM 往返：小 shape 下 `var→var_out` 全量 Phase A 拷贝与少量散射写可能合并/省略（仅当 var_out 与 var 非别名且判分不依赖未写区时谨慎验证）；
  - 队列税：`TQue→TBuf`（仅当 bench/ sim 显示 `Alloc/EnQue/DeQue` 显著；MML/LN3 同类改写中性，不先验假定）。
- [ ] **H16 每-bs 批处理（中；§3.5 表明当前判分不含大 bs，降级）**：idx16=59.6us 为离群点，4096 bs × 每 bs 读/写握手；合并连续 bs 读、按 (u0,idxA) 聚合写。
- [ ] **H-L 非对齐尾轴（中）**：idx6/7 比对齐 idx5 慢 2.8~3.7us；验证 `DataCopyPad` 握手能否合并（禁止每元素分支）。
- [ ] **H-LARGE（低）**：idx11 的 `LoadQuantParamsSlice` 每 colTile 重载 → 一次载入 + 分片复用。
- [ ] **H-Q 队列税（条件）**：同 H-BODY 子项。

> 禁止再次把本项目判成「SCALAR 受限」：P1 的 83.9% 只来自 `1×2×32` 单形状，矩阵证明小 shape 体耗是 GM 延迟、非标量解包。
