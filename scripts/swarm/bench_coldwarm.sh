#!/usr/bin/env bash
# bench_coldwarm.sh — 对远端 bench 可执行文件的指定 case 采集 cold10 / warm10 稳态耗时。
#
# 背景：同一 kernel 连续 launch 常呈双峰（冷段 ~6.5us / 热段 ~2.5us），
# 取全量中位数会把两段混在一起，掩盖真实差异。本脚本统一给出：
#   cold10 = 前 10 次中位数（含冷启动/profiler 前几帧开销）
#   warm10 = 后 10 次中位数（稳态，判定回归用这个）
#
# 用法：
#   scripts/swarm/bench_coldwarm.sh <bench_path> <pkg_vendors_dir> [case_idxs...]
# 例：
#   scripts/swarm/bench_coldwarm.sh /mnt/workspace/_bench_PReluGradUpdate/bench \
#       /mnt/workspace/huawei_ACT_ascend/PReluGradUpdate/code/build/packages/vendors/p_relu_grad_update_custom \
#       "1 2 3 12"
set -uo pipefail

BENCH="${1:?bench 可执行文件路径}"
PKG="${2:?算子包 vendors 目录}"
IDXS="${3:-0}"
HOST="${CANNLAB_HOST:-cannlab_act.de91d23d49cf49e59259ef12568af304.atomgit.0}"
CANN="${CANN_ROOT:-/home/developer/Ascend/cann-9.1.0}"

ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "bash -lc '
A=${CANN}
V=${PKG}
export ASCEND_CUSTOM_OPP_PATH=\$V
export LD_LIBRARY_PATH=\$V/op_api/lib:\$LD_LIBRARY_PATH
B=${BENCH}
for i in ${IDXS}; do
  D=/tmp/cw_\$i; rm -rf \$D; mkdir -p \$D
  \$A/bin/msprof --output=\$D --aic-metrics=PipeUtilization --application=\"\$B 0 \$i\" >/dev/null 2>&1
  python3 - \$D \$i <<PY
import csv,glob,sys
fs=glob.glob(sys.argv[1]+\"/**/op_summary_*.csv\",recursive=True)
if not fs:
    print(\"case %-3s <无数据>\" % sys.argv[2]); raise SystemExit
rows=list(csv.DictReader(open(fs[0])))
v=[float(r[\"Task Duration(us)\"]) for r in rows]
m=lambda a: sorted(a)[len(a)//2]
cold, warm = m(v[:10]), m(v[-10:])
print(\"case %-3s block=%-3s cold10=%6.2f  warm10=%6.2f  all=%6.2f  min=%5.2f  x=%.2f\" % (
  sys.argv[2], rows[0][\"Block Num\"], cold, warm, m(v), min(v), (cold/warm if warm else 0)))
PY
done'"
