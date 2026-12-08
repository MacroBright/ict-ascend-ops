#!/usr/bin/env bash
# sync_cloud.sh — 把「算子代码 + 调优/验证文档 + SCOREBOARD」单向同步到云端仓库
#
# 设计约束（对应 AGENTS.md 与团队约定）：
#   * 只同步 CANNJudge 7 文件边界（op_host/*.cpp、op_kernel/*.cpp|*.h）
#   * 只同步调优过程文档（DESIGN_THOUGHTS.md / TUNING_LOG.md / VERIFY_REPORT.md）
#   * 只同步团队台账 SCOREBOARD.md
#   * 同步 docs/*.md（调优方法论、工具说明、阶段计划）
#   * 同步共享调优工具白名单（scripts/opdev、scripts/swarm/perf_aggregate.py、
#     scripts/swarm/pystub/、scripts/swarm/device_gate.sh、
#     scripts/swarm/floor_ablation.sh + ablation_report.py + _ablate_patch.py（三点消融仪器）、
#     scripts/sync_cloud.sh）
#   * 绝不同步：agent/IDE 配置（.agent/ .agents/ .claude/ .swarm/ .vscode/ GEMINI.md、
#     .opdev.conf）、个人实例脚本（cannlab_power.sh / cannlab_watchdog.sh，含个人实例 ID）、
#     本地 README/AGENTS 版本、perf_records 原始 CSV/raw 目录、
#     以及冻结的 examples/ samples/ tests/ CMakeLists（防止本地假通过污染仓库）
#
# 用法：
#   scripts/sync_cloud.sh --check              # 只报告差异，不写文件（默认）
#   scripts/sync_cloud.sh --push "提交信息"     # 同步 + 提交 + 推送 main
#
# 环境变量：LOCAL=<本地工作区> CLOUD=<云端 clone 目录>
set -euo pipefail

LOCAL="${LOCAL:-/home/bright/win_office/ubantu_files/project/huawei_ICT_ascend}"
CLOUD="${CLOUD:-/home/bright/win_office/ubantu_files/project/ict-ascend-ops}"
MODE="${1:---check}"
MSG="${2:-}"

die() { printf '错误: %s\n' "$*" >&2; exit 1; }
[ -d "$LOCAL" ] || die "本地工作区不存在: $LOCAL"
[ -d "$CLOUD/.git" ] || die "云端 clone 不存在: $CLOUD"

# ---- 1. 生成白名单 ----
FILES=$(mktemp); trap 'rm -f "$FILES"' EXIT
ops=$(git -C "$CLOUD" ls-tree -d --name-only HEAD | grep -vE '^\.' || true)
{
  printf '%s\n' SCOREBOARD.md
  # 性能方法论 / 工具说明 / 阶段计划（团队共享文档）
  for f in "$LOCAL"/docs/*.md; do [ -e "$f" ] && printf '%s\n' "$f"; done
  # 共享调优工具白名单（不含个人实例脚本与 agent 配置）
  for f in "$LOCAL"/scripts/opdev \
           "$LOCAL"/scripts/sync_cloud.sh \
           "$LOCAL"/scripts/swarm/perf_aggregate.py \
           "$LOCAL"/scripts/swarm/matrix_gen.py \
           "$LOCAL"/scripts/swarm/matrix_run.sh \
           "$LOCAL"/scripts/swarm/matrix_bench_run.sh \
           "$LOCAL"/scripts/swarm/bench_coldwarm.sh \
           "$LOCAL"/scripts/swarm/device_gate.sh \
           "$LOCAL"/scripts/swarm/floor_ablation.sh \
           "$LOCAL"/scripts/swarm/ablation_report.py \
           "$LOCAL"/scripts/swarm/_ablate_patch.py \
           "$LOCAL"/scripts/swarm/pystub/tensorflow/__init__.py \
           "$LOCAL"/scripts/swarm/pystub/tensorflow/python/__init__.py \
           "$LOCAL"/scripts/swarm/pystub/tensorflow/python/ops/__init__.py \
           "$LOCAL"/scripts/swarm/pystub/tensorflow/python/ops/array_ops.py; do
    [ -e "$f" ] && printf '%s\n' "$f"
  done
  for op in $ops; do
    # 只处理真正的算子目录（云端顶层还有 docs/、scripts/ 等非算子目录）
    [ -d "$LOCAL/$op/code" ] || continue
    for f in "$LOCAL/$op"/code/op_host/*.cpp "$LOCAL/$op"/code/op_kernel/*.cpp \
             "$LOCAL/$op"/code/op_kernel/*.h; do
      [ -e "$f" ] && printf '%s\n' "$f"
    done
    for d in DESIGN_THOUGHTS TUNING_LOG VERIFY_REPORT; do
      [ -f "$LOCAL/$op/$d.md" ] && printf '%s\n' "$LOCAL/$op/$d.md"
    done
  done
  true
} | sed "s|^$LOCAL/||" | LC_ALL=C sort -u > "$FILES"
[ -s "$FILES" ] || die "白名单为空，检查 $LOCAL 目录"
op_count=$(printf '%s\n' $ops | while IFS= read -r o; do [ -d "$LOCAL/$o/code" ] && echo "$o" || true; done | wc -l)
echo "白名单文件数: $(wc -l < "$FILES")（算子 ${op_count} 个）"

# ---- 2. 比对 ----
changed=0
while IFS= read -r rel; do
  [ -f "$LOCAL/$rel" ] || { echo "  本地缺失  $rel"; continue; }
  if [ ! -f "$CLOUD/$rel" ]; then echo "  云端新增  $rel"; changed=$((changed+1))
  elif ! cmp -s "$LOCAL/$rel" "$CLOUD/$rel"; then echo "  内容不同  $rel"; changed=$((changed+1))
  fi
done < "$FILES"
echo "差异条目: $changed"
[ "$changed" -gt 0 ] || { echo "云盘与本地白名单范围已一致，无需同步。"; exit 0; }

# ---- 3. 同步（仅 --push）----
if [ "$MODE" != "--push" ]; then
  echo "(dry-run) 未写入任何文件；确认后执行: scripts/sync_cloud.sh --push \"提交信息\""
  exit 0
fi
[ -n "$MSG" ] || die "请提供提交信息: scripts/sync_cloud.sh --push \"docs/perf: ...\""
[ -z "$(git -C "$CLOUD" status --porcelain)" ] || die "云端 clone 有未提交改动，先手工处理: $CLOUD"

while IFS= read -r rel; do
  mkdir -p "$CLOUD/$(dirname "$rel")"
  cp -p "$LOCAL/$rel" "$CLOUD/$rel"
done < "$FILES"

# ---- 4. 防越界校验：暂存区必须完全落在白名单内 ----
git -C "$CLOUD" add -A
staged=$(git -C "$CLOUD" diff --cached --name-only)
extra=$(printf '%s\n' "$staged" | LC_ALL=C sort -u | LC_ALL=C comm -23 - "$FILES" || true)
[ -z "$extra" ] || { git -C "$CLOUD" reset -q; die "检测到白名单外文件，已回滚暂存区:
$extra"; }

echo "--- 待提交变更 ---"
git -C "$CLOUD" diff --cached --stat | tail -5
git -C "$CLOUD" commit -q -m "$MSG"
echo "--- 推送 main ---"
git -C "$CLOUD" push origin HEAD:main
git -C "$CLOUD" log --oneline -1