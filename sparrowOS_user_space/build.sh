#!/usr/bin/env bash
#
# sparrowOS_user_space/build.sh —— v0.0.0 用户程序构建 + 严格 ELF ABI 自检
#
# 产出 sparrowOS_user_space/build/<app>（当前：uhello、nanosleep），
# 不碰内核构建（不取 .build.lock、不写 out/human、不调 scripts/build_image.sh）。
#
# 严格 ABI 自检（对应 Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md §1）：
#   - e_type == ET_EXEC、e_machine == EM_X86_64；
#   - 无 PT_INTERP；
#   - 每个 PT_LOAD：Offset/VirtAddr/FileSiz/MemSiz % 4096 == 0，
#     MemSiz >= FileSiz，p_align == 0x1000，LOAD 区间两两不重叠；
#   - e_entry 落在某个 PF_X 的 LOAD 的 [vaddr, vaddr+memsz) 内。
# 任一条不满足 → 打印原因并 exit 1（不留「看着像通过」的半成品）。

set -euo pipefail

# readelf 的输出被 grep/awk 解析，锁死 C locale（否则本地化标题会变中文）。
export LC_ALL=C

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/.." && pwd)
out_dir="$here/build"

CXX=${CXX:-g++}
READELF=${READELF:-readelf}

mkdir -p "$out_dir"

# ------------------------------------------------------------------ #
# 严格 ABI 自检（每个 app 各跑一遍）                                   #
# ------------------------------------------------------------------ #
check_elf() {
    local elf=$1
    local fail=0
    note() { echo "  FAIL: $*" >&2; fail=1; }
    ok()   { echo "  ok  : $*"; }

    echo "== strict ABI check: $(basename "$elf")"

    # 1) ELF 头
    local hdr entry_hex entry
    hdr=$("$READELF" -hW "$elf")
    grep -q 'Type:[[:space:]]*EXEC' <<<"$hdr" || note "e_type != ET_EXEC"
    grep -q 'Machine:[[:space:]]*Advanced Micro Devices X86-64' <<<"$hdr" \
        || note "e_machine != EM_X86_64"
    entry_hex=$(awk '/Entry point address:/ { print $NF }' <<<"$hdr")
    if [ -z "$entry_hex" ]; then
        note "no e_entry found"
        entry=0
    else
        entry=$((entry_hex))
        ok "e_type=ET_EXEC, e_machine=X86-64, e_entry=$entry_hex"
    fi

    # 2) 程序头（只抓一次，后面反复用）
    local ph
    ph=$("$READELF" -lW "$elf")
    [ -n "$ph" ] || { echo "readelf -lW produced nothing" >&2; exit 1; }
    ok "segments: $(awk '$1=="LOAD"{n++} END{print n+0}' <<<"$ph") PT_LOAD"

    if grep -q '^ *INTERP' <<<"$ph"; then
        note "PT_INTERP present (v0.0.0 forbids dynamic loading)"
    else
        ok "no PT_INTERP"
    fi

    # LOAD 行规范化：offset vaddr filesz memsz flags align
    # readelf 的 flags 占 1~2 列（"R E" / "RW"），align 是最后一列，
    # 所以 flags = $7..$(NF-1) 拼起来。
    local loads
    loads=$(awk '
        $1 == "LOAD" {
            flags = "";
            for (i = 7; i < NF; i++) flags = flags $i;
            print $2, $3, $5, $6, flags, $NF;
        }
    ' <<<"$ph")
    [ -n "$loads" ] || { echo "no PT_LOAD found" >&2; exit 1; }

    # 3) 每条 LOAD：四条对齐 + MemSiz>=FileSiz + align + 非重叠 + entry
    local prev_end=0 prev_desc="" entry_ok=0
    local off va filesz memsz flags align pair name hexv fsv msz vav alv
    while read -r off va filesz memsz flags align; do
        [ -n "$off" ] || continue

        for pair in "Offset=$off" "VirtAddr=$va" "FileSiz=$filesz" "MemSiz=$memsz"; do
            name=${pair%%=*}
            hexv=${pair#*=}
            if (( hexv % 4096 != 0 )); then
                note "$name=$hexv not 4K aligned"
            fi
        done

        fsv=$((filesz)); msz=$((memsz)); vav=$((va)); alv=$((align))
        (( msz >= fsv )) || note "MemSiz=$memsz < FileSiz=$filesz"
        (( msz > 0 ))   || note "MemSiz == 0 (loader rejects empty PT_LOAD)"
        (( alv == 4096 )) || note "p_align=$align != 0x1000"

        if (( vav < prev_end )); then
            note "LOAD overlap: $prev_desc overlaps vaddr=$va"
        fi
        prev_end=$((vav + msz))
        prev_desc="[vaddr=$va, end=$prev_end)"

        if [[ "$flags" == *E* ]] && (( entry >= vav && entry < vav + msz )); then
            entry_ok=1
        fi

        ok "LOAD off=$off vaddr=$va filesz=$filesz memsz=$memsz flags=$flags align=$align"
    done <<<"$loads"

    (( entry_ok == 1 )) || note "e_entry $entry_hex not inside an executable PT_LOAD"

    # 4) 防呆：不是空程序
    (( $(stat -c '%s' "$elf") >= 4096 )) || note "ELF smaller than one page"

    if (( fail != 0 )); then
        echo "STRICT ABI CHECK FAILED: $elf" >&2
        exit 1
    fi
    echo "  ok  : $(basename "$elf") strict ELF ABI OK"
}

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
    check_elf "$elf"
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
