// kpoolmemmgr_t — kemalloc 的薄 facade（M4 辞旧）。
//
// 旧 flat bitmap / HCB_v2 / data_meta / pbase→idx 反查表 / kpool_sweeper
// 已删除；本文件只保留对外 API，并统一为 int rc + 出参的负 errno 契约。
// 调用方（operator new、out_surfaces、meminfo 等）按新契约处理失败。

#include "memory/kpoolmemmgr.h"

#include <cerrno>
#include "arch/x86_64/cpuid_intel.h"   // fast_get_processor_id
#include "arch/x86_64/mem_init.h"      // logical_processor_count
#include "memory/kemalloc/kemalloc.h"
#include "log/printk.h"

namespace {

bool g_enabled = false;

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

int kpoolmemmgr_t::multi_heap_enable()
{
    if (g_enabled) {
        return -EBUSY;
    }
    const uint64_t processor_count = logical_processor_count;
    if (processor_count == 0) {
        return -EINVAL;
    }

    kemalloc::set_max_cpus(static_cast<uint32_t>(processor_count));
    kemalloc::status st = kemalloc::enable();
    if (st != kemalloc::status::ok) {
        return (st == kemalloc::status::already_enabled) ? -EBUSY : -ENOMEM;
    }
    g_enabled = true;
    (void)kemalloc::per_cpu_init(fast_get_processor_id());
    return 0;
}

int kpoolmemmgr_t::kalloc(uint64_t size, void** out, alloc_flags_t flags)
{
    if (out == nullptr) {
        return -EINVAL;
    }
    *out = nullptr;
    if (!g_enabled) {
        return -ENODEV;
    }
    if (size == 0) {
        return -EINVAL;
    }

    kemalloc::alloc_flags kf{};
    kf.align_log2 = flags.align_require_log2;
    void* ptr = nullptr;
    kemalloc::status st = kemalloc::alloc_impl(static_cast<size_t>(size), kf, &ptr);
    if (st == kemalloc::status::ok) {
        *out = ptr;
        return 0;
    }
    switch (st) {
        case kemalloc::status::not_enabled:
            return -ENODEV;
        case kemalloc::status::invalid_argument:
            return -EINVAL;
        default:
            return -ENOMEM;
    }
}

int kpoolmemmgr_t::realloc(void* ptr, void** out, uint64_t size, alloc_flags_t flags)
{
    if (out == nullptr) {
        return -EINVAL;
    }
    *out = nullptr;
    if (!ptr) {
        return kalloc(size, out, flags);
    }
    if (size == 0) {
        kfree(ptr);
        return 0;
    }
    if (!g_enabled) {
        return -ENODEV;
    }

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
        *out = np;
        return 0;
    }
    switch (st) {
        case kemalloc::status::not_enabled:
            return -ENODEV;
        case kemalloc::status::invalid_pointer:
        case kemalloc::status::double_free:
            return -EINVAL;
        default:
            return -ENOMEM;
    }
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
