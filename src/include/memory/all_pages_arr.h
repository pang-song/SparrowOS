#pragma once
#include "stdint.h"
// ────────────────────────────────────────────────────────────────
// 内存物理页分配「对外接口」头（原 all_pages_arr 类已移除）：
//   · 保留 phyaddr_t 与 extern "C" 的页/栈分配包装
//     （__wrapped_pgs_* / stack_alloc）。
// 说明：此处不再声明任何账本类；页账本统一由 page_frame_state_mgr 承担。
// 错误语言：统一 int rc（0 成功 / 负 errno 失败）+ 出参。
// ────────────────────────────────────────────────────────────────
#include "memory/memory_base.h"
#include <util/lock.h>
#include <lib/Ktemplats.h>
#include "memory/memmodule_err_definitions.h"
#include "abi/boot.h"
typedef  uint64_t phyaddr_t;
extern "C"{
    /*
     * 分配连续物理页并映射到内核 VA。
     * 返回：
     *   0         成功，*out_va 为映射基址（非 0）
     *   -EINVAL   参数非法：out_va 空或 _4kbpgscount==0
     *   -ENOMEM   物理页或内核 VA 空间不足；已分配物理页已回滚
     *   -EIO      底层页表/区间登记一致性失败
     * 失败副作用：无（*out_va 置 nullptr）。
     */
    int __wrapped_pgs_valloc(void** out_va, uint64_t _4kbpgscount,
                             page_state_t TYPE, uint8_t alignment_log2,
                             const char* interval_name);
    /*
     * 解除 __wrapped_pgs_valloc 建立的映射并归还物理页。
     * 返回：
     *   0         成功
     *   -EINVAL   参数非法：vbase 空 / _4kbpgscount==0，或映射未命中
     *   -ENOENT   当前页表查不到该 VA 映射
     *   -EIO      页表翻译/撤销/区间移除失败
     * 失败副作用：可能已翻译但尚未完全撤销（与旧实现一致）。
     */
    int __wrapped_pgs_vfree(void* vbase, uint64_t _4kbpgscount);
    /*
     * 分配一段内核栈（含 1 页未映射 guard；返回可用区低端 bottom）。
     * 返回：
     *   0         成功，*out_base 为可用栈区低地址（4K 对齐，非 0）
     *   -EINVAL   参数非法：out_base 空或 _4kbpgscount==0
     *   -ENOMEM   物理页或内核 VA 不足；已分配物理页已回滚
     *   -EIO      映射建立失败
     * 失败副作用：无（*out_base 置 0）。
     */
    int stack_alloc(vaddr_t* out_base, uint64_t _4kbpgscount,
                    const char* interval_name);
}
