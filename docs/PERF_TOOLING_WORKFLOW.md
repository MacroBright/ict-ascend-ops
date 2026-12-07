# 算子性能测试与调优 Workflow v2（工具驱动版）

> 依据：2026-12-07 工具探测结论（见 [PROFILING_TOOLCHAIN_PROBE.md](PROFILING_TOOLCHAIN_PROBE.md)）
> 取代：`SWARM_TUNING_PLAN.md` §7「度量口径」与 §5 中 S2/S6 的证据获取方式
> 不变：7 文件边界、设备门禁、提交纪律、台账格式

## 0. 设计的出发点

v1 的闭环只有**一个**证据源：`opdev suite-record` 的实测耗时。它有两个致命缺点：

1. **一轮只能验一个假设**——因为每次测量都要占卡、要编译、要等噪声收敛；
2. **只有结论没有归因**——只知道"慢了 2us"，不知道"哪条 pipe、哪条指令、哪次同步"。

工具探测后，证据源变成三层，且**最贵的那层用得最少**：

```
零卡时（仿真，指令级）  →  秒级（msprof，pipe 级）  →  分钟级（suite/bench，结论级）
     无限次、可并行            每次 ~30s、真机口径            每次 3~30min、卡时
```

**新 workflow 的核心规则**：任何候选改动，**先在零卡时层证伪，再上真机**。
真机只用来"确认"，不用来"探索"。

## 1. 工具能力矩阵（唯一事实源）

| 编号 | 工具 | 回答什么问题 | 成本 | 状态 |
|---|---|---|---|---|
| **T1** | `msprof --application --aic-metrics=PipeUtilization` | 慢在哪条 pipe：vec / scalar / mte2 / mte3、icache miss | ~30s 真机 | ✅ 普通用户可用 |
| **T2** | `msprof --aic-metrics=L2Cache` | 访存效率：r0/r1 读命中、写命中、miss_allocate | ~30s 真机 | ✅ 已验证出列 |
| **T3** | `msprof --aic-metrics=MemoryUB / MemoryL0 / ResourceConflictRatio / ArithmeticUtilization` | 片上内存压力、bank 冲突、算力利用率 | ~30s 真机 | ✅ 同族 group（未逐项验证） |
| **T4** | `msprof op simulator --soc-version=Ascend910B3` | **哪条指令在吃 cycle**：逐核逐指令 pipe/cycles/call_count | 20~30min CPU，**0 卡时** | ✅ 已验证 |
| **T5** | `opdev suite-record / compare` | 候选是否整体变快（Geomean、worst_delta） | 3~30min 真机 | ✅ 现有 |
| **T6** | `opdev test` + `mssanitizer` | 精度与内存安全门禁 | 分钟级 | ✅ 现有 |
| ⛔ | `msopprof` / `msprof op` | （Roofline/Source/TimelineDetail） | — | ❌ 容器内不可用，**禁止再试** |
| ⛔ | `npusim` | — | — | ❌ 仅 950 |
| ⛔ | MindStudio Insight | 图形化看 T4/T1 产物 | — | ❌ 服务器无 GUI；需要时本机装 |

**命令模板**（`$A`=CANN 根，`$V`=算子包 vendors 目录，`$D`=单 case bench 目录）：

```bash
export ASCEND_OPP_PATH=$A/opp ASCEND_CUSTOM_OPP_PATH=$V
export LD_LIBRARY_PATH=$V/op_api/lib:$LD_LIBRARY_PATH

# T1/T2/T3 —— 真机分量级（普通用户即可）
$A/bin/msprof --application=$D/run_one.sh --aic-metrics=PipeUtilization --output=<dir>

# T4 —— 零卡时指令级仿真
$A/bin/msprof op simulator --soc-version=Ascend910B3 \
  --application=$D/run_one.sh --aic-metrics=PipeUtilization --output=<dir>
```

`run_one.sh` 必须是**只跑一个 case、且把 stdout 重定向掉**的包装（stdout 走管道会触发 SIGPIPE）：

```bash
#!/bin/bash
exec /path/to/bench 0 <case_idx> > /dev/null 2>&1
```

## 2. 三个阶段环（Ring）

| 环 | 工具 | 用例 | 目的 | 时间盒 | 卡时 |
|---|---|---|---|---|---|
| **R-环（Ring 0，零卡时）** | T4 | 1 个最差 case，1~2 个核 | 指令级归因、候选证伪 | ≤30 min（可并行） | 0 |
| **P-环（Ring 1，秒级）** | T1/T2/T3 | 5 个代表 case | pipe 构成、假设生成 | ≤3 min | ~15s/例 |
| **M-环（Ring 2，结论）** | T5 | 快环 5 例 + 发布环 12~20 例 | 是否变快、是否退化 | 3~30 min | 卡时主要来源 |

**铁律**：R-环免费且可并行，**一轮里可以跑 5~10 个变体**；M-环每轮**最多 2 次**（1 次对比 + 1 次复核）。

## 3. 单轮流程（T0–T9）

| 步 | 工具 | 动作 | 产物 | 通过条件 |
|---|---|---|---|---|
| **T0 会话** | `scripts/cannlab_power.sh` | `start --yes`（若已停）→ 等 SSH；`scripts/swarm/device_gate.sh` | `power.jsonl`、`device_gate.json` | SSH 通、设备空闲（无他人进程） |
| **T1 基线** | T5 | `opdev suite-record <Op> baseline`（首次）或复用 ACCEPTED 快照 | suite JSON + digest | 同 sha 两次差 <3% |
| **T2 分量归因** | T1/T2 | 5 例各跑一次 PipeUtilization（必要时补 L2Cache） | `op_summary_*.csv` | 拿到 vec/scalar/mte2/mte3 时间与 ratio |
| **T3 判型** | 本文 §4 决策树 | 按阈值把瓶颈归到 1 类 | `bottleneck.json` | 结论可被 T4 证据支持或推翻 |
| **T4 指令级** | T4 | 最差 case 跑仿真，取 1~2 核 | `instr_exe.csv`、`code_exe.csv` | 能列出 Top-5 耗 cycle 指令 |
| **T5 假设卡** | — | 1 主变量 + 预期 Δ + 可证伪判据 | `directive.json` | 明确"不改什么"、回滚点 |
| **T6 实施** | `opdev build` | 只改 7 文件 | diff | 编译过 |
| **T7 免费预筛** | T4 | 同一 case 再仿真一次，**先看目标指令的 cycles 是否下降** | sim 对比 | 下降 → 进 T8；没降 → 回 T5（不占卡时） |
| **T8 真机确认** | T5/T1 | 快环 3 次取中位数 + PipeUtilization 复核 | `measure.json` | Δ > 噪声阈值（§5） |
| **T9 裁决/回写** | `opdev compare / revert` | KEEP/REVERT + `TUNING_LOG` | 台账 | 达标才 KEEP |
| **T10 提交** | `opdev export` | 仅发布点，间隔 ≥1 天 | `score.json` | 见 §6 |

> T7 是本次新增的关键步：**真机采集之前必须先用仿真证明"目标指令真的变少了"**。
> 这一条能把"上机才发现没用"的轮次砍掉一大半。

## 4. 判型决策树（T2 数字 → 假设）

阈值是经验值，首次用某算子时先用 baseline 校准，之后同题沿用。

| 观测（baseline） | 判型 | 首选动作 | 反例（别做） |
|---|---|---|---|
| `aiv_scalar_ratio` ≥ 0.6 且 `vec_ratio` ≤ 0.3 | **标量主导** | 消 64 位除法/取模、标量循环、`GetValue`、栈数组零初始化；预计算搬到 tiling | 加 pipe 并行、调 blockDim |
| `aiv_mte2_ratio` ≥ 0.85 且 `vec_ratio` ≤ 0.3 | **搬入主导** | 32B 对齐走 `DataCopy`、合并大块、1-ahead ping-pong | 改算法结构 |
| `aiv_mte3_ratio` ≥ 0.85 | **搬出主导** | 减少 GM 往返、UB 内融合、合并写回 | 提高算力 |
| `vec_ratio` ≥ 0.85 且其余 ≤0.3 | **计算主导** | 减指令数、提高向量化率、砍冗余 `PipeBarrier` | 调搬运 |
| 四 pipe ratio 之和 ≈ 1（无重叠） | **流水未重叠** | `TQue`/`SetFlag-WaitFlag` 双缓冲、拆分 stage | 只改单条 pipe |
| `aiv_icache_miss_rate` ≥ 0.05 | **取指/代码体** | tilingKey 拆冷热路径、折叠模板 | 微调 barrier |
| `L2` 读命中低 / `miss_allocate` 高 | **GM 访存** | 复用 UB、增大单次搬运、减少重复读 | 改标量 |
| T4 里 `BAR` 占 Top cycles | **同步结构** | 结构级重构（拆 kernel / 单趟专用核） | 逐条删 `PipeBarrier`（已证伪 2 次） |

> 注：CtcLossV2 的 C0（删 33 处 `PipeBarrier`）+7 个消融全部无收益，说明**当 BAR 在仿真里占比高但删除无效时，问题不在"数量"而在"结构"**——此时正确动作是拆路线/专用核，而不是继续删同步。

## 5. 噪声协议（比 v1 更硬）

单次采集噪声 ±1us（≈6%），官网分数噪声 ±1.5 分。因此：

1. **同 sha 至少 3 次**，取**中位数**，同时记录 min/max；
2. **A/B 交错**跑（A、B、A、B、A、B），抵消漂移；
3. **判定阈值**：`Δ ≥ max(2×极差, 1.5us, 3%)` 才算真变化；
4. **worst_delta** 任一 case 退化 >5% → 直接 REVERT，不看 Geomean；
5. 采集前必须过 `device_gate.sh`；中途出现他人进程 → 本次作废。

## 6. 成本核算与止损

| 项 | 预算 | 说明 |
|---|---|---|
| 每轮 R-环 | 0 卡时，≤30 min 墙钟 | 可并行跑多个变体 |
| 每轮 P-环 | ~2~3 min 卡时 | 5 例 × 30s |
| 每轮 M-环 | ≤2 次真机 | 超标即停止当轮 |
| 每道题单日 | ≤40 min 卡时 | 超出转下一题 |
| 止损条件 | 同一机制连试 3 次无 Δ / 仿真证明指令数不变 | 写进 `TUNING_LOG` 黑名单 |
| 关服条件 | 目标分达成 / 累计 5 小时 / 本轮结束且 30 min 内无新假设 | `cannlab_power.sh stop --yes` |

## 7. 与前代 workflow 的差异（落地清单）

| 项 | v1 | v2 |
|---|---|---|
| `scripts/opdev profile` | 调 `msprof op`（**已证伪，必失败**） | 改为 `msprof --application --aic-metrics=PipeUtilization`，并落 `op_summary.csv` 到 `perf_records/<run>/` |
| 新增 `opdev sim <Op> [idx]` | 无 | 封装 T4：生成 `run_one.sh`、跑仿真、抽 `instr_exe.csv`、产出 Top-N 指令与 pipe 占比 |
| 新增 `opdev metrics <Op> [idxs]` | 无 | 封装 T1/T2：批量跑 pipe/cache 指标，输出 JSON 供 digest 引用 |
| `opdev digest` | 只有耗时 | 增加 `dominant_pipe` / `pipe_ratio` / `icache_miss` / `top_instr` 字段 |
| Swarm 并行度 | 并行"诊断"，真机串行 | 并行"**仿真**"（CPU 侧，N 个变体同时跑），真机仍串行 |
| 证据链 | 单点耗时 | 三层：结论 → pipe → 指令，全部落 `perf_records/` |

## 8. 一轮的完整命令序列（可直接照抄）

```bash
# T0 会话
scripts/cannlab_power.sh start --yes          # 已停时才需要
scripts/swarm/device_gate.sh || exit 75       # 75 = 设备被占，让出

# T2 分量归因（5 个代表 case）
for i in 0 1 2 3 4; do
  ./scripts/opdev metrics <Op> $i             # 内部调 T1，输出 op_summary
done

# T4 指令级（最差 case）
./scripts/opdev sim <Op> <worst_idx>          # 20~30 min，0 卡时

# T6 实施 → T7 免费预筛 → T8 真机确认
./scripts/opdev build <Op>
./scripts/opdev sim <Op> <worst_idx>          # 看目标指令 cycles 是否下降
./scripts/opdev suite-record <Op> rN          # 真机 3 次取中位数
./scripts/opdev compare <Op>

# T10 收尾
scripts/cannlab_power.sh stop --yes
```

## 9. 反模式清单（写死在流程里）

1. ❌ 用 `msprof op` / `msopprof` 抓真机深度指标——容器内必失败，浪费时间。
2. ❌ 抓不到证据就"凭感觉改一堆"——一次只能 1 个主变量。
3. ❌ 单次采集就下结论——噪声 ±1us，必须 3 次中位数。
4. ❌ 用仿真绝对耗时当真实耗时——仿真每核 27.4us vs 真机 19.0us，**只看相对结构**。
5. ❌ 为了源码行级映射长期改 `CMakeLists.txt` 加 `-g`——临时可以，提交前必须还原（7 文件边界）。
6. ❌ 在没有 R-环证据的情况下直接上 M-环——这是 v1 烧卡时的主因。

## 10. 已落地命令与用法（2026-12-07，P0 完成）

三个命令都已实测通过，判型逻辑在 `scripts/swarm/perf_aggregate.py`。

### 10.1 `opdev metrics` —— 分量级（真机，秒级）

```bash
./scripts/opdev metrics <Op> "0 1 2 3 4" <label>
```

- 内部：`build` → `examples/build/sample` 单 case 驱动 → 每 case 一次 `msprof --aic-metrics=PipeUtilization`
- 产物：`<Op>/perf_records/<ts>_<label>/{op_summary_case*.csv, metrics.json}`
- 输出（示例，StridedSliceGrad）：

```
  case0     11.96us  vec=0.01 scalar=0.43 mte2=0.17 mte3=0.07 icache=0.137
  ...
  dominant=scalar ratio_sum=0.68
  判型: LOW_PARALLEL: 仅用 1 个核 → 先解决多核切分，再谈 pipe 优化。 ICACHE: 代码体过大 → 拆 tilingKey / 折叠模板
```

判型顺序：`Block Num<=1` → `icache>=0.05` → `ratio_sum<=1.15`（未重叠）→ scalar≥0.6 → mte2≥0.85 → mte3≥0.85 → vec≥0.85 → 否则 MIXED。
多 launch 时取"最接近中位数"的那一行，避免首帧冷启动污染。

### 10.2 `opdev sim` —— 指令级（仿真，0 卡时）

```bash
./scripts/opdev sim <Op> <case_idx> <label>
```

- 内部：`msprof op simulator --soc-version=Ascend910B3`，只拉 1 个核（core0 优先）
- 产物：`<Op>/perf_records/<ts>_<label>/{core0.veccore0/*_instr_exe.csv, sim.json, sim_table.txt, sim.log}`
- 输出（示例）：

```
  core=core0.veccore0 total=47.4us
  SCALAR      44.67us  share=0.942  cycles=82548
  MTE2         1.58us  share=0.033  cycles=2826
  top instr:
    STP_XI_XJ_XN       SCALAR    calls=268   cycles=59609    share=0.697
```

**成本实测**：单核 kernel 约 **1 分钟**；40 核 kernel（如 PRelu）约 20–30 分钟。都不占卡时。

### 10.3 采样依赖：`scripts/swarm/pystub`

部分算子 `samples/reference.py` 顶部无条件 `import tensorflow`，但机器上没有 TF。
`opdev` 会把这层微型兼容模块同步到远端 `/tmp/opdev_pystub` 并注入 `PYTHONPATH`，
让 import 成功、TF 调用抛 `NotImplementedError`，从而触发各题自带的 numpy golden 回落分支。

- 关闭：`PYSTUB=0 ./scripts/opdev metrics ...`
- 边界：**只用于造性能测试输入**，不参与任何精度验收

### 10.4 已知限制

| 限制 | 影响 | 对策 |
|---|---|---|
| `msopprof` / `msprof op` 容器内不可用 | 拿不到 Roofline / Source / TimelineDetail | 用 `sim` 的指令级 + 手算 Roofline |
| 仿真时间口径 ≠ 真机（如 47.4us vs 11.5us） | 绝对值不可比 | **只看相对结构与 Top 指令占比** |
| `perf_records/*/raw/` 体积大（每 case ~0.6MB） | 不适合入库 | 只提交 `op_summary_case*.csv` + `*.json`，raw 留在本地 |
| 仿真无 `-g` 时无源码行映射 | 只能到指令/基本块 | 需要行级时临时加 `-g` 重编，提交前还原 |
