#!/usr/bin/env bash
# =============================================================================
# vm_stage_disk.sh — 从 A.qcow2 母版生成一份工作盘，并向其 EFI 分区写入启动产物
#
# 为什么要这个工具：
#   · A.qcow2 是只读母版（GPT 4Kn，p1 = 1GiB FAT32 EFI 分区 @1MiB）；
#   · mtools 不能直接编辑 qcow2，而 sudo/loop/qemu-nbd 不在人类测试前提里；
#   · 本工具用 qemu-img 把母版转成稀疏 raw 临时件 → mtools 写 ESP → 转回 qcow2。
#     32GiB 稀疏盘实测往返 ~0.05s；最终交给 QEMU 的仍是 qcow2，raw 结束即删。
#
# 用法：
#   scripts/vm_stage_disk.sh --out WORK/A.work.qcow2
#       [--base vm_resources/A.qcow2]
#       [--initramfs PATH] [--init-elf PATH] [--bootloader PATH]
#       [--copy SRC:/DEST ...]
#
#   --base      母版 A.qcow2（默认 <repo>/vm_resources/A.qcow2；永不原地修改）
#   --out       输出工作盘 qcow2（必须与 --base 不同；会被覆盖）
#   --initramfs 写到 ESP 的 /initramfs.img
#   --init-elf  写到 ESP 的 /init.elf
#   --bootloader 写到 ESP 的 /EFI/BOOT/BOOTX64.efi
#   --copy SRC:/DEST  额外拷贝（DEST 为 ESP 内绝对路径，可重复）
# =============================================================================
set -euo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO="$(cd "$SELF_DIR/.." && pwd -P)"
BASE="$(cd "$REPO/.." && pwd -P)"
VM_RES="${VM_RESOURCES_DIR:-$REPO/vm_resources}"

BASE_DISK="$VM_RES/A.qcow2"
OUT_DISK=""
INITRAMFS=""
INIT_ELF=""
BOOTLOADER=""
COPY_SPECS=()

# A 盘 p1 起始 = 1 MiB（与 mk_vm_resources.sh 的 P1_START=256 × 4096B 一致）
EFI_OFF="${VM_A_EFI_OFF:-1048576}"

while [ $# -gt 0 ]; do
    case "$1" in
        --base)       BASE_DISK="${2:?}"; shift ;;
        --out)        OUT_DISK="${2:?}"; shift ;;
        --initramfs)  INITRAMFS="${2:?}"; shift ;;
        --init-elf)   INIT_ELF="${2:?}"; shift ;;
        --bootloader) BOOTLOADER="${2:?}"; shift ;;
        --copy)       COPY_SPECS+=("${2:?}"); shift ;;
        -h|--help)    awk 'NR==1{next} /^set /{exit} {print}' "$0" || sed -n '2,29p' "$0"; exit 0 ;;
        *) echo "未知参数: $1" >&2; exit 1 ;;
    esac
    shift
done

die() { echo "[vm_stage_disk] 错误: $*" >&2; exit 1; }

[ -n "$OUT_DISK" ] || die "--out 必填"
[ -f "$BASE_DISK" ] || die "母版不存在: $BASE_DISK（先跑 scripts/mk_vm_resources.sh）"
command -v qemu-img >/dev/null || die "缺少 qemu-img"
command -v mcopy >/dev/null || die "缺少 mcopy"
command -v mmd >/dev/null || die "缺少 mmd"

mkdir -p "$(dirname "$OUT_DISK")"
# 严禁覆盖母版：比较真实路径（out 可能还不存在，用 realpath -m）
if [ "$(realpath -m "$OUT_DISK")" = "$(realpath "$BASE_DISK")" ]; then
    die "--out 不能指向母版 --base（A.qcow2 必须保持只读）"
fi
for f in "$INITRAMFS" "$INIT_ELF" "$BOOTLOADER"; do
    [ -z "$f" ] || [ -f "$f" ] || die "待写入文件不存在: $f"
done
for spec in "${COPY_SPECS[@]:-}"; do
    [ -z "$spec" ] && continue
    case "$spec" in
        *:/*) s="${spec%%:*}"; [ -f "$s" ] || die "待写入文件不存在: $s" ;;
        *) die "--copy 需要 SRC:/DEST 形式，收到: $spec" ;;
    esac
done

WORKDIR="$(mktemp -d "${TMPDIR:-/tmp}/vm-stage-disk.XXXXXX")"
trap 'rm -rf "$WORKDIR"' EXIT
RAW="$WORKDIR/A.raw"

qemu-img convert -f qcow2 -O raw -S 4k "$BASE_DISK" "$RAW"
export MTOOLS_SKIP_CHECK=1
IMG_Q="$RAW@@$EFI_OFF"
# -D s / -D o：关掉 mtools 的 name-clash 交互提示（"Long file name already exists.
# a)utorename ... (aArRsSq):"）。该提示从 /dev/tty 读应答，而下面把 stdout/stderr
# 重定向到 /dev/null，于是提示被吞掉、进程永久阻塞在 read(/dev/tty)；mtools 又
# 捕获 SIGINT，Ctrl+C 也杀不掉，只能 Ctrl+Z 挂起——2026-12-18 Debug/Release 都
# "起不来"就是卡在这里。无控制终端时该读会立刻失败，所以重定向到文件跑反而正常。
# 语义不变：目录/文件已存在 → skip/overwrite，返回非零由下面的 `if ! ...; then :` 吞掉。
if ! mmd -D s -i "$IMG_Q" ::/EFI >/dev/null 2>&1; then :; fi
if ! mmd -D s -i "$IMG_Q" ::/EFI/BOOT >/dev/null 2>&1; then :; fi

put() {
    local src="$1" dest="$2"
    mcopy -D o -i "$IMG_Q" -o "$src" "::$dest"
    echo "[vm_stage_disk] ESP: ::$dest <- $src"
}
[ -z "$INITRAMFS" ]  || put "$INITRAMFS"  /initramfs.img
[ -z "$INIT_ELF" ]   || put "$INIT_ELF"   /init.elf
[ -z "$BOOTLOADER" ] || put "$BOOTLOADER" /EFI/BOOT/BOOTX64.efi
for spec in "${COPY_SPECS[@]:-}"; do
    [ -z "$spec" ] && continue
    s="${spec%%:*}"; d="${spec#*:}"
    put "$s" "$d"
done

rm -f "$OUT_DISK"
qemu-img convert -f raw -O qcow2 "$RAW" "$OUT_DISK"
echo "[vm_stage_disk] 工作盘已生成: $OUT_DISK"
