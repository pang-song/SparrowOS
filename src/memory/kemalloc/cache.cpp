// per-CPU cache_bin 实现。

#include "memory/kemalloc/cache.h"

#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace cache {

namespace {

constexpr uint32_t PAGE_SIZE = 1u << 12;
constexpr uint32_t MAX_CPUS_HARD = 256;

cpu_cache_t* g_caches[MAX_CPUS_HARD];
uint32_t g_max_cpus = 0;

uint64_t g_alloc_hit = 0;
uint64_t g_alloc_miss = 0;
uint64_t g_free_hit = 0;
uint64_t g_free_miss = 0;

}  // namespace

status init(uint32_t max_cpus) {
    if (max_cpus == 0 || max_cpus > MAX_CPUS_HARD) {
        return status::invalid_config;
    }
    g_max_cpus = max_cpus;
    for (uint32_t i = 0; i < MAX_CPUS_HARD; ++i) {
        __atomic_store_n(&g_caches[i], static_cast<cpu_cache_t*>(nullptr),
                         __ATOMIC_RELAXED);
    }
    g_alloc_hit = g_alloc_miss = g_free_hit = g_free_miss = 0;
    return status::ok;
}

cpu_cache_t* get(uint32_t cpu) {
    if (cpu >= g_max_cpus) {
        return nullptr;
    }
    return __atomic_load_n(&g_caches[cpu], __ATOMIC_ACQUIRE);
}

cpu_cache_t* install(uint32_t cpu) {
    if (cpu >= g_max_cpus) {
        return nullptr;
    }
    cpu_cache_t* existing = __atomic_load_n(&g_caches[cpu], __ATOMIC_ACQUIRE);
    if (existing != nullptr) {
        return existing;
    }
    uint32_t nclasses = sc::class_count();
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
    void** tail = reinterpret_cast<void**>(static_cast<unsigned char*>(block) + header);
    for (uint32_t i = 0; i < nclasses; ++i) {
        c->bins[i].count = 0;
        c->bins[i].cap = BIN_CAP;
        c->bins[i].stack = tail + static_cast<size_t>(i) * BIN_CAP;
    }
    cpu_cache_t* prev = __atomic_exchange_n(&g_caches[cpu], c, __ATOMIC_ACQ_REL);
    if (prev != nullptr) {
        // 已有别的线程先挂上了：保留先挂的，释放本块。
        os::free_pages(c, pages * PAGE_SIZE);
        return prev;
    }
    return c;
}

void teardown_all() {
    for (uint32_t i = 0; i < g_max_cpus; ++i) {
        cpu_cache_t* c = __atomic_exchange_n(&g_caches[i], static_cast<cpu_cache_t*>(nullptr),
                                             __ATOMIC_ACQ_REL);
        if (c != nullptr) {
            uint32_t nclasses = c->nclasses;
            size_t bytes = sizeof(cpu_cache_t) +
                           static_cast<size_t>(nclasses) * BIN_CAP * sizeof(void*);
            size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
            os::free_pages(c, pages * PAGE_SIZE);
        }
    }
}

bool try_pop(cpu_cache_t* c, uint32_t ci, void** out) {
    if (c == nullptr || ci >= c->nclasses) {
        return false;
    }
    bin_t& b = c->bins[ci];
    if (b.count == 0) {
        return false;
    }
    --b.count;
    *out = b.stack[b.count];
    return true;
}

bool try_push(cpu_cache_t* c, uint32_t ci, void* ptr) {
    if (c == nullptr || ci >= c->nclasses) {
        return false;
    }
    bin_t& b = c->bins[ci];
    if (b.count >= b.cap) {
        return false;
    }
    for (uint32_t i = 0; i < b.count; ++i) {
        if (b.stack[i] == ptr) {
            return false;  // 重复指针：按 double-free 处理
        }
    }
    b.stack[b.count++] = ptr;
    return true;
}

uint32_t count(const cpu_cache_t* c, uint32_t ci) {
    if (c == nullptr || ci >= c->nclasses) {
        return 0;
    }
    return c->bins[ci].count;
}

bool contains(const cpu_cache_t* c, uint32_t ci, void* ptr) {
    if (c == nullptr || ci >= c->nclasses) {
        return false;
    }
    const bin_t& b = c->bins[ci];
    for (uint32_t i = 0; i < b.count; ++i) {
        if (b.stack[i] == ptr) {
            return true;
        }
    }
    return false;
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
