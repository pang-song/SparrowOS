#include "memory/FreePagesAllocator.h"
#include "memory/all_pages_arr.h"
#include "memory/page_frame_state_mgr.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "panic.h"
#include "log/printk.h"
#include "arch/x86_64/cpuid_intel.h"
#include "log/init_printk.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA：位图池 / BCB 存储访问
#ifdef KERNEL_MODE
#include "memory/kpoolmemmgr.h"
#endif
#ifdef USER_MODE
#include "new"
#include <unistd.h>
#include <stdlib.h>
#endif
namespace {
static uint64_t fpa_get_cpu_count()
{
return logical_processor_count;
}

static void fpa_wrapped_pgs_vfree(void* addr, uint64_t pages)
{
#ifdef KERNEL_MODE
    __wrapped_pgs_vfree(addr, pages);
#endif
#ifdef USER_MODE
    (void)addr;
    size_t bytes = static_cast<size_t>(pages) * 4096;
    void* tmp = malloc(bytes ? bytes : 1);
    (void)tmp;
#endif
}

static void* fpa_wrapped_pgs_valloc(KURD_t* kurd, uint64_t pages, page_state_t state, uint8_t align_log2)
{
#ifdef KERNEL_MODE
    return __wrapped_pgs_valloc(kurd, pages, state, align_log2,
                                "fpa_wrapped_pgs_valloc");
#endif
#ifdef USER_MODE
    (void)state;
    (void)align_log2;
    if (kurd) {
        *kurd = KURD_t();
    }
    size_t bytes = static_cast<size_t>(pages) * 4096;
    void* ptr = malloc(bytes ? bytes : 1);
    if (!ptr && kurd) {
        kurd->result = result_code::FAIL;
        kurd->level = level_code::ERROR;
    }
    return ptr;
#endif
}
}
KURD_t FreePagesAllocator::default_kurd()
{
    return KURD_t(
            0, 0, module_code::MEMORY,
            MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR,
            0, 0, err_domain::CORE_MODULE
        );
}
KURD_t FreePagesAllocator::default_success()
{
    KURD_t kurd = default_kurd();
    kurd.result = result_code::SUCCESS;
    kurd.level = level_code::INFO;
    return kurd;
}
KURD_t FreePagesAllocator::default_retry()
{
    KURD_t kurd = default_kurd();
    kurd.result = result_code::RETRY;
    kurd.level = level_code::INFO;
    return kurd;
}
KURD_t FreePagesAllocator::default_error()
{
    return set_result_fail_and_error_level(default_kurd());
}
KURD_t FreePagesAllocator::default_fatal()
{
    return set_fatal_result_level(default_kurd());
}

uint64_t FreePagesAllocator::BCB_count;
FreePagesAllocator::BuddyControlBlock*FreePagesAllocator::BCBS;
fpa_stats* FreePagesAllocator::statistics_arr;
uint64_t*FreePagesAllocator::processors_preffered_bcb_idx;
namespace {
    struct BCB_plan_entry{
        phyaddr_t base;
        uint8_t order;
    };
    constexpr uint8_t min_bcb_order = 10;//4mb
    // 初始化期定容计划数组的上限（栈上，16B/项）。
    //   cand 收集候选桶、plan 承载策略拆分后的构造计划；超限 fail-closed。
    //   256 项 = 4KB/数组，两个数组 8KB；RSP0 为 32KB，留足余量。
    constexpr uint64_t FPA_MAX_PLAN_ENTRIES = 256;
    uint64_t g_all_avaliable_mem_accumulate = 0;
}
KURD_t FreePagesAllocator::Init(strategy_t strategy)
{
    g_all_avaliable_mem_accumulate = 0;

    KURD_t success(
        result_code::SUCCESS, 0, module_code::MEMORY,
        MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR,
        MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_INIT,
        level_code::INFO, err_domain::CORE_MODULE
    );
    KURD_t fatal = set_fatal_result_level(success);

    // 定容栈数组：不碰 new，计划规模在编译期有界；超限即 FATAL（FPA/INIT 原因码）。
    BCB_plan_entry cand[FPA_MAX_PLAN_ENTRIES];
    BCB_plan_entry plan[FPA_MAX_PLAN_ENTRIES];
    uint64_t cand_count = 0;
    uint64_t plan_count = 0;

    auto fail_capacity = [&](const char* stage, uint64_t need) -> KURD_t {
        fatal.reason =
            MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::init_results::FATAL_REASONS::
                FAIL_PLAN_CAPACITY_EXCEEDED;
        init_printk("[FPA::Init] plan capacity exceeded: stage=%s need=%lu cap=%lu",
                    stage, (unsigned long)need, (unsigned long)FPA_MAX_PLAN_ENTRIES);
        return fatal;
    };

    // ── 数据源：page_frame_state_mgr 全量区间（零分配、零拷贝）──
    // interval_at() 每次从信息包内的 free_segs + phymem_segments 现解析，
    // 不按状态/光标过滤——分桶在整区间上进行，BCB 构造函数会逐页查账本写
    // order-0 叶子位图（允许内部肮脏）。
    const uint64_t iv_count = page_frame_state_mgr::intervals_count_get();
    if (iv_count == 0) {
        return fatal;
    }

    // 放弃 memory_crumbs（空闲碎片设计废弃）：低于 min_bcb_order 的碎片直接丢弃，
    // 不再单独记账。候选集只收 order >= min_bcb_order 的桶。

    init_printk("[FPA::Init] intervals (from page_frame_state_mgr): %lu", (unsigned long)iv_count);
    for (uint64_t i = 0; i < iv_count; ++i) {
        page_frame_state_mgr::interval_view_t iv{};
        if (!page_frame_state_mgr::interval_at(i, &iv))
            return fatal;
        const phyaddr_t seg_base = iv.base;
        const uint64_t  seg_size = iv.numof4kbpgs << 12;
        init_printk("  iv[%lu] base=0x%lx size=0x%lx end=0x%lx",
                    (unsigned long)i, (unsigned long)seg_base,
                    (unsigned long)seg_size, (unsigned long)(seg_base + seg_size));
        g_all_avaliable_mem_accumulate += seg_size;

        uint64_t order_max = 0;
        phyaddr_t base = seg_base;
        if (seg_base != 0) {
            uint64_t tz = __builtin_ctzll(seg_base);
            order_max = (tz > 12) ? (tz - 12) : 0;
        }
        const phyaddr_t end = seg_base + seg_size;

        while (true) {
            uint8_t order = static_cast<uint8_t>(order_max);
            phyaddr_t top = base + (1ull << (order + 12));
            while (top > end) {
                if (order == 0) break;
                --order;
                top = base + (1ull << (order + 12));
            }

            // 分桶：仅准入 order >= min_bcb_order 的桶（碎片直接丢弃）
            if (order >= min_bcb_order) {
                if (cand_count >= FPA_MAX_PLAN_ENTRIES)
                    return fail_capacity("candidate", cand_count + 1);
                cand[cand_count++] = BCB_plan_entry{base, order};
            }

            if (top >= end) {
                break;
            }

            base = top;
            if (base == 0) {
                order_max = 0;
            } else {
                uint64_t tz = __builtin_ctzll(base);
                order_max = (tz > 12) ? (tz - 12) : 0;
            }
        }
    }

    if (cand_count == 0) {
        return fatal;
    }
    init_printk("[FPA::Init] candidates total=%lu cap=%lu",
                (unsigned long)cand_count, (unsigned long)FPA_MAX_PLAN_ENTRIES);

    // strategy 变换：cand → plan（原地数组，不建中间链表）。
    if (strategy.strategy == INIT_STRATEGY_MATCH_THREAD) {
        uint64_t cpu_count = fpa_get_cpu_count();
        if (cpu_count == 0) {
            cpu_count = 1;
        }
        uint64_t per_thread_bytes = g_all_avaliable_mem_accumulate / cpu_count;
        uint8_t thread_fit_order = 0;
        if (per_thread_bytes >= (1ull << 12)) {
            thread_fit_order = static_cast<uint8_t>((63 - __builtin_clzll(per_thread_bytes)) - 12);
        }
        if (thread_fit_order < min_bcb_order) {
            thread_fit_order = min_bcb_order;
        }
        init_printk("[FPA::Init] strategy=MATCH_THREAD cpu=%lu per_thread_bytes=0x%lx thread_fit_order=%lu",
                    (unsigned long)cpu_count, (unsigned long)per_thread_bytes,
                    (unsigned long)thread_fit_order);

        for (uint64_t ci = 0; ci < cand_count; ++ci) {
            const BCB_plan_entry e = cand[ci];
            if (e.order <= thread_fit_order) {
                if (plan_count >= FPA_MAX_PLAN_ENTRIES)
                    return fail_capacity("plan(match_thread)", plan_count + 1);
                plan[plan_count++] = e;
                continue;
            }
            const uint64_t split_count = 1ull << (e.order - thread_fit_order);
            const uint64_t split_size = 1ull << (thread_fit_order + 12);
            for (uint64_t i = 0; i < split_count; ++i) {
                if (plan_count >= FPA_MAX_PLAN_ENTRIES)
                    return fail_capacity("plan(split)", plan_count + 1);
                plan[plan_count++] = BCB_plan_entry{
                    static_cast<phyaddr_t>(e.base + i * split_size),
                    thread_fit_order
                };
            }
        }
    } else {
        init_printk("[FPA::Init] strategy=BEST_ALIGN_FIT (no split)");
        for (uint64_t ci = 0; ci < cand_count; ++ci) {
            if (plan_count >= FPA_MAX_PLAN_ENTRIES)
                return fail_capacity("plan(best_fit)", plan_count + 1);
            plan[plan_count++] = cand[ci];
        }
    }

    init_printk("[FPA::Init] after strategy: plan_count=%lu", (unsigned long)plan_count);
    if (plan_count == 0) {
        return fatal;
    }

    // 原地插入排序：保证 BCBS 数组按 base 单调递增。
    for (uint64_t i = 1; i < plan_count; ++i) {
        BCB_plan_entry key = plan[i];
        uint64_t j = i;
        while (j > 0 && plan[j - 1].base > key.base) {
            plan[j] = plan[j - 1];
            --j;
        }
        plan[j] = key;
    }

    // ── 位图池：Init 自取（不再由 init.elf 预分配穿越）──
    // V5 全布局 = 2·2^N bits / 2^N 页 = 精确 2bit/页（BCB v2 曾上调到 3bit/页，
    // V5 回到 2bit/页）。按最终 plan 精确求和，外加每个 BCB 区 8B 对齐的零头。
    // 必须先于 BCB 构造 early_alloc：构造时逐页查账本，池页才会是非空闲叶子。
    uint64_t bitmap_pool_bytes = 0;
    for (uint64_t i = 0; i < plan_count; ++i) {
        const uint64_t region = (((2ull << plan[i].order) >> 3) + 7) & ~7ULL;
        bitmap_pool_bytes += region;
    }
    const uint64_t bitmap_pool_pages =
        ((bitmap_pool_bytes + 0xFFF) & ~0xFFFULL) >> 12;
    const phyaddr_t bitmap_pool_pa = page_frame_state_mgr::early_alloc(
        bitmap_pool_pages, 12, page_state_t::kernel_persisit);
    if (bitmap_pool_pa == 0) {
        init_printk("[FPA::Init] bitmap pool OOM (%lu bytes)",
                    (unsigned long)bitmap_pool_bytes);
        return fatal;
    }
    const uint64_t bitmap_pool_base = PHYACC_VA(bitmap_pool_pa);
    const uint64_t bitmap_pool_size = bitmap_pool_bytes;
    init_printk("[FPA::Init] bitmap pool: pa=0x%lx va=0x%lx size=0x%lx (2bit/page)",
                (unsigned long)bitmap_pool_pa, (unsigned long)bitmap_pool_base,
                (unsigned long)bitmap_pool_size);

    // BCB 对象存储：同样由 Init 自取物理页（早分配先于构造，账本会把这批页
    // 标成非空闲；若落在某 BCB 管理区间内，构造函数逐页查账本自然写成 0 叶子）。
    // 不走 kpool：此处早于 multi_heap_enable，且大内存机器 plan_count ×
    // sizeof(BCB) 也不适合塞进固定堆。
    {
        const uint64_t bcb_storage_bytes = plan_count * sizeof(BuddyControlBlock);
        const uint64_t bcb_storage_pages = ((bcb_storage_bytes + 0xFFF) & ~0xFFFULL) >> 12;
        const phyaddr_t bcb_storage_pa = page_frame_state_mgr::early_alloc(
            bcb_storage_pages, 12, page_state_t::kernel_persisit);
        if (bcb_storage_pa == 0) {
            init_printk("[FPA::Init] BCB storage OOM (%lu bytes)",
                        (unsigned long)bcb_storage_bytes);
            return fatal;
        }
        BCBS = reinterpret_cast<BuddyControlBlock*>(PHYACC_VA(bcb_storage_pa));
        init_printk("[FPA::Init] BCB storage: pa=0x%lx pages=%lu",
                    (unsigned long)bcb_storage_pa, (unsigned long)bcb_storage_pages);
    }

    // Per-CPU 统计 / 偏好索引：纯数据结构，由 page_frame_state_mgr 分配持久页。
    // 关键次序：必须在 BCB 构造之前完成 early_alloc——构造时按账本快照叶子位图，
    // 之后才分配会让 BCB 误以为这些页仍是 free，从而被二次发出去。
    const uint64_t processor_count = fpa_get_cpu_count();
    if (processor_count == 0) {
        fatal.reason =
            MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::init_results::FATAL_REASONS::
                FAIL_THREAD_COUNT_ZERO;
        return fatal;
    }
    {
        const uint64_t stats_bytes = processor_count * sizeof(fpa_stats);
        const uint64_t stats_pages = ((stats_bytes + 0xFFF) & ~0xFFFULL) >> 12;
        const phyaddr_t stats_pa = page_frame_state_mgr::early_alloc(
            stats_pages, 12, page_state_t::kernel_persisit);
        if (stats_pa == 0) {
            init_printk("[FPA::Init] fpa_stats storage OOM (%lu bytes)",
                        (unsigned long)stats_bytes);
            return fatal;
        }
        statistics_arr = reinterpret_cast<fpa_stats*>(PHYACC_VA(stats_pa));
        __builtin_memset(statistics_arr, 0, stats_bytes);
    }
    {
        const uint64_t pref_bytes = processor_count * sizeof(uint64_t);
        const uint64_t pref_pages = ((pref_bytes + 0xFFF) & ~0xFFFULL) >> 12;
        const phyaddr_t pref_pa = page_frame_state_mgr::early_alloc(
            pref_pages, 12, page_state_t::kernel_persisit);
        if (pref_pa == 0) {
            init_printk("[FPA::Init] preferred bcb idx storage OOM (%lu bytes)",
                        (unsigned long)pref_bytes);
            return fatal;
        }
        processors_preffered_bcb_idx = reinterpret_cast<uint64_t*>(PHYACC_VA(pref_pa));
        ksetmem_64(processors_preffered_bcb_idx, ~0ULL, pref_bytes);
    }

    uint64_t bitmap_cursor = bitmap_pool_base;
    uint64_t bitmap_end = bitmap_pool_base + bitmap_pool_size;

    auto align_up_u64 = [](uint64_t x, uint64_t a) -> uint64_t {
        if (a == 0) return x;
        return (x + (a - 1)) & ~(a - 1);
    };

    uint64_t constructed = 0;
    for (uint64_t pi = 0; pi < plan_count; ++pi) {
        const BCB_plan_entry e = plan[pi];
        // 位图全布局 2·2^N bits（V5：1-bit/节点；见 bcb_handoff.h）
        const uint64_t need_bytes = (2ull << e.order) >> 3;
        uint64_t alloc_base = align_up_u64(bitmap_cursor, 8);

        bool enough_bitmap = false;
        if (need_bytes == 0) {
            enough_bitmap = true;
        } else if (alloc_base <= bitmap_end && need_bytes <= (bitmap_end - alloc_base)) {
            enough_bitmap = true;
        }

        if (!enough_bitmap) {
            init_printk("[FPA::Init] skip BCB(base=0x%lx, order=%lu) bitmap bytes need=%lu remain=%lu",
                        (unsigned long)e.base, (unsigned long)e.order,
                        (unsigned long)need_bytes,
                        (unsigned long)((alloc_base <= bitmap_end) ? (bitmap_end - alloc_base) : 0));
            continue;
        }

        // 3-arg 构造：内部依据 page_frame_state_mgr 逐页写 order-0 叶子位图（脏叶子允许）
        // + inherit_init（幼年态 + free_count[0]） + fold_up_from_leaves（直接成年）。
        new (BCBS + constructed) BuddyControlBlock(e.base, alloc_base, e.order);
        ++constructed;
        bitmap_cursor = alloc_base + need_bytes;
    }

    BCB_count = constructed;
    if (BCB_count == 0) {
        init_printk("[FPA::Init] no BCB constructed due to bitmap pool shortage");
        return fatal;
    }

    uint64_t bcb_total_span = 0;
    init_printk("[FPA::Init] BCB count=%lu", (unsigned long)BCB_count);
    for (uint64_t bcb_i = 0; bcb_i < BCB_count; bcb_i++) {
        BuddyControlBlock& b = BCBS[bcb_i];
        uint8_t  order = b.get_max_order();
        uint64_t span = (order < 52) ? (1ULL << (order + 12)) : 0;
        phyaddr_t end  = (span > 0) ? (b.get_base() + span - 1) : b.get_base();
        bcb_total_span += span;
        init_printk("  BCB[%lu] base=0x%lx order=%lu (0x%lxbytes) end=0x%lx",
                    (unsigned long)bcb_i, (unsigned long)b.get_base(),
                    (unsigned long)order, (unsigned long)(1ULL << (order + 12)),
                    (unsigned long)end);
    }
    init_printk("[FPA::Init] summary: BCB total span=0x%lx available=0x%lx waste=0x%lx",
                (unsigned long)bcb_total_span, (unsigned long)g_all_avaliable_mem_accumulate,
                (unsigned long)(g_all_avaliable_mem_accumulate > bcb_total_span
                                    ? (g_all_avaliable_mem_accumulate - bcb_total_span) : 0));

    page_frame_state_mgr::early_alloc_close();
    return success;
}
uint8_t size_to_order(uint64_t size)
{
    if (size == 0) {
        return 0;
    }
    
    // 计算需要多少个4KB页面（向上取整）
    uint64_t numof_4kbpgs = (size + 4095) / 4096;
    
    // 使用匿名函数计算向上取整的2的幂
    auto next_pow2 = [](uint64_t n) -> uint64_t {
        n--;
        n |= n >> 1;
        n |= n >> 2;
        n |= n >> 4;
        n |= n >> 8;
        n |= n >> 16;
        n |= n >> 32;
        n++;
        return n;
    };
    
    // 将页面数向上取整到2的幂
    uint64_t np2 = next_pow2(numof_4kbpgs);
    
    // 用__builtin_clzll取log2
    // 注意：np2 保证是2的幂且不为0
    return 63 - __builtin_clzll(np2);
}

phyaddr_t FreePagesAllocator::alloc
    (   
    uint64_t size, 
    buddy_alloc_params params,
    page_state_t interval_type,
    KURD_t&kurd
)
{
    constexpr uint16_t try_fail_max = 0x40;
    uint16_t retry_rounds = 0;

    KURD_t success = default_success();
    KURD_t fail = default_error();
    KURD_t retry = default_retry();

    success.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_ALLOC;
    fail.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_ALLOC;
    retry.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_ALLOC;

    using namespace MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::alloc_results;

    uint64_t processor_count = fpa_get_cpu_count();
    if (processor_count == 0) {
        processor_count = 1;
    }
    uint64_t pid = fast_get_processor_id();
    if (pid >= processor_count) {
        pid = pid % processor_count;
    }
    fpa_stats* stat_ptr = (statistics_arr != nullptr) ? &statistics_arr[pid] : nullptr;
    uint64_t* preferred_idx_ptr = (processors_preffered_bcb_idx != nullptr) ? &processors_preffered_bcb_idx[pid] : nullptr;
    uint64_t scan_this_alloc = 0;

    auto finalize_stats = [&]() {
        if (!stat_ptr) {
            return;
        }
        stat_ptr->bcb_scan_total += scan_this_alloc;
        if (scan_this_alloc > stat_ptr->bcb_scan_max) {
            stat_ptr->bcb_scan_max = scan_this_alloc;
        }
    };

    if (size == 0) {
        kurd = fail;
        kurd.reason = FAIL_REASONS::FAIL_REASON_CODE_INVALID_SIZE;
        if (stat_ptr) {
            stat_ptr->alloc_fail++;
        }
        finalize_stats();
        return INVALID_ALLOC_BASE;
    }
    if (params.numa != 0) {
        kurd = fail;
        kurd.reason = FAIL_REASONS::FAIL_REASON_CODE_NUMA_NOT_SUPPORTED;
        if (stat_ptr) {
            stat_ptr->alloc_fail++;
        }
        finalize_stats();
        return INVALID_ALLOC_BASE;
    }
    if (BCBS == nullptr || BCB_count == 0) {
        kurd = fail;
        kurd.reason = FAIL_REASONS::FAIL_REASON_CODE_NO_AVALIABLE_BCB;
        if (stat_ptr) {
            stat_ptr->alloc_fail++;
        }
        finalize_stats();
        return INVALID_ALLOC_BASE;
    }
    if (stat_ptr) {
        stat_ptr->alloc_count++;
    }

    const uint8_t need_order = size_to_order(size);
    const uint64_t page_count = (size + 4095) >> 12;
    uint8_t* permanant_fail_map = reinterpret_cast<uint8_t*>(__builtin_alloca(BCB_count));
    ksetmem_8(permanant_fail_map, 0, BCB_count);
    uint64_t permanent_fail_count = 0;
    bool saw_busy_candidate = false;

    auto make_session_level_permenant_fail = [&](uint64_t idx) {
        if (!permanant_fail_map[idx]) {
            permanant_fail_map[idx] = 1;
            ++permanent_fail_count;
        }
    };
    auto attempt_one_bcb = [&](uint64_t idx) -> phyaddr_t {
        if (idx >= BCB_count || permanant_fail_map[idx]) {
            return INVALID_ALLOC_BASE;
        }

        ++scan_this_alloc;
        BuddyControlBlock& bcb = BCBS[idx];

        // must_down_4gb 时跳过 BCB 范围超出 4GB 的
        if (params.must_down_4gb) {
            const uint64_t bcb_base = bcb.get_base();
            const uint64_t bcb_span = 1ULL << (bcb.get_max_order() + 12);
            if (bcb_base + bcb_span > 0x100000000ULL) {
                make_session_level_permenant_fail(idx);
                return INVALID_ALLOC_BASE;
            }
        }

        if (!bcb.can_alloc(need_order)) {
            make_session_level_permenant_fail(idx);
            return INVALID_ALLOC_BASE;
        }

        { spintrylock_try_guard _g(&bcb.lock);
        if (!_g.is_locked()) {
            saw_busy_candidate = true;
            if (stat_ptr) {
                stat_ptr->lock_try_fail++;
            }
            return INVALID_ALLOC_BASE;
        }

        phyaddr_t alloc_base = params.exact_alloc
                                   ? bcb.allocate_exact_pages(size, kurd, params.align_log2)
                                   : bcb.allocate_buddy_way(size, kurd, params.align_log2);
        if (error_kurd(kurd)) {
            make_session_level_permenant_fail(idx);
            return INVALID_ALLOC_BASE;
        }

        // 账本同步：idx_base_* 直写（O(1)，免区间二分）。pages_arr_base_idx 为 BCB
        // 页基址在 pages_arr 中的下标，offset_pages = 本 BCB 内页偏移。
        {
            const uint64_t offset_pages = (alloc_base - bcb.get_base()) >> 12;
            const uint64_t base_idx     = bcb.get_pages_arr_base_idx();
            if (base_idx == ~0ULL) {
                make_session_level_permenant_fail(idx);
                kurd = fail;
                return INVALID_ALLOC_BASE;
            }
            if (page_frame_state_mgr::idx_base_state_set(base_idx + offset_pages,
                                                         page_count, interval_type) != 0) {
                if (params.exact_alloc) {
                    (void)bcb.free_exact_pages(alloc_base, size);
                } else {
                    (void)bcb.free_buddy_way(alloc_base, size);
                }
                make_session_level_permenant_fail(idx);
                kurd = fail;
                return INVALID_ALLOC_BASE;
            }
        }

        if (preferred_idx_ptr) {
            *preferred_idx_ptr = idx;
        }
        kurd = success;
        finalize_stats();
        return alloc_base;
        }
    };

    while (true) {
        saw_busy_candidate = false;

        if (preferred_idx_ptr) {
            const uint64_t preferred_idx = *preferred_idx_ptr;
            if (preferred_idx < BCB_count && !permanant_fail_map[preferred_idx]) {
                phyaddr_t hit = attempt_one_bcb(preferred_idx);
                if (hit != INVALID_ALLOC_BASE) {
                    return hit;
                }
            }
        }

        for (uint64_t i = 0; i < BCB_count; ++i) {
            if (permanant_fail_map[i]) {
                continue;
            }
            if (preferred_idx_ptr && *preferred_idx_ptr < BCB_count && i == *preferred_idx_ptr) {
                continue;
            }
            phyaddr_t hit = attempt_one_bcb(i);
            if (hit != INVALID_ALLOC_BASE) {
                return hit;
            }
        }

        if (permanent_fail_count >= BCB_count) {
            kurd = fail;
            kurd.reason = FAIL_REASONS::FAIL_REASON_CODE_NO_AVALIABLE_BCB;
            if (stat_ptr) {
                stat_ptr->alloc_fail++;
            }
            finalize_stats();
            return INVALID_ALLOC_BASE;
        }

        if (params.try_lock_always_try) {
            continue;
        }

        if (saw_busy_candidate && retry_rounds < try_fail_max) {
            ++retry_rounds;
            continue;
        }

        if (saw_busy_candidate) {
            kurd = retry;
            kurd.reason = RETRY_REASONS::RETRY_REASON_CODE_TIME_OUT;
            if (stat_ptr) {
                stat_ptr->alloc_fail++;
            }
            finalize_stats();
            return INVALID_ALLOC_BASE;
        }

        kurd = retry;
        kurd.reason = RETRY_REASONS::RETRY_REASON_CODE_TIME_OUT;
        if (stat_ptr) {
            stat_ptr->alloc_fail++;
        }
        finalize_stats();
        return INVALID_ALLOC_BASE;
    }
}
KURD_t FreePagesAllocator::free(phyaddr_t base, uint64_t size, bool exact)
{
    KURD_t success = default_success();
    KURD_t fail = default_error();

    success.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_FREE;
    fail.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_FREE;

    using namespace MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::free_results;
    auto make_not_belong = [&]() -> KURD_t {
        KURD_t r = fail;
        r.reason = FAIL_REASONS::FAIL_REASON_CODE_BASE_NOT_BELONG;
        return r;
    };

    if (size == 0) {
        return make_not_belong();
    }
    if (BCBS == nullptr || BCB_count == 0) {
        return make_not_belong();
    }

    // BCBS 按 base 单调递增：先二分找最后一个 base <= addr 的 BCB。
    uint64_t lo = 0;
    uint64_t hi = BCB_count;
    while (lo < hi) {
        uint64_t mid = lo + ((hi - lo) >> 1);
        phyaddr_t mid_base = BCBS[mid].get_base();
        if (mid_base <= base) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return make_not_belong();
    }
    const uint64_t bcb_idx = lo - 1;
    BuddyControlBlock& bcb = BCBS[bcb_idx];

    const phyaddr_t bcb_base = bcb.get_base();
    const uint8_t bcb_order = bcb.get_max_order();
    const uint64_t bcb_span = (bcb_order < 52) ? (1ULL << (bcb_order + 12)) : 0;
    if (bcb_span == 0) {
        return make_not_belong();
    }
    if (base < bcb_base || base >= (bcb_base + bcb_span)) {
        return make_not_belong();
    }

    { spintrylock_spin_guard _g(bcb.lock);
    KURD_t bcb_kurd = exact ? bcb.free_exact_pages(base, size)
                            : bcb.free_buddy_way(base, size);
    if (error_kurd(bcb_kurd)) {
        return bcb_kurd;
    }
    }

    // 账本归还：idx_base_* 直写翻回 free（O(1)，免区间二分）
    {
        const uint64_t offset_pages = (base - bcb_base) >> 12;
        const uint64_t base_idx     = bcb.get_pages_arr_base_idx();
        if (base_idx == ~0ULL) {
            return make_not_belong();
        }
        if (page_frame_state_mgr::idx_base_state_set(base_idx + offset_pages,
                                                     (size + 4095) >> 12,
                                                     page_state_t::free) != 0) {
            return make_not_belong();
        }
    }

    uint64_t cpu_count = fpa_get_cpu_count();
    if (cpu_count == 0) {
        cpu_count = 1;
    }
    uint64_t pid = fast_get_processor_id();
    if (pid >= cpu_count) {
        pid %= cpu_count;
    }
    if (statistics_arr != nullptr) {
        statistics_arr[pid].free_count++;
    }
    return success;
}
// 归还「预先占用」的连续物理页区间（initramfs 等 init 时代登记页）。
// 设计要点：
//   1) 与 free(base,size,exact) 不同：initramfs 既不是 buddy 整块分配也不是
//      exact 前缀分解的产物，而是被 BCB 构造函数按账本状态继承为"全 0 叶子"
//      的线性占用区；size/起始地址均不保证 2^k 对齐。
//   2) 先全量预检（跨 BCB 同样先全部验证）再修改：账本每页必须 == expected_state，
//      且每段按最大对齐 2^k 块分解后每块均可归还（无 FREE 节点/祖先）。
//   3) 修改阶段：BCB 锁内 free_range_pages 逐块 order_return；出锁后按
//      idx_base_state_set 把账本翻 free（与 free() 同口径）。成功后统计
//      free_count++、preferred BCB 指向最后一段。
//   4) 调用前提：boot 期单线程（B4 位于 kernel_start 早期，AP 未启、IF=0）；
//      若未来运行期并发使用需额外全局串行化。
KURD_t FreePagesAllocator::free_range(phyaddr_t base, uint64_t size,
                                      page_state_t expected_state)
{
    KURD_t success = default_success();
    KURD_t fail = default_error();
    success.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_FREE;
    fail.event_code = MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::EVENT_CODE_FREE;

    using namespace MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR::free_results;
    auto make_bad_range = [&]() -> KURD_t {
        KURD_t r = fail;
        r.reason = FAIL_REASONS::FAIL_REASON_CODE_BASE_NOT_BELONG;
        return r;
    };

    if (size == 0 || (base & 0xFFF) != 0 || (size & 0xFFF) != 0) {
        init_printk("[FPA] free_range rejected: bad base=0x%lx size=0x%lx "
                    "(need 4K aligned, nonzero)\n",
                    (unsigned long)base, (unsigned long)size);
        return make_bad_range();
    }
    if (BCBS == nullptr || BCB_count == 0) return make_bad_range();
    const phyaddr_t end = base + size;
    if (end < base) {
        init_printk("[FPA] free_range rejected: overflow base=0x%lx size=0x%lx\n",
                    (unsigned long)base, (unsigned long)size);
        return make_bad_range();
    }

    // 二分找包含 addr 的 BCB：最后一个 base <= addr。
    auto locate_bcb = [&](phyaddr_t addr, uint64_t* out_idx,
                          phyaddr_t* out_base, uint64_t* out_span) -> bool {
        uint64_t lo = 0, hi = BCB_count;
        while (lo < hi) {
            uint64_t mid = lo + ((hi - lo) >> 1);
            if (BCBS[mid].get_base() <= addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo == 0) return false;
        const uint64_t idx = lo - 1;
        BuddyControlBlock& b = BCBS[idx];
        const phyaddr_t bbase = b.get_base();
        const uint8_t order = b.get_max_order();
        if (order >= 52) return false;
        const uint64_t span = 1ull << (order + 12);
        if (addr < bbase || addr - bbase >= span) return false;
        *out_idx = idx; *out_base = bbase; *out_span = span;
        return true;
    };

    // ── Pass 1：全量预检（账本状态 + BCB 树内全占用），不做任何修改 ──
    {
        phyaddr_t cur = base;
        while (cur < end) {
            uint64_t idx = 0; phyaddr_t bbase = 0; uint64_t span = 0;
            if (!locate_bcb(cur, &idx, &bbase, &span)) {
                init_printk("[FPA] free_range precheck: no BCB covers pa=0x%lx "
                            "(range base=0x%lx len=0x%lx)\n",
                            (unsigned long)cur, (unsigned long)base,
                            (unsigned long)size);
                return make_bad_range();
            }
            const phyaddr_t piece_hi =
                (end < bbase + span) ? end : (bbase + span);
            const uint64_t piece_len = piece_hi - cur;
            BuddyControlBlock& bcb = BCBS[idx];
            const uint64_t base_idx = bcb.get_pages_arr_base_idx();
            if (base_idx == ~0ULL) {
                init_printk("[FPA] free_range precheck: BCB[%lu] pages_arr_base_idx invalid\n",
                            (unsigned long)idx);
                return make_bad_range();
            }
            const uint64_t offset_pages = (cur - bbase) >> 12;
            const uint64_t pages = piece_len >> 12;
            if (!page_frame_state_mgr::idx_base_kind_check(
                    base_idx + offset_pages, pages, expected_state)) {
                // 打印具体第一处不符页（期望/实际/失败原因），不静默泄漏。
                phyaddr_t bad_pa = cur;
                bool found_bad = false;
                uint32_t actual = 0xFFFFFFFFu;
                for (uint64_t p = 0; p < pages; ++p) {
                    page_state_t st{};
                    if (page_frame_state_mgr::idx_base_state_query(
                            base_idx + offset_pages + p, &st) != 0) {
                        bad_pa = cur + (p << 12);
                        found_bad = true;
                        break;
                    }
                    if (st != expected_state) {
                        bad_pa = cur + (p << 12);
                        actual = static_cast<uint32_t>(st);
                        found_bad = true;
                        break;
                    }
                }
                init_printk("[FPA] free_range precheck: ledger state mismatch "
                            "base=0x%lx len=0x%lx expected=%u actual=%u at_pa=0x%lx%s\n",
                            (unsigned long)base, (unsigned long)size,
                            (unsigned)expected_state,
                            (unsigned)actual, (unsigned long)bad_pa,
                            found_bad ? "" : " (range/idx invalid)");
                return make_bad_range();
            }
            {
                spintrylock_spin_guard _g(bcb.lock);
                if (!bcb.range_all_occupied_no_lock(cur, piece_len)) {
                    init_printk("[FPA] free_range precheck: BCB[%lu] range not "
                                "fully occupied: pa=0x%lx len=0x%lx\n",
                                (unsigned long)idx, (unsigned long)cur,
                                (unsigned long)piece_len);
                    return make_bad_range();
                }
            }
            cur = piece_hi;
        }
    }

    // ── Pass 2：逐段提交（BCB 锁内归还 → 出锁账本翻 free） ──
    uint64_t last_bcb_idx = 0;
    {
        phyaddr_t cur = base;
        while (cur < end) {
            uint64_t idx = 0; phyaddr_t bbase = 0; uint64_t span = 0;
            if (!locate_bcb(cur, &idx, &bbase, &span)) return make_bad_range();
            const phyaddr_t piece_hi =
                (end < bbase + span) ? end : (bbase + span);
            const uint64_t piece_len = piece_hi - cur;
            BuddyControlBlock& bcb = BCBS[idx];
            KURD_t bcb_kurd{};
            {
                spintrylock_spin_guard _g(bcb.lock);
                bcb_kurd = bcb.free_range_pages(cur, piece_len);
                if (error_kurd(bcb_kurd)) {
                    init_printk("[FPA] free_range failed: BCB[%lu] free_range_pages "
                                "pa=0x%lx len=0x%lx kurd=0x%lx\n",
                                (unsigned long)idx, (unsigned long)cur,
                                (unsigned long)piece_len,
                                (unsigned long)kurd_get_raw(bcb_kurd));
                    return bcb_kurd;
                }
            }
            const uint64_t base_idx = bcb.get_pages_arr_base_idx();
            const uint64_t offset_pages = (cur - bbase) >> 12;
            const uint64_t pages = piece_len >> 12;
            if (base_idx == ~0ULL ||
                page_frame_state_mgr::idx_base_state_set(
                    base_idx + offset_pages, pages, page_state_t::free) != 0) {
                init_printk("[FPA] free_range ledger update failed: pa=0x%lx len=0x%lx\n",
                            (unsigned long)cur, (unsigned long)piece_len);
                return make_bad_range();
            }
            last_bcb_idx = idx;
            cur = piece_hi;
        }
    }

    if (processors_preffered_bcb_idx != nullptr) {
        uint64_t cpu_count = fpa_get_cpu_count();
        if (cpu_count == 0) cpu_count = 1;
        uint64_t pid = fast_get_processor_id();
        if (pid >= cpu_count) pid %= cpu_count;
        processors_preffered_bcb_idx[pid] = last_bcb_idx;
    }
    uint64_t cpu_count = fpa_get_cpu_count();
    if (cpu_count == 0) cpu_count = 1;
    uint64_t pid = fast_get_processor_id();
    if (pid >= cpu_count) pid %= cpu_count;
    if (statistics_arr != nullptr) statistics_arr[pid].free_count++;
    return success;
}

fpa_stats FreePagesAllocator::get_fpa_stats()
{
    return get_fpa_stats(fast_get_processor_id());
}

// 总 FPA 预算（匿名 namespace 里 g_all_avaliable_mem_accumulate 的对外窗口）。
uint64_t FreePagesAllocator::get_total_budget_bytes()
{
    return g_all_avaliable_mem_accumulate;
}

// 当前空闲字节数。只读、无锁：调用方必须保证此刻没有别的核在并发分配
// （启动期水位线判定就是这个场景）。跑起来之后多核并发下这个值没有意义。
uint64_t FreePagesAllocator::get_free_bytes()
{
    uint64_t bytes = 0;
    for (uint64_t i = 0; i < BCB_count; ++i)
        bytes += BCBS[i].free_bytes();
    return bytes;
}

fpa_stats FreePagesAllocator::get_fpa_stats(uint64_t pid)
{
    return statistics_arr[pid];
}

fpa_stats FreePagesAllocator::get_fpa_stats_all()
{
    fpa_stats total = {};
    uint64_t processor_count = 1;
        processor_count = fpa_get_cpu_count();
        if (processor_count == 0) {
            processor_count = 1;
        }
    

    for (uint64_t pid = 0; pid < processor_count; ++pid) {
        const fpa_stats& current = statistics_arr[pid];
        total.alloc_count += current.alloc_count;
        if (total.bcb_scan_max < current.bcb_scan_max) {
            total.bcb_scan_max = current.bcb_scan_max;
        }
        total.bcb_scan_total += current.bcb_scan_total;
        total.alloc_fail += current.alloc_fail;
        total.lock_try_fail += current.lock_try_fail;
        total.free_count += current.free_count;
    }
    return total;
}

