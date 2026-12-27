#!/usr/bin/env bash
# =============================================================================
# scripts/run/run-ci.sh — 默认 CI 启动器（e1000e + SPDB_NET 命令面冒烟）
#
# 固定顺序：卫生检查 → build_image → kernel ELF 必检 → 装进 A 盘工作副本 →
# 起 spdbd / QEMU 推送命令并等 RunEnd。
#   · 配置硬编码：configs/run-ci.boot.cfg + configs/run-ci.initramfs.json
#   · 默认 CI 手段与实体机同源：SPDB_NET (kshell.frontend=2) + e1000e；
#     QEMU 侧用 -netdev socket 接到宿主 spdbd，无需 root / 网卡权限。
#   · 支持 TCG / KVM 自由切换：--accel tcg|kvm。
#   · 2026-12-19 起 tmpfs_test 命令与 .tmt 驱动整体退役；本脚本改为通用
#     SPDB 命令面冒烟：启动 → 等 ##KSH_READY## → `help` 探通 → 逐条
#     执行 --cmd（默认 meminfo），任一条 spdb-run 非 0 或串口 PANIC 判 FAIL。
#
# 用法:
#   scripts/run/run-ci.sh [--accel tcg|kvm] [--timeout SEC]
#                               [--port PORT] [--outdir DIR] [--keep]
#                               [--cmd 'kshell command'] [--cmd ...]
#   环境: SPDB_SOCKET 由脚本内部设置；QEMU_BIN 可覆盖
#
# 退出码: 0 PASS / 1 FAIL（命令或串口断言失败）/ 2 环境/构建/用法问题（可能无 RESULT 行）
# 成功行: RESULT=PASS ACCEL=<tcg|kvm> CMDS=<cmds> OUTDIR=<dir>
# 失败行: RESULT=FAIL ACCEL=<tcg|kvm> REASON=<原因> CMDS=<cmds> OUTDIR=<dir>
# 解析:   取 stdout 的 ^RESULT= 行并核对退出码；仅 0 + RESULT=PASS 判通过。
#         本脚本不做 stop-on 匹配，通过行没有 REASON，不要求也不虚填 REASON=MATCH。
#         失败行的 REASON 是非空说明文字；缺字段、退出码不符一律拒绝。
#         离线解析回归: bash dev_tools/tcg-trace/test-output-contract.sh
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO="$(cd "$SELF_DIR/../.." && pwd -P)"

ACCEL=tcg
TIMEOUT=180
PORT=34567
OUTDIR=""
KEEP=0
CMDS=()

while [ $# -gt 0 ]; do
  case "$1" in
    --accel)   ACCEL="${2:?}"; shift;;
    --timeout) TIMEOUT="${2:?}"; shift;;
    --port)    PORT="${2:?}"; shift;;
    --outdir)  OUTDIR="${2:?}"; shift;;
    --keep)    KEEP=1;;
    --cmd)     CMDS+=("${2:?}"); shift;;
    -h|--help) awk 'NR==1{next} /^set /{exit} {print}' "$0"; exit 0;;
    -*)        echo "unknown arg: $1" >&2; exit 2;;
    *)         echo "unexpected positional arg (use --cmd): $1" >&2; exit 2;;
  esac
  shift
done

case "$ACCEL" in tcg|kvm) ;; *) echo "--accel must be tcg|kvm" >&2; exit 2;; esac
case "$TIMEOUT" in ''|*[!0-9]*) echo "--timeout must be positive integer" >&2; exit 2;; esac
[ "$TIMEOUT" -gt 0 ] || { echo "--timeout must be positive" >&2; exit 2; }
case "$PORT" in ''|*[!0-9]*) echo "--port must be integer" >&2; exit 2;; esac
[ "${#CMDS[@]}" -gt 0 ] || CMDS=("meminfo")

# ── 0) 卫生客观指标 preflight（见 dev_tools/hygiene-check/）──
echo "[run-ci] hygiene check"
python3 "$REPO/dev_tools/hygiene-check/check.py" || {
  echo "[run-ci] hygiene check failed" >&2; exit 2; }

VM_RES="$REPO/vm_resources"
A_BASE="$VM_RES/A.qcow2"
MACHINE_CFG="$VM_RES/machine.cfg"
BOOT_CFG="$REPO/configs/run-ci.boot.cfg"
INITRAMFS_CFG="$REPO/configs/run-ci.initramfs.json"
OUT="$REPO/out/run-ci"
SPDB_BIN="$REPO/build/spdb"

# ── 1) build_image（先构建）─────────────────────────────────────
echo "[run-ci] build_image (run-ci configs) → $OUT"
"$REPO/scripts/build_image.sh" \
    --boot-cfg "$BOOT_CFG" \
    --initramfs-config "$INITRAMFS_CFG" \
    --out-dir "$OUT" || { echo "[run-ci] build_image failed" >&2; exit 2; }

for f in "$OUT/initramfs.img" "$OUT/init.elf" "$OUT/PlayOSloader.efi"; do
  [ -f "$f" ] || { echo "missing build artifact: $f" >&2; exit 2; }
done

# ── 1b) 启动前 kernel.elf 必检（宪法 §1.2 / §3.4.2）──────────────
echo "[run-ci] kernel ELF preflight"
if ! "$REPO/dev_tools/elf-preflight/check.sh" "$REPO/build/kernel/kernel.elf"; then
  echo "[run-ci] kernel ELF preflight failed" >&2; exit 2
fi

# ── 2) 虚拟机资源（首次自动初始化）─────────────────────────────
if [ ! -f "$A_BASE" ] || [ ! -f "$MACHINE_CFG" ] || [ ! -f "$VM_RES/OVMF.fd" ]; then
  "$REPO/scripts/mk_vm_resources.sh" || exit 2
fi
"$REPO/scripts/vm_stage_disk.sh" --out "$OUT/A.work.qcow2" \
    --initramfs "$OUT/initramfs.img" \
    --init-elf "$OUT/init.elf" \
    --bootloader "$OUT/PlayOSloader.efi" || exit 2

# ── 3) SpDB 宿主工具 ─────────────────────────────────────────────
echo "[run-ci] build SpDB tools → $SPDB_BIN"
cmake -S "$REPO/dev_tools/spdb" -B "$SPDB_BIN" >/dev/null || exit 2
cmake --build "$SPDB_BIN" -j >/dev/null || exit 2
for t in spdbd spdb-run spdb-status; do
  [ -x "$SPDB_BIN/$t" ] || { echo "missing SpDB tool: $SPDB_BIN/$t" >&2; exit 2; }
done

# ── 4) 工作目录与清理 ────────────────────────────────────────────
[ -n "$OUTDIR" ] || OUTDIR="$(mktemp -d /tmp/opencode/run-ci.XXXXXX)"
mkdir -p "$OUTDIR"
SER="$OUTDIR/serial.log"
SOCK="$OUTDIR/spdbd.sock"
rm -f "$SER" "$SOCK" "$OUTDIR/spdbd.log" "$OUTDIR/probe.out" "$OUTDIR/probe.err" \
      "$OUTDIR/status.json" "$OUTDIR"/cmd_*.out 2>/dev/null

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
  tail -40 "$SER" 2>/dev/null || true
  echo "--- spdbd tail ---"
  tail -20 "$OUTDIR/spdbd.log" 2>/dev/null || true
  echo "--- probe tail ---"
  tail -20 "$OUTDIR/probe.out" 2>/dev/null || true
  echo "RESULT=FAIL ACCEL=$ACCEL REASON=$reason CMDS=${CMDS[*]} OUTDIR=$OUTDIR"
  exit 1
}

# ── 5) spdbd 先监听（qemu-listen）───────────────────────────────
"$SPDB_BIN/spdbd" --link "qemu-listen:127.0.0.1:$PORT" \
    --src-mac 52:54:00:00:00:02 --sock "$SOCK" --verbose \
    > "$OUTDIR/spdbd.log" 2>&1 &
DPID=$!
for _ in $(seq 1 100); do
  grep -q LISTENING "$OUTDIR/spdbd.log" 2>/dev/null && break
  kill -0 "$DPID" 2>/dev/null || fail "spdbd exited before LISTENING"
  sleep 0.1
done
grep -q LISTENING "$OUTDIR/spdbd.log" 2>/dev/null || fail "spdbd did not print LISTENING"

# ── 6) QEMU（机器参数来自 vm_resources/machine.cfg）─────────────
# e1000e + SPDB socket：覆盖 machine.cfg 的默认外设网络。
mapfile -t QARGS < <(python3 "$REPO/scripts/vm_qemu_args.py" \
    --cfg "$MACHINE_CFG" --accel "$ACCEL" \
    --a-file "$OUT/A.work.qcow2" \
    --set nic.device=e1000e \
    --set nic.mac=52:54:00:12:34:56 \
    --set "nic.netdev=socket,id=net0,connect=127.0.0.1:$PORT") || exit 2
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
command -v "$QEMU_BIN" >/dev/null || { echo "missing QEMU: $QEMU_BIN" >&2; exit 2; }

echo "[run-ci] QEMU accel=$ACCEL cmds=${CMDS[*]} out=$OUTDIR"
"$QEMU_BIN" "${QARGS[@]}" \
    -serial "file:$SER" -display none -monitor none \
    > "$OUTDIR/qemu.log" 2>&1 &
QPID=$!

# ── 7) 等串口 ##KSH_READY## ─────────────────────────────────────
start=$SECONDS
REASON=TIMEOUT
while kill -0 "$QPID" 2>/dev/null; do
  if grep -q '##KSH_READY##' "$SER" 2>/dev/null; then REASON=KSH_READY; break; fi
  if grep -q 'PANIC' "$SER" 2>/dev/null; then REASON=PANIC; break; fi
  if [ $((SECONDS - start)) -ge "$TIMEOUT" ]; then REASON=TIMEOUT; break; fi
  sleep 0.2
done
[ "$REASON" = KSH_READY ] || fail "serial $REASON (no ##KSH_READY##)"

# ── 8) 等 SpDB 会话 + 探通命令面 ────────────────────────────────
PROBE_OK=0
for _ in $(seq 1 120); do
  if SPDB_SOCKET="$SOCK" "$SPDB_BIN/spdb-run" --strict --confirm=yes \
        "help" > "$OUTDIR/probe.out" 2> "$OUTDIR/probe.err" && \
     [ -s "$OUTDIR/probe.out" ]; then
    PROBE_OK=1
    break
  fi
  kill -0 "$QPID" 2>/dev/null || fail "QEMU exited while waiting for SpDB session"
  sleep 0.5
done
"$SPDB_BIN/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null || true
[ "$PROBE_OK" -eq 1 ] || {
  echo "--- probe stderr ---"; cat "$OUTDIR/probe.err" 2>/dev/null || true
  cat "$OUTDIR/status.json" 2>/dev/null || true
  fail "SpDB session/command not ready (probe help)"
}
grep -q 'PANIC' "$SER" 2>/dev/null && fail "serial saw PANIC before command run"
# ── 9) 逐条执行 --cmd（默认 meminfo），任一条失败即停 ────────────
i=0
for cmd in "${CMDS[@]}"; do
  i=$((i + 1))
  out="$OUTDIR/cmd_$i.out"
  if ! SPDB_SOCKET="$SOCK" "$SPDB_BIN/spdb-run" --strict --confirm=yes \
        "$cmd" > "$out" 2> "$out.err"; then
    echo "--- cmd_$i ($cmd) stderr ---"; cat "$out.err" 2>/dev/null || true
    fail "command failed: $cmd"
  fi
  echo "[run-ci] cmd_$i PASS: $cmd"
done
grep -q 'PANIC' "$SER" 2>/dev/null && fail "serial saw PANIC during command run"

"$SPDB_BIN/spdb-status" --sock "$SOCK" --json > "$OUTDIR/status.json" 2>/dev/null || true
echo "RESULT=PASS ACCEL=$ACCEL CMDS=${CMDS[*]} OUTDIR=$OUTDIR"
cleanup
trap - EXIT
[ "$KEEP" -eq 1 ] || rm -rf "$OUTDIR"
exit 0
