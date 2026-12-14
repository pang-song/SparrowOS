#!/usr/bin/env bash
# =============================================================================
# run-qemu-e2e.sh —— SpDB 以太网前端 QEMU e1000e 端到端验收（M1/M2）
#
# 拓扑：
#   spdbd --link qemu-listen:127.0.0.1:PORT   （先监听，打印 LISTENING）
#        ▲                                      │ 4 B 大端长度 + 以太帧
#        │                                      ▼
#    spdb-run date                     QEMU e1000e（SUT，-netdev socket,connect=...）
#
# 本脚本**不构建内核**：要求 build-gcc/kernel.elf、out/human/init.elf、
# build-gcc/build_utils 两个宿主工具已存在；缺了直接退出 2。
#
# 用法:
#   Tools/spdb/e2e/run-qemu-e2e.sh [--accel tcg|kvm] [--timeout 180]
#                                   [--port 34567] [--outdir DIR] [--keep]
#
# 产物（$OUTDIR，默认 mktemp）：
#   serial.log、spdbd.log、boot.cfg、boot.cfg.blob、initramfs.img、esp.img、
#   spdb-run.out、spdb-run.err、status.json
#
# 末行：RESULT=PASS|FAIL REASON=... OUTDIR=...
# 退出码：0 PASS / 1 FAIL / 2 参数或产物缺失
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SELF_DIR/../../.." && pwd)"   # e2e → spdb → Tools → kernel
BASE="${BASE:-${HOME}/PS_git/OS_pj_uefi}"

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
    -h|--help) sed -n '2,25p' "$0"; exit 0;;
    *) echo "unknown arg: $1" >&2; exit 2;;
  esac
  shift
done

case "$ACCEL" in tcg|kvm) ;; *) echo "--accel must be tcg|kvm" >&2; exit 2;; esac

VM="$BASE/VMresources"
OVMF="$VM/OVMF.fd"
ESP_SRC="$VM/efi_partion.img"
BOOTLOADER="${BOOTLOADER:-$BASE/edk2/PlayOSLoaderPkg/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi}"
KERNEL="$REPO_ROOT/build-gcc/kernel.elf"
INIT="$REPO_ROOT/out/human/init.elf"
KSYMS="$REPO_ROOT/build-gcc/ksym_kernel.ksym"
PANIC="$REPO_ROOT/build-gcc/panic.elf"
BOOTCFG_SRC="$REPO_ROOT/var/boot.cfg"

# builder 产物路径：initramfs 打包器已迁 user_utils/initramfs_builder_v2
#（旧 build_utils/initramfs_builder 已随 VFS 0.2.1 B6 删除）。
BUILDER=""
BLOB=""
for cand in \
  "$REPO_ROOT/user_utils/initramfs_builder_v2/initramfs-builder-v2" \
  "$REPO_ROOT/build-gcc/user_utils/initramfs_builder_v2/initramfs-builder-v2"; do
  [ -x "$cand" ] && BUILDER="$cand" && break
done
for cand in \
  "$REPO_ROOT/build-gcc/build_utils/boot_cfg_blob_builder/boot_cfg_blob_builder" \
  "$REPO_ROOT/build-gcc/build_utils/boot_cfg_blob_builder"; do
  [ -x "$cand" ] && BLOB="$cand" && break
done

# tester 侧产物：允许 BIN_DIR 覆盖；默认 /tmp/build-spdb。
BIN_DIR="${BIN_DIR:-/tmp/build-spdb}"

missing=0
for f in "$OVMF" "$ESP_SRC" "$BOOTLOADER" "$KERNEL" "$INIT" "$KSYMS" "$PANIC" \
         "$BOOTCFG_SRC" "$BIN_DIR/spdbd" "$BIN_DIR/spdb-run" "$BIN_DIR/spdb-status"; do
  [ -e "$f" ] || { echo "missing: $f" >&2; missing=1; }
done
[ -n "$BUILDER" ] || { echo "missing: user_utils/initramfs_builder_v2/initramfs-builder-v2" >&2; missing=1; }
[ -n "$BLOB" ]    || { echo "missing: build-gcc/build_utils/.../boot_cfg_blob_builder" >&2; missing=1; }
[ "$missing" -eq 0 ] || {
  echo "先由 SUT 队构建内核与宿主工具（本脚本不构建 kernel）" >&2
  exit 2
}

# mtools：优先仓库自带 host_tools，其次系统。
MT="$BASE/host_tools/mtools/usr/bin"
[ -x "$MT/mcopy" ] || MT="$(dirname "$(command -v mcopy)")"
for t in mcopy mmd; do
  [ -x "$MT/$t" ] || { echo "missing mtools: $MT/$t" >&2; exit 2; }
done
command -v qemu-system-x86_64 >/dev/null || { echo "missing qemu-system-x86_64" >&2; exit 2; }

[ -n "$OUTDIR" ] || OUTDIR="$(mktemp -d /tmp/spdb-e2e.XXXXXX)"
mkdir -p "$OUTDIR"

QPID=""
DPID=""
cleanup() {
  [ -n "$QPID" ] && kill "$QPID" 2>/dev/null
  [ -n "$DPID" ] && kill "$DPID" 2>/dev/null
  [ -n "$QPID" ] && wait "$QPID" 2>/dev/null
  [ -n "$DPID" ] && wait "$DPID" 2>/dev/null
}
trap cleanup EXIT

fail() {
  local reason="$1"
  echo "--- serial tail ---"
  tail -30 "$OUTDIR/serial.log" 2>/dev/null || true
  echo "--- spdbd tail ---"
  tail -20 "$OUTDIR/spdbd.log" 2>/dev/null || true
  echo "--- spdb-run stderr ---"
  cat "$OUTDIR/spdb-run.err" 2>/dev/null || true
  echo "RESULT=FAIL REASON=$reason OUTDIR=$OUTDIR"
  exit 1
}

# ── 1. boot.cfg：覆盖段（计划 §3.1）────────────────────────────────
python3 - "$BOOTCFG_SRC" "$OUTDIR/boot.cfg" <<'PY' || exit 2
import sys
src, dst = sys.argv[1], sys.argv[2]
override = {
    'log.uart', 'log.gop',
    'kshell.frontend',
    'spdb.nic.driver', 'spdb.tester.mac',
    'spdb.handshake_retries', 'spdb.handshake_timeout_ms',
}
out = []
for line in open(src, encoding='utf-8'):
    key = line.split('=', 1)[0].strip() if '=' in line else None
    if key in override:
        continue
    out.append(line)
out.append('\n# ── SpDB E2E harness 覆盖段 ──────────────────────────────\n')
out.append('log.uart = 1\n')
out.append('log.gop = 0\n')
out.append('kshell.frontend = 2\n')
out.append('spdb.nic.driver = e1000e\n')
out.append('spdb.tester.mac = 52:54:00:00:00:02\n')
out.append('spdb.handshake_retries = 5\n')
out.append('spdb.handshake_timeout_ms = 1000\n')
open(dst, 'w', encoding='utf-8').writelines(out)
PY

"$BLOB" --in "$OUTDIR/boot.cfg" --out "$OUTDIR/boot.cfg.blob" || exit 2

# ── 2. initramfs（照 D1 脚本）─────────────────────────────────────
cat > "$OUTDIR/initramfs.json" <<EOF
{
  "files": [
    {"dest_path": "/kernel.elf", "src": "$KERNEL"},
    {"dest_path": "/ksym_kernel.ksym", "src": "$KSYMS"},
    {"dest_path": "/panic.elf", "src": "$PANIC"},
    {"dest_path": "/boot.cfg.blob", "src": "$OUTDIR/boot.cfg.blob"}
  ]
}
EOF
"$BUILDER" --config "$OUTDIR/initramfs.json" --root "$REPO_ROOT" \
           --out "$OUTDIR/initramfs.img" || exit 2

# ── 3. ESP 副本（绝不动 VMresources/efi_partion.img）──────────────
cp --reflink=auto "$ESP_SRC" "$OUTDIR/esp.img" || exit 2
OFF=$((2048 * 512))
"$MT/mmd"   -i "$OUTDIR/esp.img@@$OFF" ::/EFI ::/EFI/BOOT 2>/dev/null || true
"$MT/mcopy" -i "$OUTDIR/esp.img@@$OFF" -o "$OUTDIR/initramfs.img" ::/initramfs.img       >/dev/null || exit 2
"$MT/mcopy" -i "$OUTDIR/esp.img@@$OFF" -o "$INIT"                ::/init.elf             >/dev/null || exit 2
"$MT/mcopy" -i "$OUTDIR/esp.img@@$OFF" -o "$BOOTLOADER"          ::/EFI/BOOT/BOOTX64.efi >/dev/null || exit 2

# ── 4. spdbd 先监听 ───────────────────────────────────────────────
SOCK="$OUTDIR/spdbd.sock"
"$BIN_DIR/spdbd" --link "qemu-listen:127.0.0.1:$PORT" \
    --src-mac 52:54:00:00:00:02 --sock "$SOCK" --verbose \
    > "$OUTDIR/spdbd.log" 2>&1 &
DPID=$!
for _ in $(seq 1 100); do
  grep -q LISTENING "$OUTDIR/spdbd.log" 2>/dev/null && break
  kill -0 "$DPID" 2>/dev/null || fail "spdbd exited before LISTENING"
  sleep 0.1
done
grep -q LISTENING "$OUTDIR/spdbd.log" 2>/dev/null || fail "spdbd did not print LISTENING"

# ── 5. QEMU（照计划 §3.2）─────────────────────────────────────────
SER="$OUTDIR/serial.log"
: > "$SER"
if [ "$ACCEL" = kvm ]; then
  CPU_MODEL="host,+x2apic,+invtsc"   # KVM 必须 +invtsc，否则 tsc_regist panic
else
  CPU_MODEL="max,+x2apic"
fi
QEMU_ARGS=(
  -no-reboot -bios "$OVMF" -smp 4 -m 8192
  -machine q35,kernel-irqchip=split
  -device intel-iommu,intremap=on,caching-mode=on,aw-bits=39,eim=on,device-iotlb=on
  -drive "file=$OUTDIR/esp.img,format=raw,if=none,id=efi_disk"
  -device nvme,serial=beefdead,drive=efi_disk
  -device e1000e,bus=pcie.0,netdev=net0,mac=52:54:00:12:34:56
  -netdev "socket,id=net0,connect=127.0.0.1:$PORT"
  -cpu "$CPU_MODEL"
  -display none -monitor none
  -serial "file:$SER"
)
[ "$ACCEL" = kvm ] && QEMU_ARGS+=(-enable-kvm)

"${QEMU_BIN:-qemu-system-x86_64}" "${QEMU_ARGS[@]}" &
QPID=$!

# ── 6. 等串口进入 kshell ─────────────────────────────────────────
# 判据锚点必须是串口里的 ##KSH_READY##（`kshell>` 只画到 GOP，永不入串口）。
start=$SECONDS
REASON=TIMEOUT
while kill -0 "$QPID" 2>/dev/null; do
  if grep -q '##KSH_READY##' "$SER" 2>/dev/null; then REASON=KSH_READY; break; fi
  if grep -q 'PANIC' "$SER" 2>/dev/null; then REASON=PANIC; break; fi
  if [ $((SECONDS - start)) -ge "$TIMEOUT" ]; then REASON=TIMEOUT; break; fi
  sleep 0.2
done
[ "$REASON" = KSH_READY ] || fail "serial $REASON (no ##KSH_READY##)"

# ── 7. 等会话 ready ──────────────────────────────────────────────
READY=0
for _ in $(seq 1 100); do
  if "$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null; then
    if grep -q '"state":"ready"' "$OUTDIR/status.json"; then READY=1; break; fi
  fi
  sleep 0.1
done
[ "$READY" -eq 1 ] || {
  cat "$OUTDIR/status.json" 2>/dev/null || true
  fail "session not ready (no SUT hello?)"
}

# ── 8. 执行 date 并断言 ──────────────────────────────────────────
SPDB_SOCKET="$SOCK" "$BIN_DIR/spdb-run" --save "$OUTDIR/records.jsonl" \
    date > "$OUTDIR/spdb-run.out" 2> "$OUTDIR/spdb-run.err"
RC=$?

[ "$RC" -eq 0 ] || fail "spdb-run exit $RC"

RECORDS=$(awk -F'\t' 'NF==4 { n++ } END { print n+0 }' "$OUTDIR/spdb-run.out")
[ "$RECORDS" -ge 1 ] || fail "spdb-run produced no 4-column records"

YEAR_OK=$(awk -F'\t' 'NF==4 && $4 ~ /[0-9][0-9][0-9][0-9]/ { n++ } END { print n+0 }' \
    "$OUTDIR/spdb-run.out")
[ "$YEAR_OK" -ge 1 ] || fail "record body has no 4-digit year"

grep -q 'status=ok' "$OUTDIR/spdb-run.err" || fail "stderr summary missing status=ok"

"$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null || true

echo "RESULT=PASS ACCEL=$ACCEL RECORDS=$RECORDS OUTDIR=$OUTDIR"
cleanup
trap - EXIT
[ "$KEEP" -eq 1 ] || rm -rf "$OUTDIR"
exit 0
