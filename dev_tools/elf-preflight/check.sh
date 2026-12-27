#!/usr/bin/env bash
# =============================================================================
# dev_tools/elf-preflight/check.sh — 启动前 kernel.elf 必检
#
# 宪法 §1.2（启动验证前必检）与 §3.4.2（结果期向量扫描）的机器门禁：
#   1) readelf -SW：不得出现 `.ltext` / `.ltext.*` 孤儿段（clang 事故红线）；
#   2) nm -n：`wrmsr_func` 与 `_kernel_Init` 必须存在，且地址落在 `.text`
#      输出区间 [addr, addr+size)；
#   3) dev_tools/fpu-vector-check/check.sh：kernel.elf 反汇编不得使用向量寄存器。
# 本门禁只检查 kernel.elf；init.elf 的合法 SSE2 不在检查范围。
#
# 用法：
#   dev_tools/elf-preflight/check.sh [kernel.elf]
#   默认 kernel.elf = <repo>/build/kernel/kernel.elf
#
# 环境变量覆盖（供离线测试/交叉工具链）：
#   NM / READELF / OBJDUMP / FPU_CHECK
#
# 退出码：0 = 通过；1 = 检查失败；2 = 用法/环境错误（缺文件/缺工具/工具失败）。
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="$(cd "$SELF_DIR/../.." && pwd -P)"

KERNEL_ELF="${1:-$REPO_ROOT/build/kernel/kernel.elf}"
NM_BIN="${NM:-nm}"
READELF_BIN="${READELF:-readelf}"
OBJDUMP_BIN="${OBJDUMP:-objdump}"
FPU_CHECK="${FPU_CHECK:-$REPO_ROOT/dev_tools/fpu-vector-check/check.sh}"

die() {
    local msg="$1" rc="${2:-1}"
    echo "[elf-preflight] FAIL: $msg" >&2
    exit "$rc"
}

[ -f "$KERNEL_ELF" ] || die "kernel.elf 不存在: $KERNEL_ELF" 2
command -v "$NM_BIN" >/dev/null 2>&1 || die "缺少 nm 工具（$NM_BIN），binutils 未安装？" 2
command -v "$READELF_BIN" >/dev/null 2>&1 || die "缺少 readelf 工具（$READELF_BIN），binutils 未安装？" 2
command -v "$OBJDUMP_BIN" >/dev/null 2>&1 || die "缺少 objdump 工具（$OBJDUMP_BIN），binutils 未安装？" 2
[ -x "$FPU_CHECK" ] || die "缺少可执行的 fpu-vector-check 入口: $FPU_CHECK" 2

# ── 段表解析：readelf -SW 的节头行归一化为 "name addr size" ──────────
if ! SECTION_OUT="$(LC_ALL=C "$READELF_BIN" -SW "$KERNEL_ELF" 2>/dev/null)"; then
    die "readelf 读取段表失败: $KERNEL_ELF" 2
fi

sections() {
    printf '%s\n' "$SECTION_OUT" | awk '
        /^[ \t]*\[[ \t]*[0-9]+\]/ {
            line = $0
            sub(/^[ \t]*\[[ \t]*[0-9]+\][ \t]*/, "", line)
            n = split(line, f, /[ \t]+/)
            if (n >= 5) print f[1], f[3], f[5]
        }'
}

# ── 1) 孤儿段红线：出现 .ltext / .ltext.* 立即停止 ──────────────────
LTEXT="$(sections | awk '$1 == ".ltext" || $1 ~ /^\.ltext\./ { print $1 }')"
if [ -n "$LTEXT" ]; then
    die "检测到 .ltext 孤儿段（宪法 §1.2 红线，禁止启动验证）: $(printf '%s' "$LTEXT" | tr '\n' ' ')" 1
fi

# ── 2) 符号地址必须落在 .text 输出区间 ──────────────────────────────
TEXT_INFO="$(sections | awk '$1 == ".text" { print $2, $3; exit }')"
[ -n "$TEXT_INFO" ] || die "kernel.elf 缺少 .text 输出段" 1
read -r TEXT_ADDR TEXT_SIZE <<<"$TEXT_INFO"
case "$TEXT_ADDR" in ''|*[!0-9a-fA-F]*) die "无法解析 .text 地址: '$TEXT_ADDR'" 1;; esac
case "$TEXT_SIZE" in ''|*[!0-9a-fA-F]*) die "无法解析 .text 大小: '$TEXT_SIZE'" 1;; esac
text_start=$((0x$TEXT_ADDR))
text_size=$((0x$TEXT_SIZE))
(( text_size > 0 )) || die "kernel.elf 的 .text 输出段大小为 0" 1
text_end=$((text_start + text_size))

if ! NM_OUT="$("$NM_BIN" -n "$KERNEL_ELF" 2>/dev/null)"; then
    die "nm 执行失败: $NM_BIN -n $KERNEL_ELF" 2
fi

for sym in wrmsr_func _kernel_Init; do
    addr="$(printf '%s\n' "$NM_OUT" | awk -v s="$sym" 'NF >= 3 && $3 == s { print $1; exit }')"
    [ -n "$addr" ] || die "kernel.elf 缺少必需符号: $sym" 1
    case "$addr" in
        *[!0-9a-fA-F]*) die "符号 $sym 地址不是十六进制: '$addr'" 1 ;;
    esac
    val=$((0x$addr))
    if (( val < text_start || val >= text_end )); then
        die "符号 $sym 地址 0x$addr 不在 .text [0x$TEXT_ADDR, +0x$TEXT_SIZE) 区间内" 1
    fi
done

# ── 3) 结果期向量扫描（只扫 kernel.elf；init.elf 的合法 SSE2 不受限）──
OBJDUMP="$OBJDUMP_BIN" "$FPU_CHECK" "$KERNEL_ELF"
fpu_rc=$?
if [ "$fpu_rc" -ne 0 ]; then
    echo "[elf-preflight] FAIL: fpu-vector-check 未通过 (exit=$fpu_rc)" >&2
    exit "$fpu_rc"
fi

echo "[elf-preflight] OK: $KERNEL_ELF (.text=0x$TEXT_ADDR+0x$TEXT_SIZE, 无 .ltext, wrmsr_func/_kernel_Init 在区间内)"
exit 0
