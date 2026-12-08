#!/usr/bin/env python3
"""ablation_report.py — 把 .swarm/ablation/*/ablation.json 汇总成 docs/STRUCT_BUDGET.md

用法：
  ablation_report.py [--out docs/STRUCT_BUDGET.md]

口径：
  launch = V0 first5（入口即 return）
  init   = V1 − V0
  body   = V2 − V1
  head   = init + body（即"结构可动预算"）
  head%  = head / V2
"""
import glob
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def load_all():
    out = []
    for p in sorted(glob.glob(os.path.join(ROOT, ".swarm/ablation/*/ablation.json"))):
        try:
            d = json.load(open(p, encoding="utf-8"))
        except Exception as e:  # noqa: BLE001
            print(f"[WARN] 读不了 {p}: {e}", file=sys.stderr)
            continue
        op = d.get("op") or os.path.basename(os.path.dirname(p))
        for r in d.get("rows", []):
            r["op"] = op
            out.append(r)
    return out


def main():
    rows = load_all()
    if not rows:
        print("[ERR] 没有 ablation.json，先跑 floor_ablation.sh", file=sys.stderr)
        return 1

    rows.sort(key=lambda r: (-(r.get("body_share") or 0), r["op"], r["idx"]))

    lines = []
    lines.append("# 结构可动预算（R-STRUCT 阶段 0 实测）\n")
    lines.append("> 口径：`first5` = 单进程前 5 次 launch 均值（= 官网可比口径）。")
    lines.append("> `launch` = 入口即 return 的纯启动地板；`init` = +`Init()`；`body` = +主处理。")
    lines.append("> 三者相加 = 现状全量。`head` = init + body 就是**重构能动的部分**。\n")
    lines.append("| 算子 | case | launch | init | body | 全量 | head | head% | block |")
    lines.append("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
    for r in rows:
        head = (r.get("init_us") or 0) + (r.get("body_us") or 0)
        lines.append(
            f"| `{r['op']}` | {r['idx']} | {r['launch_us']:.2f} | {r['init_us']:.2f} | "
            f"{r['body_us']:.2f} | {r['full_us']:.2f} | {head:.2f} | {r.get('body_share', 0):.1f}% | "
            f"{r.get('block', '?')} |"
        )

    lines.append("\n## 读数说明\n")
    lines.append("- `head%` 越大，结构重构的天花板越高；`launch` 部分**不可动**（实例/运行时固有）。")
    lines.append("- 若 `launch` 已接近判分用例总耗时，则该题的绝对分上限由实例决定，重构只能吃到 `head`。")
    lines.append("- `body_share` 列在脚本里定义为 `body / full`，注意与 `head%`（含 init）区分。\n")

    body = "\n".join(lines) + "\n"
    out = os.path.join(ROOT, "docs/STRUCT_BUDGET.md")
    if "--out" in sys.argv:
        out = sys.argv[sys.argv.index("--out") + 1]
    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out, "w", encoding="utf-8").write(body)
    print(body)
    print(f"[OK] 写入 {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
