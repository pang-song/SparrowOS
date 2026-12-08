#!/usr/bin/env bash
#
# userland/0.0/build.sh —— v0.0.0 用户程序构建 + 严格 ELF ABI 自检
#
# 产出 userland/0.0/build/<app>（当前：uhello、nanosleep、ufault×4），
# 不碰内核构建（不取 .build.lock、不写 out/human、不调 scripts/build_image.sh）。
#
# 严格 ABI 自检的判据在 userland/tools/check_elf.sh（与 CMake POST_BUILD
# 共用同一份脚本），本文件不再内联拷贝。

set -euo pipefail

# readelf 的输出被 grep/awk 解析，锁死 C locale（否则本地化标题会变中文）。
export LC_ALL=C

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
out_dir="$here/build"
check="$here/../tools/check_elf.sh"

CXX=${CXX:-g++}

mkdir -p "$out_dir"

# ------------------------------------------------------------------ #
# 构建一个 app：公共 runtime + 单个 app 源文件                        #
# ------------------------------------------------------------------ #
build_one() {
    local name=$1
    local src=$2
    shift 2
    local elf="$out_dir/$name"

    echo "== build: $elf"
    "$CXX" \
        -std=c++23 \
        -ffreestanding -nostdlib -static \
        -fno-exceptions -fno-rtti \
        -fno-threadsafe-statics -fno-use-cxa-atexit \
        -fno-stack-protector -fno-PIC -no-pie \
        -mgeneral-regs-only \
        -fno-asynchronous-unwind-tables -fno-unwind-tables \
        -Wall -Wextra \
        -Wl,--build-id=none \
        -Wl,-z,max-page-size=0x1000 \
        -Wl,-z,noseparate-code \
        -I "$here/include" \
        -I "$repo/src/include" \
        -T "$here/link/user.ld" \
        "$@" \
        "$src" "$here/runtime/runtime.cpp" \
        -lgcc \
        -o "$elf"

    echo "== size: $(stat -c '%s bytes' "$elf")"
    "$check" "$elf"
}

build_one uhello     "$here/apps/uhello/uhello.cpp"
build_one nanosleep  "$here/apps/nanosleep/nanosleep.cpp"
# 同一份 ufault.cpp 编三个程序，各触发一种 ring3 异常（#PF / #UD / #DE）。
build_one ufault_pf  "$here/apps/ufault/ufault.cpp" -DUF_KIND=1
build_one ufault_ud  "$here/apps/ufault/ufault.cpp" -DUF_KIND=2
build_one ufault_de  "$here/apps/ufault/ufault.cpp" -DUF_KIND=3
build_one ufault_gp  "$here/apps/ufault/ufault.cpp" -DUF_KIND=4

echo "== result"
echo "all apps: strict ELF ABI OK -> $out_dir"
