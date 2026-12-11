// page -> span 元数据哈希（开放寻址 + tombstone）。

#include "memory/kemalloc/pagemap.h"

#include "memory/kemalloc/guard.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace pagemap {

namespace {

constexpr uintptr_t EMPTY = 0;
constexpr uintptr_t TOMBSTONE = 1;  // 页地址 >= PAGE，安全
constexpr uint32_t PAGE_SIZE = 1u << 12;

struct entry_t {
    uintptr_t key;
    void* value;
};

os::lock_t g_lock;
bool g_lock_ready = false;
entry_t* g_buckets = nullptr;
uint32_t g_capacity = 0;  // 2 的幂
uint32_t g_used = 0;
uint32_t g_tombstones = 0;


uint32_t lg2_ceil_u32(uint32_t v) {
    uint32_t r = 0;
    uint32_t x = v - 1;
    while (x != 0) {
        x >>= 1;
        ++r;
    }
    return r;
}

uint32_t hash_index(uintptr_t key, uint32_t capacity) {
    uint64_t h = (key >> 12) * 0x9E3779B97F4A7C15ULL;
    uint32_t shift = 64 - lg2_ceil_u32(capacity);
    return static_cast<uint32_t>(h >> shift);
}

uint64_t bucket_bytes(uint32_t capacity) {
    return static_cast<uint64_t>(capacity) * sizeof(entry_t);
}

bool allocate_table(uint32_t capacity, entry_t** out) {
    uint64_t bytes = bucket_bytes(capacity);
    if (bytes > (1ull << 32)) {
        return false;
    }
    void* p = os::alloc_pages(static_cast<size_t>(bytes), 0);
    if (p == nullptr) {
        return false;
    }
    auto* e = static_cast<entry_t*>(p);
    __builtin_memset(e, 0, static_cast<size_t>(bytes));
    *out = e;
    return true;
}

// 调用方持锁，且已确保容量足够。
void insert_raw(entry_t* table, uint32_t capacity, uintptr_t key, void* value) {
    uint32_t i = hash_index(key, capacity);
    for (;;) {
        entry_t& e = table[i];
        if (e.key == key) {
            e.value = value;  // 覆写（split/merge 时使用）
            return;
        }
        if (e.key == EMPTY || e.key == TOMBSTONE) {
            e.key = key;
            e.value = value;
            return;
        }
        i = (i + 1) & (capacity - 1);
    }
}

bool rebuild_locked(uint32_t new_capacity) {
    entry_t* fresh = nullptr;
    if (!allocate_table(new_capacity, &fresh)) {
        return false;
    }
    for (uint32_t i = 0; i < g_capacity; ++i) {
        const entry_t& e = g_buckets[i];
        if (e.key != EMPTY && e.key != TOMBSTONE) {
            insert_raw(fresh, new_capacity, e.key, e.value);
        }
    }
    if (g_buckets != nullptr) {
        os::free_pages(g_buckets, static_cast<size_t>(bucket_bytes(g_capacity)));
    }
    g_buckets = fresh;
    g_capacity = new_capacity;
    g_tombstones = 0;
    return true;
}

// 预留 n 个新 key 的空间，必要时扩容。
bool reserve_locked(uint32_t n) {
    for (;;) {
        uint64_t projected = static_cast<uint64_t>(g_used) + g_tombstones + n;
        if (projected * 10 <= static_cast<uint64_t>(g_capacity) * 7) {
            return true;
        }
        if (!rebuild_locked(g_capacity * 2)) {
            return false;
        }
    }
}

}  // namespace

status init() {
    if (!g_lock_ready) {
        os::lock_init(g_lock);
        g_lock_ready = true;
    }
    os::irq_lock_guard g(g_lock);
    if (g_buckets != nullptr) {
        os::free_pages(g_buckets, static_cast<size_t>(bucket_bytes(g_capacity)));
        g_buckets = nullptr;
    }
    g_capacity = 0;
    g_used = 0;
    g_tombstones = 0;
    if (!rebuild_locked(1024)) {
        return status::out_of_memory;
    }
    return status::ok;
}

bool insert_range(void* base, size_t bytes, void* meta) {
    if (base == nullptr || bytes == 0) {
        return false;
    }
    uintptr_t start = reinterpret_cast<uintptr_t>(base) & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    uint32_t pages = static_cast<uint32_t>((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    os::irq_lock_guard g(g_lock);
    if (!reserve_locked(pages)) {
        return false;
    }
    for (uint32_t i = 0; i < pages; ++i) {
        uintptr_t key = start + static_cast<uintptr_t>(i) * PAGE_SIZE;
        uint32_t idx = hash_index(key, g_capacity);
        uint32_t first_tomb = UINT32_MAX;
        bool placed = false;
        for (;;) {
            entry_t& e = g_buckets[idx];
            if (e.key == key) {
                // 已有 key：覆写。必须先扫完整探测链，避免 tombstone 前插
                // 造成同一 key 出现两次（删除只摘到一个，残留一条幽灵项）。
                e.value = meta;
                placed = true;
                break;
            }
            if (e.key == TOMBSTONE && first_tomb == UINT32_MAX) {
                first_tomb = idx;
            }
            if (e.key == EMPTY) {
                if (first_tomb != UINT32_MAX) {
                    entry_t& t = g_buckets[first_tomb];
                    t.key = key;
                    t.value = meta;
                    ++g_used;
                    if (g_tombstones > 0) {
                        --g_tombstones;
                    }
                } else {
                    e.key = key;
                    e.value = meta;
                    ++g_used;
                }
                placed = true;
                break;
            }
            idx = (idx + 1) & (g_capacity - 1);
        }
        if (!placed) {
            return false;
        }
    }
    return true;
}

void remove_range(void* base, size_t bytes) {
    if (base == nullptr || bytes == 0) {
        return;
    }
    uintptr_t start = reinterpret_cast<uintptr_t>(base) & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    uint32_t pages = static_cast<uint32_t>((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    os::irq_lock_guard g(g_lock);
    for (uint32_t i = 0; i < pages; ++i) {
        uintptr_t key = start + static_cast<uintptr_t>(i) * PAGE_SIZE;
        uint32_t idx = hash_index(key, g_capacity);
        for (;;) {
            entry_t& e = g_buckets[idx];
            if (e.key == EMPTY) {
                break;
            }
            if (e.key == key) {
                e.key = TOMBSTONE;
                e.value = nullptr;
                if (g_used > 0) {
                    --g_used;
                }
                ++g_tombstones;
                // 继续探测：历史上可能留下重复 key，一并清掉。
            }
            idx = (idx + 1) & (g_capacity - 1);
        }
    }
}

void* lookup(void* ptr) {
    if (ptr == nullptr) {
        return nullptr;
    }
    uintptr_t key = reinterpret_cast<uintptr_t>(ptr) & ~(static_cast<uintptr_t>(PAGE_SIZE) - 1);
    os::irq_lock_guard g(g_lock);
    uint32_t idx = hash_index(key, g_capacity);
    for (uint32_t probe = 0; probe < g_capacity; ++probe) {
        const entry_t& e = g_buckets[idx];
        if (e.key == EMPTY) {
            return nullptr;
        }
        if (e.key == key) {
            return e.value;
        }
        idx = (idx + 1) & (g_capacity - 1);
    }
    return nullptr;
}

stats_t stats() {
    os::irq_lock_guard g(g_lock);
    return stats_t{g_capacity, g_used, g_tombstones};
}

}  // namespace pagemap
}  // namespace kemalloc
