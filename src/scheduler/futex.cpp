/*
 * scheduler/futex.cpp — futex 0.1 WAIT/WAKE（协议见
 * Docs/SparrowOS_user_call/futex_0_1_draft.md）
 *
 * 等待者复用 task_wait_queue：节点 = task::wait_node，键/claim 状态在 task。
 * 桶是全局固定数组，键 = (AddressSpace*, uaddr)。
 *
 * 锁序：futex_bucket::q.lock > task_lock > sched_lock
 */

#include "Scheduler/futex.h"

#include <stdint.h>

#include "Scheduler/bq_system.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/kill_waiter.h"
#include "Scheduler/process.h"
#include "abi/usercall_abi.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"  // TOKEN_FLAG_MASK_TOKEN_SCHEDULE
#include "arch/x86_64/cpuid_intel.h"                // fast_get_processor_id
#include "boot/panic_v2.h"
#include "ktime.h"
#include "panic.h"
#include "user/user_mem.h"                          // read_u64
#include "util/lock.h"                              // local_irq_enabled

/* kthread_common_save 没有对外声明；与 kthread_interfaces.cpp 同签名。 */
void kthread_common_save(x64_standard_context_v2* frame, bool expect_running,
                         task* task_ptr);

namespace {

constexpr uint32_t FUTEX_BUCKETS = 256;
static_assert((FUTEX_BUCKETS & (FUTEX_BUCKETS - 1)) == 0, "power of two");

/* 全局桶表：spinlock_cpp_t 是 constexpr 构造，ListIntrusive 只有指针/计数，
 * 常量初始化即可，不产生 .init_array。 */
futex_bucket g_futex_table[FUTEX_BUCKETS];

inline uint32_t futex_hash(const AddressSpace* as, uint64_t uaddr)
{
    const uint64_t k = (uaddr >> 3) ^ reinterpret_cast<uint64_t>(as);
    return static_cast<uint32_t>(k) & (FUTEX_BUCKETS - 1);
}

inline futex_bucket* futex_bucket_for(const AddressSpace* as, uint64_t uaddr)
{
    return &g_futex_table[futex_hash(as, uaddr)];
}

/* 时钟 ISR 回调：认领超时 → 摘链 → 写 uctx rax = -ETIMEDOUT → 唤醒。
 * 上下文 = 本核时钟 ISR（IF=0，不持时钟队列锁）。 */
uint64_t futex_timer_expire(void* ctx)
{
    task* w = reinterpret_cast<task*>(ctx);
    if (w == nullptr) return 0;

    futex_bucket* b = w->futex_home;
    if (b == nullptr) return 0;

    {
        spinlock_interrupt_about_guard gb(b->q.lock);
        if (w->futex_home != b || w->futex_claim != FUTEX_CLAIM_QUEUED)
            return 0;                       /* 已被 wake/kill 认领 */
        b->q.inner.erase(*w);
        w->futex_home  = nullptr;
        w->futex_claim = FUTEX_CLAIM_TIMEOUT;
        if (w->uctx != nullptr)
            w->uctx->xtd_ctx.rax = static_cast<uint64_t>(static_cast<int64_t>(-ETIMEDOUT_V));
    }

    blocked_tasks_clamps_t clamp;
    clamp.arr[0]         = w;
    clamp.batch_count    = 1;
    clamp.is_queue_empty = false;
    bq_flush_pending(&clamp);
    return TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
}

/* 在 bucket.q.lock 内调用：expected 已比较通过，把 task 入桶 + 阻塞 + 武装超时。
 * 返回 true = 命中 SIGNAL_KILL，已置 zombie、未入桶。 */
bool futex_block_prepare(task* t, x64_standard_context_v2* frame,
                         futex_bucket* b, AddressSpace* as,
                         uint64_t uaddr, uint64_t expected, uint64_t ddline_us)
{
    ktime::per_cpu_timer_base& base = ktime::timer_base();
    bool killed = false;

    {
        spinlock_interrupt_about_guard gt(t->task_lock);
        /* class-2 慢路径默认返回值：在任务变为可被 wake/timeout 认领之前，先写进
         * rsp0 帧，再让 kthread_common_save 把整帧（含 rax=0）原子地保存进
         * t->uctx->xtd_ctx。保存后 rsp0 帧即被放弃，不再回写。 */
        frame->rax = 0;
        kthread_common_save(frame, true, t);

        if (t->has_pending(SIGNAL_KILL)) {
            if (!t->set_zombie())
                panic_v2(frame, "futex_wait: set_zombie failed tid=%llu",
                         static_cast<unsigned long long>(t->get_tid()));
            killed = true;
        } else {
            t->futex_as     = as;
            t->futex_uaddr  = uaddr;
            t->futex_expect = expected;
            t->futex_home   = b;
            t->futex_claim  = FUTEX_CLAIM_QUEUED;

            if (!b->q.inner.push_back(*t))
                panic_v2(frame, "futex_wait: duplicate wait_node tid=%llu",
                         static_cast<unsigned long long>(t->get_tid()));

            if (!t->set_blocked())
                panic_v2(frame, "futex_wait: set_blocked failed tid=%llu",
                         static_cast<unsigned long long>(t->get_tid()));
            t->on_blockers_queue_bit = true;
            t->wait_kind = static_cast<uint8_t>(sync_wait_kind_t::wait_generic);
            t->task_event_shift(task::event_type_t::wait_other);

            if (ddline_us != 0) {
                ktime::timer_node& n = t->timer_node;
                n.ddline_us = ddline_us;
                n.seq       = base.next_seq();
                n.func      = &futex_timer_expire;
                n.ctx       = t;
                n.kind      = ktime::node_kind::generic;
                n.owner_cpu = static_cast<uint8_t>(fast_get_processor_id());
                n.next_due  = nullptr;
                if (!base.insert(n))
                    panic_v2(frame, "futex_wait: duplicate timer node tid=%llu",
                             static_cast<unsigned long long>(t->get_tid()));
            }
        }
    }
    return killed;
}

/* 摘掉等待者可能残留的 futex 超时节点。
 * timer_cancel_sync 返回 failed 时节点仍留在属主核队列里，直接唤醒会让下次
 * futex_wait 复用同一 task::timer_node 时撞上 rb.queued（duplicate timer node
 * panic）。因此重试到 cancelled / already_fired（调用方保证任务上下文 IF=1）。 */
void futex_cancel_wait_timer(task* v)
{
    if (v == nullptr || !v->timer_node.rb.queued) return;
    for (;;) {
        const ktime::cancel_result cr =
            ktime::timer_cancel_sync(v->timer_node);
        if (cr != ktime::cancel_result::failed) return;
        if (!v->timer_node.rb.queued) return;
    }
}

/* 公共唤醒：在桶锁内按 (as,uaddr) 精确认领至多 n 个，出锁后 cancel timer
 * 并 bq_flush_pending。n == ~0ull 时按 64 一批循环到桶空。 */
uint64_t futex_wake_common(process* p, uint64_t uaddr, uint64_t n, bool may_cancel)
{
    if (p == nullptr || p->as == nullptr || n == 0) return 0;

    futex_bucket* b = futex_bucket_for(p->as, uaddr);
    uint64_t total  = 0;
    uint64_t remain = n;

    for (;;) {
        if (remain == 0) break;

        blocked_tasks_clamps_t clamp;
        const uint32_t cap = (remain < 64) ? static_cast<uint32_t>(remain) : 64;

        {
            spinlock_interrupt_about_guard gb(b->q.lock);
            auto it = b->q.inner.begin();
            while (it != b->q.inner.end() && clamp.batch_count < cap) {
                task& v = *it;
                ++it;
                if (v.futex_home != b || v.futex_as != p->as ||
                    v.futex_uaddr != uaddr || v.futex_claim != FUTEX_CLAIM_QUEUED)
                    continue;
                v.futex_home  = nullptr;
                v.futex_claim = FUTEX_CLAIM_WAKE;
                b->q.inner.erase(v);
                clamp.arr[clamp.batch_count++] = &v;
            }
            clamp.is_queue_empty = b->q.inner.empty();
        }

        if (clamp.batch_count == 0) break;

        for (uint32_t i = 0; i < clamp.batch_count; ++i) {
            task* v = clamp.arr[i];
            if (v != nullptr && may_cancel)
                futex_cancel_wait_timer(v);
        }

        const uint32_t woke = clamp.batch_count;
        bq_flush_pending(&clamp);
        total += woke;
        if (n != ~0ull) remain -= (remain >= woke) ? woke : remain;
    }
    return total;
}

}  // namespace

int64_t do_futex_wait(task* t, x64_standard_context_v2* frame,
                      uint64_t uaddr, uint64_t expected, uint64_t wake_off_us)
{
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr)
        return -EINVAL_V;
    if (t->uctx->as == nullptr) return -EINVAL_V;
    if ((uaddr & 7ull) != 0) return -EINVAL_V;

    uint64_t ddline_us = 0;
    if (wake_off_us != 0) {
        const uint64_t now = ktime::get_microsecond_stamp();
        if (wake_off_us > (~0ull - now)) return -EINVAL_V;   /* 溢出：不支持 */
        ddline_us = now + wake_off_us;
        if (ddline_us == 0) ddline_us = 1;                   /* 0 保留给“未武装” */
    }

    process* p = t->uctx->proc;
    AddressSpace* as = t->uctx->as;
    futex_bucket* b = futex_bucket_for(as, uaddr);

    bool killed = false;
    {
        spinlock_interrupt_about_guard gb(b->q.lock);
        uint64_t val = 0;
        const int r = user_mem::read_u64(p, uaddr, &val);
        if (r < 0) return -EFAULT_V;
        if (val != expected) return -EAGAIN_V;

        /* 期望值比较 + 入桶必须在同一个桶锁临界区。 */
        killed = futex_block_prepare(t, frame, b, as, uaddr, expected, ddline_us);
    }   /* ← 桶锁已释放；任务已 blocked，timer 已入队 */

    if (killed) {
        kill_waiter_on_death(t);
    } else if (ddline_us != 0) {
        ktime::timer_base().arm_if_needed(ktime::get_microsecond_stamp());
    }

    get_self_scheduler()->next_task_with_routine();
    panic_v2(frame, "futex_wait: scheduler returned to blocked path tid=%llu",
             static_cast<unsigned long long>(t->get_tid()));
}

int64_t do_futex_wake(task* t, process* p, uint64_t uaddr, uint64_t n)
{
    (void)t;
    if ((uaddr & 7ull) != 0) return -EINVAL_V;
    /* 正常路径是 class 1 shadow（IF=1）。若因缺 uctx 落回直通路径（IF=0），
     * futex_wake_common 会跳过 timer_cancel_sync，避免与时钟 ISR 互等。 */
    return static_cast<int64_t>(
        futex_wake_common(p, uaddr, n, local_irq_enabled()));
}

int64_t futex_wake_internal(process* p, uint64_t uaddr, uint64_t n)
{
    /* IF=0 时不能走 timer_cancel_sync 的跨核 IPI（会与时钟 ISR 互等）；
     * 正常 exit 路径已被重定向到 priv shadow（IF=1）。 */
    return static_cast<int64_t>(futex_wake_common(p, uaddr, n, local_irq_enabled()));
}

bool futex_wake_killed(task* target)
{
    if (target == nullptr) return false;
    futex_bucket* b = target->futex_home;
    if (b == nullptr) return false;

    {
        spinlock_interrupt_about_guard gb(b->q.lock);
        if (target->futex_home != b) return true;             /* 已被别的路径处理 */
        if (target->futex_claim != FUTEX_CLAIM_QUEUED) return true;
        b->q.inner.erase(*target);
        target->futex_home  = nullptr;
        target->futex_claim = FUTEX_CLAIM_KILL;
    }

    futex_cancel_wait_timer(target);

    blocked_tasks_clamps_t clamp;
    clamp.arr[0]         = target;
    clamp.batch_count    = 1;
    clamp.is_queue_empty = false;
    bq_flush_pending(&clamp);
    return true;
}
