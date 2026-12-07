# 单算子调优的 Agent 编队并行设计（v1）

> 面向问题：**一次单算子调优轮次里，能否用 agent 编队并行来缩短墙钟？怎么设计？**
> 结论：**能，但只能并行"非设备段"**。910B3 是全局唯一串行资源，设计核心是「**诊断并行 → 候选并行构建 → 设备前漏斗收敛 → 单一冠军全量测量**」。
> 相关：单轮协议 [SWARM_TUNING_PLAN.md](SWARM_TUNING_PLAN.md) §5、运行手册 `.agents/skills/act-swarm-tune/SKILL.md`、设备门禁 [scripts/swarm/device_gate.sh](../scripts/swarm/device_gate.sh)。

---

## 0. 为什么上一轮没有编队（事实复盘）

2026-12-04 PReluGradUpdate 第一轮（19:05→19:32，27 min）是**单 agent 串行**跑的：
基线采集 → 读 tiling/kernel → 写补丁 → 构建 → 官方用例 → 9 例 suite → 裁决 → 回退 → 重建。

`.swarm/`（board/round/lock/leaderboard）、`scripts/swarm/workflows/diagnose.js`、`act-swarm-tune` 手册其实都已就绪，但**执行路径没接进去**——我直接在会话里手写代码、手跑 `opdev`，没有走 `round.py`/`workflow` 派发。所以"没有编队"不是能力缺失，是**没有按编队协议执行**。

---

## 1. 一轮的时间都花在哪（实测）

| 阶段 | 实测耗时 | 是否可并行 | 说明 |
| :--- | ---: | :---: | :--- |
| 远端构建（`build.sh` + examples） | 4~5 min | ✅ 可（独立远端目录） | 32 核远端；单次 `-j6` 已够 |
| 官方用例 `opdev test` | +1 min | ✅ | 与构建同链 |
| 9 例 suite 采集 | 6 min（≈40 s/case） | ❌ **串行（设备独占）** | 每 case 一次 msprof application |
| 单 case 快速采集 | 40~60 s | ❌ 串行 | 漏斗预筛用 |
| 诊断/读码/写补丁 | 5~15 min | ✅ 可（多 analyst） | 纯 token 段 |
| 静态验收（sanitize/symbol） | 2~4 min | ⚠️ 半并行 | memcheck 也占设备 |

**关键比例**：设备段 ≈ 6 min/轮，构建 ≈ 5 min/轮，思考+实现 ≈ 5~15 min/轮。所以：
- **串行 3 个候选** ≈ 3 × (5 + 6) + 思考 ≈ 33~45 min；
- **并行 3 个候选**（并行构建 + 预筛 + 冠军全量）≈ 6（构建）+ 3（预筛）+ 6（全量）≈ 15~20 min。

---

## 2. 并行度矩阵（设计核心）

| 阶段 | 并行对象 | 上限 | 串行资源/约束 |
| :--- | :--- | :---: | :--- |
| S2 侦察 + 诊断 | scout ×1 + analyst(pipe/tiling/risk) ×3 | 4 | 无（只读） |
| S3 红队/选型 | redteam ×1 → lead 决策 | 1 | 无 |
| S4 候选实现 | implementer ×N（每候选独立 worktree） | 3 | 各自 7 文件隔离；`git index` 不并发写 |
| S4' 候选构建 | 远端目录 ×N（`REMOTE_DIR=.../cand_<id>`） | 3 | 32 核，每个 `-j6`；带宽与磁盘 |
| S5' 预筛 | 每候选 1~3 个快 case | 1 | **设备锁 + 门禁，串行** |
| S6 冠军全量 | 9 例 suite | 1 | **设备锁 + 门禁，串行** |
| S7 裁决/回写 | lead + curator | 1 | 共享台账 flock |

> 铁律：**同一时刻只有一路 msprof**（`scripts/swarm/lock.sh measure`），且每次上板前过 `device_gate.sh`（队友可能在同一台 CANNLab）。

---

## 3. 拓扑：漏斗式编队（一层 fan-out）

```text
lead（唯一决策者，持有 directive/verdict 签发权）
 ├─ scout ──────────────► recon.json                （只读，1 个）
 ├─ analyst×3（并行）───► hypotheses.jsonl           （pipe / tiling / risk 三种透镜）
 ├─ redteam ────────────► shortlist.json             （枪毙黑名单/不可证伪）
 ├─ implementer×N（并行，各自 worktree）─► patch_N + build_N（N≤3）
 ├─ screener（持锁+门禁，串行）─────────► screen_N.json（每候选 1~3 快 case）
 ├─ profiler（持锁+门禁）───────────────► measure.json（仅冠军，9 例全量）
 └─ curator ────────────► TUNING_LOG / SCOREBOARD / playbook
```

**DSH 约束**：子体委派深度为 0（不能嵌套 swarm）→ 只能由 lead 单层 fan-out；实现方式二选一：
- `workflow` 脚本（推荐，`scripts/swarm/workflows/*.js`，可 `parallel()` 真并行 + schema 校验）；
- 多个 `subagent` 并行派发（≤3 个，手工收集）。
所有子体同一 flash 模型 → 靠**裁剪输入**（只给 digest + 1~2 个文件）与 **JSON schema** 控质量。

---

## 4. 两种轮次形态

### A. 快速单候选轮（默认，占 80%）
1. S2 三透镜并行诊断（~3 min）→ lead 选 1 张卡；
2. 单 implementer 改 7 文件 → 构建 + `test`（~5 min）；
3. **快筛**：3 个代表 case（小/中/大）→ 若有效 geomean 变差 ≥3% 立即回退，不做全量；
4. 通过快筛 → 9 例全量（6 min）→ 裁决。

收益：把"先全量再否决"改成"先否决后全量"，单轮平均 −8~12 min。

### B. 多候选锦标赛（新假设分歧大时，≤3 候选）
1. analysts 并行产出候选卡 → redteam 排序留 3 张；
2. 3 个 implementer 各自在 **独立 worktree** 改 7 文件；
3. 并行构建（3 个 `REMOTE_DIR`），各自跑 `opdev test` 确认 PASS；
4. **串行快筛**（每候选 1 case，40 s）→ 淘汰后两名；
5. 冠军 9 例全量 → 裁决；落选候选存档为 `REJECTED`（可复用于下一轮）。

---

## 5. 隔离与合并（多候选的关键）

| 问题 | 方案 |
| :--- | :--- |
| 同一 7 文件被并发改 | `git worktree add .swarm/wt/<round>-<cand> HEAD`，每候选一份 |
| 远端构建互相覆盖 | `REMOTE_DIR=/mnt/workspace/swarm_<op>_<cand>`（opdev 已支持 env 覆盖） |
| 测量张冠李戴 | `BENCH_BIN` 指向该候选远端包的路径；测量前打印 7-file SHA256 |
| 合并回主区 | 只有冠军 worktree 的 7 文件 `cp` 回主工作区；其余 `REJECTED` 留档 |
| 台账并发写 | `flock`（`SCOREBOARD`/`TUNING_LOG`/`playbook.jsonl`） |

---

## 6. 设备争用：门禁 + 锁 + 租约

**已实现**（本轮落地）：

```bash
scripts/swarm/device_gate.sh            # 单次探测：0=空闲，75=忙
scripts/swarm/device_gate.sh --wait 300 # 忙则每 15s 重试，最多 5 分钟
scripts/swarm/device_gate.sh --json     # 结构化输出（进程/pid/AICore/HBM）
```

- 判据：目标 chip 上**任何第三方进程**或 `AICore ≥ 10%` → BUSY；
- 证据文件：`.swarm/locks/device_gate.json`；
- `scripts/opdev` 的 `record` / `profile` / `sanitize` **入口自动调用**（实测：队友进程 `baseline(pid=121380)` 在跑时被拦截，退出码 3）；
- 关闭开关：`DEVICE_GATE=0`（不推荐）；等待上限：`DEVICE_GATE_WAIT=300`。

三层互斥关系：

```text
本地算子写锁（.swarm/locks/<Op>.lock）
  └─ 远端测量锁（/mnt/workspace/.swarm/measure.lock，跨会话/跨 agent）   ← 待接
       └─ 设备门禁（npu-smi 实况，防队友/外部会话）                      ← 已完成
```

---

## 7. 产物契约（沿用 `.swarm/rounds/<Op>/<round>/`）

```text
round.json        # round_id / label / 起止时间 / baseline sha
recon.json        # {notes, references, candidates}
hypotheses.jsonl  # 每行一张卡：mechanism/evidence/touch_files/expected_delta_pct/confidence/verification/rollback/ref_exp_id
shortlist.json    # {killed[], ranked[], recommendation}
candidates.json   # [{id, worktree, remote_dir, build_status, test_status, screen:{us,delta}}]
directive.json    # {primary_variable, expected_delta, rollback_cmd}
verify.json       # test/sanitize/symbol/diff 审计
measure.json      # suite json 路径 + geomean + worst_delta + jitter
verdict.json      # KEEP|REVERT + 证据链
```

---

## 8. 失败模式与对策

| 失败 | 现象 | 对策 |
| :--- | :--- | :--- |
| 队友抢卡 | 采集中途 AICore 飙升、`duration_cv > 15%` | 门禁前置 + 采集后校验 `duration_cv`；超阈值判 `INVALID` 重测 |
| 并行构建互相拖慢 | 3 个 `-j6` 抢 32 核，构建 8 min+ | 候选构建串行化上限 2；或 `-j4` |
| 候选 worktree 污染主区 | 7 文件被误改 | `guard.py check` 校验 7 文件边界 + SHA256 |
| 单变量被破坏 | diff 触及 >2 个机制 | redteam 预检 + lead 拒签 directive |
| 快筛误杀 | 快筛 case 不具代表性 | 快筛集合固定为「小/中/大」三个代表 case，且与全量同口径 |

---

## 9. 落地阶段

| 阶段 | 内容 | 状态 |
| :--- | :--- | :--- |
| P0 | 设备门禁 + `opdev` 入口拦截 + 台账三段式规范 | ✅ 本轮完成 |
| P1 | 接入 `workflows/diagnose.js`（三透镜并行诊断）+ 快筛（3 case）→ 全量 | 下一轮 |
| P2 | 多候选锦标赛：worktree 隔离 + 并行构建 + 预筛淘汰 | 待做 |
| P3 | 跨算子 2 lane 并行（`plan.json` lane 轮转）+ 分数回路 | 待做 |

**验收指标**：单轮墙钟 ≤ 25 min；单位时间可评估候选数 ≥ 3；测量污染事件 = 0；每轮产物齐全可复现。
