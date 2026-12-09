# 华为 ACT 第一轮 10 道算子打榜总榜 (SCOREBOARD)

> **团队协作使用规则**：
> 1. **动手前先认领**：在准备优化某个算子前，将「当前认领人」改为自己（并建议在独立分支修改），避免多人同时修改同一算子的 7 个核心文件引发冲突。
> 2. **防重复试错**：动手前必读对应 `<Op>/TUNING_LOG.md` 的「已证伪路线与踩坑黑名单」。
> 3. **更新纪律**：刷新官网最高分后同步更新本表；所有成功/失败轮次明细写入各算子的 `TUNING_LOG.md`。

| 算子 | 算子类型 | 当前最高官网得分 | 官网状态 | 对应版本 / 备注 | 当前认领人 | 当前最优版本核心优化摘要 |
| :--- | :--- | :---: | :---: | :--- | :---: | :--- |
| `ConcatD` | 搬运 / 视图 | **53.66** *(PUB)* | AC | 提交 2026-11-23；本地代码与该提交仅差 3 行注释（已哈希核对） | 空闲 | R3: `TBuf` Ping-Pong + 328B Tiling 瘦身；R4: 双 `tilingKey` + 去栈清零/除法 + 真 1-ahead（`16MB_d1=1.70 TB/s`），官网 53.66 |
| `PadV3Grad` | 搬运 / 反向 | **40.22** *(V3-C)* | AC | R0 `17.28` -> R7.1 `32.67` -> R11.1 `33.79` -> V2-C `39.98` -> V3-C `40.50` (Rank 113, 2026/12/03) | Antigravity-Swarm (V4) | V3-C (30-Key 专核): `TransDataTo5HD` (`MiniHW`/`Mini3D`/`LargeHSmallW`+1D Gather) + `WPadOnly` + `UltraTiny` + 200B Tiling（本地 25 全集 `18.15us`；按 ROI 暂存轮转） |
| `StridedSliceGrad` | 搬运 / 反向 | **38.22** *(PUB)* | AC | 首轮已通关（待专项调优） | 空闲 | `.DataTypeForBinQuery` 折叠 240->4 个 `.o`（31.4s），13/13 对抗矩阵 bit-exact PASS |
| `ConfusionTransposeD` | 搬运 / 视图 | **46.24** *(R5)* | AC | 4B 转置改硬件 5HD（16×8）：`d2_64x128` −88%、`d3_8x16x32` −89%；+4.28 官网兑现。R5：`LAST_DIM_CONTIGUOUS` 全量暂存+单次搬出（握手 2N→N+1）+ 4KB 小 shape 门控（`unaligned` −31%、4D −5%、`s_2345` 退化消除）；R2/R3 改到未执行分支 0 收益已排除 | 空闲 | 金标准 bit-exact 7/7 + `mssanitizer` 0 错（含多核） |
| `LayerNormV3` | Vector / 规约 | **32.04** *(R1+R3)* | AC | 首轮已通关（待专项调优） | 空闲 | BF16 7-bit 顺序累加对齐 + 独立可选输出 + 广义 `gamma/beta` 广播（88/88 PASS） |
| `SyncBatchNormGatherStats` | Vector / 规约 | **39.08** *(PUB)* | AC | 首轮已通关（待专项调优） | 空闲 | 跨核统计量二阶归约逐比特对齐 |
| `PReluGradUpdate` | Elementwise | **42.57** *(R11，同码 42.35~42.57)* | AC | R7 `256B 粒度` 已提交（Rank 426）；同码噪声 ±1.8 分，属噪声内 | Swarm (R12+ 结构优化) | R2 `MIN_BYTES_PER_CORE` 16KB→4KB（+14.3%）；R3 分层粒度（2KB/4KB）；R7 ≤4KB 档 256B（官网 +1.2%，噪声内） |
| `QuantUpdateScatter` | Index / 量化 | **45.62** *(E2, 2026-12-09)* | AC | E2 `MIN_BYTES_PER_CORE` 8192，官网 +0.06（噪声内）；官网逐点回读**判分=5~7us 小 shape**（TBest 3.5~3.8），主战场转向单核小 shape 体耗 | MacroBright (qus/r1-evidence) | R0 补齐 17-case 矩阵+金标准+floor 消融；E2 多核中/大 −9~13%（判分不含） |
| `MultilabelMarginLoss` | 复杂损失 | **27.34** *(R0 回退后)* | AC | 首轮已通关（待专项调优） | 空闲 | FP32/FP16/BF16 × INT32/INT64 全覆盖 PASS |
| `CtcLossV2` | 动态规划 | **28.61** *(PUB-20261209-061202)* | AC | 历史最高 28.61；TPipe-R2 latest 27.85（2026/12/09 17:06:56，Rank 448），已撤回该改动 | 空闲 | 24 组 dtype 混用 + 0D/1D/2D/空张量 21/21 PASS |

> **2026-12-08 复核说明**：下表分数已按 CANNJudge 公开排行榜 API 重新拉取（`/api/problems/<id>/ranking?q=三傻`），
> 与 12-04 记录相比普遍低 0.03~0.66 分，属**同码噪声**（实测 ±1.8 分），非退步。
> 完整状态见 [docs/STATUS_2026-12-08.md](docs/STATUS_2026-12-08.md)。
>
> **2026-12-04 补录说明**：本次 10 道官网分由 CANNJudge **公开排行榜 API** 按账号昵称 `MacroBright`（队伍 `三傻大闹Ascend`）拉取（`/api/problems/<id>/ranking?q=MacroBright`，无需登录），来源标为 `PUB`；其中 `PadV3Grad 40.50` 与历史记录一致，`ConcatD 53.99` 为榜单当前 latest 分（SCOREBOARD 原 53.45）。已由 `PadV3Grad` 12-03 04:28 提交时间与 40.50 分比对确认是本账号。
>
> 榜单口径：10 题满分 2300（raw 100 × difficulty 1/2/3 共 23 个权重单位）；当前加权总分 **905.65**，Top-1 队伍 **2063.01**；每题 raw 差距约 2x。明细见 [docs/SWARM_TUNING_PLAN.md](docs/SWARM_TUNING_PLAN.md) §1.1。
