// per-CPU cache_bin 实现（含 sweeper 协调的短临界区锁）。

#include "abi/base_types.h"
#include "memory/kemalloc/cache.h"

#include "memory/kemalloc/guard.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace cache {

namespace {

constexpr u32 PAGE_SIZE = 1u << 12;
constexpr u32 MAX_CPUS_HARD = 256;

cpu_cache_t* g_caches[MAX_CPUS_HARD];
u32 g_max_cpus = 0;

u64 g_alloc_hit = 0;
u64 g_alloc_miss = 0;
u64 g_free_hit = 0;
u64 g_free_miss = 0;

}  // namespace

status init(u32 max_cpus) {
    if (max_cpus == 0 || max_cpus > MAX_CPUS_HARD) {
        return status::invalid_config;
    }
    g_max_cpus = max_cpus;
    for (u32 i = 0; i < MAX_CPUS_HARD; ++i) {
        __atomic_store_n(&g_caches[i], static_cast<cpu_cache_t*>(nullptr),
                         __ATOMIC_RELAXED);
    }
    g_alloc_hit = g_alloc_miss = g_free_hit = g_free_miss = 0;
    return status::ok;
}

cpu_cache_t* get(u32 cpu) {
    if (cpu >= g_max_cpus) {
        return nullptr;
    }
    return __atomic_load_n(&g_caches[cpu], __ATOMIC_ACQUIRE);
}

cpu_cache_t* install(u32 cpu) {
    if (cpu >= g_max_cpus) {
        return nullptr;
    }
    cpu_cache_t* existing = __atomic_load_n(&g_caches[cpu], __ATOMIC_ACQUIRE);
    if (existing != nullptr) {
        return existing;
    }
    u32 nclasses = sc::class_count();
    size_t header = sizeof(cpu_cache_t);
    size_t stacks = static_cast<size_t>(nclasses) * BIN_CAP * sizeof(void*);
    size_t bytes = header + stacks;
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    void* block = os::alloc_pages(pages * PAGE_SIZE, 0);
    if (block == nullptr) {
        return nullptr;
    }
    auto* c = static_cast<cpu_cache_t*>(block);
    __builtin_memset(c, 0, sizeof(cpu_cache_t));
    c->cpu = cpu;
    c->nclasses = nclasses;
    c->last_use_us = 0;
    os::lock_init(c->lock);
    void** tail = reinterpret_cast<void**>(static_cast<unsigned char*>(block) + header);
    for (u32 i = 0; i < nclasses; ++i) {
        c->bins[i].count = 0;
        c->bins[i].cap = BIN_CAP;
        c->bins[i].stack = tail + static_cast<size_t>(i) * BIN_CAP;
    }
    cpu_cache_t* prev = __atomic_exchange_n(&g_caches[cpu], c, __ATOMIC_ACQ_REL);
    if (prev != nullptr) {
        os::free_pages(c, pages * PAGE_SIZE);
        return prev;
    }
    return c;
}

void teardown_all() {
    for (u32 i = 0; i < g_max_cpus; ++i) {
        cpu_cache_t* c = __atomic_exchange_n(&g_caches[i], static_cast<cpu_cache_t*>(nullptr),
                                             __ATOMIC_ACQ_REL);
        if (c != nullptr) {
            u32 nclasses = c->nclasses;
            size_t bytes = sizeof(cpu_cache_t) +
                           static_cast<size_t>(nclasses) * BIN_CAP * sizeof(void*);
            size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
            os::free_pages(c, pages * PAGE_SIZE);
        }
    }
}

bool try_pop(cpu_cache_t* c, u32 ci, void** out) {
    if (c == nullptr || ci >= c->nclasses) {
        return false;
    }
    os::irq_lock_guard g(c->lock);
    bin_t& b = c->bins[ci];
    if (b.count == 0) {
        return false;
    }
    --b.count;
    *out = b.stack[b.count];
    return true;
}

bool try_push(cpu_cache_t* c, u32 ci, void* ptr) {
    if (c == nullptr || ci >= c->nclasses) {
        return false;
    }
    os::irq_lock_guard g(c->lock);
    bin_t& b = c->bins[ci];
    if (b.count >= b.cap) {
        return false;
    }
    for (u32 i = 0; i < b.count; ++i) {
        if (b.stack[i] == ptr) {
            return false;  // 同一 cache 内重复：按 double-free 处理
        }
    }
    b.stack[b.count++] = ptr;
    return true;
}

u32 fill_bin(cpu_cache_t* c, u32 ci, void** items, u32 n) {
    if (c == nullptr || ci >= c->nclasses || items == nullptr) {
        return 0;
    }
    os::irq_lock_guard g(c->lock);
    bin_t& b = c->bins[ci];
    u32 room = b.cap - b.count;
    u32 k = n < room ? n : room;
    for (u32 i = 0; i < k; ++i) {
        b.stack[b.count++] = items[i];
    }
    return k;
}

u32 drain_bin(cpu_cache_t* c, u32 ci, void** out, u32 max) {
    if (c == nullptr || ci >= c->nclasses || out == nullptr || max == 0) {
        return 0;
    }
    os::irq_lock_guard g(c->lock);
    bin_t& b = c->bins[ci];
    u32 k = b.count < max ? b.count : max;
    for (u32 i = 0; i < k; ++i) {
        out[i] = b.stack[b.count - 1 - i];
    }
    b.count -= k;
    return k;
}

u32 count(cpu_cache_t* c, u32 ci) {
    if (c == nullptr || ci >= c->nclasses) {
        return 0;
    }
    os::irq_lock_guard g(c->lock);
    return c->bins[ci].count;
}

bool contains(cpu_cache_t* c, u32 ci, void* ptr) {
    if (c == nullptr || ci >= c->nclasses) {
        return false;
    }
    os::irq_lock_guard g(c->lock);
    const bin_t& b = c->bins[ci];
    for (u32 i = 0; i < b.count; ++i) {
        if (b.stack[i] == ptr) {
            return true;
        }
    }
    return false;
}

void touch(cpu_cache_t* c) {
    if (c == nullptr) {
        return;
    }
    __atomic_store_n(&c->last_use_us, os::now_us(), __ATOMIC_RELAXED);
}

u64 last_use(cpu_cache_t* c) {
    if (c == nullptr) {
        return 0;
    }
    return __atomic_load_n(&c->last_use_us, __ATOMIC_RELAXED);
}

stats_t stats() {
    return stats_t{__atomic_load_n(&g_alloc_hit, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_alloc_miss, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_free_hit, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_free_miss, __ATOMIC_RELAXED)};
}

void record_alloc_hit() { __atomic_fetch_add(&g_alloc_hit, 1, __ATOMIC_RELAXED); }
void record_alloc_miss() { __atomic_fetch_add(&g_alloc_miss, 1, __ATOMIC_RELAXED); }
void record_free_hit() { __atomic_fetch_add(&g_free_hit, 1, __ATOMIC_RELAXED); }
void record_free_miss() { __atomic_fetch_add(&g_free_miss, 1, __ATOMIC_RELAXED); }

}  // namespace cache
}  // namespace kemalloc
