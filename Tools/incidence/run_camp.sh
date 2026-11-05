#!/usr/bin/env bash
# =============================================================================
# run_camp.sh —— AP bringup iret 竞态「发病率战役」驱动：连跑 N 轮 tcg-trace /
#                kvm-run，逐轮用 classify.py 分类，落 TSV 台账 + 工具原始日志。
#
# 判据口径（不要改，改了就和报告对不上）：
#   · GREEN = 串口出现硬编码锚点 ##KSH_READY##（**kshell> 提示符只画屏幕、不入串口**）
#   · BUG_* = 异常入口 / panic rip 落在调度器交接命中面（classify.py v2）
#   · kvm-run.sh 自带的 KSHELL 判据是 grep 'kshell>'、默认 --stop-on 也没有
#     ##KSH_READY## ⇒ 绿轮会被白等成 HANG，所以 KVM 侧必须显式传 stop-on，
#     分类一律以 classify.py 为准，不信工具的 RESULT=。
#
# 用法:
#   run_camp.sh <tcg|kvm> <N> <prefix>
#     例: run_camp.sh tcg 100 tcr     # → tcr001..tcr100
#         D_CATS=int run_camp.sh tcg 100 tno   # 去 in_asm 对照档（tcg-trace.sh 入口）
#
# 环境:
#   TMO        TCG 单轮超时（默认 45；卡死轮吃满它，绿轮实测 ~7s）
#   KMO        KVM 单轮超时（默认 45；绿轮实测 ~2-3s）
#   D_CATS     -d 档位（透传给 tcg-trace.sh，见 TCG_TRACE_ARSENAL §3.1/§9）
#   QEMU_BIN   patched QEMU（默认 /home/PS/PS_git/qemu/build/qemu-system-x86_64，
#              须带 ioport80 魔法断点补丁，先 --selfcheck）
#   CAMP_WORK  台账目录（默认 $SPARROW_DEBUG_STORE/incidence）
#
# 产出: $CAMP_WORK/<mode>_<prefix>.tsv   逐轮: tag/工具RESULT/REASON/耗时/分类/现场
#       $CAMP_WORK/<mode>_<prefix>.tool.log  工具原始 TAG= 行
#       $SPARROW_DEBUG_STORE/traces/<prefix>NNN.{serial,trace}  样本
# 汇总: summarize.py <tsv...>   重分类: reclass.py in.tsv out.tsv
# =============================================================================
set -uo pipefail

MODE="${1:?用法: run_camp.sh <tcg|kvm> <N> <prefix>}"
N="${2:?缺 N}"
PREFIX="${3:?缺 prefix}"

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SELF_DIR/../.." && pwd)"
STORE="${SPARROW_DEBUG_STORE:-/mnt/huge_data/sparrowos_debug}"
OUT="$STORE/traces"
WORK="${CAMP_WORK:-$STORE/incidence}"
RES="$WORK/${MODE}_${PREFIX}.tsv"
LOG="$WORK/${MODE}_${PREFIX}.tool.log"
export QEMU_BIN="${QEMU_BIN:-/home/PS/PS_git/qemu/build/qemu-system-x86_64}"

mkdir -p "$WORK" "$OUT"
printf 'tag\ttool_result\treason\telapsed\tclass\tdetail\twall_s\n' >"$RES"

declare -A TALLY
for i in $(seq 1 "$N"); do
  tag="$(printf '%s%03d' "$PREFIX" "$i")"
  t0=$SECONDS
  if [ "$MODE" = tcg ]; then
    raw="$(cd "$REPO_ROOT" && Tools/tcg-trace/tcg-trace.sh --tag "$tag" \
             --timeout "${TMO:-45}" 2>&1 | grep '^TAG=' | tail -1)"
  else
    # KVM：补 ##KSH_READY## 停止判据（否则绿轮白等满 timeout 被工具判 HANG）
    raw="$(cd "$REPO_ROOT" && Tools/kvm-run/kvm-run.sh --tag "$tag" \
             --timeout "${KMO:-45}" \
             --stop-on '##KSH_READY##|#TB#|#WF#|PANIC' 2>&1 | grep '^TAG=' | tail -1)"
  fi
  wall=$(( SECONDS - t0 ))

  result=$(sed -n 's/.*RESULT=\([^ ]*\).*/\1/p' <<<"$raw")
  reason=$(sed -n 's/.*REASON=\([^ ]*\).*/\1/p' <<<"$raw")
  elapsed=$(sed -n 's/.*ELAPSED=\([^ ]*\).*/\1/p' <<<"$raw")

  cls=$(python3 "$SELF_DIR/classify.py" "$OUT/$tag.serial" "$OUT/$tag.trace" 2>&1 | tail -1)
  class=${cls%%$'\t'*}
  detail=${cls#*$'\t'}
  [ "$class" = "$cls" ] && detail=""

  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$tag" "$result" "$reason" "$elapsed" "$class" "$detail" "$wall" >>"$RES"
  echo "$raw" >>"$LOG"
  TALLY[$class]=$(( ${TALLY[$class]:-0} + 1 ))

  printf '[%s] %s result=%-7s reason=%-8s class=%-22s wall=%ss' \
    "$MODE" "$tag" "${result:-?}" "${reason:-?}" "$class" "$wall"
  printf ' | tally:'
  for k in $(printf '%s\n' "${!TALLY[@]}" | sort); do printf ' %s=%s' "$k" "${TALLY[$k]}"; done
  printf '\n'
done

echo "==== $MODE $PREFIX done: $N 轮 ===="
for k in $(printf '%s\n' "${!TALLY[@]}" | sort); do
  printf '  %-22s %s\n' "$k" "${TALLY[$k]}"
done
echo "TSV: $RES"
