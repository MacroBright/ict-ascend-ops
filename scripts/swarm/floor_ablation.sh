#!/usr/bin/env bash
# floor_ablation.sh — 三点消融：把「固定开销 vs 主体」量出来（R-STRUCT 阶段 0）
#
#   V0 纯 launch  : 入口函数体首行 return;            -> 实例地板
#   V1 Init 后回  : op.Process(); 换成空语句           -> + Init 成本
#   V2 全量       : 原样                                -> + 主体成本
#
# 三个时钟都由 matrix_bench_run.sh 产出（first5 / cold10 / warm10 / min）。
#
# 用法：
#   scripts/swarm/floor_ablation.sh <Op> <caseIdx...>
#   scripts/swarm/floor_ablation.sh LayerNormV3 0 1
#
# 纪律：
#   * 任一变体失败 -> 立刻还原 kernel、关实例、退出码 75（不烧卡时）。
#   * 每次改动都用 git checkout 还原，不留脏文件。
#   * 采集前过 device_gate.sh，避免与队友 msprof 互染。
set -uo pipefail

OP="${1:?用法: floor_ablation.sh <Op> <caseIdx...>}"; shift || true
IDXS="$*"
[[ -n "$IDXS" ]] || { echo "[ERR] 至少给一个 case idx"; exit 2; }

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
KCPP="$(ls "${ROOT}/${OP}/code/op_kernel/"*.cpp 2>/dev/null | head -1)"
OUT="${ROOT}/.swarm/ablation/${OP}"
mkdir -p "$OUT"

log() { echo "[ablate] $*"; }

restore() {
  if [[ -n "${KCPP:-}" && -f "${KCPP}" ]]; then
    ( cd "$ROOT" && git checkout -- "${KCPP#"$ROOT"/}" 2>/dev/null ) || true
  fi
}

stop_instance() {
  log "!! 失败，立即关实例省卡时"
  ( cd "$ROOT" && scripts/cannlab_power.sh stop --yes >/dev/null 2>&1 ) || true
  log "!! 已尝试关实例（请核对 scripts/cannlab_power.sh status）"
}

on_exit() {
  local rc=$?          # 先取退出码，restore 会覆盖 $?
  restore
  if [[ $rc -ne 0 ]]; then
    if [[ "${ABLATE_AUTOSTOP:-1}" == "1" ]]; then
      stop_instance
    else
      log "中止（ABLATE_AUTOSTOP=0，由驱动决定是否关实例），kernel 已还原"
    fi
  fi
  exit $rc
}
trap on_exit EXIT

# --- 0. 前置检查 ---------------------------------------------------------
python3 "${ROOT}/scripts/swarm/_ablate_patch.py" check "$KCPP" || {
  log "[ERR] 入口不可注入（找不到 __global__ __aicore__ void 或 op.Process();）: $KCPP"; exit 3; }

( cd "$ROOT" && scripts/swarm/device_gate.sh --wait 600 ) || {
  log "[ERR] 设备忙（device_gate 超时），放弃本次采集"; exit 75; }

# --- 1. 三变体循环 -------------------------------------------------------
run_one() {
  local v="$1"
  case "$v" in
    V0) python3 "${ROOT}/scripts/swarm/_ablate_patch.py" v0 "$KCPP" || return 3 ;;
    V1) python3 "${ROOT}/scripts/swarm/_ablate_patch.py" v1 "$KCPP" || return 3 ;;
    V2) : ;;
  esac

  log "== ${OP} ${v} case=[${IDXS}] 开始 $(date +%H:%M:%S)"
  local out
  out="$( cd "$ROOT" && SKIP_BUILD=0 bash scripts/swarm/matrix_bench_run.sh "$OP" $IDXS 2>&1 )" || {
    echo "$out" | tail -12
    log "[ERR] ${v} 构建/采集失败"
    restore
    return 1
  }
  echo "$out" | tail -20
  local mj
  mj="$(echo "$out" | grep -oE '/[^ ]*matrix\.json' | tail -1)"
  if [[ -z "$mj" || ! -f "$mj" ]]; then
    log "[ERR] 未找到 matrix.json"; restore; return 1
  fi
  # 空 cases 视为失败（ssh/隧道抖动时 matrix_bench_run 会静默产出空表，不能当成功）
  if ! python3 -c "
import json,sys
d=json.load(open('$mj'))
sys.exit(0 if d.get('cases') else 1)
" 2>/dev/null; then
    log "[ERR] matrix.json 为空（多为 ssh/隧道抖动），本次作废"
    restore
    return 1
  fi
  cp "$mj" "${OUT}/${v}.json"
  restore
  log "== ${OP} ${v} 完成 -> ${OUT}/${v}.json"
}

for v in V0 V1 V2; do
  if run_one "$v"; then
    :
  else
    log "[WARN] 变体 $v 首次失败，重试一次（多为 AtomGit 隧道抖动）"
    restore
    run_one "$v" || { log "[ERR] 变体 $v 重试仍失败，放弃该题"; exit 1; }
  fi
done

# --- 2. 汇总 -------------------------------------------------------------
python3 - "$OUT" "$OP" <<'PY'
import json, os, sys
out, op = sys.argv[1], sys.argv[2]
def load(v):
    p = os.path.join(out, f"{v}.json")
    if not os.path.isfile(p):
        return {}
    d = json.load(open(p, encoding="utf-8"))
    return {r["idx"]: r for r in d.get("cases", []) if "first5_us" in r}
V0, V1, V2 = load("V0"), load("V1"), load("V2")
rows = []
for i in sorted(set(V2) & set(V1) & set(V0)):
    f0, f1, f2 = V0[i]["first5_us"], V1[i]["first5_us"], V2[i]["first5_us"]
    rows.append({"idx": i, "launch_us": f0, "after_init_us": f1, "full_us": f2,
                 "init_us": round(f1 - f0, 2), "body_us": round(f2 - f1, 2),
                 "body_share": (round((f2 - f1) / f2 * 100, 1) if f2 else 0),
                 "block": V2[i].get("block")})
# 合并历史 case 行（同一算子的不同 case 分多次跑时不要互相覆盖）
prev_path = os.path.join(out, "ablation.json")
prev = []
if os.path.isfile(prev_path):
    try:
        prev = json.load(open(prev_path, encoding="utf-8")).get("rows", [])
    except Exception:
        prev = []
keep = {r["idx"]: r for r in prev if "idx" in r}
for r in rows:
    keep[r["idx"]] = r
rows = [keep[k] for k in sorted(keep)]
res = {"op": op, "rows": rows}
json.dump(res, open(os.path.join(out, "ablation.json"), "w", encoding="utf-8"),
          ensure_ascii=False, indent=1)
print(f"\n=== {op} 三点消融（first5 口径, us）===")
print(f"{'idx':>3s} {'launch':>7s} {'+Init':>7s} {'full':>7s} {'Init':>6s} {'body':>6s} {'body%':>6s} {'blk':>4s}")
for r in rows:
    print(f"{r['idx']:>3d} {r['launch_us']:>7.2f} {r['after_init_us']:>7.2f} {r['full_us']:>7.2f} "
          f"{r['init_us']:>6.2f} {r['body_us']:>6.2f} {r['body_share']:>6.1f} {str(r['block']):>4s}")
PY

log "完成 -> ${OUT}/ablation.json"
