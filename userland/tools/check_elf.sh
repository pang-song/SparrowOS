#!/usr/bin/env bash
#
# userland/tools/check_elf.sh <elf> —— 用户程序严格 ELF ABI 自检
#
# 契约来源：Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md §1
#   - e_type == ET_EXEC、e_machine == EM_X86_64；
#   - 无 PT_INTERP；
#   - 每个 PT_LOAD：Offset ≡ VirtAddr (mod 4096)，MemSiz >= FileSiz，
#     MemSiz > 0，p_align == 0x1000，页对齐后的 LOAD 区间两两不重叠；
#   - e_entry 落在某个 PF_X 的 LOAD 的 [vaddr, vaddr+memsz) 内。
#
# 对齐规则已放宽到「只保 congruence」（与 Linux elf_map 一致）：
#   · FileSiz / MemSiz 不要求 4K 对齐（部分文件页 + BSS 零页）；
#   · Offset / VirtAddr 也不要求各自 4K 对齐，只要求二者同余；
#   · 内核按 page_align(vaddr) 起映射、用 offset-delta 修正文件偏移。
# 默认构建 profile 发**页对齐**段（userland/0.0/link/user_std.ld）；
# 宽松脚本 user_relaxed.ld 只给 ucongruent / ucompat 这类专项样本显式选用。
# 任一条不满足 → 打印原因并 exit 1（不留「看着像通过」的半成品）。
#
# 独立成脚本而不是内联在构建系统里：CMake 的 POST_BUILD 与 build.sh
# 共用同一份判据，避免两套自检漂移。
#
# 用法：check_elf.sh <elf>；通过 exit 0，失败 exit 1。
set -euo pipefail

# readelf 的输出被 grep/awk 解析，锁死 C locale（否则本地化标题会变中文）。
export LC_ALL=C

READELF=${READELF:-readelf}
elf=${1:-}
[ -n "$elf" ] || { echo "usage: check_elf.sh <elf>" >&2; exit 2; }
[ -f "$elf" ] || { echo "no such file: $elf" >&2; exit 2; }

fail=0
note() { echo "  FAIL: $*" >&2; fail=1; }
ok()   { echo "  ok  : $*"; }

echo "== strict ABI check: $(basename "$elf")"

# 1) ELF 头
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
loads=$(awk '
    $1 == "LOAD" {
        flags = "";
        for (i = 7; i < NF; i++) flags = flags $i;
        print $2, $3, $5, $6, flags, $NF;
    }
' <<<"$ph")
[ -n "$loads" ] || { echo "no PT_LOAD found" >&2; exit 1; }

# 3) 每条 LOAD：Offset ≡ VirtAddr (mod 4K) + MemSiz>=FileSiz + align
#    + 页对齐区间不重叠 + entry（FileSiz/MemSiz 允许非 4K 对齐。）
prev_end=0 prev_desc="" entry_ok=0
off="" va="" filesz="" memsz="" flags="" align=""
while read -r off va filesz memsz flags align; do
    [ -n "$off" ] || continue

    offv=$((off)); vav=$((va)); fsv=$((filesz)); msz=$((memsz)); alv=$((align))
    if (( (offv % 4096) != (vav % 4096) )); then
        note "p_offset=$off and p_vaddr=$va not congruent mod 4K"
    fi
    (( msz >= fsv )) || note "MemSiz=$memsz < FileSiz=$filesz"
    (( msz > 0 ))   || note "MemSiz == 0 (loader rejects empty PT_LOAD)"
    (( alv == 4096 )) || note "p_align=$align != 0x1000"

    # 内核 VMA 粒度是 4K：按 [page_align(vaddr), align_up(end)) 判重叠。
    pg_start=$(( vav & ~4095 ))
    pg_end=$(( (vav + msz + 4095) & ~4095 ))
    if (( pg_start < prev_end )); then
        note "LOAD page-aligned overlap: $prev_desc overlaps vaddr=$va"
    fi
    prev_end=$pg_end
    prev_desc="[vaddr=$va, end=$((vav + msz)))"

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
