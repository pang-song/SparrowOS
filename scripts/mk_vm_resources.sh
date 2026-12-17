#!/usr/bin/env bash
# =============================================================================
# mk_vm_resources.sh — 初始化 kernel/vm_resources/ 下的虚拟机资源
#
# 目录位置：<repo>/vm_resources/（整体 gitignored；每个克隆自行初始化）
# 本脚本在 git 内，负责按 Docs/CICD/vm_resources_req.md 的规范现场生成：
#   · OVMF.fd          虚拟 UEFI 固件
#   · machine.cfg      QEMU 机器描述（从 configs/vm_machine.cfg.default 复制）
#   · A.qcow2          32GiB qcow2 主盘（GPT 4Kn 逻辑扇区）：
#       p1 1GiB  EFI System (FAT32)           —— SPARROW_EFI
#       p2 1GiB  RavenFS v2.0 日志卷           —— kernel_log（固定 UUID）
#       p3 8GiB  Linux swap                    —— mkswap
#       p4 余量  RavenFS v2.0 完全体数据卷     —— rfs_full（固定 UUID）
#   · A.layout.txt     生成的布局清单（人读/供脚本核对）
#
# 虚拟机规范里允许的 B 盘（init/panic 盘）和 C 盘（vfio 直通 NVMe）默认不创建；
# 本脚本只生成当前 VM 必需的 A 盘。
#
# 用法：
#   scripts/mk_vm_resources.sh [--force] [--info] [--no-efi-payload]
#                              [--bootloader PATH] [--initramfs PATH] [--init PATH]
#
#   --force           重建 A.qcow2（会丢弃本地已有 A 盘数据）
#   --info            只打印现有资源摘要，不创建/修改
#   --no-efi-payload  EFI 分区只格式化，不写入 loader/initramfs/init
#   --bootloader/--initramfs/--init  显式指定写入 EFI 分区的启动产物
#                     默认若仓库 out/human 与 ../edk2 产物存在则自动写入
#
# 环境变量：
#   VM_RESOURCES_DIR  资源目录（默认 <repo>/vm_resources）
#   OVMF_SRC          OVMF.fd 来源（缺省按以下顺序找：
#                     $VM_RESOURCES_DIR/OVMF.fd、<base>/VMresources/OVMF.fd、
#                     /usr/share/edk2*/x64/OVMF.fd）
#   MKFS_RAVENFS      mkfs.ravenfs（默认 <base>/ravenfs/mkfs/mkfs.ravenfs）
#   SBINFO_RAVENFS    sbinfo（默认 <base>/ravenfs/tools/sbinfo/sbinfo）
#
# 注意：生成过程用稀疏 raw 临时文件做 GPT/mkfs/mtools 装配，最终只保留 qcow2；
#       临时 raw 在 mktemp 目录里，结束即删。
# =============================================================================
set -euo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO="$(cd "$SELF_DIR/.." && pwd -P)"
BASE="$(cd "$REPO/.." && pwd -P)"
OUT="${VM_RESOURCES_DIR:-$REPO/vm_resources}"
A_IMG="$OUT/A.qcow2"
OVMF="$OUT/OVMF.fd"
MACHINE_CFG="$OUT/machine.cfg"
LAYOUT_TXT="$OUT/A.layout.txt"

MKFS="${MKFS_RAVENFS:-$BASE/ravenfs/mkfs/mkfs.ravenfs}"
SBINFO="${SBINFO_RAVENFS:-$BASE/ravenfs/tools/sbinfo/sbinfo}"

# ── A 盘几何（4096 字节逻辑扇区，单位 = 4Kn sector）─────────────
TOTAL_BYTES=$((32 * 1024 * 1024 * 1024))          # 32 GiB
SECTOR=4096
TOTAL_SECTORS=$((TOTAL_BYTES / SECTOR))            # 8,388,608
P1_START=256                                       # 1 MiB
P1_SIZE=$((1024 * 1024 * 1024 / SECTOR))           # 1 GiB
P2_START=$((P1_START + P1_SIZE))                   # 262400
P2_SIZE=$((1024 * 1024 * 1024 / SECTOR))           # 1 GiB
P3_START=$((P2_START + P2_SIZE))                   # 524544
P3_SIZE=$((8 * 1024 * 1024 * 1024 / SECTOR))       # 8 GiB
P4_START=$((P3_START + P3_SIZE))                   # 2621696
# 4Kn 下 GPT 备份只占尾部 5 个 sector；末尾按 1 MiB（256 sector）对齐，
# 与 sfdisk 自动补尾的算法一致：end = floor((total-6)/256)*256 - 1。
P4_SIZE=$(( ((TOTAL_SECTORS - 6) / 256) * 256 - P4_START ))  # 5766656 ≈ 22 GiB

P1_OFF=$((P1_START * SECTOR))
P2_OFF=$((P2_START * SECTOR))
P3_OFF=$((P3_START * SECTOR))
P4_OFF=$((P4_START * SECTOR))

GUID_EFI='C12A7328-F81F-11D2-BA4B-00A0C93EC93B'
GUID_FS='0FC63DAF-8483-4772-8E79-3D69D8477DE4'
GUID_SWAP='0657FD6D-A4AB-43C4-84E5-0933C84B4F4F'

# RavenFS 卷 UUID 固定（跨克隆可复现；改这里必须同步 Docs/CICD/vm_resources_req.md）
LOG_LABEL='kernel_log'
LOG_UUID='6637aec6-992f-435a-8180-71ad72da4b9e'
DATA_LABEL='rfs_full'
DATA_UUID='c10b1f52-4eed-4b1f-a92b-defcb84941f6'

FORCE=0
INFO_ONLY=0
PAYLOAD=1
BOOTLOADER="${BOOTLOADER:-}"
INITRAMFS="${INITRAMFS:-}"
INIT_ELF="${INIT_ELF:-}"

while [ $# -gt 0 ]; do
    case "$1" in
        -f|--force)   FORCE=1 ;;
        --info)       INFO_ONLY=1 ;;
        --no-efi-payload) PAYLOAD=0 ;;
        --bootloader) BOOTLOADER="${2:?}"; shift ;;
        --initramfs)  INITRAMFS="${2:?}"; shift ;;
        --init)       INIT_ELF="${2:?}"; shift ;;
        -h|--help)    awk 'NR==1{next} /^set /{exit} {print}' "$0"; exit 0 ;;
        *) echo "未知参数: $1（见 --help）" >&2; exit 1 ;;
    esac
    shift
done

log()  { echo "[mk_vm_resources] $*"; }
die()  { echo "[mk_vm_resources] 错误: $*" >&2; exit 1; }

show_info() {
    echo "== vm_resources 资源 =="
    echo "目录: $OUT"
    for f in OVMF.fd machine.cfg A.qcow2; do
        if [ -e "$OUT/$f" ]; then
            printf '  %-12s %s 字节\n' "$f" "$(stat -c %s "$OUT/$f")"
        else
            printf '  %-12s 缺失\n' "$f"
        fi
    done
    if [ -f "$A_IMG" ]; then
        qemu-img info "$A_IMG" | sed 's/^/  /'
    fi
    if [ -f "$LAYOUT_TXT" ]; then
        echo
        cat "$LAYOUT_TXT"
    fi
}

if [ "$INFO_ONLY" = 1 ]; then
    [ -d "$OUT" ] || die "目录不存在: $OUT"
    show_info
    exit 0
fi

mkdir -p "$OUT"

# ── 1) OVMF.fd ──────────────────────────────────────────────────────────────
if [ ! -f "$OVMF" ] || [ "$FORCE" = 1 ]; then
    src="${OVMF_SRC:-}"
    if [ -z "$src" ]; then
        for cand in \
            "$BASE/VMresources/OVMF.fd" \
            /usr/share/edk2/x64/OVMF.fd \
            /usr/share/edk2-ovmf/x64/OVMF.fd \
            /usr/share/ovmf/x64/OVMF.fd; do
            if [ -f "$cand" ]; then src="$cand"; break; fi
        done
    fi
    [ -n "$src" ] && [ -f "$src" ] || die "找不到 OVMF.fd（用 OVMF_SRC=... 指定）"
    if [ "$(realpath "$src")" != "$(realpath -m "$OVMF")" ]; then
        log "安装 OVMF.fd: $src -> $OVMF"
        cp -f "$src" "$OVMF"
    fi
else
    log "OVMF.fd 已存在，保留: $OVMF"
fi

# ── 2) machine.cfg（只在缺失时从模板复制）───────────────────────────────────
if [ ! -f "$MACHINE_CFG" ]; then
    log "生成 machine.cfg（来自 configs/vm_machine.cfg.default）"
    cp -f "$REPO/configs/vm_machine.cfg.default" "$MACHINE_CFG"
else
    log "machine.cfg 已存在，保留本地配置: $MACHINE_CFG"
fi

# ── 3) A.qcow2 ──────────────────────────────────────────────────────────────
if [ -f "$A_IMG" ] && [ "$FORCE" = 0 ]; then
    log "A.qcow2 已存在，跳过（--force 重建）: $A_IMG"
    show_info
    exit 0
fi

for t in sfdisk mkfs.vfat mkswap mcopy mmd dd truncate qemu-img; do
    command -v "$t" >/dev/null || die "缺少工具: $t"
done
[ -x "$MKFS" ] || make -C "$(dirname "$MKFS")" >/dev/null || die "找不到或无法构建 mkfs: $MKFS"
[ -x "$SBINFO" ] || make -C "$(dirname "$SBINFO")" >/dev/null || die "找不到 sbinfo: $SBINFO"

# 默认 EFI payload 自动探测（存在就写入，不存在只格式化空 EFI 分区）
LOADER_DEFAULT="$BASE/edk2/PlayOSLoaderPkg/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi"
[ -n "$BOOTLOADER" ] || BOOTLOADER="$LOADER_DEFAULT"
[ -n "$INITRAMFS" ]  || INITRAMFS="$REPO/out/human/initramfs.img"
[ -n "$INIT_ELF" ]   || INIT_ELF="$REPO/out/human/init.elf"

WORKDIR="$(mktemp -d "${TMPDIR:-/tmp}/mk-vm-resources.XXXXXX")"
trap 'rm -rf "$WORKDIR"' EXIT

RAW="$WORKDIR/A.raw"
log "创建稀疏 raw 装配件: $RAW ($(numfmt --to=iec "$TOTAL_BYTES" 2>/dev/null || echo "$TOTAL_BYTES B"))"
truncate -s "$TOTAL_BYTES" "$RAW"

log "写 GPT（$SECTOR 字节逻辑扇区；p1=EFI 1GiB / p2=kernel_log 1GiB / p3=swap 8GiB / p4=rfs_full 余量）"
{
    echo "label: gpt"
    echo "unit: sectors"
    echo "sector-size: $SECTOR"
    echo "start=$P1_START, size=$P1_SIZE, type=$GUID_EFI, name=sparrow_efi"
    echo "start=$P2_START, size=$P2_SIZE, type=$GUID_FS, name=$LOG_LABEL"
    echo "start=$P3_START, size=$P3_SIZE, type=$GUID_SWAP, name=sparrow_swap"
    echo "start=$P4_START, size=$P4_SIZE, type=$GUID_FS, name=$DATA_LABEL"
} | sfdisk --sector-size "$SECTOR" "$RAW" >/dev/null

# 3a) p1: FAT32 EFI 分区 + 可选 payload
ESP_RAW="$WORKDIR/esp.img"
truncate -s $((P1_SIZE * SECTOR)) "$ESP_RAW"
mkfs.vfat -F 32 -n SPARROW_EFI "$ESP_RAW" >/dev/null
export MTOOLS_SKIP_CHECK=1
mmd -i "$ESP_RAW" ::/EFI ::/EFI/BOOT >/dev/null 2>&1 || true
if [ "$PAYLOAD" = 1 ]; then
    wrote=0
    if [ -f "$BOOTLOADER" ]; then
        mcopy -i "$ESP_RAW" -o "$BOOTLOADER" ::/EFI/BOOT/BOOTX64.efi
        log "EFI payload: BOOTX64.efi <- $BOOTLOADER"
        wrote=1
    else
        log "警告: 未找到 BOOTX64.efi 源（$BOOTLOADER），EFI 分区暂空"
    fi
    if [ -f "$INITRAMFS" ]; then
        mcopy -i "$ESP_RAW" -o "$INITRAMFS" ::/initramfs.img
        log "EFI payload: initramfs.img <- $INITRAMFS"
        wrote=1
    else
        log "警告: 未找到 initramfs.img（$INITRAMFS），EFI 分区暂缺该项"
    fi
    if [ -f "$INIT_ELF" ]; then
        mcopy -i "$ESP_RAW" -o "$INIT_ELF" ::/init.elf
        log "EFI payload: init.elf <- $INIT_ELF"
        wrote=1
    else
        log "警告: 未找到 init.elf（$INIT_ELF），EFI 分区暂缺该项"
    fi
    [ "$wrote" = 1 ] || log "EFI 分区将只含空目录"
fi
log "dd p1 EFI -> offset $P1_OFF"
dd if="$ESP_RAW" of="$RAW" bs="$SECTOR" seek="$P1_START" conv=notrunc,sparse status=none
rm -f "$ESP_RAW"

# 3b) p2 / p4: RavenFS v2.0 分区（先 mkfs 临时文件，再按偏移 dd）
make_rfs_part() {
    local label="$1" uuid="$2" size_sectors="$3" start_sector="$4"
    local tmp="$WORKDIR/${label}.rfs"
    truncate -s $((size_sectors * SECTOR)) "$tmp"
    log "mkfs RavenFS v2.0: $label uuid=$uuid size=$((size_sectors * SECTOR)) bytes"
    "$MKFS" --v2.0 --label="$label" --uuid="$uuid" -f "$tmp" >/dev/null
    "$SBINFO" "$tmp" >/dev/null || die "sbinfo 校验失败: $label"
    log "dd p -> offset $((start_sector * SECTOR)) ($label)"
    dd if="$tmp" of="$RAW" bs="$SECTOR" seek="$start_sector" conv=notrunc,sparse status=none
    rm -f "$tmp"
}
make_rfs_part "$LOG_LABEL" "$LOG_UUID" "$P2_SIZE" "$P2_START"
make_rfs_part "$DATA_LABEL" "$DATA_UUID" "$P4_SIZE" "$P4_START"

# 3c) p3: swap
SWAP_RAW="$WORKDIR/swap.img"
truncate -s $((P3_SIZE * SECTOR)) "$SWAP_RAW"
chmod 600 "$SWAP_RAW"
mkswap -f -L sparrow_swap "$SWAP_RAW" >/dev/null
log "dd p3 swap -> offset $P3_OFF"
dd if="$SWAP_RAW" of="$RAW" bs="$SECTOR" seek="$P3_START" conv=notrunc,sparse status=none
rm -f "$SWAP_RAW"

# 3d) 转成 qcow2（只保留 qcow2；临时 raw 删除）
log "qemu-img convert raw -> qcow2: $A_IMG"
rm -f "$A_IMG"
qemu-img convert -f raw -O qcow2 "$RAW" "$A_IMG"
rm -f "$RAW"
trap - EXIT
rm -rf "$WORKDIR"

cat > "$LAYOUT_TXT" <<EOF
# A.qcow2 布局清单（由 scripts/mk_vm_resources.sh 生成）
image = A.qcow2
format = qcow2
size_bytes = $TOTAL_BYTES
size = 32 GiB
logical_block_size = $SECTOR
physical_block_size = $SECTOR

part.1.name = sparrow_efi
part.1.type = $GUID_EFI
part.1.start_sector = $P1_START
part.1.size_sectors = $P1_SIZE
part.1.size_bytes = $((P1_SIZE * SECTOR))
part.1.fs = fat32
part.1.label = SPARROW_EFI

part.2.name = $LOG_LABEL
part.2.type = $GUID_FS
part.2.start_sector = $P2_START
part.2.size_sectors = $P2_SIZE
part.2.size_bytes = $((P2_SIZE * SECTOR))
part.2.fs = ravenfs-v2.0
part.2.label = $LOG_LABEL
part.2.uuid = $LOG_UUID

part.3.name = sparrow_swap
part.3.type = $GUID_SWAP
part.3.start_sector = $P3_START
part.3.size_sectors = $P3_SIZE
part.3.size_bytes = $((P3_SIZE * SECTOR))
part.3.fs = swap
part.3.label = sparrow_swap

part.4.name = $DATA_LABEL
part.4.type = $GUID_FS
part.4.start_sector = $P4_START
part.4.size_sectors = $P4_SIZE
part.4.size_bytes = $((P4_SIZE * SECTOR))
part.4.fs = ravenfs-v2.0
part.4.label = $DATA_LABEL
part.4.uuid = $DATA_UUID
EOF

log "完成。"
show_info
