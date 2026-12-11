// extent 大对象层：页粒度 span + 按页数分档 free-list。

#include "memory/kemalloc/extent.h"

#include "memory/kemalloc/meta_pool.h"
#include "memory/kemalloc/pagemap.h"
#include "memory/kemalloc/guard.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace extent {

namespace {

constexpr uint32_t PAGE_SIZE = 1u << 12;
constexpr uint32_t MAX_PAGES = (4u * 1024u * 1024u) / PAGE_SIZE;  // 4 MiB / 4 KiB

os::lock_t g_lock;
bool g_lock_ready = false;
extent_meta_t* g_free[MAX_PAGES + 1];

uint32_t g_live_count = 0;
uint32_t g_live_pages = 0;
uint32_t g_free_count = 0;
uint32_t g_free_pages = 0;


uint32_t bucket_of(uint32_t pages) {
    return pages > MAX_PAGES ? MAX_PAGES : pages;  // merge 可能超过单次请求上限
}

void push_free_locked(extent_meta_t* m) {
    uint32_t bucket = bucket_of(m->pages);
    m->freed_us = os::now_us();
    m->next = g_free[bucket];
    g_free[bucket] = m;
    ++g_free_count;
    g_free_pages += m->pages;
}

bool unlink_free_locked(extent_meta_t* target) {
    uint32_t bucket = bucket_of(target->pages);
    extent_meta_t** pp = &g_free[bucket];
    while (*pp != nullptr) {
        if (*pp == target) {
            *pp = target->next;
            target->next = nullptr;
            if (g_free_count > 0) {
                --g_free_count;
            }
            if (g_free_pages >= target->pages) {
                g_free_pages -= target->pages;
            }
            return true;
        }
        pp = &(*pp)->next;
    }
    return false;
}

extent_meta_t* find_fit_locked(uint32_t pages) {
    for (uint32_t p = bucket_of(pages); p <= MAX_PAGES; ++p) {
        if (g_free[p] != nullptr) {
            extent_meta_t* m = g_free[p];
            g_free[p] = m->next;
            m->next = nullptr;
            if (g_free_count > 0) {
                --g_free_count;
            }
            if (g_free_pages >= m->pages) {
                g_free_pages -= m->pages;
            }
            return m;
        }
    }
    return nullptr;
}

}  // namespace

bool is_extent(const void* meta) {
    if (meta == nullptr) {
        return false;
    }
    return *static_cast<const uint64_t*>(meta) == KEMALLOC_EXTENT_MAGIC;
}

bool has_free() {
    os::irq_lock_guard g(g_lock);
    return g_free_count != 0;
}

void sweep_idle(uint64_t now_us, uint64_t idle_us, sweep_result& out) {
    out.spans = 0;
    out.pages = 0;
    if (idle_us == 0) {
        return;
    }
    os::irq_lock_guard g(g_lock);
    for (uint32_t p = 1; p <= MAX_PAGES; ++p) {
        extent_meta_t** pp = &g_free[p];
        while (*pp != nullptr) {
            extent_meta_t* m = *pp;
            bool old = (m->freed_us != 0) && (now_us >= m->freed_us) &&
                       (now_us - m->freed_us >= idle_us);
            if (!old) {
                pp = &m->next;
                continue;
            }
            *pp = m->next;
            if (g_free_count > 0) {
                --g_free_count;
            }
            if (g_free_pages >= m->pages) {
                g_free_pages -= m->pages;
            }
            void* base = m->base;
            uint32_t pages = m->pages;
            pagemap::remove_range(base, static_cast<size_t>(pages) * PAGE_SIZE);
            m->magic = 0;
            meta_pool::free_slot(m);
            os::free_pages(base, static_cast<size_t>(pages) * PAGE_SIZE);
            ++out.spans;
            out.pages += pages;
            // *pp 保持不变（已指向下一个）
        }
    }
}

bool is_live(void* ptr) {
    if (ptr == nullptr) {
        return false;
    }
    void* raw = pagemap::lookup(ptr);
    if (!is_extent(raw)) {
        return false;
    }
    auto* m = static_cast<extent_meta_t*>(raw);
    if (m->base != ptr) {
        return false;
    }
    os::irq_lock_guard g(g_lock);
    return m->is_free == 0;
}

status init() {
    if (!g_lock_ready) {
        os::lock_init(g_lock);
        g_lock_ready = true;
    }
    os::irq_lock_guard g(g_lock);
    for (uint32_t i = 0; i <= MAX_PAGES; ++i) {
        g_free[i] = nullptr;
    }
    g_live_count = 0;
    g_live_pages = 0;
    g_free_count = 0;
    g_free_pages = 0;
    return status::ok;
}

void* alloc(size_t bytes, uint8_t align_log2) {
    if (bytes == 0 || align_log2 > 12) {
        return nullptr;
    }
    uint32_t pages = static_cast<uint32_t>((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    if (pages == 0 || pages > MAX_PAGES) {
        return nullptr;
    }

    // 先尝试复用空闲 extent（可在锁内 split）。
    {
        os::irq_lock_guard g(g_lock);
        extent_meta_t* m = find_fit_locked(pages);
        if (m != nullptr) {
            uint32_t old_pages = m->pages;
            if (old_pages > pages) {
                uint32_t tail_pages = old_pages - pages;
                void* tail_base = static_cast<unsigned char*>(m->base) +
                                  static_cast<size_t>(pages) * PAGE_SIZE;
                extent_meta_t* tail = static_cast<extent_meta_t*>(meta_pool::alloc_slot());
                if (tail != nullptr &&
                    pagemap::insert_range(tail_base, static_cast<size_t>(tail_pages) * PAGE_SIZE,
                                          tail)) {
                    __builtin_memset(tail, 0, sizeof(*tail));
                    tail->magic = KEMALLOC_EXTENT_MAGIC;
                    tail->base = tail_base;
                    tail->pages = tail_pages;
                    tail->is_free = 1;
                    m->pages = pages;
                    push_free_locked(tail);
                } else {
                    if (tail != nullptr) {
                        meta_pool::free_slot(tail);
                    }
                    // split 失败：整段交出，避免状态不完整。
                    pages = old_pages;
                }
            }
            m->is_free = 0;
            ++g_live_count;
            g_live_pages += pages;
            return m->base;
        }
    }

    // 空闲集没有合适的：锁外取页 + 元数据。
    void* base = os::alloc_pages(static_cast<size_t>(pages) * PAGE_SIZE, 0);
    if (base == nullptr) {
        return nullptr;
    }
    void* slot = meta_pool::alloc_slot();
    if (slot == nullptr) {
        os::free_pages(base, static_cast<size_t>(pages) * PAGE_SIZE);
        return nullptr;
    }
    if (!pagemap::insert_range(base, static_cast<size_t>(pages) * PAGE_SIZE, slot)) {
        meta_pool::free_slot(slot);
        os::free_pages(base, static_cast<size_t>(pages) * PAGE_SIZE);
        return nullptr;
    }
    auto* m = static_cast<extent_meta_t*>(slot);
    __builtin_memset(m, 0, sizeof(*m));
    m->magic = KEMALLOC_EXTENT_MAGIC;
    m->base = base;
    m->pages = pages;
    m->is_free = 0;
    {
        os::irq_lock_guard g(g_lock);
        ++g_live_count;
        g_live_pages += pages;
    }
    return base;
}

bool free(void* ptr) {
    if (ptr == nullptr) {
        return false;
    }
    void* raw = pagemap::lookup(ptr);
    if (!is_extent(raw)) {
        return false;
    }
    auto* m = static_cast<extent_meta_t*>(raw);
    if (m->base != ptr) {
        return false;  // 只接受 extent 起点
    }
    os::irq_lock_guard g(g_lock);
    if (m->is_free) {
        return false;  // double free
    }
    m->is_free = 1;
    if (g_live_count > 0) {
        --g_live_count;
    }
    if (g_live_pages >= m->pages) {
        g_live_pages -= m->pages;
    }

    // 与后邻合并。
    for (;;) {
        void* next_base = static_cast<unsigned char*>(m->base) +
                          static_cast<size_t>(m->pages) * PAGE_SIZE;
        void* raw_next = pagemap::lookup(next_base);
        if (!is_extent(raw_next)) {
            break;
        }
        auto* next = static_cast<extent_meta_t*>(raw_next);
        if (next == m || next->base != next_base || !next->is_free) {
            break;
        }
        if (!unlink_free_locked(next)) {
            break;
        }
        // 后邻的所有页改指到合并后的 m（覆写现有 key）。
        pagemap::insert_range(next->base, static_cast<size_t>(next->pages) * PAGE_SIZE, m);
        m->pages += next->pages;
        next->magic = 0;
        meta_pool::free_slot(next);
    }

    // 与前邻合并。
    if (reinterpret_cast<uintptr_t>(m->base) > PAGE_SIZE) {
        void* prev_probe = static_cast<unsigned char*>(m->base) - PAGE_SIZE;
        void* raw_prev = pagemap::lookup(prev_probe);
        if (is_extent(raw_prev)) {
            auto* prev = static_cast<extent_meta_t*>(raw_prev);
            void* prev_end = static_cast<unsigned char*>(prev->base) +
                             static_cast<size_t>(prev->pages) * PAGE_SIZE;
            if (prev != m && prev->is_free && prev_end == m->base &&
                unlink_free_locked(prev)) {
                pagemap::insert_range(prev->base, static_cast<size_t>(prev->pages) * PAGE_SIZE, m);
                m->base = prev->base;
                m->pages += prev->pages;
                prev->magic = 0;
                meta_pool::free_slot(prev);
            }
        }
    }

    push_free_locked(m);
    return true;
}

stats_t stats() {
    os::irq_lock_guard g(g_lock);
    return stats_t{g_live_count, g_live_pages, g_free_count, g_free_pages};
}

status validate() {
    os::irq_lock_guard g(g_lock);
    for (uint32_t p = 1; p <= MAX_PAGES; ++p) {
        uint32_t hops = 0;
        for (extent_meta_t* m = g_free[p]; m != nullptr; m = m->next) {
            if (++hops > 1000000u) {
                return status::internal_error;
            }
            if (m->magic != KEMALLOC_EXTENT_MAGIC || bucket_of(m->pages) != p || m->is_free == 0) {
                return status::internal_error;
            }
            if (pagemap::lookup(m->base) != m) {
                return status::internal_error;
            }
        }
    }
    return status::ok;
}

}  // namespace extent
}  // namespace kemalloc
