/*
 * ummu/chunk_release.cpp — 0.2.3 阶段 4：统一按 state 的 chunk 释放分派
 *
 * 契约见 ummu/ummu.h 的 ummu_chunk_release / ummu_chunk_release_wait 注释。
 *
 * 锁纪律（Docs/LockDiscipline.md）：
 *   · 调用方不得持 host.lock / storage.lock / 任何 IF=0 自旋锁进入；
 *   · SWAPPED 槽归还经 swap_engine_release_slot_for_area（swap.cpp 强符号）：
 *     global_swap_storages_lock 只做查表指针快照，放锁后再取 storage->lock，
 *     两把叶锁不嵌套；也不与 host.lock 嵌套；
 *   · wait 走 page_wait（task_wait_queue::lock），与 host.lock 不嵌套；
 *   · SWAPPED 还槽失败 fail-closed：返回负 errno、保留记录不 delete，绝不
 *     出现「记录删了槽没还」；未链接 swap.cpp 的宿主单测里弱符号为 nullptr
 *     时同样返回 -ENODEV 并保留记录（调用方可据此保留现场，绝不误 free paddr）。
 */
#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "ummu/chunk_account.h"
#include "memory/vm_stat.h"

#include <cerrno>

#include "memory/FreePagesAllocator.h"
#include "Scheduler/kthread_abi.h"
#include "util/lock.h"

/* swap.cpp 定义的强符号；宿主单测可不链接 swap.cpp，弱声明解析为 nullptr。 */
extern "C" int swap_engine_release_slot_for_area(uint8_t area_id, uint8_t order,
                                                 uint64_t base_slot)
    __attribute__((weak));

namespace {

inline uint64_t chunk_pages(const chunk& c)
{
    const uint8_t order = c.order();
    if (order >= 63) return 0;
    return 1ull << order;
}

inline uint64_t chunk_bytes(const chunk& c)
{
    const uint8_t order = c.order();
    if (order >= 52) return 0;
    return 4096ull << order;
}

} // namespace

int ummu_chunk_release(content_host_t* host, chunk* c,
                       const ummu_chunk_release_ops* ops,
                       ummu_chunk_release_info* out)
{
    if (c == nullptr) return -EINVAL;
    if (out != nullptr) *out = ummu_chunk_release_info{};

    /* 在途 latch（含 swapoff Phase1 对 SWAPPED chunk 置的 kOnDma/kOnDma+pin）
     * 一律推迟退休：返回 deferred_busy 不删记录、不放帧、不还槽、不扣 Cached；
     * 调用方保留记录，等 swapoff 成功提交或失败回滚清 latch + wake_all 后
     * 由下一次释放/等待（ummu_chunk_release_wait）收口。 */
    if (chunk_is_busy(*c)) {
        if (out != nullptr) out->status = ummu_chunk_release_status::deferred_busy;
        return 0;
    }

    /* R5：RESIDENT 记录删除统一回扣 Cached（INODE/BLOCK 才计）与 Dirty；
     * SWAPPED 已在 swapout 提交扣过，BORROWED 不计。chunk 已摘链独占。 */
    ummu::chunk_account::note_removed(host != nullptr ? host->klass : 0, *c);

    switch (c->state()) {
    case ummu::chunk_state::resident: {
        const uint64_t pages = chunk_pages(*c);
        if (c->real_address != 0) {
            if (ops != nullptr && ops->free_resident_frame != nullptr) {
                ops->free_resident_frame(ops->ctx, c);
            } else {
                (void)FreePagesAllocator::free(c->real_address, chunk_bytes(*c),
                                               /*exact=*/true);
            }
        }
        if (out != nullptr) {
            out->status = ummu_chunk_release_status::released;
            out->released_pages = pages;
        }
        delete c;
        return 0;
    }
    case ummu::chunk_state::swapped: {
        /* 槽编码只在 SWAPPED 状态有效；绝不交给 FPA。
         * fail-closed：还槽失败不 delete 记录、不改字段，返回负 errno 让调用
         * 方保留/放回树并上报；只有还槽成功才删记录。 */
        const uint8_t area = swap_decode_area(c->real_address);
        const uint64_t base_slot = swap_decode_base_slot(c->real_address);
        int rc = 0;
        if (area >= SWAP_MAX_STORAGES) {
            rc = -EINVAL;
        } else if (swap_engine_release_slot_for_area == nullptr) {
            rc = -ENODEV;
        } else {
            rc = swap_engine_release_slot_for_area(area, c->order(), base_slot);
        }
        if (rc != 0) {
            if (out != nullptr) {
                out->status = ummu_chunk_release_status::failed;
                out->released_pages = 0;
            }
            return rc;
        }
        if (out != nullptr) {
            out->status = ummu_chunk_release_status::released;
            out->released_pages = 0;
        }
        delete c;
        return 0;
    }
    case ummu::chunk_state::faulting:
        /* chunk_is_busy 已覆盖；保留防御分支。 */
        if (out != nullptr) out->status = ummu_chunk_release_status::deferred_busy;
        return 0;
    case ummu::chunk_state::borrowed:
        /* 只归还借用记账/删除 alias；绝不释放源帧或槽。 */
        if (ops != nullptr && ops->retire_borrowed != nullptr) {
            ops->retire_borrowed(ops->ctx, c);
        } else if (host != nullptr && host->ops != nullptr &&
                   host->ops->retire_borrowed != nullptr) {
            host->ops->retire_borrowed(host, c);
        } else {
            delete c;
        }
        if (out != nullptr) {
            out->status = ummu_chunk_release_status::released;
            out->released_pages = 0;
        }
        return 0;
    default:
        return -EINVAL;
    }
}

int ummu_chunk_release_wait(content_host_t* host, uint64_t off)
{
    if (host == nullptr) return -EINVAL;
    if (!local_irq_enabled()) return -EAGAIN;

    content_tree* tree = content_host_tree(host);
    for (;;) {
        uint64_t snap = 0;
        {
            spinlock_interrupt_about_guard g(tree->page_wait.lock);
            snap = tree->page_seq;
        }

        bool present = false;
        bool busy = false;
        {
            spinlock_interrupt_about_guard g(host->lock);
            chunk* c = tree->pages.find(off);
            if (c != nullptr) {
                present = true;
                busy = chunk_is_busy(*c);
            }
        }
        if (!present || !busy) return 0;

        /* 序数法：page_seq != snap（状态已变）时不入队直接重查；否则睡到
         * 完成方 content_page_wake_all bump seq + pop。swapoff 成功提交与
         * 失败回滚清 latch 后都必须在锁外 content_page_wake_all（含本树），
         * 否则这里的等待者会丢唤醒。 */
        (void)block_if_equal(&tree->page_wait, &tree->page_seq, snap,
                             task::event_type_t::wait_other);
    }
}
