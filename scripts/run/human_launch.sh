#!/usr/bin/env bash
# =============================================================================
# scripts/run/human_launch.sh — 人类测试启动路径（前身为 ../VMtest.sh）
#
# 固定顺序：build_image → kernel ELF 必检 → 装进 A 盘工作副本 → 起 QEMU（日志走 stdout）。
#   · 配置硬编码：configs/human_launch.boot.cfg + configs/human_launch.initramfs.json
#   · 模式：Debug  = TCG (-cpu max,+x2apic) + gdb 桩 (-s -S) + QEMU 日志；
#           Release= 有 /dev/kvm 则 KVM，否则退回 TCG；不接 gdb。
#
# 用法: scripts/run/human_launch.sh <Debug|Release>
# =============================================================================
set -euo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO="$(cd "$SELF_DIR/../.." && pwd -P)"

if [ $# -ne 1 ]; then
    echo "用法: $0 <Debug|Release>" >&2
    exit 2
fi
MODE="$1"
case "$MODE" in Debug|Release) ;; *) echo "模式必须是 Debug 或 Release（收到: $MODE）" >&2; exit 2;; esac

VM_RES="$REPO/vm_resources"
A_BASE="$VM_RES/A.qcow2"
MACHINE_CFG="$VM_RES/machine.cfg"
BOOT_CFG="$REPO/configs/human_launch.boot.cfg"
INITRAMFS_CFG="$REPO/configs/human_launch.initramfs.json"
OUT="$REPO/out/human_launch"

# ── 1) build_image（先构建）─────────────────────────────────────
echo "[human_launch] build_image (human_launch configs) → $OUT"
"$REPO/scripts/build_image.sh" \
    --boot-cfg "$BOOT_CFG" \
    --initramfs-config "$INITRAMFS_CFG" \
    --out-dir "$OUT"

for f in "$OUT/initramfs.img" "$OUT/init.elf" "$OUT/PlayOSloader.efi"; do
    [ -f "$f" ] || { echo "错误: 缺少构建产物 $f" >&2; exit 2; }
done

# ── 1b) 启动前 kernel.elf 必检（宪法 §1.2 / §3.4.2）──────────────
echo "[human_launch] kernel ELF preflight"
if ! "$REPO/dev_tools/elf-preflight/check.sh" "$REPO/build/kernel/kernel.elf"; then
    echo "[human_launch] kernel ELF preflight failed" >&2; exit 2
fi

# ── 2) 虚拟机资源（首次自动初始化）─────────────────────────────
if [ ! -f "$A_BASE" ] || [ ! -f "$MACHINE_CFG" ] || [ ! -f "$VM_RES/OVMF.fd" ]; then
    "$REPO/scripts/mk_vm_resources.sh"
fi

# ── 3) 安装：派生 A 盘工作副本并写 ESP（母版只读）───────────────
WORK="$(mktemp -d /tmp/opencode/human-launch.XXXXXX)"

# ── 3b) 0xE9（isa-debugcon）字节流 → 脚本 stdout ─────────────────
#   kshell 的 SCREEN 前端把三个回调的字符流镜像到 0xE9
#   （Docs/kshell_v2/SCREEN_FRONTEND_SPEC.md §2.2）。这里用 FIFO 把它实时接到
#   stdout：先 mkfifo + 后台 cat 开读端，QEMU 的 -debugcon file:<fifo> 才打得开
#   写端。stdout 之后再重定向到哪里，由设计方另行决定。
DBGCON_FIFO="$WORK/dbgcon.pipe"
mkfifo "$DBGCON_FIFO"
cat "$DBGCON_FIFO" &
DBGCON_CAT_PID=$!
cleanup() {
    kill "$DBGCON_CAT_PID" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT
echo "[human_launch] 安装产物到工作盘: $WORK/A.work.qcow2"
"$REPO/scripts/vm_stage_disk.sh" --out "$WORK/A.work.qcow2" \
    --initramfs "$OUT/initramfs.img" \
    --init-elf "$OUT/init.elf" \
    --bootloader "$OUT/PlayOSloader.efi"

# ── 4) 推送 / 启动 QEMU ─────────────────────────────────────────
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
command -v "$QEMU_BIN" >/dev/null || { echo "错误: 找不到 QEMU '$QEMU_BIN'" >&2; exit 2; }

if [ "$MODE" = "Release" ]; then
    ACCEL="tcg"
    if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
        ACCEL="kvm"
    else
        echo "[human_launch] 警告: /dev/kvm 不可读写 → Release 退回 TCG" >&2
    fi
    mapfile -t QARGS < <(python3 "$REPO/scripts/vm_qemu_args.py" \
        --cfg "$MACHINE_CFG" --accel "$ACCEL" \
        --debugcon "file:$DBGCON_FIFO" \
        --a-file "$WORK/A.work.qcow2")
    echo "[human_launch] 启动 QEMU (Release, accel=$ACCEL, debugcon→stdout)"
    set +e
    "$QEMU_BIN" "${QARGS[@]}" -serial stdio
    rc=$?
    set -e
else
    mapfile -t QARGS < <(python3 "$REPO/scripts/vm_qemu_args.py" \
        --cfg "$MACHINE_CFG" --accel tcg \
        --debugcon "file:$DBGCON_FIFO" \
        --a-file "$WORK/A.work.qcow2")
    echo "[human_launch] 启动 QEMU (Debug, TCG, gdb :1234, -s -S, debugcon→stdout)"
    set +e
    "$QEMU_BIN" "${QARGS[@]}" \
        -serial stdio \
        -D /dev/stdout -d cpu_reset,int,guest_errors \
        -s -S
    rc=$?
    set -e
fi
exit "$rc"
