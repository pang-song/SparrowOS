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
#   scripts/run/tcg-trace.sh [--outdir DIR] [--tag NAME] [--timeout SEC]
#       [--cap-gb N] [--stop-on RE] [--fwcfg STR] [--repeat N]
#       [--dump-always] [--dump-fault-only] [--skip-noise-re RE]
#       [--dump-vmcore] [--mkcore] [--selfcheck]
#   环境: SMP / D_CATS / QEMU_BIN / SPARROW_DEBUG_STORE / VMCORE_TIMEOUT
#   末行: TAG= RESULT= REASON= ELAPSED= TRACE= LINES= SERIAL= VMCORE= CORE=
#   退出码: 0 正常(BOOT_OK/OTHER/NOISE) / 10 抓到异常样本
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

OUTDIR=""; TAG="trace"; TIMEOUT=90; CAP_GB=3
STOP_ON='PANIC|##KSH_ABSENT##|#WF#|#TB#'
REPEAT=1; DUMP_ALWAYS=0; DUMP_VMCORE=0; DO_MKCORE=0; DUMP_ONLY_FAULT=0; SKIP_NOISE_RE=""
DO_SELFCHECK=0
FWCFG_ARG=()

usage() { awk 'NR==1{next} /^set /{exit} {print}' "$0"; exit "${1:-0}"; }

while [ $# -gt 0 ]; do
  case "$1" in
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
mkdir -p "$OUTDIR"

run_one() {
  local tag="$1" tr="$OUTDIR/$1.trace" ser="$OUTDIR/$1.serial"
  local cap=$(( CAP_GB * 1024 * 1024 * 1024 ))
  local qsock="$OUTDIR/$1.qmp"
  local qmp_arg=()
  if [ "$DUMP_VMCORE" -gt 0 ]; then
    rm -f "$qsock"; qmp_arg=(-qmp "unix:$qsock,server=on,wait=off")
  fi

  # 每轮派生独立 A 盘工作副本（母版只读；装本次构建的 initramfs/init/loader）
  local workdir; workdir="$(mktemp -d /tmp/opencode/tcg-trace.XXXXXX)"
  local adisk="$workdir/A.work.qcow2"
  "$REPO/scripts/vm_stage_disk.sh" --out "$adisk" \
      --initramfs "$OUT/initramfs.img" \
      --init-elf "$OUT/init.elf" \
      --bootloader "$OUT/PlayOSloader.efi" >/dev/null || { rm -rf "$workdir"; return 2; }

  mapfile -t QARGS < <(python3 "$REPO/scripts/vm_qemu_args.py" \
      --cfg "$MACHINE_CFG" --accel tcg --a-file "$adisk" \
      --set "smp=$SMP") || { rm -rf "$workdir"; return 2; }

  "$QEMU_BIN" "${QARGS[@]}" \
    -serial stdio -display none -monitor none \
    "${FWCFG_ARG[@]}" "${qmp_arg[@]}" \
    -D "$tr" -d "$D_CATS" >"$ser" 2>&1 </dev/null &
  local pid=$! s=$SECONDS reason="" sz flag="" wpid=""
  if [ "${#qmp_arg[@]}" -gt 0 ]; then
    flag="$(mktemp -u /tmp/qemu-stop.XXXXXX.flag)"
    python3 "$TCGDIR/qmp-wait-stop.py" "$qsock" "$flag" $(( TIMEOUT + 20 )) >/dev/null 2>&1 &
    wpid=$!
  fi
  while kill -0 "$pid" 2>/dev/null; do
    if grep -qE '#WF#|#TB#' "$ser" 2>/dev/null; then reason=MAGICBP; break; fi
    grep -qE "$STOP_ON" "$ser" 2>/dev/null && { reason=MATCH; break; }
    if [ -n "$flag" ] && [ -e "$flag" ]; then reason=MAGICBP; break; fi
    [ $((SECONDS - s)) -ge "$TIMEOUT" ] && { reason=TIMEOUT; break; }
    sz=$(stat -c %s "$tr" 2>/dev/null || echo 0)
    [ "$sz" -ge "$cap" ] && { reason=SIZECAP; break; }
    sleep 0.2
  done
  [ -z "$reason" ] && reason=EXIT
  local el=$((SECONDS - s))
  sleep 1

  local res=OTHER
  if   [ "$reason" = MAGICBP ]; then res=FAULT
  elif grep -q '##SYNC_PASS##' "$ser" 2>/dev/null; then res=SYNC_PASS
  elif grep -q '##SYNC_FAIL'   "$ser" 2>/dev/null; then res=SYNC_FAIL
  elif grep -q '##KSH_ABSENT##' "$ser" 2>/dev/null; then res=BOOT_OK
  elif grep -q '##KSH_READY##' "$ser" 2>/dev/null; then res=KSHELL
  elif grep -q 'PANIC' "$ser" 2>/dev/null; then res=PANIC
  elif [ "$reason" = TIMEOUT ]; then res=HANG
  elif [ "$reason" = SIZECAP ]; then res=SIZECAP
  fi
  if [ -n "$SKIP_NOISE_RE" ] && grep -qE "$SKIP_NOISE_RE" "$ser" 2>/dev/null; then res=NOISE; fi

  local want_dump=0
  if   [ "$DUMP_ALWAYS" -gt 0 ]; then want_dump=1
  elif [ "$DUMP_ONLY_FAULT" -gt 0 ]; then { [ "$res" = FAULT ] && want_dump=1; }
  elif [ "$res" != BOOT_OK ] && [ "$res" != KSHELL ] && [ "$res" != OTHER ] && [ "$res" != NOISE ]; then want_dump=1
  fi

  if [ -n "$wpid" ]; then kill "$wpid" 2>/dev/null; wait "$wpid" 2>/dev/null; wpid=""; sleep 0.3; fi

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
  [ -n "$wpid" ] && kill "$wpid" 2>/dev/null
  rm -f "$qsock" "$flag"
  rm -rf "$workdir"

  printf 'TAG=%s RESULT=%s REASON=%s ELAPSED=%ss TRACE=%s LINES=%s SERIAL=%s VMCORE=%s CORE=%s\n' \
    "$tag" "$res" "$reason" "$el" \
    "$(du -h "$tr" 2>/dev/null | cut -f1)" \
    "$(wc -l <"$tr" 2>/dev/null || echo 0)" "$ser" "$vmcore" "$core"
  case "$res" in BOOT_OK|KSHELL|OTHER|NOISE) return 0;; *) return 10;; esac
}

rc=0
if [ "$REPEAT" = 1 ]; then
  run_one "$TAG" || { rc=10; echo ">>> 抓到样本: $TAG"; }
else
  for i in $(seq -w 1 "$REPEAT"); do
    if run_one "${TAG}${i}"; then continue; fi
    rc=10; echo ">>> 抓到样本: ${TAG}${i}"; break
  done
fi
exit "$rc"
