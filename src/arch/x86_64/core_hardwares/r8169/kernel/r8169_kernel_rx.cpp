/**
 * r8169_kernel_rx.cpp — `rx_worker` 骨架（M0.4：软件踢，无中断）
 *
 * 线程主体只有一个循环：
 *
 *     for (;;) {
 *         if (stop) break;
 *         seen = wake_seq;
 *         block_if_equal(&rx_waitq, &wake_seq, seen, wait_other);
 *         if (stop) break;
 *         if (wake_seq == seen) continue;   // 伪唤醒
 *         drain_once();
 *     }
 *
 * 注意两处 `if (stop)`：进阻塞**之前**一次（避免停止标志与唤醒竞争时白等一轮），
 * 醒来之后一次（停止请求本身就是一次唤醒，醒来要先看它）。
 *
 * drain_once 只做三件事：poll 一次环 → 记观测槽 → 写一行画板日志。
 * 帧级 L0 取证（seq/len/头/hash）是 M1 的事，这里刻意只记摘要 ——
 * M0.4 要验的是线程与唤醒，不是数据面。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"

#include <arch/x86_64/cpuid_intel.h>        /* fast_get_processor_id */
#include "ktime.h"                          /* ktime::get_microsecond_stamp */
#include "log/vprintkv2.h"                  /* klog::vprintkv2（栈缓冲格式化） */
#include "Scheduler/bq_system.h"            /* bq_pop_all / bq_flush_pending */
#include "Scheduler/kthread_abi.h"          /* creat_kthread / block_if_equal / zombie_observe */
#include "Scheduler/task.h"                 /* task::event_type_t */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"

namespace r8169 {
namespace kernel {

namespace {

uint64_t g_worker_tid = INVALID_TID;

/// 模块内故障位（不发明 KURD 拓扑；命令层读它决定打印什么）。
constexpr uint32_t kFaultNoBoard = 1u << 0;
uint32_t g_worker_faults = 0;

/// 收尸预算：与草案 §9.1 的「offline 停 worker 1 s」一致。
constexpr uint64_t kReapBudgetUs = 1000ull * 1000ull;
/// 收尸轮询间隔：短睡眠，别把 CPU 让出去太久（kshell 还要响应）。
constexpr uint64_t kReapPollUs = 1000ull;

/// M1a 的消费者：严格化 + 发布到 L2；不再只数帧。
/// 回调里不加锁、不打印、不分配——`l2_publish_frame` 只做拷贝/哈希/写槽。
class l2_sink final : public rx_consumer {
public:
    explicit l2_sink(rx_l2_ring& l2) : l2_(l2) {}

    void on_frame(const rx_frame_info& f) override
    {
        ++frames_;
        bytes_ += f.len_with_fcs;
        const l2_publish_result r = l2_publish_frame(l2_, f);
        if (r == l2_publish_result::dropped) {
            ++dropped_;
        } else {
            ++published_;
            if (r == l2_publish_result::other) ++other_;
        }
    }
    uint32_t frames() const { return frames_; }
    uint32_t bytes() const { return bytes_; }
    uint32_t published() const { return published_; }
    uint32_t other() const { return other_; }
    uint32_t dropped() const { return dropped_; }

private:
    rx_l2_ring& l2_;
    uint32_t frames_ = 0;
    uint32_t bytes_ = 0;
    uint32_t published_ = 0;
    uint32_t other_ = 0;
    uint32_t dropped_ = 0;
};

/// 格式化一行写进画板。时间戳由调用方给（采样瞬间），这里不补。
void board_logf(uint64_t ktime_us, const char* fmt, ...)
{
    char tmp[kBoardLineBytes];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, tmp, (uint32_t)sizeof(tmp));
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= (uint32_t)sizeof(tmp))
        n = (uint32_t)sizeof(tmp) - 1u;
    board_log_at(ktime_us, tmp, n);
}

/// RX 门铃的谓词与等待队列。
///
/// **必须在静态存储（BSS）**：M1b 起敲铃的是 ISR，而画板是堆对象，
/// `board_destroy()` 之后解引用就是 UAF；静态对象的生命周期 = 内核。
/// 但「零初始化」不再等于「可用」：waitq 是多态类型（f3885a9 起），vptr
/// 只在构造函数里写，故 bring-up 时必须 rx_doorbell_construct()。
struct rx_doorbell_state {
    volatile uint64_t seq;
    Ktemplats::locked_list<task*> waitq;
};
rx_doorbell_state g_rx_door;

}  // namespace

void rx_doorbell_construct()
{
    new (&g_rx_door) rx_doorbell_state();
}

/// 唤醒所有等 RX 门铃的人：先推序号，再「锁内 pop → 出锁 flush」。
/// ISR 安全：不分配、不打日志、不碰画板。
void rx_doorbell_ring()
{
    __atomic_fetch_add(&g_rx_door.seq, 1ull, __ATOMIC_RELEASE);

    blocked_tasks_clamps_t clamps = {};
    {
        spinlock_interrupt_about_guard g(g_rx_door.waitq.lock);
        bq_pop_all(&g_rx_door.waitq, &clamps);
    }
    bq_flush_pending(&clamps);
}

uint64_t rx_doorbell_seq()
{
    return __atomic_load_n(&g_rx_door.seq, __ATOMIC_RELAXED);
}

namespace {

void drain_once()
{
    r8169_board* b = board();
    if (b == nullptr)
        return;

    rx_ring* rx = online_rx();
    const uint64_t t0 = ktime::get_microsecond_stamp();

    l2_sink sink(b->l2);
    uint32_t got = 0;
    if (rx != nullptr && rx->ready())
        got = rx->poll(rx_ring::kDescCount, sink);

    // 批量发布完再统一唤醒：一次门铃只惊动订阅者一次，不是每帧一次。
    if (sink.published() != 0)
        l2_wake_all(b->l2);

    const uint64_t t1 = ktime::get_microsecond_stamp();

    __atomic_store_n(&b->worker_cpu, fast_get_processor_id(), __ATOMIC_RELAXED);
    __atomic_store_n(&b->worker_hb_us, t1, __ATOMIC_RELAXED);
    __atomic_store_n(&b->worker_frames,
                     __atomic_load_n(&b->worker_frames, __ATOMIC_RELAXED) + got,
                     __ATOMIC_RELAXED);
    const uint64_t rounds = __atomic_add_fetch(&b->worker_rounds, 1ull, __ATOMIC_RELAXED);

    // cpu 只作观测：调度器没有绑核能力（见头文件）。
    board_logf(t1,
               "round=%lu cpu=%lu drained=%u bytes=%u pub=%u other=%u drop=%u cost_us=%lu ring=%s",
               (unsigned long)rounds,
               (unsigned long)fast_get_processor_id(),
               got, sink.bytes(), sink.published(), sink.other(), sink.dropped(),
               (unsigned long)(t1 - t0),
               (rx != nullptr && rx->ready()) ? "ready" : "none");
}

KURD_t rx_worker_entry(void*)
{
    r8169_board* b = board();
    if (b == nullptr) {
        // 画板都不在了：连日志都没地方写。置一个模块内标志，让命令层能报出来。
        // 不发明 KURD 拓扑（r8169 还没有 error-tree 节点），也不假装成功。
        g_worker_faults |= kFaultNoBoard;
        return KURD_t{};
    }

    for (;;) {
        if (__atomic_load_n(&b->stop, __ATOMIC_ACQUIRE) != 0)
            break;

        const uint64_t seen = __atomic_load_n(&g_rx_door.seq, __ATOMIC_ACQUIRE);
        block_if_equal(&g_rx_door.waitq, (uint64_t*)&g_rx_door.seq, seen,
                       task::event_type_t::wait_other);

        if (__atomic_load_n(&b->stop, __ATOMIC_ACQUIRE) != 0)
            break;

        // 伪唤醒（序号没动）：回去继续等，不做假工作。
        if (__atomic_load_n(&g_rx_door.seq, __ATOMIC_ACQUIRE) == seen)
            continue;

        drain_once();
    }

    return KURD_t{};
}

}  // namespace

uint32_t rx_worker_faults() { return g_worker_faults; }
bool rx_worker_active() { return g_worker_tid != INVALID_TID; }
uint64_t rx_worker_tid() { return g_worker_tid; }

loc_code_t rx_worker_start(platform& plat)
{
    r8169_board* b = board();
    if (b == nullptr) {
        plat.log(log_level::error,
                 "rx: no board — run `r8169 board on` before starting the worker");
        return SRC_LOC();
    }
    if (g_worker_tid != INVALID_TID) {
        plat.log(log_level::error, "rx: worker already running (tid=%lu)",
                 (unsigned long)g_worker_tid);
        return SRC_LOC();
    }
    if (online_rx() == nullptr) {
        plat.log(log_level::error, "rx: device not online — worker needs a live RX ring");
        return SRC_LOC();
    }

    // 每轮 start 都从干净状态出发（画板可能被上一轮用过）。
    __atomic_store_n(&b->stop, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&b->worker_rounds, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&b->worker_frames, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&b->worker_hb_us, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&b->phase, (uint64_t)board_phase::running, __ATOMIC_RELEASE);

    KURD_t kurd{};
    kthread_creating_package pkg{};
    pkg.func_raw = (uint64_t)(uintptr_t)&rx_worker_entry;
    pkg.args[0] = 0;
    pkg.launch_pid = fast_get_processor_id();

    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd)) {
        plat.log(log_level::error, "rx: creat_kthread failed");
        __atomic_store_n(&b->phase, (uint64_t)board_phase::failed, __ATOMIC_RELEASE);
        return SRC_LOC();
    }

    g_worker_tid = tid;
    __atomic_store_n(&b->worker_tid, tid, __ATOMIC_RELEASE);
    plat.log(log_level::info,
             "rx: worker spawned tid=%lu launch_cpu=%lu "
             "(cpu 仅观测，调度器不支持绑核)",
             (unsigned long)tid, (unsigned long)pkg.launch_pid);
    return 0;
}

loc_code_t rx_worker_stop(platform& plat)
{
    r8169_board* b = board();
    if (b == nullptr) {
        // 画板没了，线程不可能还在等它 —— 但不能假装成功。
        if (g_worker_tid != INVALID_TID) {
            plat.log(log_level::error,
                     "rx: board gone but worker tid=%lu still tracked — 需要人工确认",
                     (unsigned long)g_worker_tid);
            return SRC_LOC();
        }
        return 0;
    }
    if (g_worker_tid == INVALID_TID)
        return 0;

    __atomic_store_n(&b->phase, (uint64_t)board_phase::stopping, __ATOMIC_RELEASE);
    __atomic_store_n(&b->stop, 1ull, __ATOMIC_RELEASE);
    rx_doorbell_ring();   // 停止请求本身就是一次唤醒

    const uint64_t tid = g_worker_tid;
    const uint64_t deadline = ktime::get_microsecond_stamp() + kReapBudgetUs;
    bool reaped = false;
    for (;;) {
        zombie_observe_results_t zr = ZOMBIE_ALIVE;
        (void)zombie_observe(tid, &zr);
        if (zr == ZOMBIE_DEAD) { reaped = true; break; }
        if (zr == ZOMBIE_TID_NOT_FOUND) { reaped = true; break; }
        if (ktime::get_microsecond_stamp() > deadline) break;
        kthread_sleep(kReapPollUs);
    }

    if (!reaped) {
        // 线程仍在：**不收尸、不清 tid**，把现场留给上层按 §9.2 处理。
        plat.log(log_level::error,
                 "rx: worker tid=%lu did not exit within %lu us — 保留现场",
                 (unsigned long)tid, (unsigned long)kReapBudgetUs);
        return SRC_LOC();
    }

    (void)release_kthread(tid);
    g_worker_tid = INVALID_TID;
    __atomic_store_n(&b->worker_tid, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&b->phase, (uint64_t)board_phase::done, __ATOMIC_RELEASE);
    plat.log(log_level::info, "rx: worker tid=%lu reaped (rounds=%lu frames=%lu)",
             (unsigned long)tid,
             (unsigned long)b->worker_rounds, (unsigned long)b->worker_frames);
    return 0;
}

}  // namespace kernel
}  // namespace r8169
