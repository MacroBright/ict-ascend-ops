# QuantUpdateScatter 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：消除 SetDeqScale 可变全局符号（.bl_uninit=0x18），14/14 对抗矩阵 bit-exact | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- *(暂无记录；如遇到负优化、WA、TLE 或编译器坑，请按 `[DEAD-END-XX]` 格式追加于此。)*

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

> **状态：已结题（2026-12-08）** —— 在「官网 iterations=5 + 当前虚拟化实例」口径下判定为已达可测瓶颈。
> 完整证据链、已证伪路线与残差清单见 [../docs/CLOSURE_6OPS.md](../docs/CLOSURE_6OPS.md)。
> 下面的内容保留为历史记录，不再继续投入。


**实测（P1 摸底，5 例 `msprof --aic-metrics=PipeUtilization`）**

| 项 | 值 |
| :--- | :--- |
| 5 例耗时 | 7.66 / 7.66 / 7.58 / 7.78 / 7.56 us（中位数 **7.66**） |
| Block Num | **1**（平台有 40 个 AIV） |
| vec / scalar / mte2 / mte3 | 0.03 / 0.40 / 0.31 / 0.05 |
| ratio 之和 | 0.78 |
| icache_miss | **0.16**（阈值 0.05） |

**指令级仿真（`./scripts/opdev sim QuantUpdateScatter 0`，0 卡时）**

| pipe | 仿真时间(us) | 占比 | cycles |
| :--- | ---: | ---: | ---: |
| SCALAR | 14.41 | 83.9% | 27,243 |
| MTE2 | 1.26 | 7.3% | 2,224 |
| VECTOR | 1.10 | 6.4% | 1,918 |
| MTE3 | 0.26 | 1.5% | 462 |

| Top 指令 | pipe | 调用次数 | cycles | 占比 |
| :--- | :--- | ---: | ---: | ---: |
| `ST_XD_XN_IMM` | SCALAR | 101 | 8,685 | 28.2% |
| `STI_XN_IMM` | SCALAR | 42 | 7,082 | 22.8% |
| `STP_XI_XJ_XN` | SCALAR | 29 | 6,873 | 22.1% |
| `MOV_OUT_TO_UB` | MTE2 | 5 | 1,832 | 6.1% |
| `LDP_XI_XJ_XN` | SCALAR | 19 | 1,594 | 5.2% |

**判型：SCALAR + ICACHE（标量主导）**

SCALAR **83.9%**，标量存三类合计 73%；向量只 6.4%。`icache_miss=0.16`（阈值 3.2 倍）。数据 1×2×32，说明索引/量化参数解包这类标量活完全压过了计算。

**待尝试（按顺序，单变量）**

- [ ] **H1 索引与 scale 解包前置**：offset/scale 的重复读取与地址计算前置到 tiling；目标 `LD_XD_XN_IMM` 234→x 类标量读大幅下降
- [ ] **H2 标量写入改向量**：`ST_XD_XN_IMM` 101 次/`STI_XN_IMM` 42 次都是标量写 → 改 `DataCopy` 块写
- [ ] **H3 压 icache**：拆 tilingKey：重复索引路径与唯一索引路径分离
- [ ] 每步先用 `./scripts/opdev sim QuantUpdateScatter 0` 验证目标指令 cycles 下降，再上真机。

> 公共背景：本机 `samples/build` 的 5 个 case 形状**完全相同**且极小（见上表 Input Shapes），
> 与官网 5 个展示用例不是同一批 shape。因此这里的判型用于「结构归因」，
> 绝对耗时不能直接与官网分对标；跨题可比的是 **pipe 占比与 Top 指令结构**。
