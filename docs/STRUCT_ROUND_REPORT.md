# 结构重构轮（R-STRUCT）技术报告 —— 唯一入口（2026-12-09）

> ## ⛔ 2026-12-09 05:12 线上验证补充（**推翻 §2.4 与 §3 的核心结论**）
>
> 两个包都已提交官网实测：
>
> | 算子 | 版本 | 官网分 | 结论 |
> | :--- | :--- | ---: | :--- |
> | `MultilabelMarginLoss` | R0（原版） | **27.17 / 27.34** | 基线 |
> | | R1+R4+R5 | 19.38 | 回退 **−7.9** |
> | | **仅 R1**（按行切核） | **19.86** | 回退 **−7.5** → R1 是主因，**已全部回退** |
> | `LayerNormV3` | R0（原版） | 31.95 | 基线 |
> | | R1+R3 | **32.04** | **中性（+0.09，噪声内）** |
> | `PReluGradUpdate` | R7（原版） | 41.97 | 基线，可见均值 6.70us |
> | | R8（≤4KB 单核） | 42.24 | 可见 **−16%** 但分数仅 +0.27 |
> | | **R9（4~16KB 减核）** | **42.47** | 保留（当前最高，无回退） |
>
> **⇒ §2.4「字节门限是错配」被证伪。`MIN_WORK_PER_CORE=16384` 不是错配，是保护**：
> MML 的多核归约需要 `SyncAll`+workspace 会合，法官机每核约 **30us**，40 核 → **~1.2ms**
> （实测第 5 个可见用例 9.44us → 1240us）。
> LN3 的多核无会合开销，所以只回退不了但也没收益——说明判分 shape 大多本来就没吃到核数。
>
> ### 同码噪声标定（2026-12-09 05:44，本轮最重要的度量结论）
>
> 同一份 PRelu 代码连续两次提交：**42.57 / 42.35** → **同码噪声 ±0.22**。
> 因此本轮 PRelu 的 R8(+0.27)/R9(+0.23)/R11(+0.10) **全部落在噪声内**；
> 只有 R10(−0.8) 与 R12(−1.0) 是真实退化。
> **教训：单次提交的 ±0.3 变化不可判定；要么同码多次取中位数，要么只做能预测 ≥1 分的改动。**
>
> PRelu 大档核粒度扫档（>16KB）：8192→41.80 / 4096→42.47 / **2048→42.57,42.35** / 1024→41.56
> ⇒ 平台区在 2048~4096，**原版 4096 本就接近最优**。
>
> **另一个反向证据**：PRelu R8 让 5 个可见用例快了 **16%**，分数只涨 **0.27**
> ⇒ 隐藏用例**不在 ≤4KB 档**，「中档以上」这条推断得到第三次印证（但"多核能赢"没有）。
>
> **§3 的那张「收益表」是本地假象**：MML 的本地多核**必崩**，数字是 `msprof` 掩盖崩溃后给出的。
> 唯一可信的证据是**官网分数**。详见 `MultilabelMarginLoss/TUNING_LOG.md` §五。


> **本文是这一轮的权威总结**。细节过程看 [STRUCT_ROUND_FINDINGS.md](STRUCT_ROUND_FINDINGS.md)；
> 逐题台账看各 `<Op>/TUNING_LOG.md` 的第四节。
> ⚠️ [CLOSURE_6OPS.md](CLOSURE_6OPS.md) 与 [STATUS_2026-12-09.md](STATUS_2026-12-09.md) 里的部分结论
> **已被本文推翻**，以本文为准。

---

## 0. 一页结论

**这一轮最大的产出不是几个百分点，而是三件事：**

1. **推翻了上一轮「已达瓶颈」的定性**：纯 launch 地板实测只有 **2.69~2.92us**（上轮记的 3.8~4.6us 里含了 `Init` 与部分主体），
   可优化部分占 **22~72%**，不是 30~50%。
2. **找到并修掉一类系统性错配**：计算型算子的核数按「每核 16KB 字节」切，而它们的成本是「按行」的
   → 中档 shape 严重缺核。MML/LN3 各拿到 **−40~75%**、**−73.7%**。
3. **发现一个仓库级隐患**：910B 上 `GetUserWorkspace()` **丢弃入参**、返回
   `__get_kfc_workspace_addr() + 16MB`，而本仓 10 个算子**没有一个调用 `SetSysWorkspaceForce`** →
   凡是真正写 user workspace 的路由都会设备异常。MML 的多核路径因此一直是坏的，
   且被 `msprof` 掩盖了整整三轮。

---

## 1. 度量体系（这是能得出上面结论的前提）

| 工具 | 作用 | 位置 |
| :--- | :--- | :--- |
| 三点消融 | 把 kernel 拆成「纯 launch / +Init / +主体」 | `scripts/swarm/floor_ablation.sh` |
| 入口改写器 | 幂等插入 `return;` / 掏空 `Process()` | `scripts/swarm/_ablate_patch.py` |
| 预算汇总 | 生成 [STRUCT_BUDGET.md](STRUCT_BUDGET.md) | `scripts/swarm/ablation_report.py` |
| 形态 bench | 每个算子的代理形状矩阵（12~17 例） | `.swarm/bench_src/bench_*.cpp` |
| 判分带定义 | **payload 3.3KB~16KB**（详见 §2.1） | — |

**三个时钟**：`msprof Task Duration` 前 5 次均值（官网可比）、`aclrtEvent` 端到端、稳态中位数。

### 1.1 ⚠️ 必须同时满足的三重验收（本轮确立，血泪教训）

> ① **不带 msprof 的直调**跑通（`./bench 0 <idx>`）；
> ② `mssanitizer --tool=memcheck` **归零**（注意：`opdev sanitize` 只跑单核 sample，覆盖不到多核！）；
> ③ 若 bench 自带金标准，必须看到 **`check=PASS` / `PREC_OK`**。

只看 msprof 的 `Task Duration` 会被骗——它会给一个坏的 kernel 报出"更快"的数字（见 §4.2）。

---

## 2. 关键发现

### 2.1 判分用例是中档（4~16KB），不是展示用例那种极小 shape

三条来自我们自己提交历史的互相印证：

| 证据 | 推论 |
| :--- | :--- |
| PRelu **R7** 只改 ≤4KB 档核粒度 → 官网 +1.2%（噪声），但展示用例从 5.85 退化到 7.30 | 隐藏用例不在 ≤4KB（否则总分该同跌 ~25%） |
| PRelu **R2** 改全局核粒度 16KB→4KB → **+4.7%**（远超噪声） | 隐藏用例对**核数**敏感 → 是中档 |
| MML `m_64x64`(16KB) 改前 79.65us，展示用例才 8.8us | 与 27.25 的低分吻合 |

⇒ **过去所有以「1 元素 / 192B / 4×6」为主战场的调优，打的是 5 个不计分的展示用例。**
这条是整轮的取舍依据：**中档吞吐才计分**。

> 状态：**推断**（未拿到逐 shape 得分）。提交后应按实际分数复查。

### 2.2 纯 launch 地板 ≈ 2.7~2.9us，且核对数敏感

八道题 block=1 时纯 launch 一致在 **2.69~2.92us**；
唯一走 3 核的 PRelu 是 **3.66us** —— **多核把地板抬高 0.87us**（同实例内自然实验）。

### 2.3 head ≠ 可回收（避免继续在死路上加码）

CTC 的定界实验：把逐 t 的 alpha 写回**整个删掉**只快 **2.4~2.6%**；
22 条指令/t 里便宜的 Compare/Select 每条只值 ~1.2%，真正贵的是 3×`Exp`+`Ln`+3×`Gather`
（由 logsumexp 语义决定，删不掉）。⇒ **CTC「主体占 72%」≠「72% 可优化」，实际可压缩约 5%。**

### 2.4 字节门限 vs 行成本：本题最大的可回收项

| 算子 | 原策略 | 成本性质 | 修复后 |
| :--- | :--- | :--- | :--- |
| `MultilabelMarginLoss` | `totalBytes/16384` → 64×64 只开 4 核 | **每行固定** | 约 2 行/核 → **−75.3%** |
| `LayerNormV3` | 同上 → 4096 行×8 只开 8 核 | **每行固定** | 40 核 → **−73.7%** |
| `ConcatD`/`QUS`/`CTD`/`Pad`/`SSG` | 同一条 16KB 规则 | **字节正比（拷贝型）** | ✅ 本来就对，不动 |
| `SyncBatchNorm` | 同上 | 输入是 per-rank 统计量，O(N×C) | ✅ 本来就对 |

### 2.5 仓库级隐患：user workspace 从未被正确绑定

CANN `dav_c220/kernel_operator_common_impl.h:57`：

```cpp
__aicore__ inline GM_ADDR GetUserWorkspace(GM_ADDR workspace) {
    (void)(workspace);                                       // 入参被丢弃
    return __get_kfc_workspace_addr() + RESERVED_WORKSPACE;   // 910B 硬编码 16MB
}
```

基址只能由 `SetSysWorkspaceForce()` 绑定，而**本仓 10 个算子无一调用**。
后果：多核写 workspace 落到 `0x1000000`（未映射）→ `507057`/`507035` 设备异常。

**各算子暴露面审计**：

| 算子 | 引用 `wsPtr_` | 暴露条件 | 状态 |
| :--- | :--- | :--- | :--- |
| `CtcLossV2` | 0 处 | — | ✅ 安全 |
| `QuantUpdateScatter` | 0 处 | — | ✅ 安全 |
| `SyncBatchNormGatherStats` | 8 处 | 仅 `nLen ≥ 256` 的 group-reduce | ⚠️ **休眠** |
| `MultilabelMarginLoss` | 8 处 | FP32 已绕开；fp16/bf16 仍走旧路 | ⚠️ 部分遗留（见 §5） |

---

## 3. 已交付的改动（全部本地已验证、**未提交官网**）

| 算子 | 改动 | 证据 | 可提交 |
| :--- | :--- | :--- | :--- |
| **MML** | R4 FP32 原子归约（绕开 workspace）<br>R5 RED_NONE 各核直写 y<br>R1 按行切核 | 10/10 金标准 `PREC_OK`；memcheck `illegal=0`；`m_64x64 79.65→19.90`、`b16_16x128 64.04→18.10`、`b32_32x32 41.78→12.97` | ✅ |
| **LN3** | R1 按行切核<br>R3 多行打包阈值 512→2048 | 14 例矩阵：`many_4096x8 208.21→54.72`、`b128_128x16 55.82→20.21`、`b64_64x32 31.16→14.08`；直调 `check=PASS`；memcheck 干净 | ✅ |
| `PRelu` | R8 ≤4KB 档单核 | 13 例矩阵 `1D×192 6.81→5.77`、`4×6×8 7.66→6.84` | ⏸ 在噪声边缘 |
| `CTC` | R1 窗口左边界改区间 Duplicate | `14.58→14.23`（−2.4%）、16KB `−7.5%` | ⏸ 太小 |
| `SSG` | N1 归一化去 int64 除法 | `8.59→8.42`（−2.0%） | ⏸ 太小 |

提交包：`MultilabelMarginLoss/submit_bundle/`、`LayerNormV3/submit_bundle/`（7 文件哈希已核对，
回滚包在 `.swarm/bundles/{MML,LN3}_pre_R1/`）。

---

## 4. 被证伪的路线（**不要再走**）

| 死路 | 证据 |
| :--- | :--- |
| SSG `hasHostParams` 快速路径（可省 3.67us） | 需要 `kOnHost` 放置；aclnn 直调传 device 张量 → 不可达 |
| LN3 判分带走跨核归约 | 16KB **3.5× 变慢**、64KB **1.9× 变慢**（协调开销 > 收益）；原 1.25MB 门限有依据 |
| CTC 小 N 并行 | 核数 = `ceil(N/8)`，展示用例 N≈1，并行帮不上 |
| MML 多核「固定税 F≈21.6us」 | 2 核探针实测 `13.70→13.28`（不是变慢）→ 假设不成立 |
| 靠删便宜指令换大幅提速 | CTC 每条 Compare/Select 只值 ~1.2% |
| **只看 msprof 判好坏** | 它会掩盖设备异常：MML 多核必崩，但 msprof 仍报出 −65%「收益」，骗了三轮 |

---

## 5. 遗留与已知风险（交接必读）

1. **fp16/bf16 的 MML mean/sum 路径无法在本地判定**：多核走 workspace 必崩，单核实测 `y=0`（异常）。
   线上该路径是 AC 的，因此**不做改动**。需要能在正常绑定 KFC workspace 的环境里复核。
2. **SyncBN 的 `nLen ≥ 256` group-reduce 路由**同属未验证区（判分大概率碰不到）。
3. **「隐藏用例=中档」仍是推断**，需用提交后的实际分数校验。
4. `bench_mml` 的 2 字节 dtype 支持已补，但因第 1 条暂无 fp16 用例可跑。

---

## 6. 下一步（按建议顺序）

1. **提交两个包**（MML、LN3），这是唯一能验证核心假设的动作；
2. 若都涨 → 把这套「按行/按成本切核」的审查复制到 CTC 等剩余计算型算子；
3. 若没涨 → **承认中档假设有偏**，回头重新定界，而不是继续加码本地优化；
4. 若要碰 CTC，前提是先证明「隐藏用例 batch 较大」——否则 200+ 行的 SIMD-over-samples 重写不划算。

---

## 6.5 终局判定：本地测量对「分数」的指导性（2026-12-09 05:50）

13 次线上提交之后的完整证据链：

| 本地看到的 | 官网实际 | 判定 |
| :--- | :--- | :--- |
| MML 多核 −75%（msprof 口径） | **−7.9 分**（19.38 vs 27.17） | **反向**：本地多核必崩，msprof 掩盖后给出假加速 |
| LN3 多行 −73.7% | **±0**（32.04 vs 31.95） | **无效**：判分 shape 不含该形态 |
| PRelu ≤4KB −15%（可见用例确认 −16%） | **+0.27（噪声内，同码噪声 ±0.22）** | **不传导**：可见用例不计分 |
| PRelu 大档减核 −0.67 / 超分 −1.01 | 同为负 | **方向正确**：大 shape 确实吃核数 |

**结论（三条）**：

1. **只有"大 shape 的并行度"这一类改动，本地与官网方向一致**；其余本地信号一律不可外推。
2. **同码噪声 ±0.22**（同码两次 42.57/42.35）⇒ 单次提交 ±0.3 内的变化不可判定。
3. 若要继续提分，必须满足其一：① 预测 ≥1 分的改动；② 同码多次取中位数；
   ③ 拿到隐藏用例的形状/耗时（`/api/problems/<id>` 只暴露 `testcase_id`，**不可得**）。

⇒ **本轮的本地工具链适合"发现病态"（如 208us vs 54us 这种 4× 差异），不适合"判定 5~15% 的收益"。**

---

## 7. 复现

```bash
# 消融（约 4 分钟/题）
scripts/cannlab_power.sh start --yes            # 必须先确认 status=SHUTDOWN
scripts/swarm/device_gate.sh --wait 600
scripts/swarm/floor_ablation.sh MultilabelMarginLoss 3
python3 scripts/swarm/ablation_report.py         # 刷新 docs/STRUCT_BUDGET.md

# bench（自带金标准的算子会打印 PREC_OK/PASS）
SKIP_BUILD=1 scripts/swarm/matrix_bench_run.sh MultilabelMarginLoss

# 三重验收：直调 + memcheck + 金标准
mssanitizer --tool=memcheck -- ./bench 0 3       # 远端 /mnt/workspace/_mxbench/mml/

scripts/cannlab_power.sh stop --yes
```

**运维陷阱**：`cannlab_power.sh start` 在实例处于 `SHUTTING_DOWN` 时会「假成功」（返回 RUNNING 但机器起不来，
ssh 不可达，看起来像配额耗尽）。关实例后至少等 60~90 秒，且启动前必须确认 `status=SHUTDOWN`。
