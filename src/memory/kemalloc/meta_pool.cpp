// 固定槽元数据池。

#include "memory/kemalloc/meta_pool.h"

#include "memory/kemalloc/guard.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace meta_pool {

namespace {

constexpr uint32_t PAGE_SIZE = 1u << 12;
constexpr uint32_t SLOTS_PER_PAGE = PAGE_SIZE / SLOT_BYTES;

struct free_slot_t {
    free_slot_t* next;
};

os::lock_t g_lock;
bool g_lock_ready = false;
free_slot_t* g_free = nullptr;
uint32_t g_pages = 0;
uint32_t g_slots = 0;
uint32_t g_in_use = 0;


// 调用方持锁。
bool grow_locked() {
    void* page = os::alloc_pages(PAGE_SIZE, 0);
    if (page == nullptr) {
        return false;
    }
    ++g_pages;
    auto* bytes = static_cast<unsigned char*>(page);
    for (uint32_t i = 0; i < SLOTS_PER_PAGE; ++i) {
        auto* slot = reinterpret_cast<free_slot_t*>(bytes + i * SLOT_BYTES);
        slot->next = g_free;
        g_free = slot;
    }
    g_slots += SLOTS_PER_PAGE;
    return true;
}

}  // namespace

status init() {
    if (!g_lock_ready) {
        os::lock_init(g_lock);
        g_lock_ready = true;
    }
    os::irq_lock_guard g(g_lock);
    g_free = nullptr;
    g_pages = 0;
    g_slots = 0;
    g_in_use = 0;
    if (!grow_locked()) {
        return status::out_of_memory;
    }
    return status::ok;
}

void* alloc_slot() {
    os::irq_lock_guard g(g_lock);
    if (g_free == nullptr && !grow_locked()) {
        return nullptr;
    }
    free_slot_t* slot = g_free;
    g_free = slot->next;
    ++g_in_use;
    return slot;
}

void free_slot(void* slot) {
    if (slot == nullptr) {
        return;
    }
    os::irq_lock_guard g(g_lock);
    auto* s = static_cast<free_slot_t*>(slot);
    s->next = g_free;
    g_free = s;
    if (g_in_use > 0) {
        --g_in_use;
    }
}

stats_t stats() {
    os::irq_lock_guard g(g_lock);
    return stats_t{g_pages, g_slots, g_in_use};
}

}  // namespace meta_pool
}  // namespace kemalloc
