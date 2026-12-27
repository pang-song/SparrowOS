#!/usr/bin/env bash
# build_image.sh —— SparrowOS 唯一构建入口
#
# 职责：
#   · 固定 build/kernel/ + Ninja，编译 kernel.elf / init.elf / panic.elf / ksym_kernel.ksym；
#   · 编译 userland（独立 CMake 工程，世代由 SPARROW_USERLAND_GENS 选择）；
#   · 编译 UEFI loader（../edk2），blob 与 initramfs 打包；
#   · 把 PlayOSloader.efi / initramfs.img / init.elf 三大件发布到 --out-dir。
#
# 纪律：
#   · 同一棵项目树同一时刻只允许一个构建（<repo>/.build.lock，flock -n，fail-fast）；
#   · loader 来自共享的 ../edk2，额外持 <edk2>/.sparrow-loader.lock；
#     在共享锁内先把 loader 快照到本树 build/loader_snapshot/，解锁后只发布
#     这份快照；--no-build 只读取既有快照，不读共享输出、也不取 loader 锁；
#   · 所有路径参数必须绝对；默认值由本脚本合成绝对路径。
#
# 用法：
#   scripts/build_image.sh [--boot-cfg ABS] [--mmap-mt-cfg ABS]
#                          [--mmap-cow-mt-cfg ABS] [--audit-cfg ABS]
#                          [--initramfs-config ABS] [--out-dir ABS] [--no-build]
#
# 默认（human）：
#   boot.cfg       = var/boot.cfg            （缺失则 configs/boot.cfg.default）
#   mmap_mt 配置   = configs/mmap_mt.cfg     （产物固定 var/mmap_mt.cfg.blob）
#   mmap_cow_mt 配置 = configs/mmap_cow_mt.cfg（产物固定 var/mmap_cow_mt.cfg.blob）
#   audit 配置     = configs/audit.cfg（产物固定 var/audit.cfg.blob；
#                    键 audit.device / bdev.test.device，见 draft §5.1）
#   initramfs 配置 = var/initramfs_config.json（缺失则 configs/initramfs_config.json）
#   out-dir        = out/human
#
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
BUILD_DIR="$REPO/build/kernel"
OUT_DEFAULT="$REPO/out/human"
BUILDER_V2="$BUILD_DIR/host_tools/initramfs_builder/initramfs-builder-v2"
EDK2_DIR="$(cd "$REPO/../edk2" 2>/dev/null && pwd -P || true)"
LOADER_OUT="$EDK2_DIR/PlayOSLoaderPkg/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi"
# 本树私有快照：共享锁内从 LOADER_OUT 复制，后续发布只读这里。
LOADER_SNAPSHOT="$REPO/build/loader_snapshot/PlayOSloader.efi"

BOOT_CFG=""
MMAP_MT_CFG=""
MMAP_COW_MT_CFG=""
AUDIT_CFG=""
INITRAMFS_CONFIG=""
OUT_DIR="$OUT_DEFAULT"
DO_BUILD=1

log()  { echo "[build_image] $*"; }
warn() { echo "[build_image] warning: $*" >&2; }
die()  { echo "[build_image] error: $*" >&2; exit 1; }

usage() {
    sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'
}

need_abs() {
    local what="$1" path="$2"
    [ -n "$path" ] || die "$what is required"
    case "$path" in
        /*) ;;
        *) die "$what must be an absolute path, got '$path'" ;;
    esac
}

need_file() {
    [ -f "$1" ] || die "missing file: $1"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --boot-cfg)            BOOT_CFG="${2:?--boot-cfg requires a value}"; shift 2 ;;
        --boot-cfg=*)          BOOT_CFG="${1#*=}"; shift ;;
        --mmap-mt-cfg)         MMAP_MT_CFG="${2:?--mmap-mt-cfg requires a value}"; shift 2 ;;
        --mmap-mt-cfg=*)       MMAP_MT_CFG="${1#*=}"; shift ;;
        --mmap-cow-mt-cfg)     MMAP_COW_MT_CFG="${2:?--mmap-cow-mt-cfg requires a value}"; shift 2 ;;
        --mmap-cow-mt-cfg=*)   MMAP_COW_MT_CFG="${1#*=}"; shift ;;
        --audit-cfg)           AUDIT_CFG="${2:?--audit-cfg requires a value}"; shift 2 ;;
        --audit-cfg=*)         AUDIT_CFG="${1#*=}"; shift ;;
        --initramfs-config)    INITRAMFS_CONFIG="${2:?--initramfs-config requires a value}"; shift 2 ;;
        --initramfs-config=*)  INITRAMFS_CONFIG="${1#*=}"; shift ;;
        --out-dir)             OUT_DIR="${2:?--out-dir requires a value}"; shift 2 ;;
        --out-dir=*)           OUT_DIR="${1#*=}"; shift ;;
        --no-build)            DO_BUILD=0; shift ;;
        -h|--help)             usage; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

# ── 默认配置：先 var/，再 configs/ ─────────────────────────────
if [ -z "$BOOT_CFG" ]; then
    if [ -f "$REPO/var/boot.cfg" ]; then
        BOOT_CFG="$REPO/var/boot.cfg"
    else
        BOOT_CFG="$REPO/configs/boot.cfg.default"
    fi
fi
if [ -z "$MMAP_MT_CFG" ]; then
    MMAP_MT_CFG="$REPO/configs/mmap_mt.cfg"
fi
if [ -z "$MMAP_COW_MT_CFG" ]; then
    MMAP_COW_MT_CFG="$REPO/configs/mmap_cow_mt.cfg"
fi
if [ -z "$AUDIT_CFG" ]; then
    AUDIT_CFG="$REPO/configs/audit.cfg"
fi
if [ -z "$INITRAMFS_CONFIG" ]; then
    if [ -f "$REPO/var/initramfs_config.json" ]; then
        INITRAMFS_CONFIG="$REPO/var/initramfs_config.json"
    else
        INITRAMFS_CONFIG="$REPO/configs/initramfs_config.json"
    fi
fi

need_abs --boot-cfg "$BOOT_CFG"
need_abs --mmap-mt-cfg "$MMAP_MT_CFG"
need_abs --mmap-cow-mt-cfg "$MMAP_COW_MT_CFG"
need_abs --audit-cfg "$AUDIT_CFG"
need_abs --initramfs-config "$INITRAMFS_CONFIG"
need_abs --out-dir "$OUT_DIR"
need_file "$BOOT_CFG"
need_file "$MMAP_MT_CFG"
need_file "$MMAP_COW_MT_CFG"
need_file "$AUDIT_CFG"
need_file "$INITRAMFS_CONFIG"

# --boot-cfg 生成的 blob 固定落 var/boot.cfg.blob；config 没引用它时提醒，
# 避免“以为换了 boot.cfg，实际打包的是别的 blob”。
if ! grep -q 'var/boot\.cfg\.blob' "$INITRAMFS_CONFIG"; then
    warn "initramfs config 未引用 var/boot.cfg.blob；--boot-cfg 生成的 blob 可能不会被装入"
fi
if ! grep -q 'var/mmap_mt\.cfg\.blob' "$INITRAMFS_CONFIG"; then
    warn "initramfs config 未引用 var/mmap_mt.cfg.blob；mmap_mt 配置 blob 可能不会被装入"
fi
if ! grep -q 'var/mmap_cow_mt\.cfg\.blob' "$INITRAMFS_CONFIG"; then
    warn "initramfs config 未引用 var/mmap_cow_mt.cfg.blob；mmap_cow_mt 配置 blob 可能不会被装入"
fi
if ! grep -q 'var/audit\.cfg\.blob' "$INITRAMFS_CONFIG"; then
    warn "initramfs config 未引用 var/audit.cfg.blob；audit/bdev 测试配置 blob 可能不会被装入"
fi

# ── 树锁：fail-fast，不等待 ───────────────────────────────────
mkdir -p "$REPO"
exec {LOCK_FD}>"$REPO/.build.lock"
if ! flock -n "$LOCK_FD"; then
    die "另一构建正持有 $REPO/.build.lock；本树同一时刻只允许一个构建"
fi
trap 'flock -u "$LOCK_FD" 2>/dev/null || true' EXIT

mkdir -p "$REPO/var" "$OUT_DIR"

# ── var/ 物化：只在缺失时从 configs/ 拷，绝不覆盖 ─────────────
if [ ! -f "$REPO/var/boot.cfg" ]; then
    cp "$REPO/configs/boot.cfg.default" "$REPO/var/boot.cfg"
    log "created var/boot.cfg from configs/boot.cfg.default"
fi
if [ ! -f "$REPO/var/initramfs_config.json" ]; then
    cp "$REPO/configs/initramfs_config.json" "$REPO/var/initramfs_config.json"
    log "created var/initramfs_config.json from configs/initramfs_config.json"
fi

# 本机覆盖与入库基线不一致时提醒，不阻塞构建
if [ "$BOOT_CFG" = "$REPO/var/boot.cfg" ] && \
   ! cmp -s "$REPO/var/boot.cfg" "$REPO/configs/boot.cfg.default"; then
    warn "var/boot.cfg 与 configs/boot.cfg.default 不一致（本机覆盖，未入库）"
fi
if [ "$INITRAMFS_CONFIG" = "$REPO/var/initramfs_config.json" ] && \
   ! cmp -s "$REPO/var/initramfs_config.json" "$REPO/configs/initramfs_config.json"; then
    warn "var/initramfs_config.json 与 configs/initramfs_config.json 不一致（本机覆盖，未入库）"
fi

# ── 编译：固定 build/kernel + Ninja ──────────────────────────────
if [ "$DO_BUILD" = 1 ]; then
    command -v ninja >/dev/null 2>&1 || \
        die "缺少 ninja（Arch: sudo pacman -S ninja）"

    if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
        log "configure build/kernel (Ninja, /usr/bin/g++)"
        cmake -G Ninja -S "$REPO" -B "$BUILD_DIR" \
              -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
              -DCMAKE_BUILD_TYPE=Debug
    fi

    log "build materials (build/kernel)"
    # 单目标聚合：kernel.elf / init.elf / panic.elf / ksym_kernel /
    # initramfs-builder-v2 / boot_cfg_blob_builder 由 Ninja 同一张图并行产出。
    cmake --build "$BUILD_DIR" --target materials

    # loader 来自共享 ../edk2：单独共享锁
    [ -n "$EDK2_DIR" ] || die "找不到 ../edk2（loader 构建需要它）"
    exec {LOADER_FD}>"$EDK2_DIR/.sparrow-loader.lock"
    if ! flock -n "$LOADER_FD"; then
        die "另一棵树正在构建 loader（$EDK2_DIR/.sparrow-loader.lock）"
    fi
    trap 'flock -u "$LOADER_FD" 2>/dev/null || true; flock -u "$LOCK_FD" 2>/dev/null || true' EXIT
    log "build UEFI loader (../edk2)"
    cmake --build "$BUILD_DIR" --target playos_loader

    # 共享输出 ../edk2/... 可能被另一棵树在下一次构建时覆盖；在本树持有的
    # loader 共享锁内取快照到 build/loader_snapshot/，之后所有发布只认快照。
    need_file "$LOADER_OUT"
    mkdir -p "$(dirname "$LOADER_SNAPSHOT")"
    TMP_LOADER_SNAPSHOT="$LOADER_SNAPSHOT.tmp.$$"
    cp "$LOADER_OUT" "$TMP_LOADER_SNAPSHOT"
    mv -f "$TMP_LOADER_SNAPSHOT" "$LOADER_SNAPSHOT"
    log "snapshot UEFI loader -> $LOADER_SNAPSHOT"
    flock -u "$LOADER_FD"
    exec {LOADER_FD}>&-
    trap 'flock -u "$LOCK_FD" 2>/dev/null || true' EXIT

    # ── userland：独立 CMake 工程（flag 世界与 kernel 隔离）────────
    # 为什么必须在这里构建：initramfs 打包引用 build/userland-<gen>/*，
    # 以前只靠手动跑 build.sh 刷新 → 二进制过期时打包会静默用旧程序。
    # 现在同一把树锁内、打包之前重编，保证镜像里就是当前源码。
    # 世代选择走环境变量（默认 0.1），不写死进配置。
    USERLAND_GENS="${SPARROW_USERLAND_GENS:-0.1}"
    USERLAND_BUILD_DIR="$REPO/build/userland"
    log "build userland (gens=$USERLAND_GENS)"
    cmake -G Ninja -S "$REPO/userland" -B "$USERLAND_BUILD_DIR" \
          -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
          -DSPARROW_USERLAND_GENS="$USERLAND_GENS" >/dev/null
    cmake --build "$USERLAND_BUILD_DIR"
fi

for f in "$BUILD_DIR/kernel.elf" "$BUILD_DIR/init.elf" \
         "$BUILD_DIR/panic.elf" "$BUILD_DIR/ksym_kernel.ksym"; do
    need_file "$f"
done
if [ ! -f "$LOADER_SNAPSHOT" ]; then
    if [ "$DO_BUILD" = 1 ]; then
        die "loader 快照缺失：$LOADER_SNAPSHOT"
    else
        die "--no-build 只读取本树既有 loader 快照，但 $LOADER_SNAPSHOT 不存在；先不带 --no-build 跑一次构建"
    fi
fi

# ── blob：固定落到 var/boot.cfg.blob，config 必须引用这个路径 ──
BLOB="$REPO/var/boot.cfg.blob"
TMP_BLOB="$BLOB.tmp.$$"
"$BUILD_DIR/host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder" \
    --in "$BOOT_CFG" --out "$TMP_BLOB"
mv -f "$TMP_BLOB" "$BLOB"

# ── mmap_mt 测试配置：同一 boot_cfg_blob_builder 管线，固定落 var/mmap_mt.cfg.blob ──
MMAP_MT_BLOB="$REPO/var/mmap_mt.cfg.blob"
TMP_MMAP_MT_BLOB="$MMAP_MT_BLOB.tmp.$$"
"$BUILD_DIR/host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder" \
    --in "$MMAP_MT_CFG" --out "$TMP_MMAP_MT_BLOB"
mv -f "$TMP_MMAP_MT_BLOB" "$MMAP_MT_BLOB"

# ── mmap_cow_mt 压测配置：同一管线，固定落 var/mmap_cow_mt.cfg.blob ──
MMAP_COW_MT_BLOB="$REPO/var/mmap_cow_mt.cfg.blob"
TMP_MMAP_COW_MT_BLOB="$MMAP_COW_MT_BLOB.tmp.$$"
"$BUILD_DIR/host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder" \
    --in "$MMAP_COW_MT_CFG" --out "$TMP_MMAP_COW_MT_BLOB"
mv -f "$TMP_MMAP_COW_MT_BLOB" "$MMAP_COW_MT_BLOB"

# ── audit / bdev 测试配置：同一 boot_cfg_blob_builder 管线，固定落 var/audit.cfg.blob ──
AUDIT_BLOB="$REPO/var/audit.cfg.blob"
TMP_AUDIT_BLOB="$AUDIT_BLOB.tmp.$$"
"$BUILD_DIR/host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder" \
    --in "$AUDIT_CFG" --out "$TMP_AUDIT_BLOB"
mv -f "$TMP_AUDIT_BLOB" "$AUDIT_BLOB"

# ── 打包：先写临时名，成功后原子替换（v2 builder，输出 header.version == 1）──
[ -x "$BUILDER_V2" ] || \
    die "缺少 $BUILDER_V2（先不带 --no-build 跑一次）"
TMP_IMG="$OUT_DIR/.initramfs.img.$$"
"$BUILDER_V2" \
    --config "$INITRAMFS_CONFIG" \
    --root   "$REPO" \
    --out    "$TMP_IMG"
mv -f "$TMP_IMG" "$OUT_DIR/initramfs.img"

TMP_INIT="$OUT_DIR/.init.elf.$$"
cp "$BUILD_DIR/init.elf" "$TMP_INIT"
mv -f "$TMP_INIT" "$OUT_DIR/init.elf"

TMP_LOADER="$OUT_DIR/.PlayOSloader.efi.$$"
cp "$LOADER_SNAPSHOT" "$TMP_LOADER"
mv -f "$TMP_LOADER" "$OUT_DIR/PlayOSloader.efi"

log "done"
log "  boot.cfg        = $BOOT_CFG"
log "  mmap_mt.cfg     = $MMAP_MT_CFG"
log "  mmap_cow_mt.cfg = $MMAP_COW_MT_CFG"
log "  audit.cfg       = $AUDIT_CFG"
log "  initramfs config= $INITRAMFS_CONFIG"
log "  PlayOSloader.efi= $OUT_DIR/PlayOSloader.efi"
log "  initramfs.img   = $OUT_DIR/initramfs.img"
log "  init.elf        = $OUT_DIR/init.elf"
