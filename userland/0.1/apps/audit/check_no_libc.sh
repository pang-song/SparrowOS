#!/usr/bin/env bash
# check_no_libc.sh <audit-elf> — S5 audit app 的无 libc/libc++/STL 门禁
#
# 判据（宪法 §3.1 / draft §5.1 B-R9 / R17）：
#   1) 目标 ELF 无 DT_NEEDED（静态、无动态库依赖）、无 PT_INTERP；
#   2) nm -u 无未定义符号（只允许自有 runtime + libgcc 已解析进镜像）；
#   3) audit app 源/头（排除 deps/ 契约头）不含禁用标准库/系统头：
#      仅允许 <stdint.h>/<stddef.h>；禁止 <vector>/<string>/<cstdio>/<cstring>/
#      <unordered_set>/<algorithm>/<xxhash.h>/<iostream>/<new> 等；
#   4) 源码不出现 std::，不提供/不接受 --trace（guest 入口无 argv，trace 宏 no-op）。
set -euo pipefail
export LC_ALL=C
elf=${1:?usage: check_no_libc.sh <elf>}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
fail=0
note() { echo "  FAIL: $*" >&2; fail=1; }

if readelf -dW "$elf" | grep -q NEEDED; then
    note "DT_NEEDED present"
fi
if readelf -lW "$elf" | grep -q '^ *INTERP'; then
    note "PT_INTERP present"
fi
undef=$(nm -u "$elf" 2>/dev/null | awk '{print $NF}' || true)
if [ -n "$undef" ]; then
    echo "$undef" | head -20 >&2
    note "undefined symbols present"
fi
if readelf -sW "$elf" | grep -Eq ' (malloc|free|printf|snprintf|memcpy@|__libc_start_main)$'; then
    # memcpy 等由 0.1 runtime/string.cpp 定义，不是未定义；若出现系统版本符号名也应先看 nm -u
    if nm -u "$elf" | grep -Eq ' (malloc|free|printf|snprintf|__libc_start_main)$'; then
        note "libc symbols"
    fi
fi

scan_files=( "$here"/include/*.hpp "$here"/src/*.cpp )
for f in "${scan_files[@]}"; do
    [ -f "$f" ] || continue
    if grep -nE '^[[:space:]]*#[[:space:]]*include[[:space:]]*<' "$f" \
        | grep -vE '<((stdint|stddef)\.h)>' ; then
        note "non-freestanding system header in ${f#$here/}"
    fi
    if grep -n 'std::' "$f"; then
        note "std:: usage in ${f#$here/}"
    fi
done
# trace 硬禁用：目标文件不应含 '--trace' / '[TRACE]' 字符串。
if strings "$elf" | grep -qE '(\[TRACE\]|--trace)'; then
    note "trace strings present in ELF (--trace must be compiled out)"
fi

if [ "$fail" != 0 ]; then
    echo "AUDIT NO-LIBC CHECK FAILED: $elf" >&2
    exit 1
fi
echo "  ok  : $(basename "$elf") no-libc/no-trace check OK"
