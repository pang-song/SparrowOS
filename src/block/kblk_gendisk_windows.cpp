/**
 * kblk_gendisk_windows.cpp — gendisk 数据占用区间登记树（R7.3）
 *
 * 零分配侵入红黑树：登记项由调用方提供（节点嵌在项中），本层只做
 * 半开区间 [start, start+nr) 的查重/插入/摘除。**只查重叠，不合并区间**
 * （不同 claim 的归属与生命周期不同，相邻也不合并）。
 * 锁：gendisk::window_lock（spinlock + irq-save guard，叶锁）：只护树根/
 * 节点/旋转与重叠遍历；不调 kblk、不分配、不睡眠、不与其它锁嵌套。
 */
#include "block_device.hpp"

#include <cerrno>
#include "abi/base_types.h"

namespace kblk {

namespace {

/* 调用方持 window_lock。start+nr 溢出视为非法参数。 */
bool range_ok(u64 start, u64 nr, u64* out_end)
{
    if (nr == 0) return false;
    if (start > UINT64_MAX - nr) return false;
    if (out_end != nullptr) *out_end = start + nr;
    return true;
}

/* 查找与 [start, start+nr) 相交的已登记项；持 window_lock。树按 start_lba
 * 唯一排序且现存区间互不相交。 */
gendisk_window_reg* find_overlap_locked(gendisk_window_tree_t& tree,
                                        u64 start, u64 nr)
{
    const u64 end = start + nr;
    gendisk_window_reg probe{};
    probe.start_lba = start;

    gendisk_window_reg* ge = tree.lower_bound(probe); /* 首个 start >= probe.start */
    if (ge != nullptr) {
        gendisk_window_reg* prev = tree.prev(*ge);
        if (prev != nullptr &&
            prev->start_lba + prev->nr_lbas > start &&
            prev->start_lba < end) {
            return prev;
        }
        if (ge->start_lba < end && ge->start_lba + ge->nr_lbas > start) {
            return ge;
        }
        return nullptr;
    }
    gendisk_window_reg* last = tree.last();
    if (last != nullptr &&
        last->start_lba + last->nr_lbas > start &&
        last->start_lba < end) {
        return last;
    }
    return nullptr;
}

int overlap_errno(const gendisk_window_reg& hit, u64 start, u64 nr)
{
    if (hit.start_lba == start && hit.nr_lbas == nr) return -EEXIST;
    return -EBUSY;
}

} // namespace

int gendisk::window_check(u64 start_lba, u64 nr_lbas)
{
    u64 end = 0;
    if (!range_ok(start_lba, nr_lbas, &end)) return -EINVAL;
    (void)end;
    spinlock_interrupt_about_guard g(window_lock);
    gendisk_window_reg* hit = find_overlap_locked(windows_, start_lba, nr_lbas);
    if (hit == nullptr) return 0;
    return overlap_errno(*hit, start_lba, nr_lbas);
}

bool gendisk::window_overlaps(u64 start_lba, u64 nr_lbas)
{
    if (!range_ok(start_lba, nr_lbas, nullptr)) return false;
    spinlock_interrupt_about_guard g(window_lock);
    return find_overlap_locked(windows_, start_lba, nr_lbas) != nullptr;
}

int gendisk::window_register(gendisk_window_reg& reg)
{
    if (!range_ok(reg.start_lba, reg.nr_lbas, nullptr)) return -EINVAL;
    spinlock_interrupt_about_guard g(window_lock);
    if (reg.node.queued) return -EINVAL;   /* 同一节点不能挂两棵树 */
    gendisk_window_reg* hit =
        find_overlap_locked(windows_, reg.start_lba, reg.nr_lbas);
    if (hit != nullptr) return overlap_errno(*hit, reg.start_lba, reg.nr_lbas);
    if (!windows_.insert(reg)) return -EEXIST;
    return 0;
}

int gendisk::window_unregister(gendisk_window_reg& reg)
{
    if (!range_ok(reg.start_lba, reg.nr_lbas, nullptr)) return -EINVAL;
    spinlock_interrupt_about_guard g(window_lock);
    if (!windows_.erase(reg)) return -EINVAL;
    return 0;
}

u32 gendisk::window_count()
{
    spinlock_interrupt_about_guard g(window_lock);
    return static_cast<u32>(windows_.size());
}

} // namespace kblk
