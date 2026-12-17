#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * user/msync_validate.h — msync 参数/范围校验 + VMA 覆盖检查（宿主可测）
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.2.5_bdev_inode_draft.md §4.3。
 *   · addr 页对齐、length > 0、flags 白名单且必须含 MS_SYNC 或 MS_ASYNC
 *     （MS_INVALIDATE 可组合）；否则 -EINVAL；
 *   · length 向上取整到页；长度/地址溢出或跨出用户低半区 → -ENOMEM；
 *   · [addr, addr+bytes) 必须被已知 VMA 完整覆盖到页粒度（跨多个 VMA 合法）。
 * 纯逻辑，只依赖 abi/usercall_abi.h 与 ummu/process_vm_table.h；
 * 覆盖检查调用方须持 process_vm_table lock（读锁即可）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "abi/usercall_abi.h"
#include "ummu/process_vm_table.h"

namespace usys_msync {

inline constexpr uint64_t kPageMask = SPARROW_PAGE_MASK;

/* 参数校验：成功返回 0 并写 *out_bytes（页对齐后的长度）；失败 -errno。 */
inline int64_t validate_args(uint64_t addr, uint64_t length, uint64_t flags,
                             uint64_t* out_bytes)
{
    if (out_bytes == nullptr) return -EINVAL_V;
    *out_bytes = 0;

    if ((addr & kPageMask) != 0) return -EINVAL_V;
    if (length == 0) return -EINVAL_V;

    const uint64_t known = MS_ASYNC | MS_INVALIDATE | MS_SYNC;
    if ((flags & ~known) != 0) return -EINVAL_V;
    if ((flags & (MS_SYNC | MS_ASYNC)) == 0) return -EINVAL_V;

    if (length > UINT64_MAX - kPageMask) return -ENOMEM_V;
    const uint64_t bytes = (length + kPageMask) & ~kPageMask;
    if (addr >= USER_VA_ARENA_TOP || bytes > USER_VA_ARENA_TOP - addr)
        return -ENOMEM_V;

    *out_bytes = bytes;
    return 0;
}

/* 覆盖检查（调用方持 vm lock）：整段 [addr, addr+bytes) 必须逐页落在已知
 * interval 内；中间有洞或未映射 → false。 */
inline bool range_covered(process_vm_table* vm, uint64_t addr, uint64_t bytes)
{
    if (vm == nullptr || bytes == 0) return false;
    if (addr > UINT64_MAX - bytes) return false;
    const uint64_t end = addr + bytes;
    uint64_t cur = addr;
    while (cur < end) {
        ummu_interval_t* iv = vm->find_by_vaddr(cur);
        if (iv == nullptr) return false;
        const uint64_t nend = (iv->vend < end) ? iv->vend : end;
        if (nend <= cur) return false;
        cur = nend;
    }
    return true;
}

} // namespace usys_msync
