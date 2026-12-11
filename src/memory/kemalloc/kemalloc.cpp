// kemalloc 主干：enable / alloc / free / realloc / per-CPU cache 合流。
//
// ── 锁序（代码即约定，PM 登记 LockDiscipline 时照此）───────────────────
//   bin 锁（每 size class，互不嵌套）  -> pagemap -> meta_pool
//   extent 锁（全局一把）              -> pagemap -> meta_pool
//   per-CPU cache 无锁（本 CPU/线程独占）
//   pagemap / meta_pool 是叶子锁，绝不回调 bins/extent。
//   所有 core 锁获取前先 os::irq_save()，释放后 irq_restore()。
//
// ── 快路径 ────────────────────────────────────────────────────────────
//   alloc：cache 命中直接弹栈；空则 bins::take_batch 批量补货。
//   free ：cache 未满直接压栈（扫描重复指针防 double-free）；满则批量 flush。
//   未 per_cpu_init 的 CPU 走慢路径，不阻塞。

#include "memory/kemalloc/kemalloc.h"

#include "memory/kemalloc/bins.h"
#include "memory/kemalloc/cache.h"
#include "memory/kemalloc/extent.h"
#include "memory/kemalloc/meta_pool.h"
#include "memory/kemalloc/pagemap.h"
#include "memory/kemalloc/port.h"
#include "memory/kemalloc/sc.h"
#include "memory/kemalloc/slab.h"
#include "memory/kemalloc/sweeper.h"

namespace kemalloc {

namespace {

constexpr uint32_t DEFAULT_SMALL_MAX = 4096;
constexpr uint32_t DEFAULT_MAX = 4u * 1024u * 1024u;
constexpr uint32_t DEFAULT_MAX_CPUS = 8;
constexpr uint32_t EXTENT_MAX_BYTES = KEMALLOC_EXTENT_MAX_BYTES;

uint32_t g_small_max = DEFAULT_SMALL_MAX;
uint32_t g_max = DEFAULT_MAX;
uint32_t g_max_cpus = DEFAULT_MAX_CPUS;
bool g_enabled = false;
uint64_t g_alloc_calls = 0;
uint64_t g_free_calls = 0;
uint64_t g_alloc_fail_calls = 0;

struct span_ref {
    enum class kind : uint8_t { none, slab, extent } type;
    slab_meta_t* slab;
    extent_meta_t* ext;
    uint32_t class_index;
};

status locate_span(void* ptr, span_ref& out) {
    out.type = span_ref::kind::none;
    out.slab = nullptr;
    out.ext = nullptr;
    out.class_index = 0;
    void* raw = pagemap::lookup(ptr);
    if (raw == nullptr) {
        return status::invalid_pointer;
    }
    uint64_t magic = *static_cast<uint64_t*>(raw);
    if (magic == KEMALLOC_SLAB_MAGIC) {
        auto* meta = static_cast<slab_meta_t*>(raw);
        uintptr_t base = reinterpret_cast<uintptr_t>(meta->base);
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
        if (p < base) {
            return status::invalid_pointer;
        }
        uintptr_t off = p - base;
        if (meta->region_size == 0 || off % meta->region_size != 0) {
            return status::invalid_pointer;
        }
        if (off / meta->region_size >= meta->nregions) {
            return status::invalid_pointer;
        }
        out.type = span_ref::kind::slab;
        out.slab = meta;
        out.class_index = meta->class_index;
        return status::ok;
    }
    if (magic == KEMALLOC_EXTENT_MAGIC) {
        auto* meta = static_cast<extent_meta_t*>(raw);
        if (meta->base != ptr) {
            return status::invalid_pointer;  // extent 只接受起点
        }
        out.type = span_ref::kind::extent;
        out.ext = meta;
        return status::ok;
    }
    return status::invalid_pointer;
}

status check_common(size_t bytes) {
    if (!g_enabled) {
        return status::not_enabled;
    }
    if (bytes > g_max) {
        return status::size_too_large;
    }
    if (bytes > EXTENT_MAX_BYTES) {
        return status::size_too_large;
    }
    return status::ok;
}

void flush_bin(cache::cpu_cache_t* c, uint32_t ci) {
    cache::bin_t& b = c->bins[ci];
    if (b.count == 0) {
        return;
    }
    bins::give_many(ci, b.stack, b.count);
    b.count = 0;
    cache::record_free_miss();
}

}  // namespace

const char* status_name(status s) {
    switch (s) {
        case status::ok: return "ok";
        case status::not_enabled: return "not_enabled";
        case status::already_enabled: return "already_enabled";
        case status::invalid_argument: return "invalid_argument";
        case status::invalid_config: return "invalid_config";
        case status::size_too_large: return "size_too_large";
        case status::unsupported: return "unsupported";
        case status::out_of_memory: return "out_of_memory";
        case status::double_free: return "double_free";
        case status::invalid_pointer: return "invalid_pointer";
        case status::internal_error: return "internal_error";
    }
    return "unknown";
}

void set_small_max(uint32_t bytes) { g_small_max = bytes; }
uint32_t small_max() { return g_small_max; }

void set_max(uint32_t bytes) {
    if (g_enabled) {
        return;  // enable 后不重算表/分档
    }
    g_max = (bytes > EXTENT_MAX_BYTES) ? EXTENT_MAX_BYTES : bytes;
}
uint32_t max_allocation() { return g_max; }
void set_max_cpus(uint32_t cpus) { g_max_cpus = cpus; }
uint32_t max_cpus() { return g_max_cpus; }

status enable() {
    if (g_enabled) {
        return status::already_enabled;
    }
    if (g_small_max > g_max || g_small_max < 8) {
        return status::invalid_config;
    }
    status s = sc::build(g_small_max);
    if (s != status::ok) {
        return s;
    }
    s = meta_pool::init();
    if (s != status::ok) {
        return s;
    }
    s = pagemap::init();
    if (s != status::ok) {
        return s;
    }
    s = bins::init();
    if (s != status::ok) {
        return s;
    }
    s = extent::init();
    if (s != status::ok) {
        return s;
    }
    s = cache::init(g_max_cpus);
    if (s != status::ok) {
        return s;
    }
    g_enabled = true;
    return status::ok;
}

bool is_enabled() { return g_enabled; }

status per_cpu_init(uint32_t cpu) {
    if (!g_enabled) {
        return status::not_enabled;
    }
    if (cpu >= g_max_cpus) {
        return status::invalid_argument;
    }
    cache::cpu_cache_t* c = cache::install(cpu);
    return c != nullptr ? status::ok : status::out_of_memory;
}

status alloc_impl(size_t bytes, const alloc_flags& flags, void** out) {
    if (out == nullptr || bytes == 0) {
        return status::invalid_argument;
    }
    __atomic_fetch_add(&g_alloc_calls, 1, __ATOMIC_RELAXED);
    status s = check_common(bytes);
    if (s != status::ok) {
        return s;
    }
    if (bytes > g_small_max) {
        if (flags.align_log2 > 12) {
            return status::invalid_argument;
        }
        void* p = extent::alloc(bytes, flags.align_log2);
        if (p == nullptr) {
            if (sweeper::retry_after_alloc_failure()) {
                p = extent::alloc(bytes, flags.align_log2);
                if (p == nullptr) {
                    sweeper::record_alloc_fail_after_sweep();
                }
            }
        }
        if (p == nullptr) {
            __atomic_fetch_add(&g_alloc_fail_calls, 1, __ATOMIC_RELAXED);
            return status::out_of_memory;
        }
        sweeper::maybe_notify_slow_path();
        *out = p;
        return status::ok;
    }
    int ci = sc::lookup(bytes, flags.align_log2);
    if (ci < 0) {
        return status::invalid_argument;
    }
    uint32_t cpu = os::cpu_id();
    cache::cpu_cache_t* c = cache::get(cpu);
    if (c != nullptr) {
        cache::touch(c);
        if (cache::try_pop(c, static_cast<uint32_t>(ci), out)) {
            cache::record_alloc_hit();
            return status::ok;
        }
        cache::record_alloc_miss();
        sweeper::maybe_notify_slow_path();
        void* batch[cache::BIN_CAP];
        uint32_t got = bins::take_batch(static_cast<uint32_t>(ci), batch, cache::BIN_CAP);
        if (got == 0 && sweeper::retry_after_alloc_failure()) {
            got = bins::take_batch(static_cast<uint32_t>(ci), batch, cache::BIN_CAP);
            if (got == 0) {
                sweeper::record_alloc_fail_after_sweep();
            }
        }
        if (got == 0) {
            __atomic_fetch_add(&g_alloc_fail_calls, 1, __ATOMIC_RELAXED);
            return status::out_of_memory;
        }
        // 最后一个直接交出，其余回填 cache（不能把交出的指针同时留在 cache）。
        cache::fill_bin(c, static_cast<uint32_t>(ci), batch, got - 1);
        *out = batch[got - 1];
        return status::ok;
    }
    void* p = nullptr;
    uint32_t got = bins::take_batch(static_cast<uint32_t>(ci), &p, 1);
    if (got == 0 && sweeper::retry_after_alloc_failure()) {
        got = bins::take_batch(static_cast<uint32_t>(ci), &p, 1);
        if (got == 0) {
            sweeper::record_alloc_fail_after_sweep();
        }
    }
    if (got == 0) {
        __atomic_fetch_add(&g_alloc_fail_calls, 1, __ATOMIC_RELAXED);
        return status::out_of_memory;
    }
    *out = p;
    return status::ok;
}

void* alloc(size_t bytes, const alloc_flags& flags) {
    void* p = nullptr;
    (void)alloc_impl(bytes, flags, &p);
    return p;
}

status free(void* ptr) {
    if (ptr == nullptr) {
        return status::ok;
    }
    if (!g_enabled) {
        return status::not_enabled;
    }
    span_ref span{};
    status s = locate_span(ptr, span);
    if (s != status::ok) {
        return s;
    }
    if (span.type == span_ref::kind::extent) {
        if (!extent::free(ptr)) {
            return status::double_free;
        }
        __atomic_fetch_add(&g_free_calls, 1, __ATOMIC_RELAXED);
        return status::ok;
    }
    uint32_t cpu = os::cpu_id();
    cache::cpu_cache_t* c = cache::get(cpu);
    if (c != nullptr) {
        uint32_t ci = span.class_index;
        cache::touch(c);
        if (cache::contains(c, ci, ptr)) {
            return status::double_free;
        }
        if (cache::try_push(c, ci, ptr)) {
            cache::record_free_hit();
            return status::ok;
        }
        // 满：批量清空（owner flush）再压入。
        void* batch[cache::BIN_CAP];
        uint32_t n = cache::drain_bin(c, ci, batch, cache::BIN_CAP);
        if (n != 0) {
            bins::give_many(ci, batch, n);
        }
        cache::record_free_miss();
        if (cache::try_push(c, ci, ptr)) {
            return status::ok;
        }
    }
    switch (bins::give_one(span.class_index, ptr)) {
        case slab_give_result::ok:
            __atomic_fetch_add(&g_free_calls, 1, __ATOMIC_RELAXED);
            return status::ok;
        case slab_give_result::double_free:
            return status::double_free;
        case slab_give_result::invalid_pointer:
            return status::invalid_pointer;
    }
    return status::internal_error;
}

namespace {
bool slab_live(uint32_t ci, void* ptr) {
    uint32_t cpu = os::cpu_id();
    cache::cpu_cache_t* c = cache::get(cpu);
    if (cache::contains(c, ci, ptr)) {
        return false;
    }
    return bins::region_allocated(ci, ptr);
}

bool extent_live(void* ptr) {
    void* raw = pagemap::lookup(ptr);
    if (!extent::is_extent(raw)) {
        return false;
    }
    return extent::is_live(ptr);
}
}  // namespace

status realloc_impl(void* ptr, size_t bytes, const alloc_flags& flags, void** out) {
    if (out == nullptr) {
        return status::invalid_argument;
    }
    if (ptr == nullptr) {
        return alloc_impl(bytes, flags, out);
    }
    if (bytes == 0) {
        status s = free(ptr);
        if (s == status::ok) {
            *out = nullptr;
        }
        return s;
    }
    status s = check_common(bytes);
    if (s != status::ok) {
        return s;
    }
    span_ref span{};
    s = locate_span(ptr, span);
    if (s != status::ok) {
        return s;
    }
    if (span.type == span_ref::kind::slab) {
        if (!slab_live(span.class_index, ptr)) {
            return status::double_free;
        }
        if (bytes <= g_small_max) {
            int nci = sc::lookup(bytes, flags.align_log2);
            if (nci < 0) {
                return status::invalid_argument;
            }
            if (static_cast<uint32_t>(nci) == span.class_index) {
                *out = ptr;  // 同档原地扩缩
                return status::ok;
            }
        }
    } else {
        if (!extent_live(ptr)) {
            return status::double_free;
        }
        if (bytes > g_small_max) {
            uint32_t old_pages = span.ext->pages;
            uint32_t need_pages = static_cast<uint32_t>((bytes + 4095) / 4096);
            if (need_pages <= old_pages && flags.align_log2 <= 12) {
                *out = ptr;  // 现有 extent 足够大，原地保留
                return status::ok;
            }
        }
    }

    size_t old_size = (span.type == span_ref::kind::slab)
                          ? span.slab->region_size
                          : static_cast<size_t>(span.ext->pages) * 4096;
    void* np = nullptr;
    s = alloc_impl(bytes, flags, &np);
    if (s != status::ok) {
        return s;
    }
    size_t copy = old_size < bytes ? old_size : bytes;
    __builtin_memcpy(np, ptr, copy);
    s = free(ptr);
    if (s != status::ok) {
        (void)free(np);
        return s;
    }
    *out = np;
    return status::ok;
}

void* realloc(void* ptr, size_t bytes, const alloc_flags& flags) {
    void* p = nullptr;
    (void)realloc_impl(ptr, bytes, flags, &p);
    return p;
}

status usable_size(void* ptr, size_t* out) {
    if (ptr == nullptr || out == nullptr) {
        return status::invalid_argument;
    }
    if (!g_enabled) {
        return status::not_enabled;
    }
    span_ref span{};
    status s = locate_span(ptr, span);
    if (s != status::ok) {
        return s;
    }
    if (span.type == span_ref::kind::slab) {
        *out = span.slab->region_size;
    } else {
        *out = static_cast<size_t>(span.ext->pages) * 4096;
    }
    return status::ok;
}

status validate() {
    if (!g_enabled) {
        return status::not_enabled;
    }
    status s = bins::validate();
    if (s != status::ok) {
        return s;
    }
    return extent::validate();
}

status debug_snapshot(snapshot_t* out) {
    if (out == nullptr) {
        return status::invalid_argument;
    }
    if (!g_enabled) {
        return status::not_enabled;
    }
    out->slab_count = bins::slab_count();
    out->slab_allocated = bins::allocated_regions();
    extent::stats_t es = extent::stats();
    out->extent_live = es.live_count;
    out->extent_free = es.free_count;
    out->extent_live_pages = es.live_pages;
    out->extent_free_pages = es.free_pages;
    meta_pool::stats_t ms = meta_pool::stats();
    out->meta_slots_used = ms.in_use;
    pagemap::stats_t ps = pagemap::stats();
    out->pagemap_capacity = ps.capacity;
    out->pagemap_used = ps.used;

    uint64_t slab_total = 0;
    uint64_t slab_used = 0;
    bins::byte_stats(&slab_total, &slab_used);
    uint64_t ext_total = static_cast<uint64_t>(es.live_pages + es.free_pages) * 4096u;
    uint64_t ext_used = static_cast<uint64_t>(es.live_pages) * 4096u;
    out->used_bytes = slab_used + ext_used;
    out->total_bytes = slab_total + ext_total;
    out->free_bytes = out->total_bytes - out->used_bytes;
    out->alloc_calls = __atomic_load_n(&g_alloc_calls, __ATOMIC_RELAXED);
    out->free_calls = __atomic_load_n(&g_free_calls, __ATOMIC_RELAXED);
    out->alloc_fail_calls = __atomic_load_n(&g_alloc_fail_calls, __ATOMIC_RELAXED);
    return status::ok;
}

status debug_drain_caches() {
    if (!g_enabled) {
        return status::not_enabled;
    }
    for (uint32_t cpu = 0; cpu < g_max_cpus; ++cpu) {
        cache::cpu_cache_t* c = cache::get(cpu);
        if (c == nullptr) {
            continue;
        }
        for (uint32_t ci = 0; ci < c->nclasses; ++ci) {
            flush_bin(c, ci);
        }
    }
    return status::ok;
}

cache_stats_t debug_cache_stats() {
    cache::stats_t s = cache::stats();
    return cache_stats_t{s.alloc_hit, s.alloc_miss, s.free_hit, s.free_miss};
}

}  // namespace kemalloc
