# ConfusionTransposeD 调优历史与避坑台账 (TUNING_LOG)

> **平台基线**：Ascend 910B3（CANN 9.0 / 9.1，40 AIV）  
> **规则**：每次只做单变量改动；无论成败必须回写本表，防止团队重复试错。

---

## 一、 版本演进与官网得分快照

| 轮次 | 日期 & 作者 | Git Commit / 7-File SHA256 | 单变量核心改动 | 代表用例实测（小 / 中 / 大 Shape） | 精度 & `memcheck` | 官网状态 & 得分 | 决策 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Base | 2026-11 @Bright | `149a031` | 首轮功能通关基线：全量 0/120 + mssanitizer 0 错 + 9/9 泛化 bit-exact PASS | 待补充 `msprof` 基线 | PASS / 0错 | AC / 待补录 | `BASELINE` |

---

## 二、 已证伪路线与踩坑黑名单（Dead-Ends & Gotchas）

> **后来者必读**：凡以下注明 `禁止重试` 的方案，不得在无新前置条件的情况下重复尝试。

- *(暂无记录；如遇到负优化、WA、TLE 或编译器坑，请按 `[DEAD-END-XX]` 格式追加于此。)*

---

## 三、 当前瓶颈诊断与待尝试方向（Backlog）

**实测（P1 摸底，5 例 `msprof --aic-metrics=PipeUtilization`）**

| 项 | 值 |
| :--- | :--- |
| 5 例耗时 | 8.06 / 8.40 / 8.50 / 8.10 / 8.16 us（中位数 **8.16**） |
| Block Num | **1**（平台有 40 个 AIV） |
| vec / scalar / mte2 / mte3 | 0.00 / 0.43 / 0.32 / 0.22 |
| ratio 之和 | 0.96 |
| icache_miss | **0.07**（阈值 0.05） |

**指令级仿真（`./scripts/opdev sim ConfusionTransposeD 0`，0 卡时）**

| pipe | 仿真时间(us) | 占比 | cycles |
| :--- | ---: | ---: | ---: |
| SCALAR | 12.37 | 81.1% | 23,658 |
| MTE2 | 1.42 | 9.3% | 2,825 |
| MTE3 | 1.15 | 7.5% | 2,073 |
| FLOWCTRL | 0.12 | 0.8% | 219 |

| Top 指令 | pipe | 调用次数 | cycles | 占比 |
| :--- | :--- | ---: | ---: | ---: |
| `STP_XI_XJ_XN` | SCALAR | 31 | 7,749 | 28.1% |
| `ST_XD_XN_IMM` | SCALAR | 97 | 7,130 | 25.9% |
| `MOV_SRC_TO_DST_ALIGN` | MTE3 | 16 | 4,617 | 15.8% |
| `STI_XN_IMM` | SCALAR | 17 | 3,861 | 14.0% |
| `LD_XD_XN_IMM` | SCALAR | 234 | 1,769 | 5.9% |

**判型：SCALAR（标量地址计算主导）**

**VECTOR 占比 0.00**——这题完全没用向量单元，纯搬运算子。SCALAR 81.1%，其中标量存 31+97+17 次合计 68%；`STP_XI_XJ_XN` 31 次（栈溢出）说明维度变换的索引推导写得很重。`ratio_sum=0.96` 说明三条 pipe 确实在跑，但都被标量串行卡住。

**待尝试（按顺序，单变量）**

- [ ] **H1 多级索引表前置**：把 perm/shape 推导出的「段起点+段长」表全部在 tiling 算好，kernel 只按表搬运（PadV3Grad 的 `TransDataTo5HD` 经验可直接复用）
- [ ] **H2 走 TransDataTo5HD**：常见 4D 组合用硬件转置指令替代手工 `DataCopy` 循环，tilingKey 分流
- [ ] **H3 消栈溢出**：`STP_XI_XJ_XN` 31 次 → 目标 <10
- [ ] 每步先用 `./scripts/opdev sim ConfusionTransposeD 0` 验证目标指令 cycles 下降，再上真机。

> 公共背景：本机 `samples/build` 的 5 个 case 形状**完全相同**且极小（见上表 Input Shapes），
> 与官网 5 个展示用例不是同一批 shape。因此这里的判型用于「结构归因」，
> 绝对耗时不能直接与官网分对标；跨题可比的是 **pipe 占比与 Top 指令结构**。
