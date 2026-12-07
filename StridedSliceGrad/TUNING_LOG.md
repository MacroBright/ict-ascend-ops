# StridedSliceGrad 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：.DataTypeForBinQuery 折叠 240->4 个 .o（31.4s），13/13 对抗矩阵 bit-exact PASS | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |
| **B0** | 2026-12-07 @lead | 未改动（`149a031`） | **基线实测**：无代码改动，5 例 `msprof --aic-metrics=PipeUtilization` 分量采集 | c0 11.96 / c1 11.42 / c2 11.26 / c3 11.52 / c4 11.42 us（block=1） | 沿用首轮 13/13 PASS | AC 38.04（2026-12-03 PUB） | `BASELINE` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- *(暂无记录；如遇到负优化、WA、TLE 或编译器坑，请按 `[DEAD-END-XX]` 格式追加于此。)*

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

**实测证据（B0，5 例中位数）**

| Case | Task Duration | Block Num | scalar | mte2 | mte3 | vec | icache_miss |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| c0 | 11.96 us | **1** | 0.43 | 0.17 | 0.07 | 0.01 | **0.137** |
| c1 | 11.42 us | **1** | 0.41 | 0.18 | 0.07 | 0.01 | 0.127 |
| c2 | 11.26 us | **1** | 0.41 | 0.20 | 0.07 | 0.01 | 0.123 |
| c3 | 11.52 us | **1** | 0.41 | 0.16 | 0.07 | 0.01 | 0.125 |
| c4 | 11.42 us | **1** | 0.45 | 0.19 | 0.07 | 0.01 | 0.126 |

判型（`scripts/swarm/perf_aggregate.py`）：`LOW_PARALLEL + ICACHE + SCALAR`。

1. **只用 1 个核**（`Block Num=1`，平台有 40 个 AIV）。四 pipe 占比之和仅 0.68，
   说明既没打满任何一条流水，也没吃满并行度——这是 11.5us 的第一嫌疑。
2. **`aiv_icache_miss_rate ≈ 0.13`**（阈值 0.05 的 2.6 倍）→ 代码体/分支过大，取指本身就是瓶颈。
3. **scalar 占 0.41~0.45** → 索引/步长/掩码的标量计算在单核内串行放大。

**指令级仿真证据（`./scripts/opdev sim StridedSliceGrad 0`，0 卡时）**

| pipe | 占比 | cycles |
| :--- | ---: | ---: |
| **SCALAR** | **94.2%** | 82,548 |
| MTE2 | 3.3% | 2,826 |
| MTE3 | 2.0% | 1,758 |
| VECTOR | 0.4% | 326 |

Top 指令全是标量**入栈/存栈**：

| 指令 | pipe | 调用次数 | cycles | 占比 |
| :--- | :--- | ---: | ---: | ---: |
| `STP_XI_XJ_XN`（store pair，栈溢出） | SCALAR | 268 | 59,609 | **69.7%** |
| `ST_XD_XN_IMM` | SCALAR | 128 | 6,527 | 7.5% |
| `STI_XN_IMM` | SCALAR | 29 | 5,207 | 6.1% |
| `STI_XN_XM` | SCALAR | 22 | 4,570 | 5.4% |
| `MOV_SRC_TO_DST_ALIGN` | MTE2 | 9 | 3,351 | 3.9% |

→ 结论：kernel 里**寄存器压力过大导致大量栈溢出（stack spill）**，单核内 70% 的 cycle 花在
"把寄存器写回栈"上。这与 `icache_miss 0.13`、`Block Num=1` 三者是同一种病：标量代码体过大 + 未并行。

**待尝试（按顺序，单变量）**

- [ ] **H1 多核切分**：把输出按 batch/行块切到 40 核（当前 `Block Num=1`），预期 −60% 以上；只改 `_tiling.cpp`。
- [ ] **H2 消栈溢出（最高优先）**：把 kernel 内的大栈数组/循环变量搬到 `TBuf` 或 tiling 常量，
      目标让 `STP_XI_XJ_XN` 的调用次数从 268 降到 <50（用 `opdev sim` 直接验证，0 卡时）。
- [ ] **H3 索引预计算下沉 Host**：begin/end/stride/mask 的地址计算搬到 `_tiling.cpp`，kernel 内只做直线搬运。
- [ ] **H4 tilingKey 拆冷热路径**：32B 对齐纯 `DataCopy` 与非对齐 `DataCopyPad` 分离，压 `icache_miss`。
- [ ] 每步先用 `./scripts/opdev sim StridedSliceGrad 0` 验证目标指令 cycles 下降，再上真机。
