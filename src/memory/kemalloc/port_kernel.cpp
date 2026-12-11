// kemalloc 内核移植层（Phase 0 骨架；本阶段不接入 kernel.elf）。
//
// 映射（wbs §1.1 / 设计 §4.13）：
//   alloc_pages/free_pages -> FreePagesAllocator（exact 页）
//   lock_t                 -> spintrylock_cpp_t（核心保证先 cli 再 lock）
//   irq_save/irq_restore   -> pushfq/pop + cli / popfq
//   cpu_id                 -> fast_get_processor_id()（GS）
//   now_us                 -> ktime::get_microsecond_stamp()
//   fatal                  -> panic_v2
//   log                    -> pr_info
//
// 地址 -> slab：本阶段用移植层的页块登记表（线性扫描）实现 locate_pages；
// Phase 3 引入 extent 映射后替换。登记表只记页粒度块，不是每分配头。

#include "memory/kemalloc/port.h"

#include <new>

#include "arch/x86_64/cpuid_intel.h"  // fast_get_processor_id
#include "boot/panic_v2.h"
#include "ktime.h"
#include "log/printk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/memory_base.h"
#include "util/lock.h"

namespace kemalloc {
namespace os {

namespace {

constexpr uint32_t PAGE_SIZE = 1u << 12;
constexpr uint32_t PAGE_REGISTRY_CAP = 4096;

struct page_entry {
    uintptr_t base;
    size_t bytes;
};

page_entry g_registry[PAGE_REGISTRY_CAP];
uint32_t g_registry_count = 0;
uint8_t g_registry_lock = 0;  // 0 = free；用 GCC 原子内建，避免全局构造

inline void reg_lock() {
    while (__atomic_test_and_set(&g_registry_lock, __ATOMIC_ACQUIRE)) {
        asm volatile("pause" ::: "memory");
    }
}
inline void reg_unlock() { __atomic_clear(&g_registry_lock, __ATOMIC_RELEASE); }

inline uint64_t irq_save_impl() {
    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory", "cc");
    return flags;
}
inline void irq_restore_impl(uint64_t flags) {
    asm volatile("pushq %0; popfq" ::"r"(flags) : "memory", "cc");
}

inline spintrylock_cpp_t* spin_of(lock_t& lock) {
    return reinterpret_cast<spintrylock_cpp_t*>(lock.storage);
}

}  // namespace

void lock_init(lock_t& lock) { new (lock.storage) spintrylock_cpp_t(); }
void lock_acquire(lock_t& lock) { spin_of(lock)->lock(); }
void lock_release(lock_t& lock) { spin_of(lock)->unlock(); }
bool lock_try_acquire(lock_t& lock) { return spin_of(lock)->try_lock(); }

void* alloc_pages(size_t bytes, uint8_t align_log2) {
    if (bytes == 0) {
        return nullptr;
    }
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.exact_alloc = 1;  // 精确页分配，free 必须 exact=true
    params.align_log2 = (align_log2 < 12) ? 12 : align_log2;
    KURD_t kurd{};
    phyaddr_t pa = FreePagesAllocator::alloc(bytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        return nullptr;
    }
    void* va = reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    reg_lock();
    if (g_registry_count >= PAGE_REGISTRY_CAP) {
        reg_unlock();
        FreePagesAllocator::free(pa, bytes, true);
        return nullptr;
    }
    g_registry[g_registry_count++] = page_entry{reinterpret_cast<uintptr_t>(va), bytes};
    reg_unlock();
    return va;
}

void free_pages(void* base, size_t bytes) {
    if (base == nullptr) {
        return;
    }
    uintptr_t va = reinterpret_cast<uintptr_t>(base);
    reg_lock();
    for (uint32_t i = 0; i < g_registry_count; ++i) {
        if (g_registry[i].base == va) {
            g_registry[i] = g_registry[g_registry_count - 1];
            --g_registry_count;
            break;
        }
    }
    reg_unlock();
    phyaddr_t pa = static_cast<phyaddr_t>(va - main_window_vbase);
    (void)FreePagesAllocator::free(pa, bytes, true);
}

bool locate_pages(void* ptr, page_block& out) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    reg_lock();
    for (uint32_t i = 0; i < g_registry_count; ++i) {
        uintptr_t b = g_registry[i].base;
        if (p >= b && p < b + g_registry[i].bytes) {
            out.base = reinterpret_cast<void*>(b);
            out.bytes = g_registry[i].bytes;
            reg_unlock();
            return true;
        }
    }
    reg_unlock();
    return false;
}

uint64_t now_us() { return ktime::get_microsecond_stamp(); }

uint32_t cpu_id() { return fast_get_processor_id(); }

uint64_t irq_save() { return irq_save_impl(); }
void irq_restore(uint64_t token) { irq_restore_impl(token); }

void fatal(const char* msg) {
    panic_v2(nullptr, "kemalloc: %s", msg ? msg : "(null)");
}

void log(const char* msg) {
    if (msg != nullptr) {
        pr_info("[kemalloc] %s\n", msg);
    }
}

}  // namespace os
}  // namespace kemalloc
