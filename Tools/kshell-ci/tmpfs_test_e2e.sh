#!/usr/bin/env bash
# =============================================================================
# tmpfs_test_e2e.sh —— `tmpfs_test` 的 SpDB QEMU 端到端启动器（M2-6）
#
# 拓扑（与 Tools/spdb/e2e/run-qemu-e2e.sh 同骨架）：
#   tmpfs_test_spdb.py ─ spdb-run ─ spdbd --link qemu-listen:127.0.0.1:PORT
#                                        ▲ 4 B 大端长度 + 以太帧
#                                        ▼
#                          QEMU e1000e（SUT，-netdev socket,connect=...）
#
# 本脚本**不构建内核**：要求 build-gcc/kernel.elf、build-gcc/ksym_kernel.ksym、
# build-gcc/panic.elf、out/human/init.elf、loader、OVMF、ESP 已存在；缺了退出 2。
# 只按需构建 SpDB 宿主工具（默认 /tmp/opencode/build-spdb）。
#
# 用法:
#   Tools/kshell-ci/tmpfs_test_e2e.sh [--accel tcg|kvm] [--tmt FILE]
#                                     [--timeout SEC] [--port PORT]
#                                     [--outdir DIR] [--keep]
#
# 默认 .tmt = tests/tmpfs/0.2.0/basic.tmt
#
# 产物（$OUTDIR，默认 mktemp）：
#   serial.log、spdbd.log、boot.cfg、boot.cfg.blob、initramfs.img、efi.img、
#   runner.out、probe.out、status.json
#
# 末行：RESULT=PASS|FAIL REASON=... OUTDIR=...
# 退出码：0 PASS / 1 FAIL / 2 参数或产物缺失
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SELF_DIR/../.." && pwd)"          # Tools/kshell-ci → kernel
BASE="${BASE:-$(cd "$REPO_ROOT/.." && pwd)}"        # kernel 的父目录（VMresources / edk2）

ACCEL=tcg
TIMEOUT=180
PORT=34567
OUTDIR=""
KEEP=0
TMT="$REPO_ROOT/tests/tmpfs/0.2.0/basic.tmt"

while [ $# -gt 0 ]; do
  case "$1" in
    --accel)   ACCEL="${2:?}"; shift;;
    --tmt)     TMT="${2:?}"; shift;;
    --timeout) TIMEOUT="${2:?}"; shift;;
    --port)    PORT="${2:?}"; shift;;
    --outdir)  OUTDIR="${2:?}"; shift;;
    --keep)    KEEP=1;;
    -h|--help) sed -n '2,33p' "$0"; exit 0;;
    *) echo "unknown arg: $1" >&2; exit 2;;
  esac
  shift
done

case "$ACCEL" in tcg|kvm) ;; *) echo "--accel must be tcg|kvm" >&2; exit 2;; esac
case "$TIMEOUT" in ''|*[!0-9]*) echo "--timeout must be a positive integer" >&2; exit 2;; esac
[ "$TIMEOUT" -gt 0 ] || { echo "--timeout must be positive" >&2; exit 2; }
case "$PORT" in ''|*[!0-9]*) echo "--port must be an integer" >&2; exit 2;; esac
[ -f "$TMT" ] || { echo "missing .tmt: $TMT" >&2; exit 2; }

VM="$BASE/VMresources"
OVMF="$VM/OVMF.fd"
ESP_SRC="$VM/efi_partion.img"
BOOTLOADER="${BOOTLOADER:-$BASE/edk2/PlayOSLoaderPkg/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi}"
KERNEL="$REPO_ROOT/build-gcc/kernel.elf"
KSYMS="$REPO_ROOT/build-gcc/ksym_kernel.ksym"
PANIC="$REPO_ROOT/build-gcc/panic.elf"
INIT="$REPO_ROOT/out/human/init.elf"
BOOTCFG_SRC="$REPO_ROOT/var/boot.cfg"
# 现有 initramfs 的“内容清单”：var/ 覆盖优先，缺失则用入库基线。
INITRAMFS_CFG="$REPO_ROOT/var/initramfs_config.json"
[ -f "$INITRAMFS_CFG" ] || INITRAMFS_CFG="$REPO_ROOT/configs/initramfs_config.json"
RUNNER="$REPO_ROOT/Tools/kshell-ci/tmpfs_test_spdb.py"

# builder 产物：initramfs 打包器已迁 user_utils/initramfs_builder_v2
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

# tester 侧产物（可被 SPDB_BIN_DIR 覆盖）：默认 /tmp/opencode/build-spdb。
BIN_DIR="${SPDB_BIN_DIR:-/tmp/opencode/build-spdb}"

missing=0
for f in "$OVMF" "$ESP_SRC" "$BOOTLOADER" "$KERNEL" "$KSYMS" "$PANIC" \
         "$INIT" "$BOOTCFG_SRC" "$INITRAMFS_CFG" "$RUNNER"; do
  [ -e "$f" ] || { echo "missing: $f" >&2; missing=1; }
done
[ -n "$BUILDER" ] || { echo "missing: user_utils/initramfs_builder_v2/initramfs-builder-v2" >&2; missing=1; }
[ -n "$BLOB" ]    || { echo "missing: build-gcc/build_utils/.../boot_cfg_blob_builder" >&2; missing=1; }
[ "$missing" -eq 0 ] || {
  echo "先由 SUT 队构建内核与宿主工具（本脚本不构建 kernel）" >&2
  exit 2
}

# ── 1. 按需构建 SpDB 宿主工具 ───────────────────────────────────
if [ ! -x "$BIN_DIR/spdb-run" ] || [ ! -x "$BIN_DIR/spdbd" ]; then
  echo "[tmpfs-e2e] building SpDB tools → $BIN_DIR"
  cmake -S "$REPO_ROOT/Tools/spdb" -B "$BIN_DIR" || exit 2
  cmake --build "$BIN_DIR" -j || exit 2
fi
for t in spdbd spdb-run spdb-status; do
  [ -x "$BIN_DIR/$t" ] || { echo "missing: $BIN_DIR/$t" >&2; exit 2; }
done

# mtools：优先仓库自带 host_tools，其次系统。
MT="$BASE/host_tools/mtools/usr/bin"
[ -x "$MT/mcopy" ] || MT="$(dirname "$(command -v mcopy 2>/dev/null || true)")"
for t in mcopy mmd; do
  [ -n "$MT" ] && [ -x "$MT/$t" ] || { echo "missing mtools: $MT/$t" >&2; exit 2; }
done
command -v qemu-system-x86_64 >/dev/null || { echo "missing qemu-system-x86_64" >&2; exit 2; }
command -v python3 >/dev/null || { echo "missing python3" >&2; exit 2; }

[ -n "$OUTDIR" ] || OUTDIR="$(mktemp -d /tmp/tmpfs-e2e.XXXXXX)"
mkdir -p "$OUTDIR"
rm -f "$OUTDIR"/serial.log "$OUTDIR"/spdbd.log "$OUTDIR"/runner.out \
      "$OUTDIR"/probe.out "$OUTDIR"/spdbd.sock 2>/dev/null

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
  tail -40 "$OUTDIR/serial.log" 2>/dev/null || true
  echo "--- spdbd tail ---"
  tail -20 "$OUTDIR/spdbd.log" 2>/dev/null || true
  echo "--- runner tail ---"
  tail -30 "$OUTDIR/runner.out" 2>/dev/null || true
  echo "RESULT=FAIL REASON=$reason OUTDIR=$OUTDIR"
  exit 1
}

# ── 2. boot.cfg：覆盖段（照 run-qemu-e2e.sh §3.1）─────────────────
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
out.append('\n# ── tmpfs_test E2E harness 覆盖段 ───────────────────────\n')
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

# ── 3. initramfs：沿用现有内容清单，只把 /boot.cfg.blob 换成本次生成 ──
# 说明：boot.cfg.blob 在 initramfs 内（init/util/init_boot_cfg.cpp 从 ramfs
# 查 /boot.cfg.blob），不在 ESP 根；因此“替换 blob”= 用同一批源文件重建镜像。
python3 - "$INITRAMFS_CFG" "$OUTDIR/boot.cfg.blob" "$OUTDIR/initramfs.json" <<'PY' || exit 2
import json, sys
cfg_path, blob, dst = sys.argv[1], sys.argv[2], sys.argv[3]
cfg = json.load(open(cfg_path, encoding='utf-8'))
files = cfg.get('files', [])
hit = False
for ent in files:
    if ent.get('dest_path') == '/boot.cfg.blob':
        ent['src'] = blob
        hit = True
if not hit:
    files.append({'dest_path': '/boot.cfg.blob', 'src': blob})
json.dump({'files': files}, open(dst, 'w', encoding='utf-8'), indent=2)
PY
"$BUILDER" --config "$OUTDIR/initramfs.json" --root "$REPO_ROOT" \
           --out "$OUTDIR/initramfs.img" || exit 2

# ── 4. ESP 副本（绝不动 VMresources/efi_partion.img）──────────────
cp --reflink=auto "$ESP_SRC" "$OUTDIR/efi.img" || exit 2
OFF=$((2048 * 512))
"$MT/mmd"   -i "$OUTDIR/efi.img@@$OFF" ::/EFI ::/EFI/BOOT 2>/dev/null || true
"$MT/mcopy" -i "$OUTDIR/efi.img@@$OFF" -o "$OUTDIR/initramfs.img" ::/initramfs.img       >/dev/null || exit 2
"$MT/mcopy" -i "$OUTDIR/efi.img@@$OFF" -o "$INIT"                ::/init.elf             >/dev/null || exit 2
"$MT/mcopy" -i "$OUTDIR/efi.img@@$OFF" -o "$BOOTLOADER"          ::/EFI/BOOT/BOOTX64.efi >/dev/null || exit 2

# ── 5. spdbd 先监听 ──────────────────────────────────────────────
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

# ── 6. QEMU（照 run-qemu-e2e.sh §3.2）─────────────────────────────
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
  -drive "file=$OUTDIR/efi.img,format=raw,if=none,id=efi_disk"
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

# ── 7. 等串口进入 kshell（锚点必须是 ##KSH_READY##，不是 kshell>）────
start=$SECONDS
REASON=TIMEOUT
while kill -0 "$QPID" 2>/dev/null; do
  if grep -q '##KSH_READY##' "$SER" 2>/dev/null; then REASON=KSH_READY; break; fi
  if grep -q 'PANIC' "$SER" 2>/dev/null; then REASON=PANIC; break; fi
  if [ $((SECONDS - start)) -ge "$TIMEOUT" ]; then REASON=TIMEOUT; break; fi
  sleep 0.2
done
[ "$REASON" = KSH_READY ] || fail "serial $REASON (no ##KSH_READY##)"

# ── 8. 等 SpDB 会话，并用第一条 spdb-run 探通 ────────────────────
# 判据：tmpfs_test status 退出 0（会话 ready 且命令已注册）。
PROBE_OK=0
for _ in $(seq 1 120); do
  if SPDB_SOCKET="$SOCK" "$BIN_DIR/spdb-run" --strict --confirm=yes \
        "tmpfs_test status" > "$OUTDIR/probe.out" 2> "$OUTDIR/probe.err"; then
    PROBE_OK=1
    break
  fi
  kill -0 "$QPID" 2>/dev/null || fail "QEMU exited while waiting for SpDB session"
  sleep 0.5
done
"$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null || true
[ "$PROBE_OK" -eq 1 ] || {
  echo "--- probe stderr ---"
  cat "$OUTDIR/probe.err" 2>/dev/null || true
  cat "$OUTDIR/status.json" 2>/dev/null || true
  fail "SpDB session/command not ready (probe tmpfs_test status)"
}
grep -q 'TMPFS_TEST_' "$OUTDIR/probe.out" || fail "probe produced no TMPFS_TEST_* marker"
grep -q 'PANIC' "$SER" 2>/dev/null && fail "serial saw PANIC before TMT run"

# ── 9. 跑 .tmt runner ───────────────────────────────────────────
SPDB_SOCKET="$SOCK" python3 "$RUNNER" \
    --socket "$SOCK" \
    --spdb-run "$BIN_DIR/spdb-run" \
    --timeout 30 \
    "$TMT" 2>&1 | tee "$OUTDIR/runner.out"
RC=${PIPESTATUS[0]}

if [ "$RC" -ne 0 ]; then
  fail "tmpfs_test_spdb.py exit $RC"
fi
grep -q '^RESULT=PASS ' "$OUTDIR/runner.out" || fail "runner did not print RESULT=PASS"
grep -q 'PANIC' "$SER" 2>/dev/null && fail "serial saw PANIC during TMT run"

"$BIN_DIR/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null || true

echo "RESULT=PASS ACCEL=$ACCEL TMT=$TMT OUTDIR=$OUTDIR"
cleanup
trap - EXIT
[ "$KEEP" -eq 1 ] || rm -rf "$OUTDIR"
exit 0
