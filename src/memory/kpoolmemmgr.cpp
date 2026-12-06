#include "memory/memory_base.h"
#include "util/OS_utils.h"
#include "abi/os_error_definitions.h"
#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "memory/kpoolmemmgr.h"
#include <new>          /* placement new：HCB 数组 / first_linekd_heap 就地构造 */
#ifdef TEST_MODE
#include <sys/mman.h>
#include <cstring>
#endif
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA（纯 RAM 走主窗口直映射）
#include "firmware/ACPI_APIC.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "memory/FreePagesAllocator.h"
#include "util/OS_utils.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include <cstring>

// ════════════════════════════════════════════════════════════════
// kpoolmemmgr_t — HCB_v2.1 全局堆管理器 (flat bitmap)
//
// first_linekd_heap 在 BSS 中, 内核入口尽早 linktime_init()
// multi_heap_enable() 后启用 per-processor 堆.
// ════════════════════════════════════════════════════════════════

// 静态成员定义
bool    kpoolmemmgr_t::is_muli_heap_enabled = false;
kpoolmemmgr_t::HCB_v2 kpoolmemmgr_t::first_linekd_heap;
kpoolmemmgr_t::HCB_v2* kpoolmemmgr_t::HCB_ARRAY = nullptr;
kernel_vm_desc kpoolmemmgr_t::heap_area_bitmaps = {};
kernel_vm_desc kpoolmemmgr_t::heap_area = {};

kpoolmemmgr_t::HCB_v2* kpoolmemmgr_t::find_hcb_by_address(void* ptr)
{
    if (first_linekd_heap.is_addr_belong(ptr))
        return &first_linekd_heap;
    if (!HCB_ARRAY) return nullptr;
    uint64_t uptr = (uint64_t)ptr;
    vaddr_t heap_start = heap_area.core_map.vbase();
    vaddr_t heap_end   = heap_start + heap_area.core_map.byte_cnt();
    if (uptr < heap_start || uptr >= heap_end)
        return nullptr;
    uint64_t idx = (uptr - heap_start) / HCB_DEFAULT_SIZE;
    HCB_v2* hcb = &HCB_ARRAY[idx];
    if (!hcb->valid) return nullptr;
    return hcb;
}

KURD_t kpoolmemmgr_t::default_kurd()
{
    return KURD_t(0,0,module_code::MEMORY,MEMMODULE_LOCATIONS::LOCATION_CODE_KPOOLMEMMGR,0,0,err_domain::CORE_MODULE);
}
KURD_t kpoolmemmgr_t::default_success() { KURD_t k=default_kurd(); k.result=result_code::SUCCESS; k.level=level_code::INFO; return k; }
KURD_t kpoolmemmgr_t::default_fail()   { KURD_t k=default_kurd(); k=set_result_fail_and_error_level(k); return k; }
KURD_t kpoolmemmgr_t::default_fatal()  { KURD_t k=default_kurd(); k=set_fatal_result_level(k); return k; }

void kpoolmemmgr_t::Init()
{
    /* first_linekd_heap 是 BSS 对象：零初始化不等于构造（成员带构造函数）。
     * 显式构造后再灌初值，避免「BSS 全零」这条假设随类型演化而失效。 */
    new (&first_linekd_heap) HCB_v2();
    first_linekd_heap.linktime_init();
}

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
    uint64_t heap_area_size = HCB_DEFAULT_SIZE * hcb_count;
    uint64_t bitmap_area_size = heap_area_size / 64;

#ifdef TEST_MODE
    HCB_ARRAY = (HCB_v2*)mmap(nullptr, sizeof(HCB_v2) * hcb_count,
                               PROT_READ|PROT_WRITE,
                               MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (HCB_ARRAY == MAP_FAILED) { return fail; }
    for (uint64_t i = 0; i < hcb_count; ++i)
        new (&HCB_ARRAY[i]) HCB_v2();

    void* heap_mem = mmap(nullptr, heap_area_size + bitmap_area_size,
                           PROT_READ|PROT_WRITE,
                           MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (heap_mem == MAP_FAILED) { return fail; }
    heap_area.core_map = {
        .vpn    = (vaddr_t)heap_mem >> 12,
        .ppn    = 0,
        .npages = heap_area_size >> 12,
        .access = pgaccess{},
    };
    heap_area_bitmaps.core_map = {
        .vpn    = ((vaddr_t)heap_mem + heap_area_size) >> 12,
        .ppn    = 0,
        .npages = bitmap_area_size >> 12,
        .access = pgaccess{},
    };
#else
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
        if (hcb_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(kurd))
            return kurd;
        HCB_ARRAY = reinterpret_cast<HCB_v2*>(PHYACC_VA(hcb_pbase));
    }
    /* FPA 只给「可读写的全零页」，不跑构造：HCB_v2 含
     * spintrylock 等带构造函数的成员，必须逐个 placement new（同时完成
     * 数值清零）。见 Ktemplats.h 头注「构造纪律」。 */
    for (uint64_t i = 0; i < hcb_count; ++i)
        new (&HCB_ARRAY[i]) HCB_v2();

    vaddr_t heap_va = kspace_vm_table->alloc_available_space(heap_area_size, 0);
    if (heap_va == 0) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_NO_VADDR_SPACE;
        return fail;
    }
    heap_area.core_map = {
        .vpn    = heap_va >> 12,
        .ppn    = 0,
        .npages = heap_area_size >> 12,
        .access = pgaccess{},
    };
    // 只圈 VA、页框按需映射：palloc=false, committed=false。
    if (!kspace_vm_table->insert(false, false, heap_area.core_map, "kheap_area")) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_VM_ADD_FAIL;
        return fail;
    }

    vaddr_t bitmap_va = kspace_vm_table->alloc_available_space(bitmap_area_size, 0);
    if (bitmap_va == 0) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_NO_VADDR_SPACE;
        return fail;
    }
    heap_area_bitmaps.core_map = {
        .vpn    = bitmap_va >> 12,
        .ppn    = 0,
        .npages = bitmap_area_size >> 12,
        .access = pgaccess{},
    };
    if (!kspace_vm_table->insert(false, false, heap_area_bitmaps.core_map, "kheap_bitmaps")) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_VM_ADD_FAIL;
        return fail;
    }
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

    vaddr_t data_va   = heap_area.core_map.vbase() + HCB_DEFAULT_SIZE * idx;
    vaddr_t bitmap_va = heap_area_bitmaps.core_map.vbase() + (HCB_DEFAULT_SIZE / 64) * idx;
    return HCB_ARRAY[idx].online(HCB_DEFAULT_SIZE, data_va, bitmap_va);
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
    return HCB_ARRAY[idx].offline();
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

    // first_linekd_heap 永远存在（Init 时 linktime_init 已置 valid）。
    if (first_linekd_heap.valid) {
        u.heap_capacity     = 1;
        u.heap_online      += 1;
        u.used_bytes       += first_linekd_heap.used_bytes();
        u.total_bytes      += first_linekd_heap.total_size_;
        u.stat_alloc       += first_linekd_heap.stat_alloc;
        u.stat_free        += first_linekd_heap.stat_free;
        u.stat_alloc_fail  += first_linekd_heap.stat_alloc_fail;
        u.stat_oom         += first_linekd_heap.stat_oom;
    }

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
    if (first_linekd_heap.valid && n < cap) {
        out[n].idx             = 0;
        out[n].used_bytes      = first_linekd_heap.used_bytes();
        out[n].total_bytes     = first_linekd_heap.total_size_;
        out[n].stat_alloc      = first_linekd_heap.stat_alloc;
        out[n].stat_free       = first_linekd_heap.stat_free;
        out[n].stat_alloc_fail = first_linekd_heap.stat_alloc_fail;
        out[n].stat_oom        = first_linekd_heap.stat_oom;
        ++n;
    }

    if (!is_muli_heap_enabled || HCB_ARRAY == nullptr)
        return n;

    const uint64_t dynamic = (uint64_t)logical_processor_count
                           * (1u << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
    for (uint64_t i = 0; i < dynamic && n < cap; ++i) {
        if (!HCB_ARRAY[i].valid)
            continue;
        out[n].idx             = (uint32_t)(i + 1);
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

    void* ptr = nullptr;
    KURD_t contain;

    if (!flags.force_first_linekd_heap && is_muli_heap_enabled && HCB_ARRAY) {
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
                no_succes_report = contain;
                return ptr;
            }
            }
        }
    }

    // Phase 3: first_linekd_heap fallback（自旋等待）
    { spintrylock_spin_interrupt_about_guard _g(first_linekd_heap.hcb_lock);
    contain = first_linekd_heap.alloc(ptr, size, flags);
    if (success_all_kurd(contain)) {
        no_succes_report = contain;
        return ptr;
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
