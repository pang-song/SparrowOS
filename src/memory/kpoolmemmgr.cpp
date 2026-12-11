#include "memory/memory_base.h"
#include "util/OS_utils.h"
#include "abi/os_error_definitions.h"
#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "memory/kpoolmemmgr.h"
#include "memory/kemalloc/kemalloc.h"
#include <new>          /* placement new：HCB 数组就地构造 */
#ifdef TEST_MODE
#include <sys/mman.h>
#include <cstring>
#endif
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA（纯 RAM 走主窗口直映射）
#include "arch/x86_64/mem_init.h"               // Kspace_phyaddr_access_window
#include "firmware/ACPI_APIC.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "memory/FreePagesAllocator.h"
#include "util/OS_utils.h"
#include "ktime.h"          // ktime::get_microsecond_stamp：冷堆回收时间戳
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include <cstring>

static inline uint64_t kpool_now_us() { return ktime::get_microsecond_stamp(); }

// ════════════════════════════════════════════════════════════════
// kpoolmemmgr_t — HCB_v2.1 全局堆管理器 (flat bitmap)
//
// 只有 multi_heap_enable() 之后才有堆可用（链接堆已删除）；任何更早的
// new/delete 都会以 REASON_CODE_HEAP_NOT_ONLINE 失败（operator new → panic）。
// ════════════════════════════════════════════════════════════════

// 静态成员定义
bool    kpoolmemmgr_t::is_muli_heap_enabled = false;
kpoolmemmgr_t::HCB_v2* kpoolmemmgr_t::HCB_ARRAY = nullptr;
uint16_t* kpoolmemmgr_t::heap_pbase_idx = nullptr;
uint64_t  kpoolmemmgr_t::heap_pbase_idx_entries = 0;

kpoolmemmgr_t::HCB_v2* kpoolmemmgr_t::find_hcb_by_address(void* ptr)
{
    if (!HCB_ARRAY || heap_pbase_idx == nullptr || heap_pbase_idx_entries == 0)
        return nullptr;

    const uint64_t uptr = (uint64_t)ptr;
    if (uptr < main_window_vbase)
        return nullptr;

    // 堆数据块恒为 2MB 对齐、2MB 大小：由窗口 VA 反推候选物理块基址，
    // 再用 pbase→idx 平索引表取 HCB。
    const uint64_t pbase = (uptr - main_window_vbase) & ~((uint64_t)HCB_DEFAULT_SIZE - 1);
    const uint16_t v = pbase_idx_lookup(pbase);
    if (v == 0)
        return nullptr;

    HCB_v2* hcb = &HCB_ARRAY[(uint32_t)(v - 1)];
    if (!hcb->valid || !hcb->is_addr_belong(ptr))
        return nullptr;
    return hcb;
}

// ── pbase→idx 平索引表 ────────────────────────────────────────────
uint16_t kpoolmemmgr_t::pbase_idx_lookup(phyaddr_t pbase)
{
    const uint64_t ei = pbase >> 21;
    if (ei >= heap_pbase_idx_entries)
        return 0;
    return __atomic_load_n(&heap_pbase_idx[ei], __ATOMIC_ACQUIRE);
}

void kpoolmemmgr_t::pbase_idx_insert(phyaddr_t pbase, uint32_t idx)
{
    const uint64_t ei = pbase >> 21;
    if (ei >= heap_pbase_idx_entries)
        return;
    __atomic_store_n(&heap_pbase_idx[ei], (uint16_t)(idx + 1), __ATOMIC_RELEASE);
}

void kpoolmemmgr_t::pbase_idx_remove(phyaddr_t pbase)
{
    const uint64_t ei = pbase >> 21;
    if (ei >= heap_pbase_idx_entries)
        return;
    __atomic_store_n(&heap_pbase_idx[ei], (uint16_t)0, __ATOMIC_RELEASE);
}

KURD_t kpoolmemmgr_t::default_kurd()
{
    return KURD_t(0,0,module_code::MEMORY,MEMMODULE_LOCATIONS::LOCATION_CODE_KPOOLMEMMGR,0,0,err_domain::CORE_MODULE);
}
KURD_t kpoolmemmgr_t::default_success() { KURD_t k=default_kurd(); k.result=result_code::SUCCESS; k.level=level_code::INFO; return k; }
KURD_t kpoolmemmgr_t::default_fail()   { KURD_t k=default_kurd(); k=set_result_fail_and_error_level(k); return k; }
KURD_t kpoolmemmgr_t::default_fatal()  { KURD_t k=default_kurd(); k=set_fatal_result_level(k); return k; }

// ── multi_heap_enable ──
//
// M2a：主干初始化转交 kemalloc。旧 HCB 数组不再构造，HCB_ARRAY 恒为
// nullptr；get_usage / sweep_cold_heaps 等诊断路径遇到 nullptr 返回 0/空。
// 本函数保留为唯一调用点（exec_env_prepare 不变），内部即 kemalloc::enable。
KURD_t kpoolmemmgr_t::multi_heap_enable()
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;

    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = EVENT_CODE_PER_PROCESSOR_HEAP_INIT;
    fail.event_code    = EVENT_CODE_PER_PROCESSOR_HEAP_INIT;

    if (is_muli_heap_enabled) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_ALREADY_ENABLED;
        return fail;
    }
    uint64_t processor_count = logical_processor_count;
    if (processor_count == 0) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_BAD_PROCESSOR_COUNT;
        return fail;
    }

    kemalloc::set_max_cpus(static_cast<uint32_t>(processor_count));
    kemalloc::status st = kemalloc::enable();
    if (st != kemalloc::status::ok) {
        fail.reason = (st == kemalloc::status::already_enabled)
                          ? per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_ALREADY_ENABLED
                          : per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_NO_VADDR_SPACE;
        return fail;
    }
    is_muli_heap_enabled = true;

    // BSP 的 per-CPU cache 在 FPA 就绪后即可挂载；AP 留给 M2b。
    (void)kemalloc::per_cpu_init(0);
    return success;
}

KURD_t kpoolmemmgr_t::alloc_heap(uint32_t idx)
{
    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_PER_PROCESSOR_HEAP_INIT;
    fail.event_code    = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_PER_PROCESSOR_HEAP_INIT;
    uint64_t processor_count = logical_processor_count;
    uint64_t hcb_count = processor_count * (1 << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);

    if (idx >= hcb_count) {
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_IDX_OUT_OF_RANGE;
        return fail;
    }
    if (HCB_ARRAY[idx].valid) {
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_HEAP_ALREADY_EXISTS;
        return fail;
    }

    KURD_t rc = HCB_ARRAY[idx].online(HCB_DEFAULT_SIZE);
    if (success_all_kurd(rc)) {
        pbase_idx_insert(HCB_ARRAY[idx].data_pbase, idx);
        HCB_ARRAY[idx].last_alloc_us = kpool_now_us();
    }
    return rc;
}

KURD_t kpoolmemmgr_t::free_heap(uint32_t idx)
{
    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_PER_PROCESSOR_HEAP_INIT;
    fail.event_code    = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_PER_PROCESSOR_HEAP_INIT;
    uint64_t processor_count = logical_processor_count;
    uint64_t hcb_count = processor_count * (1 << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
    if (idx >= hcb_count) {
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_IDX_OUT_OF_RANGE;
        return fail;
    }
    if (!HCB_ARRAY[idx].valid) {
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_HEAP_NOT_EXIST;
        return fail;
    }
    const phyaddr_t pbase = HCB_ARRAY[idx].data_pbase;
    KURD_t rc = HCB_ARRAY[idx].offline();
    if (success_all_kurd(rc) && pbase != 0)
        pbase_idx_remove(pbase);
    return rc;
}

// ── 冷堆回收 ──
// 单线程（kthread_ymir 的 kpool_sweeper）遍历全部 HCB：
//   valid && 无活跃分配（used_bytes==0 && entry_count==0 && 全空闲位图）
//   && now - last_alloc_us >= idle_us  → offline，归还 FPA 物理页 + 摘反查表。
// 逐堆 try_lock：抢不到就跳过（该堆正被 alloc/free 使用，下个 3s 周期再看）。
uint32_t kpoolmemmgr_t::sweep_cold_heaps(uint64_t idle_us)
{
    if (!is_muli_heap_enabled || HCB_ARRAY == nullptr || idle_us == 0)
        return 0;

    const uint64_t hcb_count = (uint64_t)logical_processor_count
                             * (1u << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
    const uint64_t now = kpool_now_us();
    uint32_t reclaimed = 0;

    for (uint64_t i = 0; i < hcb_count; ++i) {
        HCB_v2* hcb = &HCB_ARRAY[i];
        spintrylock_try_interrupt_about_guard _g(&hcb->hcb_lock);
        if (!_g.is_locked())
            continue;
        if (!hcb->valid)
            continue;

        // “纯空闲”：没有任何活跃分配，位图整段空闲。
        if (hcb->cache_.entry_count != 0 || hcb->used_bytes() != 0 ||
            hcb->cache_.free_bit_count != hcb->total_bits_)
            continue;

        // 刚 online 过、还没分配过的堆用 online 时间戳兜底。
        if (hcb->last_alloc_us == 0 || now < hcb->last_alloc_us)
            continue;
        if (now - hcb->last_alloc_us < idle_us)
            continue;

        const phyaddr_t pbase = hcb->data_pbase;
        KURD_t rc = hcb->offline();
        if (!success_all_kurd(rc))
            continue;
        if (pbase != 0)
            pbase_idx_remove(pbase);
        ++reclaimed;
    }
    return reclaimed;
}

// ── 诊断快照 ──
//
// 只读、不加锁：每个堆的 used_bytes/stat_* 由所属 CPU 更新，跨核读取是
// 非原子快照。`meminfo` 的价值是“同一台机器 offline 前后的相对变化”，
// 不是强一致账本；要精确判泄漏，按 ctrl_lifecycle_draft.md §9.2 用驱动
// 本地 live 计数。
kpool_usage_t kpoolmemmgr_t::get_usage()
{
    kpool_usage_t u{};

    if (!is_muli_heap_enabled || HCB_ARRAY == nullptr)
        return u;

    const uint64_t dynamic = (uint64_t)logical_processor_count
                           * (1u << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
    u.heap_capacity += (uint32_t)dynamic;

    for (uint64_t i = 0; i < dynamic; ++i) {
        if (!HCB_ARRAY[i].valid)
            continue;
        u.heap_online      += 1;
        u.used_bytes       += HCB_ARRAY[i].used_bytes();
        u.total_bytes      += HCB_ARRAY[i].total_size_;
        u.stat_alloc       += HCB_ARRAY[i].stat_alloc;
        u.stat_free        += HCB_ARRAY[i].stat_free;
        u.stat_alloc_fail  += HCB_ARRAY[i].stat_alloc_fail;
        u.stat_oom         += HCB_ARRAY[i].stat_oom;
    }
    return u;
}

uint32_t kpoolmemmgr_t::get_usage_detail(kpool_heap_info_t* out, uint32_t cap)
{
    if (out == nullptr || cap == 0)
        return 0;

    uint32_t n = 0;
    if (!is_muli_heap_enabled || HCB_ARRAY == nullptr)
        return n;

    const uint64_t dynamic = (uint64_t)logical_processor_count
                           * (1u << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
    for (uint64_t i = 0; i < dynamic && n < cap; ++i) {
        if (!HCB_ARRAY[i].valid)
            continue;
        out[n].idx             = (uint32_t)i;
        out[n].used_bytes      = HCB_ARRAY[i].used_bytes();
        out[n].total_bytes     = HCB_ARRAY[i].total_size_;
        out[n].stat_alloc      = HCB_ARRAY[i].stat_alloc;
        out[n].stat_free       = HCB_ARRAY[i].stat_free;
        out[n].stat_alloc_fail = HCB_ARRAY[i].stat_alloc_fail;
        out[n].stat_oom        = HCB_ARRAY[i].stat_oom;
        ++n;
    }
    return n;
}

// ── kalloc ──
// M2a 起全部转交 kemalloc；alloc_flags_t.align_require_log2 直接映射。
static KURD_t kemalloc_status_to_alloc_kurd(kemalloc::status st, KURD_t fail)
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;
    switch (st) {
        case kemalloc::status::not_enabled:
            fail.reason = alloc_results::FAIL_REASONS::REASON_CODE_HEAP_NOT_ONLINE;
            break;
        case kemalloc::status::invalid_argument:
            fail.reason = alloc_results::FAIL_REASONS::REASON_CODE_SIZE_IS_ZERO;
            break;
        case kemalloc::status::size_too_large:
        case kemalloc::status::unsupported:
        case kemalloc::status::out_of_memory:
        case kemalloc::status::internal_error:
        default:
            fail.reason = alloc_results::FAIL_REASONS::REASON_CODE_NO_AVALIABLE_MEM;
            break;
    }
    return fail;
}

void* kpoolmemmgr_t::kalloc(uint64_t size, KURD_t& no_succes_report, alloc_flags_t flags)
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;
    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = EVENT_CODE_ALLOC;
    fail.event_code    = EVENT_CODE_ALLOC;

    kemalloc::alloc_flags kf{};
    kf.align_log2 = flags.align_require_log2;
    void* ptr = nullptr;
    kemalloc::status st = kemalloc::alloc_impl(static_cast<size_t>(size), kf, &ptr);
    if (st == kemalloc::status::ok) {
        no_succes_report = success;
        return ptr;
    }
    no_succes_report = kemalloc_status_to_alloc_kurd(st, fail);
    return nullptr;
}

// ── realloc ──
void* kpoolmemmgr_t::realloc(void* ptr, KURD_t& no_succes_report, uint64_t size, alloc_flags_t flags)
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;
    if (!ptr) return kalloc(size, no_succes_report, flags);
    if (size == 0) {
        kfree(ptr);
        no_succes_report = default_success();
        return nullptr;
    }

    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = EVENT_CODE_REALLOC;
    fail.event_code    = EVENT_CODE_REALLOC;

    kemalloc::alloc_flags kf{};
    kf.align_log2 = flags.align_require_log2;
    void* np = nullptr;
    kemalloc::status st;

    if (flags.is_when_realloc_force_new_addr) {
        // 强制新地址：alloc + copy + free（保留旧 flag 语义）。
        st = kemalloc::alloc_impl(static_cast<size_t>(size), kf, &np);
        if (st == kemalloc::status::ok) {
            size_t old = 0;
            if (kemalloc::usable_size(ptr, &old) != kemalloc::status::ok) {
                old = 0;
            }
            size_t copy = old < size ? old : static_cast<size_t>(size);
            __builtin_memcpy(np, ptr, copy);
            (void)kemalloc::free(ptr);
        }
    } else {
        np = ptr;
        st = kemalloc::realloc_impl(ptr, static_cast<size_t>(size), kf, &np);
    }

    if (st == kemalloc::status::ok) {
        no_succes_report = success;
        return np;
    }
    switch (st) {
        case kemalloc::status::not_enabled:
        case kemalloc::status::invalid_pointer:
        case kemalloc::status::double_free:
            fail.reason = realloc_results::FAIL_REASONS::REASON_CODE_PTR_NOT_IN_ANY_HEAP;
            break;
        default:
            fail.reason = realloc_results::FAIL_REASONS::REASON_CODE_NO_AVALIABLE_MEM;
            break;
    }
    no_succes_report = fail;
    return nullptr;
}

// ── clear ──
// 旧语义：把该分配的用户区清零。kemalloc 无每分配头，用 usable_size
// 取 region/extent 容量（>= 原请求），清零不越界。
void kpoolmemmgr_t::clear(void* ptr)
{
    if (!ptr) return;
    size_t n = 0;
    if (kemalloc::usable_size(ptr, &n) != kemalloc::status::ok || n == 0) {
        return;
    }
    __builtin_memset(ptr, 0, n);
}

// ── kfree ──
// 旧路径：非法指针静默返回；double-free 只是 error，不 panic。保持该口径。
void kpoolmemmgr_t::kfree(void* ptr)
{
    if (!ptr) return;
    kemalloc::status st = kemalloc::free(ptr);
    if (st == kemalloc::status::invalid_pointer) {
        pr_err("kpoolmemmgr_t::kfree: invalid pointer 0x%llx (ignored)\n",
               (unsigned long long)(uintptr_t)ptr);
    } else if (st == kemalloc::status::double_free) {
        pr_err("kpoolmemmgr_t::kfree: double free 0x%llx (ignored)\n",
               (unsigned long long)(uintptr_t)ptr);
    }
}
