#include "memory/vm_stat.h"
#include "memory/FreePagesAllocator.h"

namespace {

/* 只读诊断计数器：不建全局 C++ 构造，全部 BSS 常量初始化清零。 */
struct vm_stat_counters {
    uint64_t swap_total_pages;
    uint64_t swap_free_pages;
    uint64_t cached_pages;
    uint64_t dirty_pages;
    uint64_t writeback_pages;
    uint64_t pswpin_pages;
    uint64_t pswpout_pages;
    uint64_t kswapd_steal_pages;
};

vm_stat_counters g_stat = {};

inline void atomic_add(uint64_t* p, uint64_t n)
{
    if (n != 0) __atomic_add_fetch(p, n, __ATOMIC_ACQ_REL);
}

/* 饱和减：计数只应成对；异常路径保底不把无符号计数器翻成天文数字。 */
inline void atomic_sub(uint64_t* p, uint64_t n)
{
    if (n == 0) return;
    uint64_t cur = __atomic_load_n(p, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint64_t next = (cur > n) ? (cur - n) : 0;
        if (__atomic_compare_exchange_n(p, &cur, next, false,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

inline uint64_t atomic_get(const uint64_t* p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

inline uint64_t pages_to_bytes(uint64_t pages)
{
    return pages << 12;
}

} // namespace

void vm_stat_snapshot_read(struct vm_stat_snapshot* out)
{
    if (out == nullptr) return;
    struct vm_stat_snapshot s{};

    s.mem_total_pages = FreePagesAllocator::get_total_pages();
    s.mem_free_pages = FreePagesAllocator::get_free_pages();
    s.mem_available_pages = s.mem_free_pages; /* 尚无 reclaimable 估算 */
    s.swap_total_pages = atomic_get(&g_stat.swap_total_pages);
    s.swap_free_pages = atomic_get(&g_stat.swap_free_pages);
    s.swap_cached_pages = 0; /* 换入即还槽：恒 0 */
    s.cached_pages = atomic_get(&g_stat.cached_pages);
    s.dirty_pages = atomic_get(&g_stat.dirty_pages);
    s.writeback_pages = atomic_get(&g_stat.writeback_pages);
    s.pswpin_pages = atomic_get(&g_stat.pswpin_pages);
    s.pswpout_pages = atomic_get(&g_stat.pswpout_pages);
    s.kswapd_steal_pages = atomic_get(&g_stat.kswapd_steal_pages);

    s.mem_total_bytes = pages_to_bytes(s.mem_total_pages);
    s.mem_free_bytes = pages_to_bytes(s.mem_free_pages);
    s.mem_available_bytes = pages_to_bytes(s.mem_available_pages);
    s.swap_total_bytes = pages_to_bytes(s.swap_total_pages);
    s.swap_free_bytes = pages_to_bytes(s.swap_free_pages);
    s.swap_cached_bytes = 0;
    s.cached_bytes = pages_to_bytes(s.cached_pages);
    s.dirty_bytes = pages_to_bytes(s.dirty_pages);
    s.writeback_bytes = pages_to_bytes(s.writeback_pages);
    *out = s;
}

void vm_stat_swap_total_add(uint64_t pages)
{
    atomic_add(&g_stat.swap_total_pages, pages);
}
void vm_stat_swap_total_sub(uint64_t pages)
{
    atomic_sub(&g_stat.swap_total_pages, pages);
}
void vm_stat_swap_free_add(uint64_t pages)
{
    atomic_add(&g_stat.swap_free_pages, pages);
}
void vm_stat_swap_free_sub(uint64_t pages)
{
    atomic_sub(&g_stat.swap_free_pages, pages);
}
void vm_stat_cached_add(uint64_t pages)
{
    atomic_add(&g_stat.cached_pages, pages);
}
void vm_stat_cached_sub(uint64_t pages)
{
    atomic_sub(&g_stat.cached_pages, pages);
}
void vm_stat_dirty_add(uint64_t pages)
{
    atomic_add(&g_stat.dirty_pages, pages);
}
void vm_stat_dirty_sub(uint64_t pages)
{
    atomic_sub(&g_stat.dirty_pages, pages);
}
void vm_stat_writeback_add(uint64_t pages)
{
    atomic_add(&g_stat.writeback_pages, pages);
}
void vm_stat_writeback_sub(uint64_t pages)
{
    atomic_sub(&g_stat.writeback_pages, pages);
}
void vm_stat_pswpin_add(uint64_t pages)
{
    atomic_add(&g_stat.pswpin_pages, pages);
}
void vm_stat_pswpout_add(uint64_t pages)
{
    atomic_add(&g_stat.pswpout_pages, pages);
}
void vm_stat_kswapd_steal_add(uint64_t pages)
{
    atomic_add(&g_stat.kswapd_steal_pages, pages);
}

void vm_stat_reset_for_test()
{
    __atomic_store_n(&g_stat.swap_total_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.swap_free_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.cached_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.dirty_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.writeback_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.pswpin_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.pswpout_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_stat.kswapd_steal_pages, 0ull, __ATOMIC_RELEASE);
}
