// kpoolmemmgr_t — kemalloc 的薄 facade（M4 辞旧）。
//
// 旧 flat bitmap / HCB_v2 / data_meta / pbase→idx 反查表 / kpool_sweeper
// 已删除；本文件只保留对外 API 与 KURD 映射。调用方（operator new、
// out_surfaces、meminfo 等）零改动。

#include "memory/kpoolmemmgr.h"

#include "abi/os_error_definitions.h"
#include "arch/x86_64/cpuid_intel.h"   // fast_get_processor_id
#include "arch/x86_64/mem_init.h"      // logical_processor_count
#include "memory/kemalloc/kemalloc.h"
#include "log/printk.h"

namespace {

bool g_enabled = false;

KURD_t default_kurd()
{
    return KURD_t(0, 0, module_code::MEMORY,
                  MEMMODULE_LOCATIONS::LOCATION_CODE_KPOOLMEMMGR, 0, 0,
                  err_domain::CORE_MODULE);
}
KURD_t default_success()
{
    KURD_t k = default_kurd();
    k.result = result_code::SUCCESS;
    k.level = level_code::INFO;
    return k;
}
KURD_t default_fail()
{
    KURD_t k = default_kurd();
    return set_result_fail_and_error_level(k);
}
KURD_t kemalloc_status_to_alloc_kurd(kemalloc::status st, KURD_t fail)
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;
    switch (st) {
        case kemalloc::status::not_enabled:
            fail.reason = alloc_results::FAIL_REASONS::REASON_CODE_HEAP_NOT_ONLINE;
            break;
        case kemalloc::status::invalid_argument:
            fail.reason = alloc_results::FAIL_REASONS::REASON_CODE_SIZE_IS_ZERO;
            break;
        default:
            fail.reason = alloc_results::FAIL_REASONS::REASON_CODE_NO_AVALIABLE_MEM;
            break;
    }
    return fail;
}

}  // namespace

kpool_usage_t kpoolmemmgr_t::get_usage()
{
    kpool_usage_t u{};
    if (!g_enabled) {
        return u;
    }
    kemalloc::snapshot_t snap{};
    if (kemalloc::debug_snapshot(&snap) != kemalloc::status::ok) {
        return u;
    }
    u.heap_capacity   = snap.slab_count;
    u.heap_online     = snap.slab_count;
    u.used_bytes      = snap.used_bytes;
    u.total_bytes     = snap.total_bytes;
    u.stat_alloc      = snap.alloc_calls;
    u.stat_free       = snap.free_calls;
    u.stat_alloc_fail = snap.alloc_fail_calls;
    u.stat_oom        = snap.alloc_fail_calls;
    return u;
}

uint32_t kpoolmemmgr_t::get_usage_detail(kpool_heap_info_t* out, uint32_t cap)
{
    (void)out;
    (void)cap;
    return 0;
}

KURD_t kpoolmemmgr_t::multi_heap_enable()
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;

    KURD_t success = default_success();
    KURD_t fail    = default_fail();
    success.event_code = EVENT_CODE_PER_PROCESSOR_HEAP_INIT;
    fail.event_code    = EVENT_CODE_PER_PROCESSOR_HEAP_INIT;

    if (g_enabled) {
        fail.reason = per_processor_heap_init_results::FAIL_REASONS::REASON_CODE_ALREADY_ENABLED;
        return fail;
    }
    const uint64_t processor_count = logical_processor_count;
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
    g_enabled = true;
    (void)kemalloc::per_cpu_init(fast_get_processor_id());
    return success;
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

void* kpoolmemmgr_t::realloc(void* ptr, KURD_t& no_succes_report, uint64_t size, alloc_flags_t flags)
{
    using namespace MEMMODULE_LOCATIONS::KPOOLMEMMGR_EVENTS;
    if (!ptr) {
        return kalloc(size, no_succes_report, flags);
    }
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

void kpoolmemmgr_t::clear(void* ptr)
{
    if (!ptr) {
        return;
    }
    size_t n = 0;
    if (kemalloc::usable_size(ptr, &n) != kemalloc::status::ok || n == 0) {
        return;
    }
    __builtin_memset(ptr, 0, n);
}

void kpoolmemmgr_t::kfree(void* ptr)
{
    if (!ptr) {
        return;
    }
    kemalloc::status st = kemalloc::free(ptr);
    if (st == kemalloc::status::invalid_pointer) {
        pr_err("kpoolmemmgr_t::kfree: invalid pointer 0x%llx (ignored)\n",
               (unsigned long long)(uintptr_t)ptr);
    } else if (st == kemalloc::status::double_free) {
        pr_err("kpoolmemmgr_t::kfree: double free 0x%llx (ignored)\n",
               (unsigned long long)(uintptr_t)ptr);
    }
}
