#!/usr/bin/env bash
# matrix_run.sh — 生成并测量某算子的「形状代理矩阵」。
#
# 流程：
#   1. 远端生成矩阵数据（scripts/swarm/matrix_gen.py，复用算子自己的 samples/reference.py）
#   2. 构建 examples/sample（一次）
#   3. 逐 case 用 msprof 采 kernel Task Duration，取 cold10（与官网可比口径）
#   4. 结果落 <Op>/perf_records/<ts>_matrix/matrix.json 并打印
#
# 用法：
#   scripts/swarm/matrix_run.sh <Op> [case_name ...]
# 环境：
#   SKIP_GEN=1   复用已生成的矩阵数据
#   DEVICE_ID=0
set -uo pipefail

OP="${1:?用法: matrix_run.sh <Op> [case ...]}"; shift || true
ONLY="$*"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HOST="${CANNLAB_HOST:-cannlab_act.de91d23d49cf49e59259ef12568af304.atomgit.0}"
REMOTE_DIR="${CANNLAB_DIR:-/mnt/workspace/huawei_ACT_ascend}"
CANN="${CANN_ROOT:-/home/developer/Ascend/cann-9.1.0}"
MX="/mnt/workspace/_matrix/${OP}"
PYSTUB="${PYSTUB:-1}"
TS=$(date +%Y%m%d_%H%M%S)
OUT="${ROOT}/${OP}/perf_records/${TS}_matrix"

echo "[matrix] ${OP} -> ${OUT}"

if [[ "${SKIP_GEN:-0}" != "1" ]]; then
  scp -q "${ROOT}/scripts/swarm/matrix_gen.py" "${HOST}:/tmp/matrix_gen.py" || exit 1
  if [[ "${PYSTUB}" != "0" ]]; then
    ssh -o BatchMode=yes "$HOST" "mkdir -p /tmp/opdev_pystub" 2>/dev/null
    rsync -az "${ROOT}/scripts/swarm/pystub/" "${HOST}:/tmp/opdev_pystub/" 2>/dev/null || true
  fi
  ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "bash -lc '
    export PYTHONPATH=/tmp/opdev_pystub:\${PYTHONPATH:-}
    rm -rf ${MX}
    python3 /tmp/matrix_gen.py --op ${OP} --samples-dir ${REMOTE_DIR}/${OP}/code/samples --out ${MX}
  '" || { echo "[matrix] 生成失败"; exit 1; }
fi

ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "bash -lc '
  set -u
  A=${CANN}
  cd ${REMOTE_DIR}/${OP}/code || exit 1
  V=\$PWD/build/packages/vendors/$(echo ${OP} | sed -E "s/([a-z0-9])([A-Z])/\1_\2/g" | tr "[:upper:]" "[:lower:]")_custom
  export ASCEND_CUSTOM_OPP_PATH=\$V
  export LD_LIBRARY_PATH=\$V/op_api/lib:\$LD_LIBRARY_PATH
  if [ ! -x examples/build/sample ]; then
    cmake -S examples -B examples/build >/dev/null 2>&1 && cmake --build examples/build --parallel 8 >/dev/null 2>&1 || { echo "[matrix] examples 构建失败"; exit 1; }
  fi
  R=/tmp/mx_${OP}; rm -rf \$R; mkdir -p \$R
  CASES=\"${ONLY}\"
  [ -z \"\$CASES\" ] && CASES=\$(cd ${MX} && ls -d */ 2>/dev/null | tr -d /)
  for c in \$CASES; do
    [ -d ${MX}/\$c ] || continue
    D=\$R/\$c; mkdir -p \$D
    \$A/bin/msprof --output=\$D --aic-metrics=PipeUtilization --application=\"\$PWD/examples/build/sample ${MX}/\$c \${DEVICE_ID:-0}\" >\$D/run.log 2>&1
  done
  echo __DONE__
'" || { echo "[matrix] 采集失败"; exit 1; }

mkdir -p "${OUT}"
ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "cd /tmp/mx_${OP} && tar czf /tmp/mx_${OP}.tgz . 2>/dev/null"
scp -q "${HOST}:/tmp/mx_${OP}.tgz" "${OUT}/raw.tgz" && tar xzf "${OUT}/raw.tgz" -C "${OUT}" && rm -f "${OUT}/raw.tgz"
scp -q "${HOST}:${MX}/manifest.json" "${OUT}/manifest.json" 2>/dev/null

python3 - "${OUT}" <<'PY'
import csv, glob, json, os, sys
out = sys.argv[1]
man = json.load(open(os.path.join(out, 'manifest.json'), encoding='utf-8'))
meta = {c['case']: c for c in man['cases']}
rows = []
for d in sorted(glob.glob(os.path.join(out, '*'))):
    if not os.path.isdir(d):
        continue
    name = os.path.basename(d)
    fs = glob.glob(os.path.join(d, '**', 'op_summary_*.csv'), recursive=True)
    if not fs:
        continue
    recs = list(csv.DictReader(open(fs[0], encoding='utf-8', errors='replace')))
    v = [float(r['Task Duration(us)']) for r in recs if r.get('Task Duration(us)')]
    if not v:
        continue
    med = lambda a: sorted(a)[len(a) // 2]
    rows.append({
        'case': name,
        'cold10_us': round(med(v[:10]), 2),
        'warm10_us': round(med(v[-10:]), 2),
        'min_us': round(min(v), 2),
        'block_num': recs[0].get('Block Num'),
        'launches': len(v),
        'meta': meta.get(name, {}),
    })
rows.sort(key=lambda r: r['cold10_us'])
res = {'op': man['op'], 'cases': rows}
json.dump(res, open(os.path.join(out, 'matrix.json'), 'w', encoding='utf-8'), ensure_ascii=False, indent=1)
print(f"{'case':22s} {'cold10':>7s} {'warm10':>7s} {'min':>6s} {'block':>5s}  elems")
for r in rows:
    print(f"{r['case']:22s} {r['cold10_us']:>7.2f} {r['warm10_us']:>7.2f} {r['min_us']:>6.2f} {str(r['block_num']):>5s}  {r['meta'].get('elems','')}")
PY
