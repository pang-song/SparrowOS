#include "memory/vm_pressure.h"

#include <cerrno>
#include <new>

#include "memory/FreePagesAllocator.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/wait_queue.h"
#include "util/lock.h"
#include "boot/boot_cfg.h"
#include "boot/boot_cfg_view.h"

#ifdef KERNEL_MODE
#include "log/printk.h"
#endif

namespace {

struct vm_pressure_state {
    task_wait_queue q;
    uint64_t seq;
    uint64_t total_pages;
    uint64_t low_pages;
    uint64_t high_pages;
    uint32_t low_pct;
    uint32_t high_pct;
    bool ready;

    vm_pressure_state()
        : seq(0), total_pages(0), low_pages(0), high_pages(0),
          low_pct(0), high_pct(0), ready(false)
    {
    }
};

/* 禁止全局 C++ 构造：对象存储放 .bss，由 vm_pressure_init 首次 placement new。 */
alignas(vm_pressure_state) uint8_t g_pressure_storage[sizeof(vm_pressure_state)];
vm_pressure_state* g_pressure = nullptr;
spinlock_cpp_t g_pressure_init_lock;

vm_pressure_state* state_acquire()
{
    return __atomic_load_n(&g_pressure, __ATOMIC_ACQUIRE);
}

void state_publish(vm_pressure_state* s)
{
    __atomic_store_n(&g_pressure, s, __ATOMIC_RELEASE);
}

uint64_t mul_pct_safe(uint64_t total, uint32_t pct)
{
    /* pct <= 99，total 为物理页数（远小于 2^64/100）；仍用商余避免溢出。 */
    return (total / 100ull) * pct + ((total % 100ull) * pct) / 100ull;
}

void warn_invalid_knob(const char* key, int def)
{
#ifdef KERNEL_MODE
    const blob_parser* cfg = boot_cfg_view();
    const char* val = nullptr;
    uint32_t len = 0;
    if (cfg != nullptr && cfg->find(key, &val, &len)) {
        pr_warn("[vm] %s invalid -> fallback %d\n", key, def);
    }
#else
    (void)key;
    (void)def;
#endif
}

} // namespace

int vm_watermark_compute(uint64_t total_pages, uint32_t low_pct,
                         uint32_t high_pct, uint64_t* out_low_pages,
                         uint64_t* out_high_pages)
{
    if (out_low_pages == nullptr || out_high_pages == nullptr) return -EINVAL;
    if (low_pct < 1 || low_pct > 99 || high_pct < 1 || high_pct > 99)
        return -EINVAL;
    if (low_pct >= high_pct) return -EINVAL;

    uint64_t low = mul_pct_safe(total_pages, low_pct);
    if (low < 1) low = 1;
    uint64_t high = mul_pct_safe(total_pages, high_pct);
    if (high <= low) high = low + 1;
    *out_low_pages = low;
    *out_high_pages = high;
    return 0;
}

void vm_pressure_init()
{
    spinlock_interrupt_about_guard g(g_pressure_init_lock);
    if (state_acquire() != nullptr) return;

    uint32_t low_pct = 10;
    uint32_t high_pct = 20;
    const blob_parser* cfg = boot_cfg_view();

    int v = 0;
    if (knob_int(cfg, "vm.watermark.low_pct", 1, 99, &v)) {
        low_pct = static_cast<uint32_t>(v);
    } else {
        warn_invalid_knob("vm.watermark.low_pct", 10);
    }
    if (knob_int(cfg, "vm.watermark.high_pct", 1, 99, &v)) {
        high_pct = static_cast<uint32_t>(v);
    } else {
        warn_invalid_knob("vm.watermark.high_pct", 20);
    }
    /* 约束：low_pct < high_pct；违反则两者都回退默认，避免 low>=high 抖动。 */
    if (low_pct >= high_pct) {
#ifdef KERNEL_MODE
        pr_warn("[vm] watermark low_pct=%u >= high_pct=%u -> fallback 10/20\n",
                (unsigned)low_pct, (unsigned)high_pct);
#endif
        low_pct = 10;
        high_pct = 20;
    }

    const uint64_t total = FreePagesAllocator::get_total_pages();
    uint64_t low_pages = 0;
    uint64_t high_pages = 0;
    if (vm_watermark_compute(total, low_pct, high_pct, &low_pages,
                             &high_pages) != 0) {
        low_pct = 10;
        high_pct = 20;
        (void)vm_watermark_compute(total, low_pct, high_pct, &low_pages,
                                   &high_pages);
    }

    vm_pressure_state* s =
        new (g_pressure_storage) vm_pressure_state();
    s->total_pages = total;
    s->low_pages = low_pages;
    s->high_pages = high_pages;
    s->low_pct = low_pct;
    s->high_pct = high_pct;
    s->ready = true;
    state_publish(s);
}

bool vm_pressure_ready()
{
    return state_acquire() != nullptr;
}

void vm_pressure_get(struct vm_watermark_config* out)
{
    if (out == nullptr) return;
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) {
        *out = vm_watermark_config{};
        return;
    }
    out->total_pages = __atomic_load_n(&s->total_pages, __ATOMIC_ACQUIRE);
    out->low_pages = __atomic_load_n(&s->low_pages, __ATOMIC_ACQUIRE);
    out->high_pages = __atomic_load_n(&s->high_pages, __ATOMIC_ACQUIRE);
    out->low_pct = __atomic_load_n(&s->low_pct, __ATOMIC_ACQUIRE);
    out->high_pct = __atomic_load_n(&s->high_pct, __ATOMIC_ACQUIRE);
}

uint64_t vm_pressure_low_pages()
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return 0;
    return __atomic_load_n(&s->low_pages, __ATOMIC_ACQUIRE);
}

uint64_t vm_pressure_high_pages()
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return 0;
    return __atomic_load_n(&s->high_pages, __ATOMIC_ACQUIRE);
}

void vm_pressure_notify_if_low()
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return;

    const uint64_t low = __atomic_load_n(&s->low_pages, __ATOMIC_ACQUIRE);
    if (FreePagesAllocator::get_free_pages() > low) return;

    blocked_tasks_clamps_t batch;
    bool bumped = false;
    for (;;) {
        bool more = false;
        {
            spinlock_interrupt_about_guard g(s->q.lock);
            /* 在 q.lock 内复核水位，和等待者「读 free + seq」同一临界区语义：
             * 若此刻已重新高于 low，无需唤醒；否则 bump seq 并弹等待者。 */
            if (!bumped && FreePagesAllocator::get_free_pages() > low) return;
            if (!bumped) {
                __atomic_add_fetch(&s->seq, 1ull, __ATOMIC_ACQ_REL);
                bumped = true;
            }
            bq_pop_all(&s->q, &batch);
            more = !s->q.inner.empty();
        }
        bq_flush_pending(&batch);
        if (!more) break;
    }
}

void vm_pressure_wait_low()
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return;

    for (;;) {
        uint64_t snap = 0;
        {
            spinlock_interrupt_about_guard g(s->q.lock);
            const uint64_t low =
                __atomic_load_n(&s->low_pages, __ATOMIC_ACQUIRE);
            if (FreePagesAllocator::get_free_pages() <= low) return;
            snap = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        }
        (void)block_if_equal(&s->q, &s->seq, snap,
                             task::event_type_t::wait_other);
    }
}

uint64_t vm_pressure_seq_snapshot()
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return 0;
    spinlock_interrupt_about_guard g(s->q.lock);
    return __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
}

void vm_pressure_wait_seq_change(uint64_t seen_seq)
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return;
    (void)block_if_equal(&s->q, &s->seq, seen_seq,
                         task::event_type_t::wait_other);
}

void vm_pressure_test_set_watermarks(uint64_t low_pages, uint64_t high_pages)
{
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return;
    if (high_pages <= low_pages) high_pages = low_pages + 1;
    __atomic_store_n(&s->low_pages, low_pages, __ATOMIC_RELEASE);
    __atomic_store_n(&s->high_pages, high_pages, __ATOMIC_RELEASE);
}

void vm_pressure_test_reset()
{
    spinlock_interrupt_about_guard g(g_pressure_init_lock);
    vm_pressure_state* s = state_acquire();
    if (s == nullptr) return;
    {
        spinlock_interrupt_about_guard qg(s->q.lock);
        s->q.inner.clear();
        __atomic_store_n(&s->seq, 0ull, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s->total_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&s->low_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&s->high_pages, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&s->low_pct, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s->high_pct, 0u, __ATOMIC_RELEASE);
    s->ready = false;
    state_publish(nullptr);
    /* 析构无需回收任何资源：等待队列必须为空，下一轮 init placement new
     * 会覆盖同一存储。 */
}
