#include "memory/memory_base.h"
#include "util/OS_utils.h"
#include "abi/os_error_definitions.h"
#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "memory/kpoolmemmgr.h"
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
    uint64_t hcb_count = processor_count * (1 << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
    // pbase→idx 表项为 uint16_t（idx+1，0=空）：65535 个堆是硬上限。
    if (hcb_count >= 0xFFFFu) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_IDX_OUT_OF_RANGE;
        return fail;
    }

#ifdef TEST_MODE
    HCB_ARRAY = (HCB_v2*)mmap(nullptr, sizeof(HCB_v2) * hcb_count,
                               PROT_READ|PROT_WRITE,
                               MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (HCB_ARRAY == MAP_FAILED) { return fail; }
    for (uint64_t i = 0; i < hcb_count; ++i)
        new (&HCB_ARRAY[i]) HCB_v2();

    // 宿主测试没有真主窗口/物理地址：给一张足够大的表避免越界，实际不参与寻址。
    heap_pbase_idx_entries = 1u << 20;
    heap_pbase_idx = (uint16_t*)mmap(nullptr,
                                     heap_pbase_idx_entries * sizeof(uint16_t),
                                     PROT_READ|PROT_WRITE,
                                     MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (heap_pbase_idx == MAP_FAILED) { heap_pbase_idx = nullptr; return fail; }
#else
    // 反查表必须在任何 alloc_heap/kfree 之前就绪；顺序：表 → HCB_ARRAY。
    // 容量 = 主窗口字节数 >> 21（PHYACC_VA 的合法域；窗口 pbase=0 归一化）。
    if (main_window_vbase == 0 || Kspace_phyaddr_access_window.byte_cnt() == 0) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_NO_VADDR_SPACE;
        return fail;
    }
    const uint64_t table_entries = Kspace_phyaddr_access_window.byte_cnt() >> 21;
    const uint64_t table_bytes = table_entries * sizeof(uint16_t);
    const uint64_t table_alloc = (table_bytes + 0xFFF) & ~0xFFFULL;
    {
        KURD_t kurd{};
        phyaddr_t table_pbase = FreePagesAllocator::alloc(
            table_alloc, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, kurd);
        if (table_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(kurd))
            return kurd;
        heap_pbase_idx = reinterpret_cast<uint16_t*>(PHYACC_VA(table_pbase));
        heap_pbase_idx_entries = table_entries;
        // 不依赖「FPA 给全零页」这条隐含契约。
        __builtin_memset((void*)heap_pbase_idx, 0, table_bytes);
    }

    {
        // HCB 数组是纯 RAM、内核生命周期、无越界访问风险 → FPA 精确页分配，
        // 直接走主窗口 PHYACC_VA；不再登记独立 VA 区间（vminfo 里不应再出现
        // kpool_hcb_array）。注意：分配必须晚于 exec_env_prepare 的
        // main_window_vbase 就绪（multi_heap_enable 由 basic_init 调用，满足）。
        const uint64_t hcb_pages =
            alignup_and_shift_right(sizeof(HCB_v2) * hcb_count, 12);
        KURD_t kurd{};
        const phyaddr_t hcb_pbase = FreePagesAllocator::alloc(
            hcb_pages << 12,
            BUDDY_ALLOC_EXACT,
            page_state_t::kernel_pinned,
            kurd);
        if (hcb_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(kurd)) {
            // 回滚已分配的反查表。
            FreePagesAllocator::free(
                (phyaddr_t)((uintptr_t)heap_pbase_idx - main_window_vbase),
                table_alloc, true);
            heap_pbase_idx = nullptr;
            heap_pbase_idx_entries = 0;
            return kurd;
        }
        HCB_ARRAY = reinterpret_cast<HCB_v2*>(PHYACC_VA(hcb_pbase));
    }
    /* FPA 只给「可读写的全零页」，不跑构造：HCB_v2 含
     * spintrylock 等带构造函数的成员，必须逐个 placement new（同时完成
     * 数值清零）。见 Ktemplats.h 头注「构造纪律」。 */
    for (uint64_t i = 0; i < hcb_count; ++i)
        new (&HCB_ARRAY[i]) HCB_v2();
#endif

    is_muli_heap_enabled = true;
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
void* kpoolmemmgr_t::kalloc(uint64_t size, KURD_t& no_succes_report, alloc_flags_t flags)
{
    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_ALLOC;
    fail.event_code    = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_ALLOC;

    if (size == 0) {
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::alloc_results::FAIL_REASONS::REASON_CODE_SIZE_IS_ZERO;
        no_succes_report = fail;
        return nullptr;
    }

    // 链接堆已删除：堆必须由 multi_heap_enable 上线。早于它的 new/delete
    // 一律以明确原因失败（operator new 会 panic，便于定位误用点）。
    if (!is_muli_heap_enabled || HCB_ARRAY == nullptr) {
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::alloc_results::FAIL_REASONS::REASON_CODE_HEAP_NOT_ONLINE;
        no_succes_report = fail;
        return nullptr;
    }

    void* ptr = nullptr;
    KURD_t contain;

    {
        uint32_t id = fast_get_processor_id();
        uint64_t hcb_count = logical_processor_count * (1 << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
        uint32_t hotspot_start = id << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2;
        uint32_t hotspot_end   = hotspot_start + (1 << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);

        // Phase 1: 本 CPU 热点堆（优先，cache 亲和）
        for (uint32_t i = hotspot_start; i < hotspot_end; ++i) {
            HCB_v2* hcb = &HCB_ARRAY[i];
            { spintrylock_try_interrupt_about_guard _g(&hcb->hcb_lock);
            if (!_g.is_locked()) continue;

            if (!hcb->valid) {
                contain = alloc_heap(i);
                if (!success_all_kurd(contain)) continue;  // online 失败跳过
            }
            contain = hcb->alloc(ptr, size, flags);
            if (success_all_kurd(contain)) {
                hcb->last_alloc_us = kpool_now_us();
                no_succes_report = contain;
                return ptr;
            }
            }
        }

        // Phase 2: 全局扫描（跳过已试过热点堆）
        for (uint32_t i = 0; i < hcb_count; ++i) {
            if (i >= hotspot_start && i < hotspot_end) continue;
            HCB_v2* hcb = &HCB_ARRAY[i];
            { spintrylock_try_interrupt_about_guard _g(&hcb->hcb_lock);
            if (!_g.is_locked()) continue;

            if (!hcb->valid) {
                contain = alloc_heap(i);
                if (!success_all_kurd(contain)) continue;
            }
            contain = hcb->alloc(ptr, size, flags);
            if (success_all_kurd(contain)) {
                hcb->last_alloc_us = kpool_now_us();
                no_succes_report = contain;
                return ptr;
            }
            }
        }
    }

    fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::alloc_results::FAIL_REASONS::REASON_CODE_NO_AVALIABLE_MEM;
    no_succes_report = fail;
    return nullptr;
}

// ── realloc ──
void* kpoolmemmgr_t::realloc(void* ptr, KURD_t& no_succes_report, uint64_t size, alloc_flags_t flags)
{
    if (!ptr) return kalloc(size, no_succes_report, flags);
    if (size == 0) {
        kfree(ptr);
        no_succes_report = default_success();
        return nullptr;
    }

    HCB_v2* hcb = find_hcb_by_address(ptr);
    if (!hcb) {
        KURD_t fail = default_fail();
        fail.event_code = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::EVENT_CODE_REALLOC;
        fail.reason = MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS::realloc_results::FAIL_REASONS::REASON_CODE_PTR_NOT_IN_ANY_HEAP;
        no_succes_report = fail;
        return nullptr;
    }
    KURD_t contain;
    {// 锁定目标 HCB（自旋等待）
        spintrylock_spin_interrupt_about_guard _g(hcb->hcb_lock);
        contain = hcb->realloc(ptr, size, flags);
    }
    if (!success_all_kurd(contain)) {
        // fallback: alloc new + copy + free old
        void* new_ptr = kalloc(size, no_succes_report, flags);
        if (new_ptr) {
            data_meta* meta = (data_meta*)((uint8_t*)ptr - sizeof(data_meta));
            memmove(new_ptr, ptr, meta->data_size < size ? meta->data_size : size);
            kfree(ptr);
            return new_ptr;
        }
        no_succes_report = contain;
        return nullptr;
    }
    hcb->last_alloc_us = kpool_now_us();
    no_succes_report = contain;
    return ptr;
}

// ── clear ──
void kpoolmemmgr_t::clear(void* ptr)
{
    if (!ptr) return;
    HCB_v2* hcb = find_hcb_by_address(ptr);
    if (!hcb) return;
    spintrylock_spin_interrupt_about_guard _g(hcb->hcb_lock);
    hcb->clear(ptr);
}

// ── kfree ──
void kpoolmemmgr_t::kfree(void* ptr)
{
    if (!ptr) return;
    HCB_v2* hcb = find_hcb_by_address(ptr);
    if (!hcb) return;

    // 锁定目标 HCB（自旋等待）
    spintrylock_spin_interrupt_about_guard _g(hcb->hcb_lock);

    KURD_t contain = hcb->free(ptr);
    if (contain.result == result_code::FATAL && contain.level == level_code::FATAL) {
        pr_err("kpoolmemmgr_t::kfree: METADATA_DESTROYED at 0x%llx\n",
               (unsigned long long)(uintptr_t)ptr);
        panic_v2(nullptr, "kfree: metadata corrupted kurd=0x%llx",
                 (unsigned long long)kurd_get_raw(contain));
    }
}
