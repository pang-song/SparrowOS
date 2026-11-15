#pragma once
#include <stdint.h>
#include "Scheduler/task.h"
#include "util/locked_list.h"

struct blocked_tasks_clamps_t;

/*
 * sleep_sync — 可睡眠的同步原语（kmutex / krwlock / ksemaphore）
 * ═══════════════════════════════════════════════════════════════════════
 * 定位：线程态、临界区可能较长（含内核堆分配 / STL 节点）的互斥与读写锁。
 * 不替代 util/lock.h 的自旋锁：IRQ / IF=0 临界区仍只能用 spinlock。
 *
 * 共同底座（2026-11-15 设计方拍板）：
 *   · 每个原语自己持有 locked_list<task*> q；q.lock 同时保护「状态字段 +
 *     等待队列」。判谓词与入队仍在 block_if_equal 的同一个 q->lock 临界区。
 *   · 等待者只 push_back（FIFO）；唤醒侧只从队首 pop（bq_pop_head /
 *     bq_pop_head_n / krwlock 的连续读者批），不做广播 → 不惊群。
 *   · 无超时兜底：丢唤醒 = 永久挂起，防线移交 CI。
 *
 * 锁纪律（必须与 Docs/LockDiscipline.md 同 commit 更新）：
 *   · 禁止在 IRQ / IF=0 自旋锁临界区内调用 lock/wait/lock_shared。
 *   · 睡眠锁之间按子系统总序拿；RavenFS 计划：fr > extent、fr > slice。
 *   · 不支持递归；不支持读锁升级写锁；无优先级继承。
 *
 * 调用入口：block_if_equal_tagged（调用号 8）把等待标签写进 task::wait_kind，
 * 唤醒侧在持有 q->lock 时只读它决定醒几个。
 */

/* 可睡眠互斥。对应 std::mutex 的 lock/unlock/try_lock：
 *   lock       —— FIFO 阻塞抢；空闲则立即取；严格交接，禁止插队
 *   try_lock   —— 非阻塞探针；忙则 false，不排队（RavenFS 分片路由「忙则换片」）
 *   unlock     —— 有等待者则把 owner 交给队首（state 保持 1），否则置空闲
 */
class kmutex {
public:
    kmutex() = default;
    kmutex(const kmutex&) = delete;
    kmutex& operator=(const kmutex&) = delete;

    void lock();
    bool try_lock();
    void unlock();

    /// 调试/自测：当前等待者数量（内部取 q.lock）。
    uint32_t waiter_count();

private:
    Ktemplats::locked_list<task*> q;
    uint64_t state = 0;      ///< 0 = free / 1 = held（block_if_equal 的谓词）
    task*    owner = nullptr;
};

/* 可睡眠读写锁。对应 std::shared_mutex：
 *   lock_shared   / unlock_shared —— 读锁（读者共享）
 *   lock          / unlock        —— 写锁（写者独占）
 *   FIFO：队首连续的读者可一次批唤醒；队首是写者则只醒一个写者；
 *   有等待者时新来者不插队（写者不会被读流饿死）。
 */
class krwlock {
public:
    krwlock() = default;
    krwlock(const krwlock&) = delete;
    krwlock& operator=(const krwlock&) = delete;

    void lock_shared();
    void unlock_shared();
    void lock();
    void unlock();

    // 兼容 util/lock.h 的命名习惯；语义与 lock/unlock 相同（写锁）。
    void read_lock()  { lock_shared(); }
    void read_unlock(){ unlock_shared(); }
    void write_lock() { lock(); }
    void write_unlock(){ unlock(); }

    /// 调试/自测：当前等待者数量（内部取 q.lock）。
    uint32_t waiter_count();

private:
    /// 持 q.lock 调用：把队首连续的读者 / 一个写者填进 clamp。
    void grant_locked(blocked_tasks_clamps_t* clamp);

    Ktemplats::locked_list<task*> q;
    uint64_t seq = 0;              ///< 入队门闩：任何放行/释放都 +1
    uint32_t readers = 0;
    bool     writer_active = false;
    task*    writer_owner = nullptr;
};

/* 可睡眠计数信号量（P/V）。wait 只能线程态；post 可在 IRQ（只动队列不进睡眠）。
 * FIFO 严格交接：post 每弹出一个等待者就把一张 permit 直接交给它，不再进 count；
 * 没有等待者才累加 count。 */
class ksemaphore {
public:
    ksemaphore() = default;
    explicit ksemaphore(uint64_t initial_count) : count(initial_count) {}
    ksemaphore(const ksemaphore&) = delete;
    ksemaphore& operator=(const ksemaphore&) = delete;

    void post(uint64_t n = 1);   ///< V
    void wait();                 ///< P（线程态）
    bool try_wait();             ///< 非阻塞 P

    uint32_t waiter_count();

private:
    Ktemplats::locked_list<task*> q;
    uint64_t count = 0;          ///< 可用 permit（无等待者时才 > 0）
};

/* ── RAII guard（不可拷贝）────────────────────────────────────────── */
class kmutex_guard {
    kmutex& lock_ref;
public:
    explicit kmutex_guard(kmutex& l) : lock_ref(l) { lock_ref.lock(); }
    ~kmutex_guard() { lock_ref.unlock(); }
    kmutex_guard(const kmutex_guard&) = delete;
    kmutex_guard& operator=(const kmutex_guard&) = delete;
};

class krwlock_shared_guard {
    krwlock& lock_ref;
public:
    explicit krwlock_shared_guard(krwlock& l) : lock_ref(l) { lock_ref.lock_shared(); }
    ~krwlock_shared_guard() { lock_ref.unlock_shared(); }
    krwlock_shared_guard(const krwlock_shared_guard&) = delete;
    krwlock_shared_guard& operator=(const krwlock_shared_guard&) = delete;
};

class krwlock_unique_guard {
    krwlock& lock_ref;
public:
    explicit krwlock_unique_guard(krwlock& l) : lock_ref(l) { lock_ref.lock(); }
    ~krwlock_unique_guard() { lock_ref.unlock(); }
    krwlock_unique_guard(const krwlock_unique_guard&) = delete;
    krwlock_unique_guard& operator=(const krwlock_unique_guard&) = delete;
};

class ksemaphore_guard {
    ksemaphore& sem_ref;
public:
    explicit ksemaphore_guard(ksemaphore& s) : sem_ref(s) { sem_ref.wait(); }
    ~ksemaphore_guard() { sem_ref.post(); }
    ksemaphore_guard(const ksemaphore_guard&) = delete;
    ksemaphore_guard& operator=(const ksemaphore_guard&) = delete;
};
