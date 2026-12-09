#!/usr/bin/env bash
# matrix_bench_run.sh — 编译并运行某算子的「参数化形状表 bench」：
#   1) 读取 .opdev.conf 环境，强制过 device_gate.sh；
#   2) 先【无 msprof 裸跑直调 + 金标准/退出码校验】，失败立即中止，杜绝 msprof 掩盖崩溃；
#   3) 再跑 msprof --aic-metrics=PipeUtilization（支持 REPEATS=3 取中位数），输出官网可比 first5_us 与 pipe 占比。
#
# 用法：
#   scripts/swarm/matrix_bench_run.sh <Op> [case_idx ...]
#   REPEATS=3 scripts/swarm/matrix_bench_run.sh LayerNormV3 0 1 2
#
# 环境：SKIP_BUILD=1 跳过算子包构建；DEVICE_ID=0；REPEATS=1；DEVICE_GATE=1；DIRECT_ONLY=0
set -uo pipefail

OP="${1:?用法: matrix_bench_run.sh <Op> [case ...]}"; shift || true
IDXS="$*"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [[ -f "${ROOT}/.opdev.conf" ]]; then
  # shellcheck source=/dev/null
  source "${ROOT}/.opdev.conf"
fi

HOST="${REMOTE_HOST:-${CANNLAB_HOST:-cannlab_act.de91d23d49cf49e59259ef12568af304.atomgit.0}}"
REMOTE_DIR_USE="${REMOTE_DIR:-${CANNLAB_DIR:-/mnt/workspace/huawei_ACT_ascend}}"
CANN_ENV_USE="${REMOTE_ENV:-${CANNLAB_ENV:-/home/developer/Ascend/ascend-toolkit/set_env.sh}}"
CANN="${CANN_ROOT:-/home/developer/Ascend/cann-9.1.0}"
REPEATS="${REPEATS:-1}"
DIRECT_ONLY="${DIRECT_ONLY:-0}"
TS=$(date +%Y%m%d_%H%M%S)
OUT="${ROOT}/${OP}/perf_records/${TS}_benchmatrix"

declare -A SHORT=(
  [LayerNormV3]=ln3 [StridedSliceGrad]=ssg [SyncBatchNormGatherStats]=sbn
  [MultilabelMarginLoss]=mml [ConfusionTransposeD]=ctd [QuantUpdateScatter]=qus
  [PReluGradUpdate]=prelu [CtcLossV2]=ctc [ConcatD]=cd [PadV3Grad]=pad
)
declare -A NCASE=(
  [LayerNormV3]=17 [StridedSliceGrad]=7 [SyncBatchNormGatherStats]=6
  [MultilabelMarginLoss]=12 [ConfusionTransposeD]=9 [QuantUpdateScatter]=17
  [PReluGradUpdate]=13 [CtcLossV2]=8 [ConcatD]=1 [PadV3Grad]=1
)
S="${SHORT[$OP]:-}"
[[ -n "$S" ]] || { echo "[ERR] 未知算子 $OP"; exit 2; }
SRC="${ROOT}/.swarm/bench_src/bench_${S}.cpp"
[[ -f "$SRC" ]] || { echo "[ERR] 缺少参数化 bench 源码 $SRC（ConcatD/PadV3Grad 可改用 opdev suite-record 或补建 bench_${S}.cpp）"; exit 2; }
[[ -n "$IDXS" ]] || IDXS=$(seq 0 $(( ${NCASE[$OP]} - 1 )) | tr '\n' ' ')

# 设备门禁：防止与队友或其他会话撞卡污染数据
if [[ "${DEVICE_GATE:-1}" != "0" && -x "${ROOT}/scripts/swarm/device_gate.sh" ]]; then
  "${ROOT}/scripts/swarm/device_gate.sh" --wait "${DEVICE_GATE_WAIT:-300}" --device "${DEVICE_ID:-0}" \
    || { echo "[ERR] 设备被第三方占用，已取消本次 bench（退出码 3）"; exit 3; }
fi

snake=$(echo "$OP" | sed -E 's/([a-z0-9])([A-Z])/\1_\2/g' | tr '[:upper:]' '[:lower:]')
case "$OP" in
  PReluGradUpdate) snake=p_relu_grad_update ;;
esac
PKG="${REMOTE_DIR_USE}/${OP}/code/build/packages/vendors/${snake}_custom"

echo "[benchmatrix] ${OP} (${S}) cases=[${IDXS}] repeats=${REPEATS} host=${HOST}"

if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  ( cd "$ROOT" && ./scripts/opdev build "$OP" >/tmp/bm_build_${S}.log 2>&1 ) \
    || { echo "[ERR] 构建失败，见 /tmp/bm_build_${S}.log"; tail -n 10 /tmp/bm_build_${S}.log; exit 1; }
fi

ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "mkdir -p /mnt/workspace/_mxbench/${S}" || exit 1
scp -q "$SRC" "${HOST}:/mnt/workspace/_mxbench/${S}/bench.cpp" || exit 1

ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "bash -lc '
set -u
[[ -f \"${CANN_ENV_USE}\" ]] && source \"${CANN_ENV_USE}\" >/dev/null 2>&1 || true
A=\${ASCEND_HOME_PATH:-${CANN}}
[[ -x \"\$A/bin/msprof\" ]] || A=${CANN}
V=${PKG}
cd /mnt/workspace/_mxbench/${S}
g++ -O2 -std=c++17 -I\$V/op_api/include -I\$A/include bench.cpp -o bench \
    -L\$V/op_api/lib -lcust_opapi \$A/lib64/libascendcl.so \$A/lib64/libnnopbase.so 2>/tmp/bm_cc_${S}.log \
  || { echo BUILD_FAIL; head -n 20 /tmp/bm_cc_${S}.log; exit 1; }
export ASCEND_CUSTOM_OPP_PATH=\$V
export LD_LIBRARY_PATH=\$V/op_api/lib:\$A/lib64:\${LD_LIBRARY_PATH:-}
R=/tmp/bm_${S}; rm -rf \$R; mkdir -p \$R
for i in ${IDXS}; do
  D=\$R/c\$i; mkdir -p \$D
  # Step 1 (强制红线): 无 msprof 裸跑直调校验，严防 msprof 掩盖崩溃给出假加速
  timeout 60 ./bench \${DEVICE_ID:-0} \$i >\$D/direct.log 2>&1
  DRC=\$?
  echo \"\$DRC\" > \$D/direct.rc
  if [[ \"\$DRC\" != \"0\" ]] || grep -Eiq \"(FAIL|MISMATCH|ERROR|507035|507057|EZ9999)\" \$D/direct.log; then
    echo \"[DIRECT_FAIL] case \$i rc=\$DRC (跳过 msprof，避免假加速)\"
    tail -n 5 \$D/direct.log
    continue
  fi
  if [[ \"${DIRECT_ONLY}\" == \"1\" ]]; then
    continue
  fi
  # Step 2: 裸跑通过后才执行 msprof 采集（支持多次重复取中位数）
  for rep in \$(seq 1 ${REPEATS}); do
    RD=\$D/rep\$rep; mkdir -p \$RD
    timeout 180 \$A/bin/msprof --output=\$RD --aic-metrics=PipeUtilization --application=\"./bench \${DEVICE_ID:-0} \$i\" >\$RD/run.log 2>&1 \
      || echo \"[WARN] case \$i rep \$rep 超时或失败\"
  done
done
echo __DONE__
'" || { echo "[ERR] 远端编译/采集失败"; exit 1; }

mkdir -p "${OUT}"
ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "rm -f /tmp/bm_${S}.tgz && cd /tmp/bm_${S} && tar czf /tmp/bm_${S}.tgz ." \
  || { echo "[ERR] 远端打包失败"; exit 1; }
scp -q "${HOST}:/tmp/bm_${S}.tgz" "${OUT}/raw.tgz" && tar xzf "${OUT}/raw.tgz" -C "${OUT}" && rm -f "${OUT}/raw.tgz"

python3 - "${OUT}" "${OP}" "${REPEATS}" "${DIRECT_ONLY}" <<'PY'
import csv, glob, json, math, os, re, sys
from pathlib import Path

out, op, repeats, direct_only = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4] == "1"
rows = []
direct_pass = 0
direct_fail = 0

def pfloat(v):
    if v is None:
        return None
    s = str(v).strip()
    if not s or s.upper() in ("NA", "N/A", "NONE", "-"):
        return None
    try:
        x = float(s)
        return None if (math.isnan(x) or math.isinf(x)) else x
    except ValueError:
        return None

def median(arr):
    s = sorted(arr)
    return s[len(s) // 2]

for d in sorted(glob.glob(os.path.join(out, "c*"))):
    if not os.path.isdir(d):
        continue
    idx = int(os.path.basename(d)[1:])
    rc_file = Path(d) / "direct.rc"
    dlog = Path(d) / "direct.log"
    drc = int(rc_file.read_text().strip()) if rc_file.is_file() else -1
    dtxt = dlog.read_text(encoding="utf-8", errors="replace") if dlog.is_file() else ""
    bad_kw = bool(re.search(r"(FAIL|MISMATCH|ERROR|507035|507057|EZ9999)", dtxt, re.I))
    if drc != 0 or bad_kw:
        direct_fail += 1
        rows.append({"idx": idx, "direct_ok": False, "direct_rc": drc, "error": "DIRECT_FAIL"})
        continue
    direct_pass += 1
    if direct_only:
        rows.append({"idx": idx, "direct_ok": True})
        continue

    rep_first5, rep_cold10, rep_warm10, rep_min = [], [], [], []
    pipe_acc = {"vec": [], "scalar": [], "mte2": [], "mte3": [], "icache": []}
    block_dim = None
    launches = 0
    for rd in sorted(glob.glob(os.path.join(d, "rep*"))):
        fs = glob.glob(os.path.join(rd, "**", "op_summary_*.csv"), recursive=True)
        if not fs:
            continue
        with open(fs[0], encoding="utf-8", errors="replace") as fh:
            recs = list(csv.DictReader(fh))
        v = [pfloat(r.get("Task Duration(us)")) for r in recs]
        v = [x for x in v if x is not None and x > 0]
        if not v:
            continue
        launches = max(launches, len(v))
        block_dim = block_dim or recs[0].get("Block Num")
        rep_first5.append(sum(v[:5]) / min(5, len(v)))
        rep_cold10.append(median(v[:10]))
        rep_warm10.append(median(v[-10:]))
        rep_min.append(min(v))
        mid = recs[len(recs) // 2]
        for k, col in [
            ("vec", "aiv_vec_ratio"), ("scalar", "aiv_scalar_ratio"),
            ("mte2", "aiv_mte2_ratio"), ("mte3", "aiv_mte3_ratio"),
            ("icache", "aiv_icache_miss_rate"),
        ]:
            val = pfloat(mid.get(col))
            if val is not None:
                pipe_acc[k].append(val)

    if not rep_first5:
        rows.append({"idx": idx, "direct_ok": True, "error": "no_msprof_data"})
        continue

    pipes = {k: round(median(vals), 4) for k, vals in pipe_acc.items() if vals}
    dom = max(("vec", "scalar", "mte2", "mte3"), key=lambda k: pipes.get(k, -1.0)) if any(k in pipes for k in ("vec", "scalar", "mte2", "mte3")) else None
    rows.append({
        "idx": idx,
        "direct_ok": True,
        "first5_us": round(median(rep_first5), 2),
        "first5_spread_us": round(max(rep_first5) - min(rep_first5), 2) if len(rep_first5) > 1 else 0.0,
        "cold10_us": round(median(rep_cold10), 2),
        "warm10_us": round(median(rep_warm10), 2),
        "min_us": round(min(rep_min), 2),
        "block": block_dim,
        "launches": launches,
        "dominant_pipe": dom,
        "pipes": pipes,
    })

rows.sort(key=lambda r: r["idx"])
f5_vals = [r["first5_us"] for r in rows if r.get("first5_us") and r["first5_us"] > 0]
gm_f5 = round(math.exp(sum(math.log(x) for x in f5_vals) / len(f5_vals)), 3) if f5_vals else None
summary = {
    "op": op,
    "repeats": repeats,
    "direct_pass": direct_pass,
    "direct_fail": direct_fail,
    "geomean_first5_us": gm_f5,
    "cases": rows,
}
with open(os.path.join(out, "matrix.json"), "w", encoding="utf-8") as fh:
    json.dump(summary, fh, ensure_ascii=False, indent=2)

print(f"{'idx':>3s} {'direct':>6s} {'first5':>8s} {'cold10':>8s} {'warm10':>8s} {'blk':>4s} {'dom':>7s}   <- first5 = 官网可比口径 (gm={gm_f5}us)")
for r in rows:
    if not r.get("direct_ok"):
        print(f"{r['idx']:>3d} {'FAIL':>6s}  <DIRECT_FAIL rc={r.get('direct_rc')}>")
    elif "error" in r:
        print(f"{r['idx']:>3d} {'PASS':>6s}  <{r['error']}>")
    elif direct_only:
        print(f"{r['idx']:>3d} {'PASS':>6s}  (direct-only)")
    else:
        print(f"{r['idx']:>3d} {'PASS':>6s} {r['first5_us']:>8.2f} {r['cold10_us']:>8.2f} {r['warm10_us']:>8.2f} {str(r.get('block') or '-'):>4s} {str(r.get('dominant_pipe') or '-'):>7s}")

if direct_fail > 0:
    print(f"[ERR] {direct_fail} case(s) failed direct-run gate! Rejecting candidate.", file=sys.stderr)
    raise SystemExit(4)
PY
echo "[benchmatrix] 结果: ${OUT}/matrix.json"
