#!/usr/bin/env bash
# =============================================================================
# scripts/run/tcg-trace.sh — TCG + trace 取证启动器（默认不带 kshell）
#
# 固定顺序：build_image → kernel ELF 必检 → 装进 A 盘工作副本 → 起 TCG QEMU 抓 trace。
#   · 配置硬编码：configs/tcg-trace.boot.cfg + configs/tcg-trace.initramfs.json
#   · 默认 kshell.frontend=0（不启用 kshell），专抓 TCG 时序相关崩溃/竞态；
#     正常完成锚点 = 串口 `##KSH_ABSENT##`（kernel 在无 shell 前端时直写 COM1），
#     异常为 PANIC / #WF# / #TB# / 超时 / 超帽。
#   · 机器参数来自 vm_resources/machine.cfg（QEMU 参数不再手写）。
#   · 权威文档：Docs/Debug/TCG_TRACE_ARSENAL.md
#
# 用法:
#   scripts/run/tcg-trace.sh [--strict|--forensic] [--outdir DIR] [--tag NAME] [--timeout SEC]
#       [--cap-gb N] [--stop-on RE] [--fwcfg STR] [--repeat N]
#       [--dump-always] [--dump-fault-only] [--skip-noise-re RE]
#       [--dump-vmcore] [--mkcore] [--selfcheck]
#   环境: SMP / D_CATS / QEMU_BIN / SPARROW_DEBUG_STORE / VMCORE_TIMEOUT
#   --strict (默认): 首个不通过的样本即停。--forensic: 跳过噪声、无锚点、停点不符或提前退出继续采样。
#   每轮 ^TAG= 行: TAG= RESULT= REASON= ELAPSED= TRACE= LINES= SERIAL= VMCORE= CORE=
#   验收: 退出 0 且每轮 RESULT=BOOT_OK REASON=MATCH；显式停在 ##KSH_READY## 时为 KSHELL。
#   退出码: 0 全部通过 / 10 未通过 / 11 取证有跳过 / 2 环境或读写错误 / 1 用法错误
#   --selfcheck 单独运行 QEMU 探针，SELFCHECK=PASS/FAIL (0/1)，不产生启动结论。
#   离线回归 (无需 QEMU): bash dev_tools/tcg-trace/test-results.sh
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO="$(cd "$SELF_DIR/../.." && pwd -P)"
TCGDIR="$REPO/dev_tools/tcg-trace"

SMP="${SMP:-6}"
D_CATS="${D_CATS:-in_asm,int,guest_errors,unimp,cpu_reset,pcall}"
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
BOOT_CFG="$REPO/configs/tcg-trace.boot.cfg"
INITRAMFS_CFG="$REPO/configs/tcg-trace.initramfs.json"
OUT="$REPO/out/tcg-trace"
VM_RES="$REPO/vm_resources"
MACHINE_CFG="$VM_RES/machine.cfg"
KERNEL_ELF="$REPO/build/kernel/kernel.elf"

OUTDIR=""; TAG="trace"; TIMEOUT=90; CAP_GB=3; MODE=strict
STOP_ON='PANIC|##KSH_ABSENT##|#WF#|#TB#'
REPEAT=1; DUMP_ALWAYS=0; DUMP_VMCORE=0; DO_MKCORE=0; DUMP_ONLY_FAULT=0; SKIP_NOISE_RE=""
DO_SELFCHECK=0
FWCFG_ARG=()

usage() { awk 'NR==1{next} /^set /{exit} {print}' "$0"; exit "${1:-0}"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --strict) MODE=strict;;
    --forensic) MODE=forensic;;
    --outdir)  OUTDIR="${2:?}";  shift;;
    --tag)     TAG="${2:?}";     shift;;
    --timeout) TIMEOUT="${2:?}"; shift;;
    --cap-gb)  CAP_GB="${2:?}";  shift;;
    --stop-on) STOP_ON="${2:?}"; shift;;
    --fwcfg)   FWCFG_ARG+=(-fw_cfg "${2:?}"); shift;;
    --repeat)  REPEAT="${2:?}";  shift;;
    --dump-always) DUMP_ALWAYS=1;;
    --dump-fault-only) DUMP_ONLY_FAULT=1;;
    --skip-noise-re) SKIP_NOISE_RE="${2:?}"; shift;;
    --dump-vmcore) DUMP_VMCORE=1;;
    --mkcore) DO_MKCORE=1; DUMP_VMCORE=1;;
    --selfcheck) DO_SELFCHECK=1;;
    -h|--help) usage 0;;
    *) echo "未知参数: $1" >&2; usage 1;;
  esac
  shift
done

# ── 魔法断点自检（不需要构建/资源）──────────────────────────────
make_probe() {
  python3 - "$1" <<'PY'
import sys
b = bytearray(512)
b[0:10] = bytes([0xBA,0x80,0x00,0xB0,0xDB,0xEE,0xFA,0xF4,0xEB,0xFC])
b[510], b[511] = 0x55, 0xAA
open(sys.argv[1], "wb").write(b)
PY
}
selfcheck() {
  local probe sock st="NOCONN" s2
  probe="$(mktemp /tmp/qemu-magicbp-probe.XXXXXX.img)"
  sock="$(mktemp -u /tmp/qemu-magicbp.XXXXXX.qmp)"
  make_probe "$probe"
  "$QEMU_BIN" -drive "file=$probe,format=raw,index=0,media=disk" \
    -display none -monitor none -no-reboot -m 128 \
    -qmp "unix:$sock,server=on,wait=off" >/dev/null 2>&1 &
  local p=$!
  for _ in $(seq 1 30); do
    sleep 0.3
    s2="$(python3 "$TCGDIR/qmp-status.py" "$sock" 2>/dev/null || true)"
    [ -n "$s2" ] && st="$s2"
    case "$st" in debug|paused) break;; esac
  done
  kill -TERM "$p" 2>/dev/null; wait "$p" 2>/dev/null
  rm -f "$probe" "$sock"
  case "$st" in
    debug|paused) echo "SELFCHECK=PASS  QEMU_BIN=$QEMU_BIN"; return 0;;
    *) echo "SELFCHECK=FAIL  status=${st:-NOCONN}" >&2; return 1;;
  esac
}
if [ "$DO_SELFCHECK" = 1 ]; then selfcheck; exit $?; fi

source "$TCGDIR/trace-result.sh" || exit 2
# --repeat 0 或 seq 解析失败时，旧循环会在零个样本的情况下返回成功。
for n in "$REPEAT" "$TIMEOUT" "$CAP_GB"; do
  [[ $n =~ ^[1-9][0-9]*$ ]] && [ "$n" -gt 0 ] || {
    echo '--repeat/--timeout/--cap-gb must be positive decimal integers' >&2; exit 1; }
done
for re in "$STOP_ON" "$SKIP_NOISE_RE"; do
  grep -E -- "$re" /dev/null
  [ $? -le 1 ] || exit 1
done

# ── 1) build_image（先构建）─────────────────────────────────────
echo "[tcg-trace] build_image (tcg-trace configs) → $OUT"
"$REPO/scripts/build_image.sh" \
    --boot-cfg "$BOOT_CFG" \
    --initramfs-config "$INITRAMFS_CFG" \
    --out-dir "$OUT" || { echo "[tcg-trace] build_image failed" >&2; exit 2; }
for f in "$OUT/initramfs.img" "$OUT/init.elf" "$OUT/PlayOSloader.efi"; do
  [ -f "$f" ] || { echo "missing build artifact: $f" >&2; exit 2; }
done

# ── 1b) 启动前 kernel.elf 必检（宪法 §1.2 / §3.4.2）──────────────
echo "[tcg-trace] kernel ELF preflight"
if ! "$REPO/dev_tools/elf-preflight/check.sh" "$KERNEL_ELF"; then
  echo "[tcg-trace] kernel ELF preflight failed" >&2; exit 2
fi

# ── 2) 虚拟机资源（首次自动初始化）─────────────────────────────
if [ ! -f "$VM_RES/A.qcow2" ] || [ ! -f "$MACHINE_CFG" ] || [ ! -f "$VM_RES/OVMF.fd" ]; then
  "$REPO/scripts/mk_vm_resources.sh" || exit 2
fi

# ── 默认输出目录 ────────────────────────────────────────────────
if [ -z "$OUTDIR" ]; then
  STORE="${SPARROW_DEBUG_STORE:-/mnt/huge_data/sparrowos_debug}"
  if [ -d "$(dirname "$STORE")" ]; then OUTDIR="$STORE/traces"
  else OUTDIR="$REPO/out/tcg-trace/traces"; fi
fi
mkdir -p "$OUTDIR" || exit 2

run_one() {
  local tag="$1" tr="$OUTDIR/$1.trace" ser="$OUTDIR/$1.serial"
  local cap=$(( CAP_GB * 1024 * 1024 * 1024 ))
  local qsock="$OUTDIR/$1.qmp"
  local qmp_arg=()
  if [ "$DUMP_VMCORE" -gt 0 ]; then
    rm -f "$qsock"; qmp_arg=(-qmp "unix:$qsock,server=on,wait=off")
  fi

  # 每轮派生独立 A 盘工作副本（母版只读；装本次构建的 initramfs/init/loader）
  local workdir; workdir="$(mktemp -d /tmp/opencode/tcg-trace.XXXXXX)" || return 2
  local adisk="$workdir/A.work.qcow2"
  "$REPO/scripts/vm_stage_disk.sh" --out "$adisk" \
      --initramfs "$OUT/initramfs.img" \
      --init-elf "$OUT/init.elf" \
      --bootloader "$OUT/PlayOSloader.efi" >/dev/null || { rm -rf "$workdir"; return 2; }

  mapfile -t QARGS < <(python3 "$REPO/scripts/vm_qemu_args.py" \
      --cfg "$MACHINE_CFG" --accel tcg --a-file "$adisk" \
      --set "smp=$SMP") || { rm -rf "$workdir"; return 2; }

  # 同 tag 复跑时，后台进程打开文件前不能读到上轮的成功锚点或 trace 体积。
  if ! : >"$ser" || ! : >"$tr"; then rm -rf "$workdir"; return 2; fi
  "$QEMU_BIN" "${QARGS[@]}" \
    -serial stdio -display none -monitor none \
    "${FWCFG_ARG[@]}" "${qmp_arg[@]}" \
    -D "$tr" -d "$D_CATS" >"$ser" 2>&1 </dev/null &
  local pid=$! s=$SECONDS reason="" hit="" match_rc sz flag="" wpid=""
  if [ "${#qmp_arg[@]}" -gt 0 ]; then
    flag="$workdir/qemu-stop.flag"
    python3 "$TCGDIR/qmp-wait-stop.py" "$qsock" "$flag" $(( TIMEOUT + 20 )) >/dev/null 2>&1 &
    wpid=$!
  fi
  while kill -0 "$pid" 2>/dev/null; do
    if [[ -e $flag ]] || grep -aqE '#WF#|#TB#' "$ser" 2>/dev/null; then reason=MAGICBP; break; fi
    hit=$(trace_first_match "$STOP_ON" "$ser")
    match_rc=$?
    if (( match_rc > 1 )); then reason=READ_ERROR; break; fi
    [ $((SECONDS - s)) -ge "$TIMEOUT" ] && { reason=TIMEOUT; break; }
    sz=$(stat -c %s "$tr" 2>/dev/null || echo 0)
    [ "$sz" -ge "$cap" ] && { reason=SIZECAP; break; }
    (( match_rc == 0 )) && { reason=MATCH; break; }
    sleep 0.2
  done
  [ -z "$reason" ] && reason=EXIT
  local el=$((SECONDS - s))
  sleep 1

  if [ -n "$wpid" ]; then kill "$wpid" 2>/dev/null; wait "$wpid" 2>/dev/null; wpid=""; sleep 0.3; fi

  local res rc want_dump=0
  res=$(trace_classify "$reason" "$hit" "$ser" "$flag" "$tr" "$cap")
  rc=$?
  if   [ "$DUMP_ALWAYS" -gt 0 ]; then want_dump=1
  elif [ "$rc" -eq 11 ]; then want_dump=0
  elif [ "$DUMP_ONLY_FAULT" -gt 0 ]; then { [ "$res" = FAULT ] && want_dump=1; }
  elif [[ $rc == 10 ]]; then
    case $res in NO_ANCHOR|WRONG_STOP|EARLY_EXIT|NOISE) ;; *) want_dump=1;; esac
  fi

  local vmcore="-" core="-"
  if [ "$DUMP_VMCORE" -gt 0 ] && [ "$want_dump" = 1 ]; then
    if python3 "$TCGDIR/qmp-dump-vmcore.py" "$qsock" "$OUTDIR/$1.vmcore" \
               --timeout "${VMCORE_TIMEOUT:-900}" 2>&1 | sed 's/^/  /'; then
      vmcore="$(du -h "$OUTDIR/$1.vmcore" 2>/dev/null | cut -f1)"
      if [ "$DO_MKCORE" -gt 0 ]; then
        if python3 "$TCGDIR/vmcore-mkcore.py" "$OUTDIR/$1.vmcore" "$ser" \
                   --kernel "$KERNEL_ELF" --out "$OUTDIR/$1.core" \
                   --report "$OUTDIR/$1.map-report.txt" 2>&1 | sed 's/^/  /'; then
          core="$(du -h "$OUTDIR/$1.core" 2>/dev/null | cut -f1)"
        else core="MKFAIL"; fi
      fi
    else vmcore="DUMPFAIL"; rm -f "$OUTDIR/$1.vmcore"; fi
  fi

  kill -TERM "$pid" 2>/dev/null; sleep 0.3; kill -KILL "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
  # 转储/关机窗口仍可能出现 PANIC、冻结标记或超帽。以停止写入后的完整样本判定。
  res=$(trace_classify "$reason" "$hit" "$ser" "$flag" "$tr" "$cap")
  rc=$?
  rm -f "$qsock"
  rm -rf "$workdir"

  printf 'TAG=%s RESULT=%s REASON=%s ELAPSED=%ss TRACE=%s LINES=%s SERIAL=%s VMCORE=%s CORE=%s\n' \
    "$tag" "$res" "$reason" "$el" \
    "$(du -h "$tr" 2>/dev/null | cut -f1 || echo -)" \
    "$(wc -l <"$tr" 2>/dev/null || echo 0)" "$ser" "$vmcore" "$core" || return 2
  return "$rc"
}

trace_repeat "$TAG" "$REPEAT"
exit $?
