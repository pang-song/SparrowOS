/* ═══════════════════════════════════════════════════════════════════════
 * sleep_sync.cpp — 可睡眠同步原语实现（kmutex / krwlock / ksemaphore）
 *
 * 共同纪律：
 *   · 状态字段与等待队列共用 q.lock；判谓词 + 入队由 block_if_equal_tagged
 *     （调用号 8）在同一个临界区完成。
 *   · 唤醒侧只从队首 pop（FIFO），锁内只搬指针，出锁后 bq_flush_pending。
 *   · 严格交接：unlock/post/grant 在锁内把状态直接写给被唤醒者，醒来不再重判。
 *
 * 锁序：task_wait_queue::lock > task_lock > sched_lock（与既有调度链一致）。
 * 注意：本文件的 q.lock 仍是 spinlock；睡眠锁的“可睡”指的是**不跨临界区
 * 自旋等待**——等待者被 block_if_equal 切走，锁本身只做状态搬运用。
 * ═══════════════════════════════════════════════════════════════════════ */

#include "Scheduler/sleep_sync.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/cpuid_intel.h"
#include "boot/panic_v2.h"
#include "panic.h"                 // GlobalKernelStatus（early-boot 单线程判据）
#include "util/lock.h"

// 0.2.1 B3：kernel_start 在调度器起来之前（GlobalKernelStatus < SCHEDUL_READY，
// 单 BSP、AP 未启动、IF=0）需要把 initramfs 溶解进 kshell_view 的 tmpfs 根，
// 调用 VFS 语义层（s_vfs_lock / i_rwsem 均为 krwlock）。该窗口不存在并发与
// 等待对象，krwlock 的 lock/unlock 退化为无状态 no-op 即等价于“无竞争获取”；
// 进入 SCHEDUL_READY 后恢复完整 FIFO 睡眠语义（含 IF=0 断言）。
// 仅 krwlock 需要此 boot 窗口例外；kmutex / ksemaphore 仍严格要求线程态。
static inline bool early_boot_single_threaded()
{
    return GlobalKernelStatus < kernel_state::SCHEDUL_READY;
}

static inline task* current_task_or_panic(const char* where)
{
    task* t = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    if (!t) panic_v2(nullptr, "%s: no running task (before scheduler?)", where);
    return t;
}

// 睡眠锁只允许线程态调用。IRQ handler 里 lock 会把当前线程塞进等待队列，
// 之后再也没有“当前线程”可返回——必须显式拦下。
static inline void require_thread_context(const char* where)
{
    if (!local_irq_enabled())
        panic_v2(nullptr, "%s: sleeping lock in IRQ/IF=0 context", where);
}

// ── kmutex ─────────────────────────────────────────────────────────────
void kmutex::lock()
{
    require_thread_context("kmutex::lock");
    task* self = current_task_or_panic("kmutex::lock");

    for (;;) {
        {
            spinlock_interrupt_about_guard g(q.lock);
            if (state == 0) {
                state = 1;
                owner = self;
                return;
            }
            if (owner == self)
                panic_v2(nullptr, "kmutex::lock: recursive lock");
        }
        // 谓词 state==1；unlock 若在入队前把 state 置 0，本调用返回 0，回环重判。
        if (block_if_equal_tagged(&q, &state, 1,
                                  task::event_type_t::wait_mutex,
                                  (uint64_t)sync_wait_kind_t::wait_generic)) {
            // unlock 已把 owner 直接交给我，state 保持 1。
            spinlock_interrupt_about_guard g(q.lock);
            if (owner != self)
                panic_v2(nullptr, "kmutex::lock: handoff lost");
            return;
        }
    }
}

bool kmutex::try_lock()
{
    require_thread_context("kmutex::try_lock");
    task* self = current_task_or_panic("kmutex::try_lock");

    spinlock_interrupt_about_guard g(q.lock);
    if (state != 0) return false;   // 交接中的锁 state 仍为 1，抢不走
    state = 1;
    owner = self;
    return true;
}

void kmutex::unlock()
{
    task* self = current_task_or_panic("kmutex::unlock");
    blocked_tasks_clamps_t c;

    {
        spinlock_interrupt_about_guard g(q.lock);
        if (owner != self)
            panic_v2(nullptr, "kmutex::unlock: non-owner");
        if (bq_pop_head(&q, &c)) {
            owner = c.arr[0];       // 严格交接：state 保持 1，队首直接成为 owner
        } else {
            owner = nullptr;
            state = 0;
        }
    }
    bq_flush_pending(&c);           // 出锁后唤醒
}

uint32_t kmutex::waiter_count()
{
    spinlock_interrupt_about_guard g(q.lock);
    return (uint32_t)q.inner.size();
}

// ── krwlock ────────────────────────────────────────────────────────────
void krwlock::lock_shared()
{
    if (early_boot_single_threaded()) return;
    require_thread_context("krwlock::lock_shared");

    for (;;) {
        uint64_t snap;
        {
            spinlock_interrupt_about_guard g(q.lock);
            // 有等待者时不插队（写者偏好由 FIFO 自然得到）。
            if (!writer_active && q.inner.empty()) {
                ++readers;
                return;
            }
            snap = seq;
        }
        if (block_if_equal_tagged(&q, &seq, snap,
                                  task::event_type_t::wait_mutex,
                                  (uint64_t)sync_wait_kind_t::wait_reader)) {
            return;   // grant_locked 已经 ++readers
        }
    }
}

void krwlock::unlock_shared()
{
    if (early_boot_single_threaded()) return;
    blocked_tasks_clamps_t c;
    {
        spinlock_interrupt_about_guard g(q.lock);
        if (readers == 0)
            panic_v2(nullptr, "krwlock::unlock_shared: no readers");
        if (--readers == 0) {
            ++seq;              // 状态变化：堵住“入队侧丢唤醒”
            grant_locked(&c);
        }
    }
    bq_flush_pending(&c);
}

void krwlock::lock()
{
    if (early_boot_single_threaded()) return;
    require_thread_context("krwlock::lock");
    task* self = current_task_or_panic("krwlock::lock");

    for (;;) {
        uint64_t snap;
        {
            spinlock_interrupt_about_guard g(q.lock);
            if (!writer_active && readers == 0 && q.inner.empty()) {
                writer_active = true;
                writer_owner = self;
                return;
            }
            if (writer_owner == self)
                panic_v2(nullptr, "krwlock::lock: recursive write");
            snap = seq;
        }
        if (block_if_equal_tagged(&q, &seq, snap,
                                  task::event_type_t::wait_mutex,
                                  (uint64_t)sync_wait_kind_t::wait_writer)) {
            spinlock_interrupt_about_guard g(q.lock);
            if (!writer_active || writer_owner != self)
                panic_v2(nullptr, "krwlock::lock: handoff lost");
            return;
        }
    }
}

void krwlock::unlock()
{
    if (early_boot_single_threaded()) return;
    task* self = current_task_or_panic("krwlock::unlock");
    blocked_tasks_clamps_t c;
    {
        spinlock_interrupt_about_guard g(q.lock);
        if (!writer_active || writer_owner != self)
            panic_v2(nullptr, "krwlock::unlock: non-owner");
        writer_active = false;
        writer_owner = nullptr;
        ++seq;
        grant_locked(&c);
    }
    bq_flush_pending(&c);
}

void krwlock::grant_locked(blocked_tasks_clamps_t* c)
{
    if (q.inner.empty()) {
        c->is_queue_empty = true;
        return;
    }

    task* head = q.inner.front();
    const uint8_t kind = head->wait_kind;

    if (kind == (uint8_t)sync_wait_kind_t::wait_reader) {
        // 只醒队首连续的一段读者；遇写者/上限即停，后面的人继续睡。
        do {
            task* t = q.inner.pop_front();
            c->arr[c->batch_count++] = t;
            ++readers;
            head = q.inner.front();
        } while (head &&
                 head->wait_kind == (uint8_t)sync_wait_kind_t::wait_reader &&
                 c->batch_count < 64);
    } else if (kind == (uint8_t)sync_wait_kind_t::wait_writer) {
        task* t = q.inner.pop_front();
        c->arr[c->batch_count++] = t;
        writer_active = true;
        writer_owner = t;
    } else {
        // 读写锁队列只接受 block_if_equal_tagged 入队；出现 none/generic
        // 说明有人拿 7 号或手工 push 污染了这条队列。
        panic_v2(nullptr, "krwlock: untagged waiter kind=%u", (unsigned)kind);
    }

    ++seq;   // 放行门闩：让尚未入队的等待者看到状态变化
    c->is_queue_empty = q.inner.empty();
}

uint32_t krwlock::waiter_count()
{
    spinlock_interrupt_about_guard g(q.lock);
    return (uint32_t)q.inner.size();
}

// ── ksemaphore ─────────────────────────────────────────────────────────
void ksemaphore::post(uint64_t n)
{
    while (n) {
        blocked_tasks_clamps_t c;
        uint64_t handed = 0;
        {
            spinlock_interrupt_about_guard g(q.lock);
            const uint32_t want = (n > 64) ? 64u : (uint32_t)n;
            handed = bq_pop_head_n(&q, &c, want);
            if (handed == 0) count += n;   // 没人等 → permit 进账
            else             n -= handed;  // 弹出去的人直接拿走 permit
        }
        bq_flush_pending(&c);
        if (handed == 0) break;
    }
}

void ksemaphore::wait()
{
    require_thread_context("ksemaphore::wait");

    for (;;) {
        {
            spinlock_interrupt_about_guard g(q.lock);
            if (count > 0) { --count; return; }
        }
        // 慢路径：谓词 count==0；post 若在入队前加 count，则返回 0 回环重判。
        if (block_if_equal_tagged(&q, &count, 0,
                                  task::event_type_t::wait_mutex,
                                  (uint64_t)sync_wait_kind_t::wait_generic)) {
            return;   // post 已把一张 permit 直接交接给我
        }
    }
}

bool ksemaphore::try_wait()
{
    spinlock_interrupt_about_guard g(q.lock);
    if (count == 0) return false;
    --count;
    return true;
}

uint32_t ksemaphore::waiter_count()
{
    spinlock_interrupt_about_guard g(q.lock);
    return (uint32_t)q.inner.size();
}
