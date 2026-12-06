#!/usr/bin/env bash
# =============================================================================
# run-d1-qemu.sh — 用 QEMU 的 e1000e（82574L）模型跑 D1 验收脚本
#
# 目的：在 TCG/KVM 上把 scripts/kshell/e1000e_rx_d1.txt 跑通，让实机严格复用
# 同一份脚本。差别只在 tester：
#   · QEMU：host 侧 qemu_tester.py 通过 `-netdev socket` 注入/接收以太帧；
#   · 实机：同一份 tester 逻辑换成 AF_PACKET 物理网口（real_mechain_test）。
#
# 不放宽驱动门禁：QEMU 的 e1000e 就是 82574L，走 family_82574 路径。
#
# 用法：
#   Tools/e1000e-d1/run-d1-qemu.sh [--accel tcg|kvm] [--timeout 120]
#                                 [--port 34567] [--outdir DIR] [--keep]
#
# 输出：<outdir>/serial.log、<outdir>/tester.log、<outdir>/boot.cfg、
#       <outdir>/initramfs.img、<outdir>/esp.img
# 末行：RESULT=... SCRIPT=... SENT=...
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SELF_DIR/../.." && pwd)"
BASE="${BASE:-/home/PS/PS_git/OS_pj_uefi}"
VM="$BASE/VMresources"
MT="$BASE/host_tools/mtools/usr/bin"
BOOTLOADER="${BOOTLOADER:-$BASE/edk2/PlayOSLoaderPkg/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi}"
OVMF="$VM/OVMF.fd"
ESP_SRC="$VM/efi_partion.img"
INIT_ELF="${INIT_ELF:-$REPO_ROOT/out/human/init.elf}"
KERNEL_ELF="${KERNEL_ELF:-$REPO_ROOT/build-gcc/kernel.elf}"
KSYMS="${KSYMS:-$REPO_ROOT/build-gcc/ksym_kernel.ksym}"
PANIC="${PANIC:-$REPO_ROOT/build-gcc/panic.elf}"
SCRIPT="${SCRIPT:-$REPO_ROOT/scripts/kshell/e1000e_rx_d1.txt}"
BUILDER="$REPO_ROOT/build-gcc/build_utils/initramfs_builder/initramfs-builder"
BLOB_BUILDER="$REPO_ROOT/build-gcc/build_utils/boot_cfg_blob_builder/boot_cfg_blob_builder"

ACCEL=tcg
TIMEOUT=180
PORT=34567
OUTDIR=""
KEEP=0

while [ $# -gt 0 ]; do
  case "$1" in
    --accel)   ACCEL="${2:?}"; shift;;
    --timeout) TIMEOUT="${2:?}"; shift;;
    --port)    PORT="${2:?}"; shift;;
    --outdir)  OUTDIR="${2:?}"; shift;;
    --keep)    KEEP=1;;
    -h|--help) sed -n '2,28p' "$0"; exit 0;;
    *) echo "unknown arg: $1" >&2; exit 2;;
  esac
  shift
done

[ -n "$OUTDIR" ] || OUTDIR="$(mktemp -d /tmp/e1000e-d1.XXXXXX)"
mkdir -p "$OUTDIR"

for f in "$OVMF" "$ESP_SRC" "$BOOTLOADER" "$INIT_ELF" "$KERNEL_ELF" "$KSYMS" "$PANIC" "$SCRIPT" "$BUILDER" "$BLOB_BUILDER"; do
  [ -e "$f" ] || { echo "missing: $f" >&2; exit 2; }
done
for t in "$MT/mcopy" "$MT/mmd"; do
  [ -x "$t" ] || { echo "missing mtools: $t" >&2; exit 2; }
done

# ── 1. boot.cfg：只覆盖脚本前端相关键（其余沿用 var/boot.cfg）─────────────
python3 - "$REPO_ROOT/var/boot.cfg" "$OUTDIR/boot.cfg" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
override = {
    'log.uart', 'log.gop',
    'kshell.frontend', 'kshell.script.path', 'kshell.script.echo',
    'kshell.script.review', 'kshell.script.review_wait_ms', 'kshell.script.finish',
}
out = []
for line in open(src, encoding='utf-8'):
    key = line.split('=', 1)[0].strip() if '=' in line else None
    if key in override:
        continue
    out.append(line)
out.append('\n# ── e1000e D1 QEMU harness 覆盖段 ──────────────────────────\n')
out.append('log.uart = 1\n')
out.append('log.gop = 0\n')
out.append('kshell.frontend = 4\n')
out.append('kshell.script.path = /scripts/e1000e_rx_d1.txt\n')
out.append('kshell.script.echo = UART\n')
out.append('kshell.script.review = UART\n')
out.append('kshell.script.review_wait_ms = 60000\n')
out.append('kshell.script.finish = NONE\n')
open(dst, 'w', encoding='utf-8').writelines(out)
PY
[ $? -eq 0 ] || exit 2

"$BLOB_BUILDER" --in "$OUTDIR/boot.cfg" --out "$OUTDIR/boot.cfg.blob" || exit 2

# ── 2. 只放 D1 需要的 initramfs 文件 ──────────────────────────────────────
cat > "$OUTDIR/initramfs.json" <<EOF
{
  "files": [
    {"dest_path": "/kernel.elf", "src": "$KERNEL_ELF"},
    {"dest_path": "/ksym_kernel.ksym", "src": "$KSYMS"},
    {"dest_path": "/panic.elf", "src": "$PANIC"},
    {"dest_path": "/boot.cfg.blob", "src": "$OUTDIR/boot.cfg.blob"},
    {"dest_path": "/scripts/e1000e_rx_d1.txt", "src": "$SCRIPT"}
  ]
}
EOF
"$BUILDER" --config "$OUTDIR/initramfs.json" --root "$REPO_ROOT" \
            --out "$OUTDIR/initramfs.img" || exit 2

# ── 3. ESP 副本 + 装载（绝不动 VMresources/efi_partion.img）────────────────
cp --reflink=auto "$ESP_SRC" "$OUTDIR/esp.img" || exit 2
OFF=$((2048 * 512))
"$MT/mmd"   -i "$OUTDIR/esp.img@@$OFF" ::/EFI ::/EFI/BOOT 2>/dev/null || true
"$MT/mcopy" -i "$OUTDIR/esp.img@@$OFF" -o "$OUTDIR/initramfs.img" ::/initramfs.img       >/dev/null || exit 2
"$MT/mcopy" -i "$OUTDIR/esp.img@@$OFF" -o "$INIT_ELF"            ::/init.elf             >/dev/null || exit 2
"$MT/mcopy" -i "$OUTDIR/esp.img@@$OFF" -o "$BOOTLOADER"          ::/EFI/BOOT/BOOTX64.efi >/dev/null || exit 2

# ── 4. tester 先监听，QEMU 再 connect ─────────────────────────────────────
python3 "$SELF_DIR/qemu_tester.py" --listen "127.0.0.1:$PORT" \
        --log "$OUTDIR/tester.log" --timeout "$TIMEOUT" &
TPID=$!
for _ in $(seq 1 50); do
  grep -q LISTENING "$OUTDIR/tester.log" 2>/dev/null && break
  sleep 0.1
done
if ! grep -q LISTENING "$OUTDIR/tester.log" 2>/dev/null; then
  echo "tester failed to listen" >&2
  kill "$TPID" 2>/dev/null; wait "$TPID" 2>/dev/null
  exit 2
fi

SER="$OUTDIR/serial.log"
: > "$SER"
# KVM 下用 -cpu host 才有可用的 TSC 频率；TCG 用 max。
# KVM 必须显式 +invtsc：QEMU 11 的 host 模型默认把 CPUID.80000007H:EDX[8]
# 掩成 0，内核 tsc_regist() 会按「TSC 不可靠」直接 panic
# （`[PANIC] TSC registration failed`）。这是 QEMU 模型默认值，不是内核问题。
if [ "$ACCEL" = kvm ]; then CPU_MODEL="host,+x2apic,+invtsc"; else CPU_MODEL="max,+x2apic"; fi
QEMU_ARGS=(
  -no-reboot -bios "$OVMF" -smp 4 -m 8192
  -drive "file=$OUTDIR/esp.img,format=raw,if=none,id=efi_disk"
  -device nvme,serial=beefdead,drive=efi_disk
  -machine q35,kernel-irqchip=split
  -device intel-iommu,intremap=on,caching-mode=on,aw-bits=39,eim=on,device-iotlb=on
  -device e1000e,bus=pcie.0,netdev=net0
  -netdev "socket,id=net0,connect=127.0.0.1:$PORT"
  -cpu "$CPU_MODEL"
  -display none -monitor none
  -serial "file:$SER"
)
if [ "$ACCEL" = kvm ]; then
  QEMU_ARGS+=(-enable-kvm)
fi

"${QEMU_BIN:-qemu-system-x86_64}" "${QEMU_ARGS[@]}" &
QPID=$!

REASON=TIMEOUT
start=$SECONDS
while kill -0 "$QPID" 2>/dev/null; do
  if grep -q '##SCRIPT_DONE##' "$SER" 2>/dev/null; then REASON=SCRIPT_DONE; break; fi
  if grep -q 'PANIC' "$SER" 2>/dev/null; then REASON=PANIC; break; fi
  if [ $((SECONDS - start)) -ge "$TIMEOUT" ]; then REASON=TIMEOUT; break; fi
  sleep 0.2
done
sleep 1
kill "$QPID" 2>/dev/null; wait "$QPID" 2>/dev/null
# 给 tester 收尾（guest 已停，连接会断）
for _ in $(seq 1 10); do kill -0 "$TPID" 2>/dev/null || break; sleep 0.1; done
kill "$TPID" 2>/dev/null; wait "$TPID" 2>/dev/null

# ── 5. 摘要 ────────────────────────────────────────────────────────────────
DONE_LINES=$(awk '/rx_d1: done/{n++} END{print n+0}' "$SER")
SENT=$(grep -E 'SENT [0-9]+ frames' "$OUTDIR/tester.log" 2>/dev/null | tail -1 || true)
# 每个 done 行取 expected/received 比较；不依赖 shell 反引用。
RECEIVED_OK=$(awk '
  /rx_d1: done/ {
    e=-1; r=-1;
    for (i=1;i<=NF;i++) {
      split($i,a,"=");
      if (a[1]=="expected") e=a[2]+0;
      if (a[1]=="received") r=a[2]+0;
    }
    if (e>=0 && e==r) n++;
  }
  END{print n+0}' "$SER")
DISCONNECT=$(awk '/rx_d1: done/ && /disconnect=1/{n++} END{print n+0}' "$SER")
WINDOWS=$(grep -cE '^[[:space:]]*e1000e[[:space:]]+rx_d1[[:space:]]' "$SCRIPT" || true)

echo "--- serial: e1000e rx_d1 ---"
grep -E 'e1000e (online|rx_d1|rx_cls|rx_hw|rx_ring)|##SCRIPT_DONE##|PANIC' "$SER" 2>/dev/null | tail -40
echo "--- tester ---"
cat "$OUTDIR/tester.log" 2>/dev/null
echo "--- summary ---"
echo "RESULT=$REASON WINDOWS=$WINDOWS DONE_LINES=$DONE_LINES RECEIVED_EQ=$RECEIVED_OK DISCONNECT=$DISCONNECT LAST_SENT=${SENT:-none} OUTDIR=$OUTDIR"

# 同一作业日志会在串口出现两份（job 环 + script review），所以比较用 >=。
if [ "$REASON" = SCRIPT_DONE ] && \
   [ "$RECEIVED_OK" -ge "$WINDOWS" ] && [ "$DISCONNECT" -eq 0 ]; then
  exit 0
fi
exit 1
