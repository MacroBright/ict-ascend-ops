# SyncBatchNormGatherStats 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：跨核统计量二阶归约逐比特对齐，官网已 PASS | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- *(暂无记录；如遇到负优化、WA、TLE 或编译器坑，请按 `[DEAD-END-XX]` 格式追加于此。)*

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

**实测（P1 摸底，5 例 `msprof --aic-metrics=PipeUtilization`）**

| 项 | 值 |
| :--- | :--- |
| 5 例耗时 | 8.90 / 9.14 / 9.24 / 9.60 / 9.42 us（中位数 **9.24**） |
| Block Num | **1**（平台有 40 个 AIV） |
| vec / scalar / mte2 / mte3 | 0.19 / 0.34 / 0.22 / 0.07 |
| ratio 之和 | 0.81 |
| icache_miss | **0.17**（阈值 0.05） |

**指令级仿真（`./scripts/opdev sim SyncBatchNormGatherStats 0`，0 卡时）**

| pipe | 仿真时间(us) | 占比 | cycles |
| :--- | ---: | ---: | ---: |
| VECTOR | 53.67 | 73.6% | 97,079 |
| SCALAR | 16.95 | 23.2% | 32,302 |
| MTE2 | 1.68 | 2.3% | 2,984 |
| MTE3 | 0.52 | 0.7% | 929 |

| Top 指令 | pipe | 调用次数 | cycles | 占比 |
| :--- | :--- | ---: | ---: | ---: |
| `BAR` | VECTOR | 170 | 92,988 | 70.8% |
| `ST_XD_XN_IMM` | SCALAR | 105 | 12,796 | 9.8% |
| `STP_XI_XJ_XN` | SCALAR | 27 | 7,883 | 6.0% |
| `STI_XN_IMM` | SCALAR | 32 | 6,196 | 4.7% |
| `MOV_SRC_TO_DST_ALIGN` | MTE3 | 9 | 2,870 | 2.2% |

**判型：BARRIER（同步屏障主导）**

**`BAR` 一条指令占 70.8% cycle，调用 170 次**——数据只有 6 个元素，却执行了 170 次屏障。这是六道题里唯一「不是标量问题」的，也与它 `VECTOR 73.6%` 的表面象矛盾：那 73.6% 里有 70.8% 是屏障。统计量二阶归约的同步结构过密是首要嫌疑。

**待尝试（按顺序，单变量）**

- [ ] **H1 合并屏障**：把逐次 `PipeBarrier`/`SetFlag-WaitFlag` 合并为按块一次；目标 `BAR` 调用 170 → <40
- [ ] **H2 二阶归约改单次 SyncAll**：若现在是「每核各算一段 → 多次跨核同步 → 再归约」，改成一次 `SyncAll` + workspace 归约
- [ ] **H3 复核 n 与 blockDim**：数据仅 1×6，若仍按 40 核切分再归约，同步次数被核数放大——先确认 blockDim 是否该收敛
- [ ] 每步先用 `./scripts/opdev sim SyncBatchNormGatherStats 0` 验证目标指令 cycles 下降，再上真机。

> 公共背景：本机 `samples/build` 的 5 个 case 形状**完全相同**且极小（见上表 Input Shapes），
> 与官网 5 个展示用例不是同一批 shape。因此这里的判型用于「结构归因」，
> 绝对耗时不能直接与官网分对标；跨题可比的是 **pipe 占比与 Top 指令结构**。
