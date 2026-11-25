#!/bin/bash
# ════════════════════════════════════════════════════════════════
# run-ci.sh —— 把 kshell_v2「魔法断点 CI 路径」跑起来（与人类路径完全隔离）
#
# 与 VMtest.sh 的区别（为什么另起一个）：
#   · 人类路径吃 kernel/out/human/initramfs.img + VMresources/efi_partion.img（VMtest 原地改它）；
#   · CI 路径【全部改副本】：initramfs 副本后补 kshell.frontend=3、ESP 副本塞副本；
#     人类工件一个字节都不动。
#   · 起 patched QEMU + gdb 桩（-s -S），串口/日志落 $WORK，交由宿主驱动接管。
#
# 用法: run-ci.sh [Debug|Release]      （默认 Debug=TCG）
#   QEMU_BIN=/path/to/patched/qemu-system-x86_64   # 必须带 ioport80 补丁
#   KSHELL_CI_WORK=/tmp/kshell-ci                  # 工作目录
#   RAVENFS_NS=/path/to/rfs.img                    # RavenFS NS（默认 VMresources/ravenfs-data.img）
#   BLKTEST_NS=/path/to/blktest.img                # 4GiB GPT 测试盘（默认 VMresources/blktest.img）
#   RFS_KERNEL_NS=/path/to/rfs-kernel.img          # 8GiB RavenFS v2.0 kernel 日志卷（默认 VMresources/rfs-kernel.img）
#   RFS_MULTI_NS=/path/to/rfs-multi.img            # 4Kn GPT 多分区 RavenFS（默认 VMresources/rfs-multi.img）
# ════════════════════════════════════════════════════════════════
set -euo pipefail

BASE_DIR="/home/PS/PS_git/OS_pj_uefi"
# kernel 产物取脚本所在仓库根（worktree 友好：在哪个树跑 CI 就测哪棵树；env 可覆盖）
K="${K:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
VM_RESOURCES="${BASE_DIR}/VMresources"
WORK="${KSHELL_CI_WORK:-/tmp/kshell-ci}"

OVMF_PATH="${VM_RESOURCES}/OVMF.fd"
ROOT_PARTION="${VM_RESOURCES}/arch-root.qcow2"       # 只读命令测试，直接复用（human）
HUMAN_ESP="${VM_RESOURCES}/efi_partion.img"          # human ESP：只读它，改副本
HUMAN_INITRAMFS="${HUMAN_INITRAMFS:-$K/out/human/initramfs.img}"
RAVENFS_NS="${RAVENFS_NS:-${VM_RESOURCES}/ravenfs-data.img}"  # human 32GiB RavenFS 整盘 NS：只做 overlay 底盘
BLKTEST_NS="${BLKTEST_NS:-${VM_RESOURCES}/blktest.img}"      # human 4GiB GPT 测试盘：只做 overlay 底盘
RFS_KERNEL_NS="${RFS_KERNEL_NS:-${VM_RESOURCES}/rfs-kernel.img}"  # human 8GiB RavenFS v2.0 kernel 日志卷：只做 overlay 底盘
RFS_MULTI_NS="${RFS_MULTI_NS:-${VM_RESOURCES}/rfs-multi.img}"    # 4Kn GPT 多分区 RavenFS（p1..p4 RFS / p5 非 RFS）：只做 overlay 底盘

MT="${BASE_DIR}/host_tools/mtools/usr/bin"
ESP_OFF=$((2048 * 512))
QEMU_BIN="${QEMU_BIN:-${BASE_DIR}/qemu/build/qemu-system-x86_64}"    # 默认 patched 构建
QEMU_IMG="${QEMU_IMG:-qemu-img}"

MODE="${1:-Debug}"
[ "$MODE" = "Debug" ] || [ "$MODE" = "Release" ] || { echo "用法: $0 <Debug|Release>" >&2; exit 1; }

for f in "$OVMF_PATH" "$ROOT_PARTION" "$HUMAN_ESP" "$HUMAN_INITRAMFS"; do
    [ -f "$f" ] || { echo "缺文件: $f" >&2; exit 1; }
done
[ -f "$RAVENFS_NS" ] || { echo "缺文件: $RAVENFS_NS（生成: $BASE_DIR/mk-ravenfs-ns.sh）" >&2; exit 1; }
[ -f "$BLKTEST_NS" ] || { echo "缺文件: $BLKTEST_NS（生成: $BASE_DIR/mk-blktest-ns.sh）" >&2; exit 1; }
[ -f "$RFS_KERNEL_NS" ] || { echo "缺文件: $RFS_KERNEL_NS（生成: $BASE_DIR/mk-rfs-kernel-ns.sh）" >&2; exit 1; }
[ -f "$RFS_MULTI_NS" ] || { echo "缺文件: $RFS_MULTI_NS（生成: $BASE_DIR/mk-rfs-multi-ns.sh）" >&2; exit 1; }
[ -x "$QEMU_BIN" ] || { echo "找不到 QEMU: $QEMU_BIN（用 QEMU_BIN=... 指定 patched 构建）" >&2; exit 1; }
command -v "$QEMU_IMG" >/dev/null 2>&1 || { echo "找不到 qemu-img: $QEMU_IMG（可用 QEMU_IMG=... 指定）" >&2; exit 1; }

mkdir -p "$WORK"

# ── 1) initramfs 副本 + 后补 /boot.cfg.blob（kshell.frontend=3）──
echo "[ci] 后补 initramfs 副本 ..."
python3 "$K/Tools/kshell-ci/initramfs_patch_bootcfg.py" \
    "$HUMAN_INITRAMFS" "$WORK/initramfs.ci.img" --set kshell.frontend=3

# ── 2) ESP 副本 + 塞入补丁副本（human ESP 只读）──
echo "[ci] 复制 ESP 并塞入补丁 initramfs ..."
cp "$HUMAN_ESP" "$WORK/efi_ci.img"
IMG_Q="$WORK/efi_ci.img@@$ESP_OFF"
"$MT/mcopy" -i "$IMG_Q" -o "$WORK/initramfs.ci.img" ::/initramfs.img < /dev/null

# ── 2b) RavenFS 整盘 NS 副本（qcow2 overlay，零拷贝；human 映像不被 guest 写）──
echo "[ci] 为 RavenFS NS 建 qcow2 overlay（backing=$RAVENFS_NS）..."
rm -f "$WORK/ravenfs.ci.qcow2"
"$QEMU_IMG" create -f qcow2 -b "$RAVENFS_NS" -F raw "$WORK/ravenfs.ci.qcow2" > /dev/null

# ── 2c) blktest GPT 测试盘 副本（同 overlay 模式；raw 模板永不被 guest 直写）──
echo "[ci] 为 blktest 测试盘建 qcow2 overlay（backing=$BLKTEST_NS）..."
rm -f "$WORK/blktest.ci.qcow2"
"$QEMU_IMG" create -f qcow2 -b "$BLKTEST_NS" -F raw "$WORK/blktest.ci.qcow2" > /dev/null

# ── 2d) kernel 日志卷 副本（同 overlay 模式；raw 模板永不被 guest 直写）──
echo "[ci] 为 kernel 日志卷建 qcow2 overlay（backing=$RFS_KERNEL_NS）..."
rm -f "$WORK/rfs-kernel.ci.qcow2"
"$QEMU_IMG" create -f qcow2 -b "$RFS_KERNEL_NS" -F raw "$WORK/rfs-kernel.ci.qcow2" > /dev/null

# ── 2e) 多分区 RavenFS 测试盘 副本（4Kn GPT；同 overlay 模式）──
echo "[ci] 为多分区测试盘建 qcow2 overlay（backing=$RFS_MULTI_NS）..."
rm -f "$WORK/rfs-multi.ci.qcow2"
"$QEMU_IMG" create -f qcow2 -b "$RFS_MULTI_NS" -F raw "$WORK/rfs-multi.ci.qcow2" > /dev/null

# ── 3) CPU 参数 ──
RELEASE_CPU="${RELEASE_CPU:-host,+invtsc,tsc-freq=2995200000,+x2apic}"
DEBUG_CPU="${DEBUG_CPU:-max,+x2apic}"
KVM_ARGS=""
CPU_ARGS="$DEBUG_CPU"; LOG_ARGS=""
if [ "$MODE" = "Release" ]; then
    CPU_ARGS="$RELEASE_CPU"
    [ -r /dev/kvm ] && [ -w /dev/kvm ] && KVM_ARGS="-enable-kvm"
fi

# ── 4) 起 QEMU（patched + gdb 桩 -s -S，串口/日志落文件）──
echo "[ci] 起 patched QEMU（-s -S，gdb :1234）: $QEMU_BIN"
exec "$QEMU_BIN" -no-reboot \
    -bios "$OVMF_PATH" -smp 6 \
    -drive file="$WORK/efi_ci.img",format=raw,if=none,id=efi_disk \
    -device nvme,serial=beefdead,drive=efi_disk \
    -machine q35,kernel-irqchip=split \
    -device intel-iommu,intremap=on,caching-mode=on,aw-bits=39,eim=on,device-iotlb=on \
    -drive file="$ROOT_PARTION",format=qcow2,if=none,id=nvme_disk \
    -device nvme,serial=deadbeef,drive=nvme_disk \
    -drive file="$WORK/ravenfs.ci.qcow2",format=qcow2,if=none,id=ravenfs_disk \
    -device nvme,serial=cafed00d,drive=ravenfs_disk,logical_block_size=4096,physical_block_size=4096 \
    -drive file="$WORK/blktest.ci.qcow2",format=qcow2,if=none,id=blktest_disk \
    -device nvme,serial=0xdead0004,drive=blktest_disk \
    -drive file="$WORK/rfs-kernel.ci.qcow2",format=qcow2,if=none,id=rfs_kernel_disk \
    -device nvme,serial=0xdead0005,drive=rfs_kernel_disk,logical_block_size=4096,physical_block_size=4096 \
    -drive file="$WORK/rfs-multi.ci.qcow2",format=qcow2,if=none,id=rfs_multi_disk \
    -device nvme,serial=0xdead0006,drive=rfs_multi_disk,logical_block_size=4096,physical_block_size=4096 \
    -netdev user,id=net0 -device virtio-net-pci,bus=pcie.0,netdev=net0 -m 8192 \
    -cpu "$CPU_ARGS" $KVM_ARGS \
    -serial "file:$WORK/serial.log" -monitor "unix:$WORK/qmp.sock,server,nowait" \
    -display none \
    -s -S
