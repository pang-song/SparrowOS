// kemalloc 内核移植层（Phase 2/3 骨架；本阶段不接入 kernel.elf）。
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
// 地址 -> slab/extent 由核心 pagemap 维护，移植层不再登记页块。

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

// 锁类型长大时立刻编译失败，避免静默溢出 lock_t 的不透明存储。
static_assert(sizeof(spintrylock_cpp_t) <= sizeof(lock_t),
              "lock_t storage too small for spintrylock_cpp_t");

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
    return reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
}

void free_pages(void* base, size_t bytes) {
    if (base == nullptr) {
        return;
    }
    uintptr_t va = reinterpret_cast<uintptr_t>(base);
    phyaddr_t pa = static_cast<phyaddr_t>(va - main_window_vbase);
    (void)FreePagesAllocator::free(pa, bytes, true);
}

uint64_t now_us() { return ktime::get_microsecond_stamp(); }

// TODO(M2/Phase 6): 接 creat_kthread；睡眠接 kthread_sleep_hres。
// 本阶段只保证内核 flags 语法编译通过，不实际起线程。
bool thread_start(thread_fn fn, void* arg, const char* name) {
    (void)fn;
    (void)arg;
    (void)name;
    return false;
}

void sleep_us(uint64_t us) { (void)us; }

uint32_t cpu_id() { return fast_get_processor_id(); }

uint64_t irq_save() { return irq_save_impl(); }
void irq_restore(uint64_t token) { irq_restore_impl(token); }

bool irq_disabled() {
    uint64_t flags;
    asm volatile("pushfq; popq %0" : "=r"(flags)::"memory", "cc");
    return (flags & 0x200ULL) == 0;  // RFLAGS.IF
}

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
