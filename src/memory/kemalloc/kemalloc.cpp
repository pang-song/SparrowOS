// kemalloc 主干：enable / alloc / free / realloc / validate。
//
// Phase 1 单线程等价物直接走全局 bins（每 class 一条 slab 链表）；per-CPU
// cache 属 Phase 2，本文件的慢路径就是将来的补货路径。锁秩序：全局一把
// 自旋锁（先关中断再上锁），页分配在锁外完成、回锁重试。

#include "memory/kemalloc/kemalloc.h"

#include "memory/kemalloc/port.h"
#include "memory/kemalloc/sc.h"
#include "memory/kemalloc/slab.h"

namespace kemalloc {

namespace {

constexpr uint32_t DEFAULT_SMALL_MAX = 4096;
constexpr uint32_t DEFAULT_MAX = 4u * 1024u * 1024u;
constexpr uint32_t PAGE_SIZE = 1u << 12;

// BSS 边界参数：enable() 读取一次。
uint32_t g_small_max = DEFAULT_SMALL_MAX;
uint32_t g_max = DEFAULT_MAX;

bool g_enabled = false;
bool g_lock_ready = false;
os::lock_t g_lock;

slab_meta_t* g_bins[sc::KEMALLOC_MAX_CLASSES];

// 先关中断、再上锁（宪法 §3.3 / 设计 §4.3）。宿主侧 irq_save 为 no-op。
struct irq_lock_guard {
    os::lock_t& lock;
    uint64_t token;
    explicit irq_lock_guard(os::lock_t& l) : lock(l), token(os::irq_save()) {
        os::lock_acquire(lock);
    }
    ~irq_lock_guard() {
        os::lock_release(lock);
        os::irq_restore(token);
    }
    irq_lock_guard(const irq_lock_guard&) = delete;
    irq_lock_guard& operator=(const irq_lock_guard&) = delete;
};

// 地址 -> slab 元数据。ptr 必须落在 slab 数据区，且是 region 起点。
status locate(void* ptr, slab_meta_t** out_meta, uint32_t* out_index) {
    os::page_block blk{};
    if (!os::locate_pages(ptr, blk) || blk.base == nullptr || blk.bytes < PAGE_SIZE) {
        return status::invalid_pointer;
    }
    auto* meta = reinterpret_cast<slab_meta_t*>(
        static_cast<unsigned char*>(blk.base) + blk.bytes - PAGE_SIZE);
    if (meta->magic != KEMALLOC_SLAB_MAGIC) {
        return status::invalid_pointer;
    }
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t base = reinterpret_cast<uintptr_t>(meta->base);
    if (p < base) {
        return status::invalid_pointer;
    }
    uintptr_t off = p - base;
    if (meta->region_size == 0 || off % meta->region_size != 0) {
        return status::invalid_pointer;
    }
    uint32_t index = static_cast<uint32_t>(off / meta->region_size);
    if (index >= meta->nregions) {
        return status::invalid_pointer;
    }
    *out_meta = meta;
    *out_index = index;
    return status::ok;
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
void set_max(uint32_t bytes) { g_max = bytes; }
uint32_t max_allocation() { return g_max; }

status enable() {
    if (g_enabled) {
        return status::already_enabled;
    }
    if (g_small_max > g_max) {
        return status::invalid_config;
    }
    status s = sc::build(g_small_max);
    if (s != status::ok) {
        return s;
    }
    if (!g_lock_ready) {
        os::lock_init(g_lock);
        g_lock_ready = true;
    }
    __builtin_memset(g_bins, 0, sizeof(g_bins));
    g_enabled = true;
    return status::ok;
}

bool is_enabled() { return g_enabled; }

// Phase 2 占位：per-CPU cache 尚未实现，enable() 之后慢路径即可用。
// 返回 ok 表示「本 CPU 可以继续分配」，不改变任何状态。
status per_cpu_init(uint32_t cpu) {
    (void)cpu;
    return g_enabled ? status::ok : status::not_enabled;
}

status alloc_impl(size_t bytes, const alloc_flags& flags, void** out) {
    if (out == nullptr) {
        return status::invalid_argument;
    }
    if (bytes == 0) {
        return status::invalid_argument;
    }
    if (!g_enabled) {
        return status::not_enabled;
    }
    if (bytes > g_max) {
        return status::size_too_large;
    }
    if (bytes > g_small_max) {
        return status::unsupported;  // Phase 3 extent 路径
    }
    int ci = sc::lookup(bytes, flags.align_log2);
    if (ci < 0) {
        return status::invalid_argument;
    }

    for (;;) {
        {
            irq_lock_guard g(g_lock);
            for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
                if (m->free_count == 0) {
                    continue;
                }
                void* p = slab_take(m);
                if (p != nullptr) {
                    *out = p;
                    return status::ok;
                }
            }
        }
        // 锁外分配新 slab，再回锁挂链；本轮循环会重新扫描。
        slab_meta_t* fresh = slab_new(static_cast<uint32_t>(ci));
        if (fresh == nullptr) {
            return status::out_of_memory;
        }
        {
            irq_lock_guard g(g_lock);
            fresh->next = g_bins[ci];
            g_bins[ci] = fresh;
        }
    }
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
    slab_meta_t* meta = nullptr;
    uint32_t index = 0;
    status s = locate(ptr, &meta, &index);
    if (s != status::ok) {
        return s;
    }
    irq_lock_guard g(g_lock);
    switch (slab_give(meta, ptr)) {
        case slab_give_result::ok:
            return status::ok;
        case slab_give_result::double_free:
            return status::double_free;
        case slab_give_result::invalid_pointer:
            return status::invalid_pointer;
    }
    return status::internal_error;
}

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
    if (!g_enabled) {
        return status::not_enabled;
    }
    if (bytes > g_max) {
        return status::size_too_large;
    }
    if (bytes > g_small_max) {
        return status::unsupported;
    }
    int new_ci = sc::lookup(bytes, flags.align_log2);
    if (new_ci < 0) {
        return status::invalid_argument;
    }
    slab_meta_t* old_meta = nullptr;
    uint32_t old_index = 0;
    status s = locate(ptr, &old_meta, &old_index);
    if (s != status::ok) {
        return s;
    }
    if (static_cast<int>(old_meta->class_index) == new_ci) {
        *out = ptr;  // 同一档：原地扩缩
        return status::ok;
    }
    void* np = nullptr;
    s = alloc_impl(bytes, flags, &np);
    if (s != status::ok) {
        return s;
    }
    size_t copy = old_meta->region_size;
    if (copy > bytes) {
        copy = bytes;
    }
    __builtin_memcpy(np, ptr, copy);
    s = free(ptr);
    if (s != status::ok) {
        (void)free(np);  // 回滚，不泄漏新块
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

status validate() {
    if (!g_enabled) {
        return status::not_enabled;
    }
    irq_lock_guard g(g_lock);
    for (uint32_t ci = 0; ci < sc::class_count(); ++ci) {
        uint32_t hops = 0;
        for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
            if (++hops > 1000000u) {
                return status::internal_error;  // 链表成环
            }
            if (!slab_valid(m) || m->class_index != ci) {
                return status::internal_error;
            }
        }
    }
    return status::ok;
}

status debug_stats(uint32_t* out_slabs, uint32_t* out_allocated) {
    if (out_slabs == nullptr || out_allocated == nullptr) {
        return status::invalid_argument;
    }
    if (!g_enabled) {
        return status::not_enabled;
    }
    irq_lock_guard g(g_lock);
    uint32_t slabs = 0;
    uint32_t allocated = 0;
    for (uint32_t ci = 0; ci < sc::class_count(); ++ci) {
        for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
            ++slabs;
            allocated += slab_allocated(m);
        }
    }
    *out_slabs = slabs;
    *out_allocated = allocated;
    return status::ok;
}

}  // namespace kemalloc
