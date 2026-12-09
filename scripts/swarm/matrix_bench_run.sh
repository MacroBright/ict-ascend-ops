#!/usr/bin/env bash
# matrix_bench_run.sh — 编译并运行某算子的「形状表 bench」，逐 case 用 msprof 取 kernel-only cold10。
#
# 与 matrix_run.sh 的区别：
#   matrix_run.sh      走 examples/build/sample（形状硬编码，只适用于官方样本形状）
#   matrix_bench_run.sh 走 .swarm/bench_src/bench_<short>.cpp（参数化形状表，覆盖矩阵）
#
# 用法：
#   scripts/swarm/matrix_bench_run.sh <Op> [case_idx ...]
#   scripts/swarm/matrix_bench_run.sh LayerNormV3
#
# 环境：SKIP_BUILD=1 跳过算子包构建；DEVICE_ID=0
set -uo pipefail

OP="${1:?用法: matrix_bench_run.sh <Op> [case ...]}"; shift || true
IDXS="$*"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HOST="${CANNLAB_HOST:-cannlab_act.de91d23d49cf49e59259ef12568af304.atomgit.0}"
REMOTE_DIR="${CANNLAB_DIR:-/mnt/workspace/huawei_ACT_ascend}"
CANN="${CANN_ROOT:-/home/developer/Ascend/cann-9.1.0}"
TS=$(date +%Y%m%d_%H%M%S)
OUT="${ROOT}/${OP}/perf_records/${TS}_benchmatrix"

declare -A SHORT=(
  [LayerNormV3]=ln3 [StridedSliceGrad]=ssg [SyncBatchNormGatherStats]=sbn
  [MultilabelMarginLoss]=mml [ConfusionTransposeD]=ctd [QuantUpdateScatter]=qus
  [PReluGradUpdate]=prelu [CtcLossV2]=ctc
)
declare -A NCASE=(
  [LayerNormV3]=17 [StridedSliceGrad]=7 [SyncBatchNormGatherStats]=6
  [MultilabelMarginLoss]=12 [ConfusionTransposeD]=9 [QuantUpdateScatter]=5
  [PReluGradUpdate]=13 [CtcLossV2]=8
)
S="${SHORT[$OP]:-}"
[[ -n "$S" ]] || { echo "[ERR] 未知算子 $OP"; exit 2; }
SRC="${ROOT}/.swarm/bench_src/bench_${S}.cpp"
[[ -f "$SRC" ]] || { echo "[ERR] 缺少 bench 源码 $SRC"; exit 2; }
[[ -n "$IDXS" ]] || IDXS=$(seq 0 $(( ${NCASE[$OP]} - 1 )) | tr '\n' ' ')

snake=$(echo "$OP" | sed -E 's/([a-z0-9])([A-Z])/\1_\2/g' | tr '[:upper:]' '[:lower:]')
# 包名特例：PReluGradUpdate 的 vendor 包是 p_relu_grad_update（P + Relu），
# 通用驼峰转换会得到 prelu_grad_update，找不到 op_api 头文件。
case "$OP" in
  PReluGradUpdate) snake=p_relu_grad_update ;;
esac
PKG="${REMOTE_DIR}/${OP}/code/build/packages/vendors/${snake}_custom"

echo "[benchmatrix] ${OP} (${S}) cases=[${IDXS}]"

if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  ( cd "$ROOT" && ./scripts/opdev build "$OP" >/tmp/bm_build_${S}.log 2>&1 ) || { echo "[ERR] 构建失败，见 /tmp/bm_build_${S}.log"; tail -5 /tmp/bm_build_${S}.log; exit 1; }
fi

ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "mkdir -p /mnt/workspace/_mxbench/${S}" || exit 1
scp -q "$SRC" "${HOST}:/mnt/workspace/_mxbench/${S}/bench.cpp" || exit 1

ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "bash -lc '
set -u
A=${CANN}
V=${PKG}
cd /mnt/workspace/_mxbench/${S}
g++ -O2 -std=c++17 -I\$V/op_api/include -I\$A/include bench.cpp -o bench \
    -L\$V/op_api/lib -lcust_opapi \$A/lib64/libascendcl.so \$A/lib64/libnnopbase.so 2>/tmp/bm_cc_${S}.log \
  || { echo BUILD_FAIL; head -20 /tmp/bm_cc_${S}.log; exit 1; }
export ASCEND_CUSTOM_OPP_PATH=\$V
export LD_LIBRARY_PATH=\$V/op_api/lib:\$LD_LIBRARY_PATH
R=/tmp/bm_${S}; rm -rf \$R; mkdir -p \$R
for i in ${IDXS}; do
  D=\$R/c\$i; mkdir -p \$D
  timeout 180 \$A/bin/msprof --output=\$D --aic-metrics=PipeUtilization --application=\"./bench \${DEVICE_ID:-0} \$i\" >\$D/run.log 2>&1 || echo \"[WARN] case \$i 超时或失败（kernel 可能挂死）\"
done
echo __DONE__
'" || { echo "[ERR] 远端编译/采集失败"; exit 1; }

mkdir -p "${OUT}"
ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "cd /tmp/bm_${S} && tar czf /tmp/bm_${S}.tgz . 2>/dev/null"
scp -q "${HOST}:/tmp/bm_${S}.tgz" "${OUT}/raw.tgz" && tar xzf "${OUT}/raw.tgz" -C "${OUT}" && rm -f "${OUT}/raw.tgz"

python3 - "${OUT}" "${OP}" <<'PY'
import csv, glob, json, os, sys
out, op = sys.argv[1], sys.argv[2]
rows = []
for d in sorted(glob.glob(os.path.join(out, 'c*'))):
    if not os.path.isdir(d):
        continue
    idx = os.path.basename(d)[1:]
    fs = glob.glob(os.path.join(d, '**', 'op_summary_*.csv'), recursive=True)
    if not fs:
        rows.append({'idx': int(idx), 'error': 'no data'}); continue
    recs = list(csv.DictReader(open(fs[0], encoding='utf-8', errors='replace')))
    v = [float(r['Task Duration(us)']) for r in recs if r.get('Task Duration(us)')]
    if not v:
        rows.append({'idx': int(idx), 'error': 'empty'}); continue
    med = lambda a: sorted(a)[len(a) // 2]
    # 2026-12-08 校准：官网 iterations=5，官方耗时 ≈ 前 5 次 launch 的均值
    # 证据: PRelu R7 前5均值 7.04us vs 官方 7.30us（偏 3.6%）；其 steady(warm) 2.50us 偏 66%
    first5 = sum(v[:5]) / min(5, len(v))
    rows.append({'idx': int(idx), 'first5_us': round(first5, 2),
                 'cold10_us': round(med(v[:10]), 2),
                 'warm10_us': round(med(v[-10:]), 2), 'min_us': round(min(v), 2),
                 'block': recs[0].get('Block Num'), 'launches': len(v)})
rows.sort(key=lambda r: r['idx'])
json.dump({'op': op, 'cases': rows}, open(os.path.join(out, 'matrix.json'), 'w', encoding='utf-8'),
          ensure_ascii=False, indent=1)
print(f"{'idx':>3s} {'first5':>8s} {'cold10':>8s} {'warm10':>8s} {'min':>7s} {'block':>5s}   <- first5 = 官网可比口径")
for r in rows:
    if 'error' in r:
        print(f"{r['idx']:>3d}  <{r['error']}>")
    else:
        print(f"{r['idx']:>3d} {r['first5_us']:>8.2f} {r['cold10_us']:>8.2f} {r['warm10_us']:>8.2f} {r['min_us']:>7.2f} {str(r['block']):>5s}")
PY
echo "[benchmatrix] 结果: ${OUT}/matrix.json"
