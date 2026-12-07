# LayerNormV3 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：BF16 7-bit 顺序累加对齐 + 独立可选输出 + 广义 gamma/beta 广播（88/88 PASS） | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- *(暂无记录；如遇到负优化、WA、TLE 或编译器坑，请按 `[DEAD-END-XX]` 格式追加于此。)*

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

**实测（P1 摸底，5 例 `msprof --aic-metrics=PipeUtilization`）**

| 项 | 值 |
| :--- | :--- |
| 5 例耗时 | 12.10 / 11.26 / 10.74 / 11.00 / 11.14 us（中位数 **11.14**） |
| Block Num | **1**（平台有 40 个 AIV） |
| vec / scalar / mte2 / mte3 | 0.09 / 0.41 / 0.17 / 0.05 |
| ratio 之和 | 0.71 |
| icache_miss | **0.14**（阈值 0.05） |

**指令级仿真（`./scripts/opdev sim LayerNormV3 0`，0 卡时）**

| pipe | 仿真时间(us) | 占比 | cycles |
| :--- | ---: | ---: | ---: |
| SCALAR | 21.98 | 80.7% | 42,492 |
| VECTOR | 3.90 | 14.3% | 6,870 |
| MTE2 | 0.82 | 3.0% | 1,456 |
| MTE3 | 0.39 | 1.4% | 698 |

| Top 指令 | pipe | 调用次数 | cycles | 占比 |
| :--- | :--- | ---: | ---: | ---: |
| `STP_XI_XJ_XN` | SCALAR | 47 | 11,473 | 22.9% |
| `ST_XD_XN_IMM` | SCALAR | 180 | 11,312 | 22.6% |
| `STI_XN_IMM` | SCALAR | 64 | 11,154 | 22.2% |
| `MOVEMASK` | VECTOR | 168 | 3,048 | 6.5% |
| `BAR` | VECTOR | 74 | 2,864 | 5.8% |

**判型：SCALAR + ICACHE（标量存栈主导，非向量计算）**

向量计算只占 14.3%，而标量存栈类指令（`STP`/`ST_XD`/`STI`）合计 **68%** cycle。说明 4×6×8 这种极小张量下，kernel 的时间几乎全花在**函数桩/寄存器保存**与索引算术上，均值-方差-归一化的向量运算根本不是瓶颈。

**待尝试（按顺序，单变量）**

- [ ] **H1 砍掉标量前导**：把 normalize 的 shape/stride/axis 归一化计算全部下沉 `_tiling.cpp`，kernel 内只读 tiling 常量；目标 `STP_XI_XJ_XN` 调用数 47 → <15
- [ ] **H2 消大栈数组**：检查 kernel 内 `= {}` 零初始化的栈数组与按 N 展开的临时量，改为 `TBuf` 或按实际块数初始化
- [ ] **H3 一次遍历求 sum/sumSq**：现在若为两遍扫描，合并成一遍可省一次 UB 往返 + 一次跨核同步
- [ ] **H4 压 icache**：`icache_miss=0.14`（阈值 0.05 的 2.8 倍）→ tilingKey 拆冷热路径 / 折叠模板
- [ ] 每步先用 `./scripts/opdev sim LayerNormV3 0` 验证目标指令 cycles 下降，再上真机。

> 公共背景：本机 `samples/build` 的 5 个 case 形状**完全相同**且极小（见上表 Input Shapes），
> 与官网 5 个展示用例不是同一批 shape。因此这里的判型用于「结构归因」，
> 绝对耗时不能直接与官网分对标；跨题可比的是 **pipe 占比与 Top 指令结构**。
