#!/usr/bin/env bash
# ============================================================
# Tools/r8169-guard/check.sh
#
# r8169 共享核心 / kernel 专有层的隔离检查。
# 设计见 Docs/r8169/interrupt_test_draft.md §12。
#
# 检查项：
#   1. 共享源清单 cmake/r8169_core_sources.cmake 与本目录 *.cpp 完全一致；
#   2. 共享核心不得 include 世界头（Scheduler / Interrupt / lock /
#      bq / ktime / printk / shell / efi / r8169/kernel/）；
#   3. 共享核心不得按世界宏分支（KERNEL_MODE / R8169_KERNEL_LAYER）；
#   4. 共享核心不得直接引用 kernel 符号（kthread / spinlock / waitq / ...）；
#   5. 已构建的 core .o 不得有 kernel 符号未定义引用；
#   6. init.elf / panic.elf（若存在）不得含 r8169::kernel:: 符号。
#
# 用法：
#   Tools/r8169-guard/check.sh          # 源码级检查 + 已有产物检查
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CORE_DIR="$ROOT/src/arch/x86_64/core_hardwares/r8169"
CORE_INC="$ROOT/src/include/arch/x86_64/core_hardwares/r8169"
CORE_LIST="$ROOT/cmake/r8169_core_sources.cmake"

fail=0
err() { echo "FAIL: $*" >&2; fail=1; }

# ── 1. 源清单一致性 ──────────────────────────────────────────
if [[ ! -f "$CORE_LIST" ]]; then
    err "missing $CORE_LIST"
else
    mapfile -t list_files < <(
        grep -oE 'r8169_[a-z0-9_]+\.cpp' "$CORE_LIST" | sort -u
    )
    mapfile -t dir_files < <(
        find "$CORE_DIR" -maxdepth 1 -type f -name '*.cpp' -printf '%f\n' | sort
    )
    if ! diff -u <(printf '%s\n' "${list_files[@]}") \
                 <(printf '%s\n' "${dir_files[@]}") >/tmp/r8169_core_list.diff; then
        err "R8169_CORE_SOURCES 与目录内 *.cpp 不一致（见 /tmp/r8169_core_list.diff）"
    fi
fi

# ── 2. 世界头 include ───────────────────────────────────────
mapfile -t core_tus < <(
    { find "$CORE_DIR" -maxdepth 1 -type f -name '*.cpp';
      find "$CORE_INC" -maxdepth 1 -type f -name '*.h'; } | sort
)
if ((${#core_tus[@]})); then
    if grep -nE '^[[:space:]]*#include[[:space:]]*[<"](Scheduler/|Interrupt_system/|util/lock\.h|util/locked_list\.h|Scheduler/bq_system\.h|ktime\.h|log/printk\.h|log/vprintkv2\.h|memory/FreePagesAllocator|memory/.*Kspace|shell/|arch/x86_64/core_hardwares/r8169/kernel/|efi\.h)' \
            "${core_tus[@]}"; then
        err "共享核心 include 了世界头（见上）"
    fi
fi

# ── 3. 世界宏 ───────────────────────────────────────────────
# 允许共享文件顶部那段固定守卫（它必须提到这两个宏）；其余位置一律禁止。
if ((${#core_tus[@]})); then
    if grep -nE '\b(KERNEL_MODE|R8169_KERNEL_LAYER)\b' "${core_tus[@]}" | \
       grep -vE ':#if defined\(R8169_KERNEL_LAYER\)$|:#[[:space:]]*error "shared r8169 core'; then
        err "共享核心按世界宏分支（见上）"
    fi
fi

# ── 4. kernel 符号直接引用 ──────────────────────────────────
if ((${#core_tus[@]})); then
    if grep -nE '\b(creat_kthread|kthread_sleep|kthread_exit|block_if_equal|bq_pop_all|bq_flush_pending|spinlock_cpp_t|spinlock_interrupt_about_guard|locked_list|out_interrupt_vec_alloc|out_interrupt_vec_free|zombie_observe|release_kthread|exec_log_slice)\b' \
            "${core_tus[@]}"; then
        err "共享核心直接引用了 kernel 符号（见上）"
    fi
fi

# ── 5. 已构建 core .o 的未定义符号 ──────────────────────────
core_objs=()
while IFS= read -r -d '' d; do
    while IFS= read -r -d '' o; do
        core_objs+=("$o")
    done < <(find "$d" -type f -name '*.o' -print0)
done < <(find "$ROOT" -type d \( -name 'r8169_core_kernel.dir' \
                                   -o -name 'r8169_core_init.dir' \
                                   -o -name 'r8169_core_panic.dir' \) -print0 2>/dev/null)
if ((${#core_objs[@]})); then
    if nm -uC "${core_objs[@]}" 2>/dev/null | \
       grep -E 'r8169::kernel::|spinlock|task::|bq_|out_interrupt_vec|FreePagesAllocator|Kspace_|ktime::|klog::|exec_log_slice'; then
        err "core .o 引用了 kernel 符号（见上）"
    fi
else
    echo "NOTE: 未找到 core .o，跳过符号检查（先构建再跑）"
fi

# ── 6. init.elf / panic.elf 不得含 kernel 层符号 ────────────
for elf in "$ROOT/init.elf" "$ROOT/panic.elf"; do
    if [[ -f "$elf" ]]; then
        if nm -C "$elf" 2>/dev/null | grep -q 'r8169::kernel::'; then
            err "$(basename "$elf") 含 r8169::kernel:: 符号"
        fi
    fi
done

if ((fail)); then
    echo "r8169-guard: FAIL" >&2
    exit 1
fi
echo "r8169-guard: PASS"
