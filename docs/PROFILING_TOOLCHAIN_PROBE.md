# 云服务器侧算子性能工具链探测报告（910B3 / CANN 9.1.0）

> 探测时间：2026-12-07 11:00–11:25（实例号 …af304，device 6）
> 目的：确认 msprof / MindStudio 等工具是否可用、能否拿到"深度"（指令级 / 分量级）性能信息
> 证据目录：`.swarm/probe/`

## 一、结论速览

| 工具 | 可用性 | 深度 | 是否耗卡时 | 结论 |
|---|---|---|---|---|
| `msprof --application --aic-metrics=PipeUtilization` | ✅ 直接可用（普通用户） | 分量级：每个算子的 vec/scalar/mte2/mte3 时间与占比、icache miss、cycles | 秒级，少量 | **主力工具，保持使用** |
| `msprof op simulator --soc-version=Ascend910B3` | ✅ 可用（本次首次验证成功） | **指令级**：逐核逐指令 pipe/cycles/调用次数 + 每核耗时表 | 零卡时（纯 CPU 仿真，单 kernel 约 6–15 分钟） | **新增能力，用于定位"谁在耗 cycle"** |
| `msopprof`（MindStudio Profiler for Operator 26.1.0） | ⚠️ 二进制存在但跑不通 | 理论最深（Roofline/Source/TimelineDetail/Occupancy/Cache） | — | 本容器内 non-root 起不了 profiling channel；root 能起但采集 0 kernel |
| `npusim`（新版 cannsim 改名） | ❌ 不支持 910B3 | 仅 Ascend950 / Ascend950DT | — | 与本题无关 |
| MindStudio 图形端（Insight） | ❌ 服务器未装 | — | — | 只有 CLI；要看图需本机装 Insight 读产物 |
| 其他随 CANN 附带 | ✅ | mssanitizer / msdebug / msmemscope / msobjdump / mspti / asys / msnpureport / msopgen+opst | — | 按需 |

## 二、可用命令（实测可复制）

### 1) 分量级：msprof（普通用户，无需 root）

```bash
A=/home/developer/Ascend/cann-9.1.0
V=/mnt/workspace/huawei_ACT_ascend/PReluGradUpdate/code/build/packages/vendors/p_relu_grad_update_custom
export ASCEND_OPP_PATH=$A/opp ASCEND_CUSTOM_OPP_PATH=$V
export LD_LIBRARY_PATH=$V/op_api/lib:$LD_LIBRARY_PATH
$A/bin/msprof --application=<单case可执行> --aic-metrics=PipeUtilization --output=<dir>
```

产出 `op_summary_*.csv`，关键列：

`Task Duration(us)`、`aiv_time(us)`、`aiv_total_cycles`、
`aiv_vec_time/ratio`、`aiv_scalar_time/ratio`、`aiv_mte2_time/ratio`、`aiv_mte3_time/ratio`、`aiv_icache_miss_rate`，
以及 `aic_*` 同族列、`cube_utilization`。

实测样例（PRelu 4M fp32，单 launch，19.0us）：

| 指标 | 值 |
|---|---|
| Task Duration | 19.00 us（40 block） |
| aiv_time | 16.83 us |
| aiv_vec | 9.83 us / 0.584 |
| **aiv_scalar** | **12.92 us / 0.768** |
| aiv_mte2 | 11.65 us / 0.692 |
| aiv_mte3 | 9.33 us / 0.554 |
| icache miss | 0.0 |

→ 说明该 case 是"scalar 最长、四 pipe 高度重叠"的形态；单看 Task Duration 看不出这一层。

### 2) 指令级：910B3 仿真（`msprof op simulator`）

```bash
export ASCEND_OPP_PATH=$A/opp ASCEND_CUSTOM_OPP_PATH=$V
export LD_LIBRARY_PATH=$V/op_api/lib:$LD_LIBRARY_PATH
$A/bin/msprof op simulator --soc-version=Ascend910B3 \
  --application=<单case可执行> --aic-metrics=PipeUtilization --output=<dir>
```

产出结构（本次实测）：

```
OPPROF_*/device0/<KernelName>/0/
├── dump/{aicore_binary.o, pc_start_addr.txt, object_dump.txt}
├── simulator/coreN.veccore0/
│   ├── coreN.veccore0_instr_exe_*.csv    # 逐指令
│   ├── coreN.veccore0_code_exe_*.csv     # 基本块
│   └── trace.json
└── (40 个核各一份，合计约 446MB)
```

`instr_exe.csv` 列：`instr, addr, pipe, call_count, cycles, running_time(us), detail`

单核聚合示例（core0，PRelu case0）：

| pipe | 时间占比 | cycles |
|---|---:|---:|
| VECTOR（含 BAR 屏障） | 61.4% | 945,685 |
| SCALAR | 17.5% | 127,280 |
| MTE3 | 11.4% | 120,691 |
| MTE2 | 9.6% | 78,200 |

Top 指令全部是 `BAR`（28 次调用，各约 9–10 万 cycle）——与"同步/屏障链吃时间"的直觉一致，
但注意仿真时间口径与真机 msprof 不同（仿真每核 ~27.4us vs 真机 19.0us），**只能看相对结构，不能当绝对耗时**。

已知限制：
- 仿真单 kernel 需 6–15 分钟（CPU），40 核全开；不占卡时。
  本次实测：单 case（40 核）跑到 30 分钟仍在收尾（已产出 40 核 × 2 份 CSV，共 80 个），
  为控制时长在 30 分钟处终止。**建议下次只取 1–2 个代表核的数据，或接受 20–30 分钟等待。**
- 内核未带 `-g` 编译时只能到指令/基本块，无源码行映射（日志会提示 `missed debug_line information`）。

## 三、跑不通的两条路（避免重复踩坑）

### 1) msopprof（真机设备侧深度指标）

`msprof op` 与 `msopprof` 是同一个引擎，失败现象一致。共试过 7 组组合（非 root / root / 完整 env /
ELF 启动器屏蔽 stdout / `--replay-mode=application` / `--kernel-name` 通配 / BasicInfo vs PipeUtilization），全部失败。

失败链条（可复现）：

1. 首次运行报硬件侧错误：
   `[ERROR] <StartTSFWTask> Profiling channel start failed, channel is 47` +
   `<StartFFTSTask> Profiling channel start failed` + `[WARN] <ReplayOnce> Start profiling failed. Skipping 1`。
2. 后续运行不再报 channel 错（显示 `All task success`），但**设备侧 dump 从未生成**：
   `device6/<Kernel>/0/dump/` 缺 `op_basic_info.txt`、`duration.bin`、`L2Cache.bin`、`DeviceProf1..10.bin`。
   全盘 `find` 也找不到任何 `DeviceProf*.bin` → 不是路径写错。
3. 于是解析出 `Op Name=NA / Task Duration=0.000000 / Block Dim=NA`
   → `Profiling kernels result is: 0 success, 1 failed`。
4. 唯一成功产出的是 `dump/aicore_binary.o` + `pc_start_addr.txt`
   —— 这两个恰好是**仿真模式**的输入，所以 `msprof op simulator` 能跑通、`msprof op` 不行。

root 与 non-root 现象相同（root 只是多了"不推荐 root"警告），说明**不是权限问题**，而是
TSFW 采集通道在该虚拟化实例里拿不到、以及 replay 对 aclnn 自定义算子（动态 tiling）不生效。
容器内没有可修的开关。

### 3) 可用的补偿：msprof 的其它 metric group

`msprof --aic-metrics` 除 `PipeUtilization` 外还支持
`ArithmeticUtilization / Memory / MemoryL0 / MemoryUB / L2Cache / ResourceConflictRatio / MemoryAccess`，
实测 `--aic-metrics=L2Cache` 正常产出 `aic_r0_read_cache_hit / aiv_write_cache_hit / *_miss_allocate` 等列。
即 msopprof 的大部分**指标**msprof 都能给，差别只在**分析视图**（Roofline / Source / Timeline）。

### 2) npusim（新 cannsim）

`npusim record -s Ascend910B3` 直接报：`soc-version 'Ascend910B3' is not supported. Supported: ['Ascend950','Ascend950DT']`。
`tools/simulator/` 下虽有 Ascend910B3 模型目录，但那是给 `msprof op simulator` 用的，不是 npusim。

## 四、对下一轮调优的意义

> 基于本报告的 workflow 已固化为 [PERF_TOOLING_WORKFLOW.md](PERF_TOOLING_WORKFLOW.md)（工具驱动版 v2）。

1. 现在的瓶颈归因可以做到 **"四 pipe 分量 + 逐指令 cycle"** 两级，不再只有 `Task Duration` 一个数。
2. **零卡时的仿真可以无限次试**：改代码 → 重编 → 仿真 → 看 BAR/SCALAR/MTE2 归因，再决定要不要上真机。
   这把"每轮一次真机采集"的成本模型改成"仿真筛 + 真机确认"。
3. CtcLossV2 建议下一步：先对 5 个可见 case 跑 `msprof --aic-metrics` 拿到 scalar/vec/mte2 构成，
   再用 `op simulator` 看 DP 循环里 BAR 与 SCALAR 的指令级归属，然后才决定结构性改法（拆 kernel / 单趟 small 专用核）。
4. 若需要源码行级映射，重编 kernel 时加 `-g`（注意：会改变 .o 体积，提交前必须还原为不带 `-g` 的正式产物）。
