#!/bin/bash
# ════════════════════════════════════════════════════════════════
# run-script.sh —— 用 SCRIPT 前端跑一次无人值守回归（stock QEMU，KVM 或 TCG）
#
# 与 run-ci.sh 的分工：
#   · run-ci.sh   = magic-bp 路径（需要 patched QEMU + gdb 桩 + 宿主驱动）；
#   · 本脚本      = 脚本前端路径（**stock QEMU** 即可，判据是串口上的
#                   ##SCRIPT_DONE##；见 Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md §9.2）。
#
# 隔离纪律（与 run-ci.sh 相同）：
#   · 只动副本：initramfs 副本后补 kshell.frontend=4 + 脚本键；ESP 副本塞入；
#   · 不写 VMresources/efi_partion.img，不改 initramfs_config.json。
#
# 用法:
#   Tools/kshell-ci/run-script.sh [--mode tcg|kvm] [--script /scripts/smoke.txt]
#                                 [--echo UART|NONE|DBGCON|SCREEN]
#                                 [--review UART|NONE|DBGCON|SCREEN]
#                                 [--wait-ms N] [--finish NONE|RESET]
#                                 [--nic none|e1000e] [--smp N]
#                                 [--timeout SEC] [--work DIR] [--tag NAME]
#   --smp N          guest CPU 数（默认 4；正整数）
#   --test-disk FILE 额外挂载一块可丢弃测试盘（raw 模板；经 qcow2 overlay，模板只读）
#   --test-disk-lbs N 测试盘逻辑块大小（512|4096，默认 4096；NVMe logical_block_size）
#   QEMU_BIN=/path/to/qemu-system-x86_64      # 默认 PATH 里的 stock 构建
#   INITRAMFS=/path/to/initramfs.img          # 默认本树 out/human/initramfs.img
#
# 退出码: 0 = ##SCRIPT_DONE## 且 status=OK 且 failed/unknown/parse_err 全 0
#         1 = 脚本跑完但判红（status=ABORT 或计数非 0）
#         2 = 环境/参数问题（缺文件、没等到 DONE、PANIC、超时）
# ════════════════════════════════════════════════════════════════
set -uo pipefail

BASE="${BASE:-${HOME}/PS_git/OS_pj_uefi}"
K="${K:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
VM_RESOURCES="${BASE}/VMresources"
MT="${BASE}/host_tools/mtools/usr/bin"
ESP_OFF=$((2048 * 512))
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
INITRAMFS="${INITRAMFS:-${K}/out/human/initramfs.img}"
INIT_ELF="${INIT_ELF:-${K}/out/human/init.elf}"

MODE="tcg"; SCRIPT="/scripts/smoke.txt"; ECHO_SINK="UART"; REVIEW_SINK="UART"
WAIT_MS=1000; FINISH="NONE"; TIMEOUT=180; TAG="script"; WORK="${KSHELL_SCRIPT_WORK:-/tmp/kshell-script}"
NIC="none"
SMP="${SMP:-4}"
# 可选：挂一块 kernel 日志卷（RavenFS v2.0，4Kn），用于 log 命令面回归。
# 空 = 不挂（默认，保持冒烟脚本的「任何机器都跑得起来」）。挂载走 qcow2 overlay，
# raw 模板不被 guest 直写（与 run-ci.sh 同一隔离纪律）。
LOG_DEV="${RFS_KERNEL_NS:-}"
# 可选：附加一块隔离测试盘（如 RavenFS audit 镜像 / bdev_rw_smoke 空盘）。
# raw 模板只读，QEMU 用 qcow2 overlay 承载写；不写死任何机器路径。
TEST_DISK="${TEST_DISK:-}"
TEST_DISK_LBS="${TEST_DISK_LBS:-4096}"

while [ $# -gt 0 ]; do
    case "$1" in
        --mode)      MODE="${2:?}";      shift;;
        --script)    SCRIPT="${2:?}";    shift;;
        --echo)      ECHO_SINK="${2:?}"; shift;;
        --review)    REVIEW_SINK="${2:?}"; shift;;
        --wait-ms)   WAIT_MS="${2:?}";   shift;;
        --finish)    FINISH="${2:?}";    shift;;
        --timeout)   TIMEOUT="${2:?}";   shift;;
        --work)      WORK="${2:?}";      shift;;
        --tag)       TAG="${2:?}";       shift;;
        --nic)       NIC="${2:?}";       shift;;
        --smp)       SMP="${2:?}";       shift;;
        --log-dev)   LOG_DEV="${2:?}";   shift;;
        --test-disk) TEST_DISK="${2:?}"; shift;;
        --test-disk-lbs) TEST_DISK_LBS="${2:?}"; shift;;
        -h|--help)   awk 'NR==1{next} /^set /{exit} {print}' "$0"; exit 0;;
        *) echo "未知参数: $1" >&2; exit 2;;
    esac
    shift
done

case "$MODE" in tcg|kvm) :;; *) echo "--mode 只认 tcg / kvm" >&2; exit 2;; esac
case "$SMP" in ''|*[!0-9]*) echo "--smp 必须是正整数: $SMP" >&2; exit 2;; esac
[ "$SMP" -ge 1 ] || { echo "--smp 必须是正整数: $SMP" >&2; exit 2; }
case "$TEST_DISK_LBS" in 512|4096) :;; *) echo "--test-disk-lbs 只认 512 / 4096: $TEST_DISK_LBS" >&2; exit 2;; esac

for f in "$INITRAMFS" "${VM_RESOURCES}/OVMF.fd" "${VM_RESOURCES}/efi_partion.img" \
         "$MT/mcopy" "$MT/mmd"; do
    [ -e "$f" ] || { echo "缺文件: $f" >&2; exit 2; }
done
command -v "$QEMU_BIN" >/dev/null 2>&1 || { echo "找不到 QEMU: $QEMU_BIN" >&2; exit 2; }
if [ -n "$LOG_DEV" ] && [ ! -f "$LOG_DEV" ]; then
    echo "缺日志卷：$LOG_DEV（生成: $BASE/mk-rfs-kernel-ns.sh）" >&2; exit 2
fi
if [ -n "$TEST_DISK" ] && [ ! -f "$TEST_DISK" ]; then
    echo "缺测试盘：$TEST_DISK" >&2; exit 2
fi

mkdir -p "$WORK"

# ── 1) initramfs 副本 + 后补 SCRIPT 前端键 ──
echo "[script] 后补 initramfs 副本: $WORK/initramfs.script.img"
python3 "${K}/Tools/kshell-ci/initramfs_patch_bootcfg.py" \
    "$INITRAMFS" "$WORK/initramfs.script.img" \
    --set kshell.frontend=4 \
    --set "kshell.script.path=${SCRIPT}" \
    --set "kshell.script.echo=${ECHO_SINK}" \
    --set "kshell.script.review=${REVIEW_SINK}" \
    --set "kshell.script.review_wait_ms=${WAIT_MS}" \
    --set "kshell.script.finish=${FINISH}" >/dev/null || exit 2

# ── 2) ESP 副本（human 映像只读）──
# cp 失败必须硬停：静默留下截断的 efi.script.img 会让 OVMF 不输出、
# 测试表现为「串口空文件 + QEMU 挂死」，看起来像内核挂起（2026-12-10 踩过）。
cp "${VM_RESOURCES}/efi_partion.img" "$WORK/efi.script.img" || {
    echo "[script] ESP 副本失败（检查 /tmp 空间）: $WORK/efi.script.img" >&2
    exit 2
}
"$MT/mcopy" -i "$WORK/efi.script.img@@$ESP_OFF" -o \
    "$WORK/initramfs.script.img" ::/initramfs.img >/dev/null || exit 2
"$MT/mcopy" -i "$WORK/efi.script.img@@$ESP_OFF" -o \
    "$INIT_ELF" ::/init.elf >/dev/null || exit 2

# ── 2b) 可选：日志卷 / 测试盘 qcow2 overlay（raw 模板只读）──
LOG_ARGS=()
if [ -n "$LOG_DEV" ]; then
    command -v qemu-img >/dev/null 2>&1 || { echo "找不到 qemu-img" >&2; exit 2; }
    rm -f "$WORK/rfs-kernel.script.qcow2"
    qemu-img create -f qcow2 -b "$LOG_DEV" -F raw "$WORK/rfs-kernel.script.qcow2" >/dev/null || exit 2
    LOG_ARGS=(-drive file="$WORK/rfs-kernel.script.qcow2",format=qcow2,if=none,id=rfs_kernel_disk
              -device nvme,serial=0xdead0005,drive=rfs_kernel_disk,logical_block_size=4096,physical_block_size=4096)
fi
TEST_ARGS=()
if [ -n "$TEST_DISK" ]; then
    command -v qemu-img >/dev/null 2>&1 || { echo "找不到 qemu-img" >&2; exit 2; }
    rm -f "$WORK/${TAG}.testdisk.qcow2"
    qemu-img create -f qcow2 -b "$TEST_DISK" -F raw "$WORK/${TAG}.testdisk.qcow2" >/dev/null || exit 2
    TEST_ARGS=(-drive file="$WORK/${TAG}.testdisk.qcow2",format=qcow2,if=none,id=test_disk
               -device nvme,serial=0xdead0006,drive=test_disk,logical_block_size="$TEST_DISK_LBS",physical_block_size="$TEST_DISK_LBS")
fi

# ── 3) 起 stock QEMU ──
SER="$WORK/${TAG}.serial"
rm -f "$SER"
ACCEL=(); CPU=(-cpu max)
if [ "$MODE" = kvm ]; then
    ACCEL=(-enable-kvm); CPU=(-cpu "host,+invtsc")     # 内核要求 invariant TSC
fi

echo "[script] 起 QEMU（mode=$MODE, script=${SCRIPT}, tag=${TAG}）"
NIC_ARGS=()
case "$NIC" in
    none) ;;
    e1000e) NIC_ARGS=(-netdev user,id=net0 -device e1000e,bus=pcie.0,netdev=net0) ;;
    *) echo "--nic 只认 none / e1000e" >&2; exit 2;;
esac
"$QEMU_BIN" -no-reboot \
    -bios "${VM_RESOURCES}/OVMF.fd" -smp "$SMP" \
    -machine q35,kernel-irqchip=split \
    -device intel-iommu,intremap=on,caching-mode=on,aw-bits=39,eim=on,device-iotlb=on \
    "${NIC_ARGS[@]}" \
    -drive file="$WORK/efi.script.img",format=raw,if=none,id=efi_disk \
    -device nvme,serial=beefdead,drive=efi_disk \
    "${LOG_ARGS[@]}" \
    "${TEST_ARGS[@]}" \
    -m 4096 "${ACCEL[@]}" "${CPU[@]}" \
    -serial "file:$SER" -display none -monitor none \
    >"$WORK/${TAG}.qemu.log" 2>&1 </dev/null &
pid=$!

# ── 4) 等 ##SCRIPT_DONE## / PANIC / 超时 ──
start=$SECONDS
reason=""
while kill -0 "$pid" 2>/dev/null; do
    if grep -q '##SCRIPT_DONE##' "$SER" 2>/dev/null; then reason=DONE; break; fi
    if grep -q 'PANIC' "$SER" 2>/dev/null; then reason=PANIC; break; fi
    if [ $((SECONDS - start)) -ge "$TIMEOUT" ]; then reason=TIMEOUT; break; fi
    sleep 0.2
done
kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null

if [ "$reason" != DONE ]; then
    echo "[script] 没等到 ##SCRIPT_DONE##（REASON=$reason）；串口尾部："
    tail -n 20 "$SER" 2>/dev/null
    echo "TAG=${TAG} MODE=${MODE} RESULT=FAIL REASON=${reason} SERIAL=${SER}"
    exit 2
fi

# ── 5) 判绿：status=OK 且 failed/unknown/parse_err 全 0 ──
line="$(grep '##SCRIPT_DONE##' "$SER" | tail -n 1)"
echo "[script] $line"
ok=0
case "$line" in *"status=OK"*) :;; *) ok=1;; esac
for k in failed unknown parse_err; do
    v="$(printf '%s\n' "$line" | sed -n "s/.* ${k}=\([0-9]*\).*/\1/p")"
    [ "${v:-1}" = "0" ] || ok=1
done

if [ "$ok" = 0 ]; then
    echo "TAG=${TAG} MODE=${MODE} RESULT=OK SERIAL=${SER}"
    exit 0
fi
echo "TAG=${TAG} MODE=${MODE} RESULT=FAIL REASON=VERDICT SERIAL=${SER}"
exit 1
