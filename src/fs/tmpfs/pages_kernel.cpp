/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/pages_kernel.cpp — tmpfs 页数据面的 4 个 OS 钩子（kernel 实现）
 *
 * `pages.cpp` 是通用数据面（宿主可测），只依赖这 4 个符号：
 *   · tmpfs_frame_alloc — FreePagesAllocator 精确页（1 页），user_file 记账；
 *   · tmpfs_frame_free  — 与 alloc 成对，exact=true（占用形态不可交叉释放）；
 *   · tmpfs_frame_map   — 主窗口 PHYACC_VA，帧内可直接读写；
 *   · tmpfs_time_us     — ktime 微秒时基（0 = 无时基）。
 *
 * 本 TU 只在 kernel.elf / init 侧链接；宿主单测用同名桩，不链本文件。
 * 不打印、不取任何 VFS 锁。
 * ──────────────────────────────────────────────────────────────────────── */

#include "abi/base_types.h"
#include "fs/tmpfs/tmpfs_pages.h"

#include "fs/tmpfs/tmpfs.h"                     /* TMPFS_PAGE_SIZE */
#include "memory/FreePagesAllocator.h"          /* FreePagesAllocator / BUDDY_ALLOC_EXACT */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "ktime.h"                              /* ktime::get_microsecond_stamp */

extern "C" u64 tmpfs_frame_alloc()
{
    phyaddr_t paddr = 0;
    int alloc_rc = FreePagesAllocator::alloc(TMPFS_PAGE_SIZE, BUDDY_ALLOC_EXACT, page_state_t::user_file, &paddr);
    if (paddr == 0 || alloc_rc < 0) return 0;
    return static_cast<u64>(paddr);
}

extern "C" void tmpfs_frame_free(u64 paddr)
{
    if (paddr == 0) return;
    (void)FreePagesAllocator::free(static_cast<phyaddr_t>(paddr),
                                   TMPFS_PAGE_SIZE, true);
}

extern "C" void* tmpfs_frame_map(u64 paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(paddr)));
}

extern "C" u64 tmpfs_time_us()
{
    return ktime::get_microsecond_stamp();
}
