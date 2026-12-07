#!/usr/bin/env bash
# device_gate.sh — 910B3 采集前设备占用探针（防止与队友/其他 agent 的 msprof 互染）
#
# 判据（任一成立即 BUSY）：
#   * 目标 chip 上存在任何第三方进程（含僵尸上下文；名字/pid 都打印出来）
#   * 目标 chip 的 AICore 利用率 >= --aicore-busy（默认 10%）
#
# 用法：
#   scripts/swarm/device_gate.sh                 # 单次探测，输出一行结论
#   scripts/swarm/device_gate.sh --json          # 输出 JSON（供脚本消费）
#   scripts/swarm/device_gate.sh --wait 600      # 忙则每 15s 重试，最多等 600s
#   scripts/swarm/device_gate.sh --device 0      # 指定 chip/device id（默认 $DEVICE_ID 或 0）
#
# 退出码：0=空闲可采集；75=忙/等待超时（调用方应放弃本次采集）
#
# 证据落在 .swarm/locks/device_gate.json（最近一次探测结果）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
# shellcheck source=/dev/null
[[ -f "${ROOT}/.opdev.conf" ]] && source "${ROOT}/.opdev.conf"

DEV="${DEVICE_ID:-0}"
WAIT=0
JSON=0
AICORE_BUSY=10
INTERVAL=15

usage() { sed -n '2,16p' "$0"; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --wait) WAIT="${2:?}"; shift 2 ;;
        --device) DEV="${2:?}"; shift 2 ;;
        --aicore-busy) AICORE_BUSY="${2:?}"; shift 2 ;;
        --interval) INTERVAL="${2:?}"; shift 2 ;;
        --json) JSON=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[ERR] 未知参数: $1" >&2; exit 2 ;;
    esac
done

probe() {
    local path_prefix="${REMOTE_PATH_PREFIX:-/usr/local/bin}"
    local env_sh="${REMOTE_ENV:-}"
    local inner="export PATH=${path_prefix}:\$PATH && "
    [[ -n "${env_sh}" ]] && inner+="source ${env_sh} >/dev/null 2>&1 || true; "
    inner+="npu-smi info"
    ssh -o BatchMode=yes -o ConnectTimeout=10 "${REMOTE_HOST}" "${inner}" 2>&1
}

parse() {
    # $1: 含 npu-smi 原文的临时文件；stdout: JSON
    python3 - "$DEV" "$AICORE_BUSY" "$1" <<'PYEOF'
import json, re, sys

dev = str(sys.argv[1]).strip()
aicore_busy = float(sys.argv[2])
with open(sys.argv[3], "r", encoding="utf-8", errors="replace") as fh:
    lines = [l.rstrip("\n") for l in fh]

procs = []
aicore = None
hbm_mb = None
chip_seen = False

for line in lines:
    if "|" not in line:
        continue
    cols = [c.strip() for c in line.strip().strip("|").split("|")]
    if len(cols) == 3 and ":" in cols[1]:
        # chip 明细行: | 0 | 0000:0A:00.0 | 0   0 / 0   3501 / 65536 |
        if cols[0] == dev:
            chip_seen = True
            nums = re.findall(r"-?\d+(?:\.\d+)?", cols[2])
            if nums:
                aicore = float(nums[0])
            if len(nums) >= 5:
                hbm_mb = float(nums[3])   # used MB（第 4/5 个数为 used/total）
        continue
    if len(cols) == 4 and re.match(r"^\d+\s+\d+$", cols[0]) and cols[1].isdigit():
        npu, chip = cols[0].split()
        if chip != dev:
            continue
        name = cols[2]
        mem = 0.0
        m = re.match(r"^\d+(?:\.\d+)?", cols[3])
        if m:
            mem = float(m.group(0))
        procs.append({"npu": int(npu), "chip": int(chip), "pid": int(cols[1]), "name": name, "mem_mb": mem})

busy_reasons = []
if procs:
    busy_reasons.append("foreign-process: " + ", ".join(f"{p['name']}(pid={p['pid']})" for p in procs[:4]))
if aicore is not None and aicore >= aicore_busy:
    busy_reasons.append(f"aicore={aicore:.0f}%>={aicore_busy:.0f}%")
if not chip_seen:
    busy_reasons.append(f"chip-{dev}-not-found")

print(json.dumps({
    "status": "busy" if busy_reasons else "idle",
    "device": dev,
    "aicore_pct": aicore,
    "hbm_mb": hbm_mb,
    "processes": procs,
    "reasons": busy_reasons,
}, ensure_ascii=False))
PYEOF
}

mkdir -p "${ROOT}/.swarm/locks"
deadline=$(( $(date +%s) + WAIT ))
attempt=0
while :; do
    attempt=$((attempt + 1))
    if ! raw=$(probe) || [[ -z "${raw}" ]]; then
        echo "[GATE] 无法读取 npu-smi（SSH 或环境异常）" >&2
        exit 75
    fi
    raw_file=$(mktemp)
    printf '%s\n' "${raw}" > "${raw_file}"
    result=$(parse "${raw_file}")
    rm -f "${raw_file}"
    printf '%s\n' "${result}" > "${ROOT}/.swarm/locks/device_gate.json"

    status=$(python3 -c 'import json,sys;print(json.loads(sys.argv[1])["status"])' "${result}")
    if [[ "${status}" == "idle" ]]; then
        [[ "${JSON}" == "1" ]] && printf '%s\n' "${result}"
        [[ "${JSON}" == "1" ]] || echo "[GATE] device ${DEV} IDLE（第 ${attempt} 次探测）"
        exit 0
    fi

    if [[ "$(date +%s)" -ge "${deadline}" ]]; then
        if [[ "${JSON}" == "1" ]]; then
            printf '%s\n' "${result}"
        else
            echo "[GATE] device ${DEV} BUSY：$(python3 -c 'import json,sys;print("; ".join(json.loads(sys.argv[1])["reasons"]))' "${result}")"
        fi
        echo "[GATE] 等待 ${WAIT}s 后仍被占用；为避免与队友采集互染，本次放弃上板。" >&2
        exit 75
    fi
    echo "[GATE] 忙（$(python3 -c 'import json,sys;print("; ".join(json.loads(sys.argv[1])["reasons"]))' "${result}")），${INTERVAL}s 后重试..." >&2
    sleep "${INTERVAL}"
done