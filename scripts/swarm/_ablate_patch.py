#!/usr/bin/env python3
"""_ablate_patch.py — 三点消融的 kernel 入口临时改写器（配合 floor_ablation.sh）

用法：
  _ablate_patch.py v0 <kernel_entry.cpp>   # 入口函数体首行插 return;  -> 纯 launch 地板
  _ablate_patch.py v1 <kernel_entry.cpp>   # 把所有 op.Process(); 换成空语句 -> Init 后回
  _ablate_patch.py check <kernel_entry.cpp># 只检查能否定位入口/Process，不改文件

设计要点：
  * 只认 `<op>.cpp`（kernel 入口），不碰 .h —— 回滚只需 git checkout 一个文件。
  * 幂等：重复执行同一变体不会叠加注入。
  * 找不到注入点时以退出码 3 报错，调用方必须中止（不要盲测）。
"""
import re
import sys

V0_MARK = "/*ABLATE_V0*/"
V1_MARK = "/*ABLATE_V1*/"

ENTRY_RE = re.compile(r"__global__\s+__aicore__\s+void")


def find_body_brace(lines):
    """定位入口函数体的第一个 `{` 行（在 __global__ __aicore__ void 声明之后）。"""
    try:
        start = next(i for i, l in enumerate(lines) if ENTRY_RE.search(l))
    except StopIteration:
        return None
    for i in range(start, min(start + 40, len(lines))):
        if lines[i].strip() == "{":
            return i
    return None


def patch_v0(lines):
    if any(V0_MARK in l for l in lines):
        return lines, False
    b = find_body_brace(lines)
    if b is None:
        raise SystemExit("3")
    lines.insert(b + 1, f"    return; {V0_MARK}\n")
    return lines, True


def patch_v1(lines):
    if any(V1_MARK in l for l in lines):
        return lines, False
    n = 0
    out = []
    for l in lines:
        if "op.Process();" in l:
            out.append(l.replace("op.Process();", f"(void)0; {V1_MARK}"))
            n += 1
        else:
            out.append(l)
    if n == 0:
        raise SystemExit("3")
    return out, True


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    mode, path = sys.argv[1], sys.argv[2]
    with open(path, "r", encoding="utf-8") as fh:
        lines = fh.readlines()

    if mode == "check":
        b = find_body_brace(lines)
        nproc = sum(1 for l in lines if "op.Process();" in l)
        ok = b is not None and nproc > 0
        print(f"entry_brace_line={None if b is None else b + 1} process_calls={nproc} ok={ok}")
        return 0 if ok else 3

    if mode == "v0":
        lines, changed = patch_v0(lines)
    elif mode == "v1":
        lines, changed = patch_v1(lines)
    else:
        print(f"unknown mode {mode}")
        return 2

    if changed:
        with open(path, "w", encoding="utf-8") as fh:
            fh.writelines(lines)
    print(f"{mode} applied={changed}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
