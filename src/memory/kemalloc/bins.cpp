// 全局 size-class bins。

#include "memory/kemalloc/bins.h"

#include "memory/kemalloc/pagemap.h"
#include "memory/kemalloc/guard.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace bins {

namespace {

slab_meta_t* g_bins[sc::KEMALLOC_MAX_CLASSES];
os::lock_t g_locks[sc::KEMALLOC_MAX_CLASSES];
bool g_ready = false;


uint32_t fill_locked(uint32_t ci, void** out, uint32_t max) {
    uint32_t n = 0;
    for (slab_meta_t* m = g_bins[ci]; m != nullptr && n < max; m = m->next) {
        while (m->free_count > 0 && n < max) {
            void* p = slab_take(m);
            if (p == nullptr) {
                break;
            }
            out[n++] = p;
        }
    }
    return n;
}

uint32_t take_from_slab_locked(slab_meta_t* m, void** out, uint32_t max) {
    uint32_t n = 0;
    while (m->free_count > 0 && n < max) {
        void* p = slab_take(m);
        if (p == nullptr) {
            break;
        }
        out[n++] = p;
    }
    return n;
}

void unlink_locked(uint32_t ci, slab_meta_t* target) {
    slab_meta_t** pp = &g_bins[ci];
    while (*pp != nullptr) {
        if (*pp == target) {
            *pp = target->next;
            return;
        }
        pp = &(*pp)->next;
    }
}

// 收集本 class 的空 slab 并从链表摘除（调用方持锁）。
uint32_t collect_empty_locked(uint32_t ci, slab_meta_t** out, uint32_t max) {
    uint32_t n = 0;
    slab_meta_t* m = g_bins[ci];
    while (m != nullptr) {
        slab_meta_t* next = m->next;
        if (m->free_count == m->nregions) {
            unlink_locked(ci, m);
            if (n < max) {
                out[n++] = m;
            }
        }
        m = next;
    }
    return n;
}

constexpr uint32_t DESTROY_BATCH = 32;

}  // namespace

status init() {
    if (g_ready) {
        return status::ok;
    }
    for (uint32_t i = 0; i < sc::KEMALLOC_MAX_CLASSES; ++i) {
        os::lock_init(g_locks[i]);
        g_bins[i] = nullptr;
    }
    g_ready = true;
    return status::ok;
}

uint32_t take_batch(uint32_t ci, void** out, uint32_t max) {
    if (ci >= sc::class_count() || out == nullptr || max == 0) {
        return 0;
    }
    uint32_t n = 0;
    {
        os::irq_lock_guard g(g_locks[ci]);
        n = fill_locked(ci, out, max);
    }
    if (n == max) {
        return n;
    }
    // 锁外建新 slab。
    slab_meta_t* fresh = slab_new(ci);
    if (fresh == nullptr) {
        return n;
    }
    bool linked = false;
    {
        os::irq_lock_guard g(g_locks[ci]);
        // 复查：别的线程可能已经补上了空 region，优先用现成的。
        n += fill_locked(ci, out + n, max - n);
        if (n < max) {
            fresh->next = g_bins[ci];
            g_bins[ci] = fresh;
            linked = true;
            n += take_from_slab_locked(fresh, out + n, max - n);
        }
    }
    if (!linked) {
        slab_destroy(fresh);  // 竞争失败：新 slab 未使用，归还页/槽
    }
    return n;
}

slab_give_result give_one(uint32_t ci, void* region) {
    if (ci >= sc::class_count()) {
        return slab_give_result::invalid_pointer;
    }
    slab_meta_t* meta = static_cast<slab_meta_t*>(pagemap::lookup(region));
    if (meta == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC ||
        meta->class_index != ci) {
        return slab_give_result::invalid_pointer;
    }
    slab_meta_t* empty[DESTROY_BATCH];
    uint32_t empty_n = 0;
    slab_give_result rc = slab_give_result::invalid_pointer;
    {
        os::irq_lock_guard g(g_locks[ci]);
        rc = slab_give(meta, region);
        if (rc == slab_give_result::ok) {
            empty_n = collect_empty_locked(ci, empty, DESTROY_BATCH);
        }
    }
    for (uint32_t i = 0; i < empty_n; ++i) {
        slab_destroy(empty[i]);
    }
    return rc;
}

void give_many(uint32_t ci, void** items, uint32_t n) {
    if (ci >= sc::class_count() || items == nullptr || n == 0) {
        return;
    }
    slab_meta_t* empty[DESTROY_BATCH];
    uint32_t empty_n = 0;
    {
        os::irq_lock_guard g(g_locks[ci]);
        for (uint32_t i = 0; i < n; ++i) {
            slab_meta_t* meta = static_cast<slab_meta_t*>(pagemap::lookup(items[i]));
            if (meta == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC ||
                meta->class_index != ci) {
                continue;
            }
            (void)slab_give(meta, items[i]);
        }
        empty_n = collect_empty_locked(ci, empty, DESTROY_BATCH);
    }
    for (uint32_t i = 0; i < empty_n; ++i) {
        slab_destroy(empty[i]);
    }
}

bool region_allocated(uint32_t ci, void* region) {
    slab_meta_t* meta = static_cast<slab_meta_t*>(pagemap::lookup(region));
    if (meta == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC ||
        meta->class_index != ci) {
        return false;
    }
    os::irq_lock_guard g(g_locks[ci]);
    return slab_region_allocated(meta, region);
}

uint32_t slab_count() {
    uint32_t total = 0;
    for (uint32_t ci = 0; ci < sc::class_count(); ++ci) {
        os::irq_lock_guard g(g_locks[ci]);
        for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
            ++total;
        }
    }
    return total;
}

uint32_t allocated_regions() {
    uint32_t total = 0;
    for (uint32_t ci = 0; ci < sc::class_count(); ++ci) {
        os::irq_lock_guard g(g_locks[ci]);
        for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
            total += slab_allocated(m);
        }
    }
    return total;
}

void byte_stats(uint64_t* total_bytes, uint64_t* used_bytes) {
    uint64_t total = 0;
    uint64_t used = 0;
    for (uint32_t ci = 0; ci < sc::class_count(); ++ci) {
        os::irq_lock_guard g(g_locks[ci]);
        for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
            total += static_cast<uint64_t>(m->nregions) * m->region_size;
            used += static_cast<uint64_t>(slab_allocated(m)) * m->region_size;
        }
    }
    *total_bytes = total;
    *used_bytes = used;
}

uint32_t class_slab_count(uint32_t class_index) {
    if (class_index >= sc::class_count()) {
        return 0;
    }
    uint32_t total = 0;
    os::irq_lock_guard g(g_locks[class_index]);
    for (slab_meta_t* m = g_bins[class_index]; m != nullptr; m = m->next) {
        ++total;
    }
    return total;
}

status validate() {
    for (uint32_t ci = 0; ci < sc::class_count(); ++ci) {
        os::irq_lock_guard g(g_locks[ci]);
        uint32_t hops = 0;
        for (slab_meta_t* m = g_bins[ci]; m != nullptr; m = m->next) {
            if (++hops > 1000000u) {
                return status::internal_error;
            }
            if (!slab_valid(m) || m->class_index != ci) {
                return status::internal_error;
            }
        }
    }
    return status::ok;
}

}  // namespace bins
}  // namespace kemalloc
