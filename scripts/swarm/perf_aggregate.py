#!/usr/bin/env python3
"""perf_aggregate.py — 把 msprof / msprof-op-simulator 的产物聚合成判型用 JSON。

用法：
  perf_aggregate.py metrics <metrics_dir> <out.json>
  perf_aggregate.py sim     <sim_dir>     <out.json>

metrics: 目录下按 case 分子目录，每个子目录含 op_summary_*.csv
sim:     目录下含 simulator/core*.veccore0/*_instr_exe_*.csv

输出字段（metrics）：
  cases[].{case, op, duration_us, block_num, aiv_time_us,
           vec,scalar,mte2,mte3 (time+ratio), icache_miss}
  dominant_pipe / verdict  —— 按 docs/PERF_TOOLING_WORKFLOW.md §4 的判型规则

输出字段（sim）：
  cores, pipes[{pipe,time_us,share,cycles}], top_instr[{instr,pipe,call_count,cycles,time_us}]
"""
import csv
import glob
import json
import os
import sys
from collections import Counter

PIPE_COLS = [
    ("vec", "aiv_vec_time(us)", "aiv_vec_ratio"),
    ("scalar", "aiv_scalar_time(us)", "aiv_scalar_ratio"),
    ("mte2", "aiv_mte2_time(us)", "aiv_mte2_ratio"),
    ("mte3", "aiv_mte3_time(us)", "aiv_mte3_ratio"),
]


def _f(row, key):
    try:
        return float(row.get(key) or 0.0)
    except (TypeError, ValueError):
        return 0.0


def parse_metrics(metrics_dir):
    cases = []
    for sub in sorted(glob.glob(os.path.join(metrics_dir, "*"))):
        if not os.path.isdir(sub):
            continue
        csvs = sorted(glob.glob(os.path.join(sub, "**", "op_summary_*.csv"), recursive=True))
        if not csvs:
            continue
        with open(csvs[-1], newline="", encoding="utf-8", errors="replace") as fh:
            rows = [r for r in csv.DictReader(fh)]
        if not rows:
            continue
        # 多行时取"最接近中位数"的一行：避开首次 launch 的冷启动拉高
        durs = sorted(_f(r, "Task Duration(us)") for r in rows)
        def _med(a):
            return sorted(a)[len(a) // 2] if a else 0.0

        # 同一 kernel 的多次 launch 常呈双峰（冷段 ~6.5us / 热段 ~2.5us）。
        # 取全量中位数会把两段混在一起，掩盖真实差异 -> 同时给 cold10 / warm10 / steady。
        # 2026-12-08 校准：官网 iterations=5 -> 官方耗时 ≈ 前 5 次 launch 均值
        # 证据: PRelu R7 前5均值 7.04us vs 官方 7.30us（3.6%）；steady 2.50us 偏 66%
        first5 = sum(durs[:5]) / min(5, len(durs)) if durs else 0.0
        cold10 = _med(durs[:10])
        warm10 = _med(durs[-10:])
        # 2026-12-07 官网回采校准：官方 5 个展示用例耗时 ≈ 本地 cold10（误差 <10%），
        # 而本地 warm10 的 2.5us 平台在官网上从未出现（R7 提交实测）。
        # 故 primary 口径改用 cold10；warm10 仅作本地诊断。
        steady = first5 if len(durs) >= 5 else _med(durs)
        # 代表行用于取 pipe 占比：取最接近 steady 的那一行
        best = min(rows, key=lambda r: abs(_f(r, "Task Duration(us)") - steady))
        rec = {
            "case": os.path.basename(sub),
            "op": best.get("Op Name") or best.get("OP Type"),
            "launches": len(rows),
            # duration_us = 与官网可比的判定口径（cold10）
            "duration_us": round(steady, 3),
            "first5_us": round(first5, 3),
            "cold10_us": round(cold10, 3),
            "warm10_us": round(warm10, 3),
            "all_median_us": round(_med(durs), 3),
            "min_us": round(min(durs), 3) if durs else 0.0,
            "bimodal": round(cold10 / warm10, 2) if warm10 else 0.0,
            "block_num": best.get("Block Num"),
            "aiv_time_us": round(_f(best, "aiv_time(us)"), 3),
            "icache_miss": round(_f(best, "aiv_icache_miss_rate"), 4),
        }
        for name, tcol, rcol in PIPE_COLS:
            rec[name] = {"time_us": round(_f(best, tcol), 3), "ratio": round(_f(best, rcol), 3)}
        cases.append(rec)

    summary = {"cases": cases}
    if cases:
        worst = max(cases, key=lambda c: c["duration_us"])
        dom = max(PIPE_COLS, key=lambda p: worst[p[0]]["ratio"])[0]
        ratios = {p[0]: worst[p[0]]["ratio"] for p in PIPE_COLS}
        overlap = round(sum(ratios.values()), 2)
        summary["worst_case"] = worst["case"]
        summary["dominant_pipe"] = dom
        summary["ratio_sum"] = overlap
        verdict = classify(ratios, overlap, worst["icache_miss"])
        try:
            if int(str(worst.get("block_num") or "0")) <= 1:
                verdict = "LOW_PARALLEL: 仅用 1 个核 → 先解决多核切分，再谈 pipe 优化。 " + verdict
        except ValueError:
            pass
        summary["verdict"] = verdict
    return summary


def classify(ratios, overlap, icache):
    if icache >= 0.05:
        return "ICACHE: 代码体过大 → 拆 tilingKey / 折叠模板"
    if overlap <= 1.15:
        return "SERIALIZED: 四 pipe 未重叠 → 双缓冲/软件流水"
    if ratios.get("scalar", 0) >= 0.6 and ratios.get("vec", 0) <= 0.3:
        return "SCALAR: 标量主导 → 消灭除模/GetValue/标量循环"
    if ratios.get("mte2", 0) >= 0.85:
        return "MTE2: 搬入主导 → 对齐/大块/1-ahead ping-pong"
    if ratios.get("mte3", 0) >= 0.85:
        return "MTE3: 搬出主导 → 减少 GM 往返/UB 内融合"
    if ratios.get("vec", 0) >= 0.85:
        return "VECTOR: 计算主导 → 减指令数/提向量化率"
    return "MIXED: 多 pipe 均衡，按 top 占比继续拆"


def parse_sim(sim_dir):
    files = sorted(glob.glob(os.path.join(sim_dir, "**", "*_instr_exe*.csv"), recursive=True))
    if not files:
        return {"error": "no instr_exe csv found"}
    # 只聚合一个核（core0 优先），避免重复计数
    target = next((f for f in files if os.path.basename(f).startswith("core0.")), files[0])
    pipe_time = Counter()
    pipe_cycles = Counter()
    instr_time = Counter()
    instr_cycles = Counter()
    instr_pipe = {}
    instr_calls = Counter()
    with open(target, newline="", encoding="utf-8", errors="replace") as fh:
        for r in csv.DictReader(fh):
            try:
                t = float(r["running_time(us)"])
                c = int(r["cycles"])
            except (KeyError, TypeError, ValueError):
                continue
            pipe = r.get("pipe") or "UNKNOWN"
            pipe_time[pipe] += t
            pipe_cycles[pipe] += c
            name = r.get("instr") or "?"
            instr_time[name] += t
            instr_cycles[name] += c
            instr_pipe[name] = pipe
            try:
                instr_calls[name] += int(r.get("call_count") or 0)
            except ValueError:
                pass

    total = sum(pipe_time.values()) or 1.0
    return {
        "core": os.path.basename(target).split("_instr_exe")[0],
        "cores_seen": len({os.path.basename(f).split("_instr_exe")[0] for f in files}),
        "total_time_us": round(total, 2),
        "pipes": [
            {"pipe": p, "time_us": round(v, 2), "share": round(v / total, 3), "cycles": pipe_cycles[p]}
            for p, v in pipe_time.most_common()
        ],
        "top_instr": [
            {
                "instr": n,
                "pipe": instr_pipe[n],
                "call_count": instr_calls.get(n, 0),
                "cycles": instr_cycles[n],
                "time_us": round(instr_time[n], 2),
                "share": round(instr_time[n] / total, 3),
            }
            for n, _ in instr_cycles.most_common(8)
        ],
    }


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    mode, src, out = sys.argv[1], sys.argv[2], sys.argv[3]
    data = parse_metrics(src) if mode == "metrics" else parse_sim(src)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w", encoding="utf-8") as fh:
        json.dump(data, fh, ensure_ascii=False, indent=1)
    print(json.dumps(data, ensure_ascii=False)[:600])
    return 0


if __name__ == "__main__":
    sys.exit(main())
