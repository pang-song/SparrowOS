#!/bin/sh
# dev_tools/fpu-vector-check/check.sh —— kernel.elf 向量指令门禁
#
# 判据（0.1.0 路线图 §4 第 4 条）：
#   kernel.elf 反汇编里 **命中 0 条带向量寄存器操作数** 的指令才算过。
#   向量寄存器 = %xmm / %ymm / %zmm / %k0..%k7。
#
# 为什么按寄存器操作数判、而不是按助记符：
#   - boot 模板生成必须用 fninit / ldmxcsr / xsave / xsaveopt / xsaves，
#     这些指令**本身不带向量寄存器操作数**（操作数是内存区），属于合法内核代码，
#     不需要白名单；按寄存器判就自动放行。
#   - 反过来，`vzeroupper` 之类不带操作数的向量指令也放行 —— 它不读写
#     xmm 内容，不破坏「内核不保存/不污染 FPU 状态」的前提。
#   - 不能 grep "xmmword"：objdump 的内存操作数尺寸说明符（如
#     `vmovaps %xmm0,0x20(%rax)`）与数据段里的 `xmmword ptr` 注释都会误报，
#     且 "xmmword" 不是寄存器。
#
# 用法：
#   dev_tools/fpu-vector-check/check.sh [kernel.elf]
#   默认 kernel.elf = <repo>/build/kernel/kernel.elf（来自 scripts/build_image.sh）
#
# 退出码：0 = 0 命中；1 = 有命中（门禁失败）；2 = 用法/环境错误（缺文件、无 objdump）。
#
# 依赖：binutils objdump（宿主工具，非内核工具链）。

set -eu

SCRIPT_DIR=$(dirname -- "$0")
SCRIPT_DIR=$(cd -- "$SCRIPT_DIR" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)

KERNEL_ELF=${1:-"$REPO_ROOT/build/kernel/kernel.elf"}
OBJDUMP=${OBJDUMP:-objdump}

if [ ! -f "$KERNEL_ELF" ]; then
    echo "FAIL: kernel.elf 不存在: $KERNEL_ELF" >&2
    echo "      先跑 scripts/build_image.sh（产物固定在 build/kernel/），或用参数指定路径。" >&2
    exit 2
fi

if ! command -v "$OBJDUMP" >/dev/null 2>&1; then
    echo "FAIL: 找不到 objdump（$OBJDUMP），binutils 未安装？" >&2
    exit 2
fi

TMP_DIS=$(mktemp "${TMPDIR:-/tmp}/fpu-vector-check.XXXXXX")
trap 'rm -f "$TMP_DIS"' EXIT INT TERM

# --no-show-raw-insn：只留助记符与操作数，避免十六进制立即数（如 0x...a0）
# 撞上 %xmm 之类模式；反汇编失败要当环境错误，不能当「0 命中」。
if ! "$OBJDUMP" -d --no-show-raw-insn "$KERNEL_ELF" >"$TMP_DIS" 2>"$TMP_DIS.err"; then
    echo "FAIL: objdump 反汇编失败: $KERNEL_ELF" >&2
    cat "$TMP_DIS.err" >&2
    rm -f "$TMP_DIS.err"
    exit 2
fi
rm -f "$TMP_DIS.err"

# 只匹配寄存器操作数：%xmm0..%xmm31 / %ymm* / %zmm* / %k0..%k7。
# %k 后面必须紧跟 0-7 且不能接数字（%k10 不存在，但防止未来混淆）。
VEC_RE='%(xmm|ymm|zmm)[0-9]+|%k[0-7]([^0-9]|$)'

HITS=$(grep -E -n -- "$VEC_RE" "$TMP_DIS" || true)
COUNT=$(printf '%s' "$HITS" | grep -c . || true)

if [ "$COUNT" -eq 0 ]; then
    echo "OK: $KERNEL_ELF 无向量寄存器操作数（xmm/ymm/zmm/k），命中 0 条"
    exit 0
fi

echo "FAIL: $KERNEL_ELF 命中 $COUNT 条向量寄存器操作数" >&2
echo "      （内核必须 -mgeneral-regs-only；检查是否漏了 flag 或内联了向量代码）" >&2
echo "----------------------------------------" >&2
SHOWN=0
printf '%s\n' "$HITS" | while IFS= read -r line; do
    [ -n "$line" ] || continue
    SHOWN=$((SHOWN + 1))
    if [ "$SHOWN" -le 40 ]; then
        printf '%s\n' "$line" >&2
    elif [ "$SHOWN" -eq 41 ]; then
        echo "  ...（仅显示前 40 条，共 $COUNT 条；完整清单自行 objdump -d | grep -E）" >&2
    fi
done
exit 1
