#!/usr/bin/env bash
# dev_tools/elf-preflight/selftest.sh — 离线替身 ELF 覆盖 check.sh 的正常/异常路径
set -euo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
CHECK="$SELF_DIR/check.sh"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/elf-preflight-selftest.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

command -v as >/dev/null 2>&1 || { echo "selftest: missing as" >&2; exit 2; }
command -v ld >/dev/null 2>&1 || { echo "selftest: missing ld" >&2; exit 2; }

build_elf() {
    local name="$1" asm="$2"
    printf '%s\n' "$asm" > "$WORK/$name.s"
    as --64 -o "$WORK/$name.o" "$WORK/$name.s"
    ld -e _kernel_Init -Ttext=0x400000 --build-id=none \
        -o "$WORK/$name.elf" "$WORK/$name.o"
}

build_elf normal '
.text
.global _kernel_Init
_kernel_Init:
    nop
.global wrmsr_func
wrmsr_func:
    nop
'

build_elf ltext '
.text
.global _kernel_Init
_kernel_Init:
    nop
.global wrmsr_func
wrmsr_func:
    nop
.section .ltext,"ax",@progbits
.global ltext_fn
ltext_fn:
    nop
'

build_elf out_of_range '
.text
.global _kernel_Init
_kernel_Init:
    nop
.data
.global wrmsr_func
wrmsr_func:
    .quad 0
'

build_elf missing_symbol '
.text
.global _kernel_Init
_kernel_Init:
    nop
'

build_elf vector '
.text
.global _kernel_Init
_kernel_Init:
    nop
.global wrmsr_func
wrmsr_func:
    movaps %xmm0, %xmm1
'

printf '#!/bin/sh\nexit 1\n' > "$WORK/fail_nm.sh"
chmod +x "$WORK/fail_nm.sh"

expect() {
    local desc="$1" want_rc="$2" want_pat="$3"
    shift 3
    local out rc
    set +e
    out="$("$@" 2>&1)"
    rc=$?
    set -e
    if [ "$rc" -ne "$want_rc" ]; then
        echo "selftest FAIL: $desc: expected rc=$want_rc got rc=$rc" >&2
        printf '%s\n' "$out" >&2
        exit 1
    fi
    if [ -n "$want_pat" ] && ! printf '%s\n' "$out" | grep -q -- "$want_pat"; then
        echo "selftest FAIL: $desc: output missing pattern '$want_pat'" >&2
        printf '%s\n' "$out" >&2
        exit 1
    fi
    echo "  PASS: $desc (rc=$rc)"
}

expect "normal ELF passes" 0 "OK: $WORK/normal.elf" \
    "$CHECK" "$WORK/normal.elf"
expect ".ltext orphan section rejected" 1 ".ltext 孤儿段" \
    "$CHECK" "$WORK/ltext.elf"
expect "symbol outside .text rejected" 1 "不在 .text" \
    "$CHECK" "$WORK/out_of_range.elf"
expect "missing symbol rejected" 1 "缺少必需符号" \
    "$CHECK" "$WORK/missing_symbol.elf"
expect "vector instruction rejected" 1 "命中" \
    "$CHECK" "$WORK/vector.elf"
expect "missing ELF rejected" 2 "kernel.elf 不存在" \
    "$CHECK" "$WORK/no_such.elf"
expect "missing nm rejected" 2 "缺少 nm" \
    env NM=__elf_preflight_no_such_nm__ "$CHECK" "$WORK/normal.elf"
expect "missing readelf rejected" 2 "缺少 readelf" \
    env READELF=__elf_preflight_no_such_readelf__ "$CHECK" "$WORK/normal.elf"
expect "missing objdump rejected" 2 "缺少 objdump" \
    env OBJDUMP=__elf_preflight_no_such_objdump__ "$CHECK" "$WORK/normal.elf"
expect "failing nm rejected" 2 "nm 执行失败" \
    env NM="$WORK/fail_nm.sh" "$CHECK" "$WORK/normal.elf"

echo "elf-preflight selftest: PASS"
