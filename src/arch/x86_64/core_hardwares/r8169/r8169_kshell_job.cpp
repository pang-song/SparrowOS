/**
 * r8169_kshell_job.cpp — `r8169 tx burst` 后台作业（阻塞 TX 压测）
 *
 * 设计方口径（2026-12-01，两轮拍板）：
 *   1. 压测必须走真实数据面语义：`send_frame_async` + `tx_wait_on`（真睡、
 *      等中断唤醒、没有超时出口）；
 *   2. 服从 kshell 隔离铁律：**无界的阻塞只跑在独立 kthread**，shell 是观测位；
 *   3. shell 侧不是「甩手异步」，而是**按线速算出等待预算后睡着等**：
 *      `tx burst` handler 在 `job_launch` 之后 `kthread_sleep` 分片等作业结束，
 *      等到就收尸，等不到就宣告失败；
 *   4. 作业体**接受 kshell 传来的日志打印器**，行直接落进本次命令的
 *      `exec_log_slice` —— 命令一返回，kshell 核心就把整片 commit 进环 / 落盘，
 *      不再自建静态文本环（不复造 e1000e 那个轮子）。
 *
 * 为什么不能在 handler 里直接跑：`tx_wait_on` 无超时，3000 帧一旦撞上丢失
 * 唤醒，kshell 线程就永久睡死，后续取证命令一条也发不出去。
 *
 * 打印器的跨线程纪律（本文件的**唯一**新增同步点）
 * ------------------------------------------------
 * `exec_log_slice` 的头注写死了「单线程 by construction、无锁、禁止在其它
 * 线程上触碰」。本作业要跨线程写它，所以必须补一道**唯一的门**：
 *   · 门 = `burst_args_t::lock` + `::slice`（静态，单作业）；
 *   · 作业线程写切片前先拿门；命令线程返回前 `job_printer_detach()` 拿门
 *     把 `slice` 置空 —— detach 返回后，作业线程再也碰不到切片；
 *   · 命令自己的结论行在 **detach 之后**才打，于是切片上不存在并发写者。
 * 这样切片类本身仍然无锁、仍然单写者语义（每个时刻只有一个线程在写），
 * 只是「写者」在作业期与收尾期之间做了交接。
 */

#include "r8169_kshell_internal.hpp"

#include <stdarg.h>

#include "Scheduler/kthread_abi.h"                   // creat_kthread / kthread_sleep
#include "abi/os_error_definitions.h"                 // set_result_fail_and_error_level
#include "arch/x86_64/cpuid_intel.h"                  // fast_get_processor_id
#include "ktime.h"                                    // get_microsecond_stamp
#include "log/printk.h"                               // klog::printk / vprintkv2
#include "memory/FreePagesAllocator.h"                // 帧缓冲
#include "memory/main_phyaddr_access_window.h"        // PHYACC_VA
#include "memory/memory_base.h"                       // page_state_t
#include "shell/kshell_v2.h"                          // kshell_v2_job_register
#include "util/lock.h"                                // spinlock_cpp_t

namespace r8169_shell {

namespace {

// ════════════════════════════════════════════════════════════════
// 作业状态槽
// ════════════════════════════════════════════════════════════════

enum class job_state_t : uint8_t { idle = 0, pending, done, failed };

struct job_slot_t
{
    job_state_t state = job_state_t::idle;
    uint32_t    id = 0;
    uint64_t    rc = 0;
    uint32_t    len = 0;
    uint32_t    n = 0;
    uint32_t    wait_ms = 0;      ///< shell 侧等待预算（作业自己没有超时）
    uint64_t    start_us = 0;
    uint64_t    end_us = 0;
    uint64_t    frames_done = 0;
    bool        worker_alive = false;
    bool        timeout_declared = false;
};

spinlock_cpp_t g_job_lock;
job_slot_t     g_job;
uint32_t       g_job_next_id = 0;

const char* job_state_name(job_state_t s)
{
    switch (s)
    {
    case job_state_t::pending: return "pending";
    case job_state_t::done:    return "done";
    case job_state_t::failed:  return "failed";
    default:                   return "idle";
    }
}

uint64_t now_us()
{
    return ktime::get_microsecond_stamp();
}

job_slot_t job_snapshot()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return g_job;
}

// ════════════════════════════════════════════════════════════════
// 日志打印器：作业体 → 发起命令的 exec_log_slice（kshell 传进来的那道引用）
// ════════════════════════════════════════════════════════════════

/**
 * 单作业的启动参数 + 打印器门。静态存储（单设备单作业，新作业遇 pending
 * 直接 BUSY，不会被并发覆写）；`args[0]` 交给作业线程。
 *
 * `slice` 为非空时，作业行同时进**命令切片**（命令返回后由 kshell 核心
 * commit 进环 / 落盘）与**持久环**（kglog 取证）。detach 后只剩持久环。
 */
struct burst_args_t
{
    spinlock_cpp_t  lock;        ///< 只保护 slice 这一个字段
    exec_log_slice* slice = nullptr;
    uint32_t        id = 0;
    uint32_t        len = 0;
    uint32_t        n = 0;
    uint32_t        wait_ms = 0;
    uint32_t        batch_max = 1;   ///< 1 = 逐帧；>1 = 批量提交
};

burst_args_t g_burst;

/// 作业行的统一出口：格式化一次 → 持久环一份 → 命令切片一份（若还挂着）。
void job_log(klog::level_t level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void job_log(klog::level_t level, const char* fmt, ...)
{
    if (fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    va_end(ap);

    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= static_cast<uint32_t>(sizeof(body)))
        n = static_cast<uint32_t>(sizeof(body)) - 1u;
    body[n] = '\0';

    // 先持久环：真机只认落盘日志；即使切片交接中丢了行，证据也在。
    klog::printk(level, "%s", body);

    // 再命令切片：切片是无锁单写者，这道门就是「当前唯一写者」的交接点。
    spinlock_interrupt_about_guard g(g_burst.lock);
    if (g_burst.slice != nullptr)
        g_burst.slice->print(level, "%s", body);
}

/// 命令返回前调用：此后作业线程再调 `job_log` 也碰不到切片。
void job_printer_detach()
{
    spinlock_interrupt_about_guard g(g_burst.lock);
    g_burst.slice = nullptr;
}

/// 收尾：先写日志（调用方已写完），再翻状态 —— 观测者看到 done 时，
/// 汇总行一定已经在切片/环里。
void job_mark_finished(uint64_t rc, uint64_t frames_done)
{
    spinlock_interrupt_about_guard g(g_job_lock);
    g_job.frames_done = frames_done;
    g_job.rc = rc;
    g_job.end_us = now_us();
    g_job.state = (rc == 0) ? job_state_t::done : job_state_t::failed;
    g_job.worker_alive = false;
}

/// 每帧推进一次进度（3000 次锁操作，代价远小于一帧的硬件往返）。
void job_set_progress(uint64_t frames_done)
{
    spinlock_interrupt_about_guard g(g_job_lock);
    g_job.frames_done = frames_done;
}

// ════════════════════════════════════════════════════════════════
// 作业体
// ════════════════════════════════════════════════════════════════

/// 每帧在线上额外占用的字节：FCS 4 + 前导码/SFD 8 + 帧间 gap 12。
/// 与 `default_wait_ms()` 里的 +24 同源（线速推断，见
/// `Docs/r8169/tx_rx_stress_draft.md` §3.2）。
constexpr uint64_t kWireOverheadBytes = 24;
constexpr uint64_t kLineRateBps       = 1000000000ull;

/// 一次 `send_frame_async` 的提交上限。设备层契约是
/// `1 <= descs_count <= tx_desc_count - 1`（环里留一个空槽，见
/// `send_frame_async()` 头注），当前环长 256 故为 255。这里用字面量而不是
/// 去碰设备私有常量：即使环长将来变大，我们只是提交得更小，不会越界；
/// 真越界时 `send_frame_async` 会拒绝并记账。
constexpr uint32_t kBatchMax = 255;

constexpr uint64_t kPageBytes = 4096ull;
constexpr uint64_t align_up_page(uint64_t v)
{
    return (v + kPageBytes - 1ull) & ~(kPageBytes - 1ull);
}

/// 1 Gbps 线速换算：在线上占满 `wire_ms` 毫秒需要的帧数。
///   n = wire_ms/1000 × 1e9 / ((len + 24) × 8)
uint64_t frames_for_wire_ms(uint32_t len, uint64_t wire_ms)
{
    const uint64_t bits_per_frame =
        (static_cast<uint64_t>(len) + kWireOverheadBytes) * 8ull;
    const uint64_t n = (wire_ms * (kLineRateBps / 1000ull)) / bits_per_frame;
    return (n == 0ull) ? 1ull : n;
}

void build_frame(uint8_t* buf, uint32_t len, const uint8_t mac[6], uint32_t seq)
{
    __builtin_memset(buf, 0, len);

    buf[0] = 0xFF; buf[1] = 0xFF; buf[2] = 0xFF;
    buf[3] = 0xFF; buf[4] = 0xFF; buf[5] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i)
        buf[6 + i] = mac[i];

    buf[12] = 0x88;                 // 实验 EtherType 0x88B5
    buf[13] = 0xB5;

    // 偏移 14..17：大端 32 位序号，对端可据此判 gap / dup / 乱序。
    if (len >= 18) {
        buf[14] = static_cast<uint8_t>(seq >> 24);
        buf[15] = static_cast<uint8_t>(seq >> 16);
        buf[16] = static_cast<uint8_t>(seq >> 8);
        buf[17] = static_cast<uint8_t>(seq);
    }
    for (uint32_t i = 18; i < len; ++i)
        buf[i] = static_cast<uint8_t>(i + seq);
}

/// 批量提交的描述符数组。单设备单作业，作业期间独占；放静态区是为了
/// 不把 255 × 16 B 压在作业线程栈上。
r8169_frame_descriptor_t g_desc[kBatchMax];

/**
 * TX 压测作业体（逐帧 / 批量两种模式共用）。
 *
 * 模式由 `batch_max` 决定：
 *   · `batch_max == 1`（`r8169 tx burst`）：每帧一次
 *     `send_frame_async(1)` + `tx_wait_on`，把阻塞等待路径走满 n 次；
 *   · `batch_max > 1`（`r8169 tx batch`）：每轮按**当前空闲槽数**尽量灌满
 *     环（上限 `tx_desc_count - 1`），整批一次 `send_frame_async`，然后
 *     阻塞在这批**最后一个描述符**的 handle 上等唤醒。
 *
 * 两种模式共用同一套收尸/统计，差异只体现在「一次提交几帧」：
 * 批量模式下 `send_frame_async` 次数 ≈ n/255，`tx_wait_on` 次数同步下降。
 *
 * 帧缓冲池按 `batch_max × len` 申请：环里同时在飞的每帧必须各占一块，
 * 否则硬件 DMA 读到的就是下一轮覆盖后的内容。批完成（wait 返回）之后
 * 才复用，故只需「在飞槽位数」块。
 */
KURD_t tx_burst_body(void* arg)
{
    const auto* a = static_cast<const burst_args_t*>(arg);
    const uint32_t len = a->len;
    const uint64_t n   = a->n;
    const uint32_t batch_max = (a->batch_max == 0u) ? 1u : a->batch_max;
    const uint64_t pool_bytes =
        align_up_page(static_cast<uint64_t>(batch_max) * len);

    r8169_v1* dev = device();
    job_log(klog::level::INFO,
            "[r8169] tx burst: start id=%u len=%u n=%lu wait_ms=%u "
            "batch_max=%u pool_bytes=%lu\n",
            static_cast<unsigned>(a->id), static_cast<unsigned>(len),
            static_cast<unsigned long>(n),
            static_cast<unsigned>(a->wait_ms),
            static_cast<unsigned>(batch_max),
            static_cast<unsigned long>(pool_bytes));

    if (dev == nullptr || dev->phase() != r8169_v1::phase_t::tx_ready) {
        job_log(klog::level::ERROR,
                "[r8169] tx burst: device not tx_ready (run online first)\n");
        job_mark_finished(static_cast<uint64_t>(SRC_LOC()), 0);
        return KURD_t{};
    }

    uint8_t mac[6] = {0};
    if (!dev->station_mac(mac)) {
        job_log(klog::level::ERROR,
                "[r8169] tx burst: station MAC unknown\n");
        job_mark_finished(static_cast<uint64_t>(SRC_LOC()), 0);
        return KURD_t{};
    }

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        pool_bytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        job_log(klog::level::ERROR,
                "[r8169] tx burst: frame buffer alloc failed bytes=%lu\n",
                static_cast<unsigned long>(pool_bytes));
        job_mark_finished(static_cast<uint64_t>(SRC_LOC()), 0);
        return KURD_t{};
    }
    auto* buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(PHYACC_VA(pa)));

    job_log(klog::level::INFO,
            "[r8169] tx burst: frame pool pa=0x%lx bytes=%lu "
            "src=%02x:%02x:%02x:%02x:%02x:%02x\n",
            static_cast<unsigned long>(pa),
            static_cast<unsigned long>(pool_bytes),
            static_cast<unsigned>(mac[0]), static_cast<unsigned>(mac[1]),
            static_cast<unsigned>(mac[2]), static_cast<unsigned>(mac[3]),
            static_cast<unsigned>(mac[4]), static_cast<unsigned>(mac[5]));

    const r8169_v1::stats_t before = dev->stats();
    const uint64_t start_us = now_us();

    loc_code_t rc = 0;
    uint64_t done = 0;
    uint64_t batches = 0;
    uint32_t seen_min = 0xFFFFFFFFu;
    uint32_t seen_max = 0;
    uint64_t last_token = 0;

    // 17.8M 帧也要把进度控制在 ~20 行（每档 5%）。
    uint64_t log_step = n / 20ull;
    if (log_step < 512ull)
        log_step = 512ull;
    uint64_t next_log = log_step;

    while (done < n) {
        const uint32_t free = static_cast<uint32_t>(dev->tx_free_slots());

        // 环里一个空槽都没有：睡在最后一个已提交批次的尾描述符上。
        // 正常路径下每轮提交后都已等待（free 会回到满），这里只兜
        // 「环被别的东西占住」的异常。
        if (free == 0u) {
            if (last_token == 0u) {
                job_log(klog::level::ERROR,
                        "[r8169] tx burst: ring full with no in-flight batch "
                        "frames=%lu/%lu free=0\n",
                        static_cast<unsigned long>(done),
                        static_cast<unsigned long>(n));
                rc = SRC_LOC();
                break;
            }
            const loc_code_t wrc = dev->tx_wait_on(last_token);
            if (wrc != 0) {
                job_log(klog::level::ERROR,
                        "[r8169] tx burst: drain wait failed frames=%lu/%lu "
                        "handle=0x%lx phase=%u\n",
                        static_cast<unsigned long>(done),
                        static_cast<unsigned long>(n),
                        static_cast<unsigned long>(last_token),
                        static_cast<unsigned>(dev->phase()));
                rc = wrc;
                break;
            }
            last_token = 0;
            continue;
        }

        // 本次提交多少帧：当前空闲槽数、批上限、剩余帧数三者取小。
        uint32_t k = free;
        if (k > batch_max)
            k = batch_max;
        const uint64_t remain = n - done;
        if (static_cast<uint64_t>(k) > remain)
            k = static_cast<uint32_t>(remain);

        for (uint32_t j = 0; j < k; ++j) {
            const uint64_t off = static_cast<uint64_t>(j) * len;
            build_frame(buf + off, len, mac,
                        static_cast<uint32_t>(done + j + 1ull));
            g_desc[j].frame_base = static_cast<phyaddr_t>(pa + off);
            g_desc[j].len = static_cast<uint16_t>(len);
        }

        uint64_t token = 0;
        const loc_code_t src =
            dev->send_frame_async(g_desc, static_cast<uint16_t>(k), &token);
        if (src != 0) {
            job_log(klog::level::ERROR,
                    "[r8169] tx burst: submit rejected frames=%lu/%lu "
                    "batch=%u phase=%u free=%u src=0x%lx\n",
                    static_cast<unsigned long>(done),
                    static_cast<unsigned long>(n),
                    static_cast<unsigned>(k),
                    static_cast<unsigned>(dev->phase()),
                    static_cast<unsigned>(dev->tx_free_slots()),
                    static_cast<unsigned long>(src));
            rc = src;
            break;
        }

        done += k;
        ++batches;
        if (k < seen_min) seen_min = k;
        if (k > seen_max) seen_max = k;
        job_set_progress(done);
        last_token = token;

        // 阻塞在这批**最后一个描述符**上等唤醒：真睡、等中断、无超时出口。
        const loc_code_t wrc = dev->tx_wait_on(token);
        if (wrc != 0) {
            job_log(klog::level::ERROR,
                    "[r8169] tx burst: wait failed frames=%lu/%lu "
                    "handle=0x%lx batch=%u phase=%u head_opts1=0x%08x "
                    "intr=0x%04x mask=0x%04x\n",
                    static_cast<unsigned long>(done),
                    static_cast<unsigned long>(n),
                    static_cast<unsigned long>(token),
                    static_cast<unsigned>(k),
                    static_cast<unsigned>(dev->phase()),
                    static_cast<unsigned>(dev->tx_head_opts1()),
                    static_cast<unsigned>(dev->hw_intr_status()),
                    static_cast<unsigned>(dev->hw_intr_mask()));
            rc = wrc;
            break;
        }
        last_token = 0;

        if (done >= next_log || done == n) {
            job_log(klog::level::INFO,
                    "[r8169] tx burst: progress done=%lu/%lu batches=%lu\n",
                    static_cast<unsigned long>(done),
                    static_cast<unsigned long>(n),
                    static_cast<unsigned long>(batches));
            next_log = done + log_step;
        }
    }

    // 收尸：把可能残留的完成事件再扫一遍，确认环回到空闲。
    const uint64_t reclaimed = dev->tx_reclaim();
    const uint16_t free_slots = dev->tx_free_slots();
    const r8169_v1::stats_t after = dev->stats();

    (void)FreePagesAllocator::free(pa, pool_bytes);

    const uint64_t elapsed_ms = (now_us() - start_us) / 1000ull;

    job_log(rc == 0 ? klog::level::NOTICE : klog::level::ERROR,
            "[r8169] tx burst: %s id=%u len=%u n=%lu frames=%lu/%lu "
            "batches=%lu batch_min=%u batch_max=%u reclaimed=%lu free=%u "
            "elapsed_ms=%lu\n",
            rc == 0 ? "done" : "failed",
            static_cast<unsigned>(a->id), static_cast<unsigned>(len),
            static_cast<unsigned long>(n),
            static_cast<unsigned long>(done),
            static_cast<unsigned long>(n),
            static_cast<unsigned long>(batches),
            static_cast<unsigned>(batches == 0 ? 0u : seen_min),
            static_cast<unsigned>(seen_max),
            static_cast<unsigned long>(reclaimed),
            static_cast<unsigned>(free_slots),
            static_cast<unsigned long>(elapsed_ms));

    job_log(klog::level::INFO,
            "[r8169] tx burst: delta wait_calls=%lu blocks=%lu wakeups=%lu "
            "races=%lu spurious=%lu stuck=%lu irqs=%lu entries=%lu\n",
            static_cast<unsigned long>(after.wait_calls - before.wait_calls),
            static_cast<unsigned long>(after.wait_blocks - before.wait_blocks),
            static_cast<unsigned long>(after.wait_wakeups - before.wait_wakeups),
            static_cast<unsigned long>(after.wait_races - before.wait_races),
            static_cast<unsigned long>(after.wait_spurious - before.wait_spurious),
            static_cast<unsigned long>(after.tx_stuck_polls - before.tx_stuck_polls),
            static_cast<unsigned long>(after.tx_irqs - before.tx_irqs),
            static_cast<unsigned long>(after.isr_entries - before.isr_entries));

    job_mark_finished(static_cast<uint64_t>(rc), done);
    return KURD_t{};
}

// ════════════════════════════════════════════════════════════════
// 启动 / 等待 / 观测
// ════════════════════════════════════════════════════════════════

constexpr uint32_t kWaitStepUs = 10000;   // shell 侧等待步长 10 ms

/// 占坑 + 打印器交接 + 起 per-job kthread。失败回滚为 idle 并 detach。
bool job_launch_burst(uint32_t len, uint32_t n, uint32_t wait_ms,
                      uint32_t batch_max,
                      exec_log_slice* log, uint32_t* out_id, exec_log_slice& out)
{
    {
        spinlock_interrupt_about_guard g(g_job_lock);
        if (g_job.worker_alive) {
            out.print(klog::level::WARNING,
                      "[r8169] tx burst: BUSY — job id=%u still pending "
                      "(single device, single job; no queue, no wait)\n",
                      static_cast<unsigned>(g_job.id));
            return false;
        }
        ++g_job_next_id;
        g_job.state = job_state_t::pending;
        g_job.id = g_job_next_id;
        g_job.rc = 0;
        g_job.len = len;
        g_job.n = n;
        g_job.wait_ms = wait_ms;
        g_job.start_us = now_us();
        g_job.end_us = 0;
        g_job.frames_done = 0;
        g_job.worker_alive = true;
        g_job.timeout_declared = false;
    }

    {
        spinlock_interrupt_about_guard g(g_burst.lock);
        g_burst.slice = log;
        g_burst.id = g_job.id;
        g_burst.len = len;
        g_burst.n = n;
        g_burst.wait_ms = wait_ms;
        g_burst.batch_max = batch_max;
    }

    kthread_creating_package pkg{};
    pkg.func_raw = reinterpret_cast<uint64_t>(&tx_burst_body);
    pkg.args[0] = reinterpret_cast<uint64_t>(&g_burst);   // → 作业体的 arg
    pkg.launch_pid = fast_get_processor_id();

    KURD_t kurd{};
    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd)) {
        {
            spinlock_interrupt_about_guard g(g_job_lock);
            g_job.state = job_state_t::idle;
            g_job.worker_alive = false;
        }
        job_printer_detach();
        out.print(klog::level::ERROR,
                  "[r8169] tx burst: creat_kthread failed\n");
        return false;
    }

    (void)kshell_v2_job_reset_wait("r8169");
    if (out_id != nullptr)
        *out_id = g_job.id;
    return true;
}

/// shell 侧有界等待：睡着等（不忙等），直到作业收尾或预算用尽。
/// 返回 true = 作业已收尾（done 或 failed 都算收尾）。
bool job_wait_finished(uint32_t wait_ms)
{
    const uint64_t start = now_us();
    for (;;) {
        {
            spinlock_interrupt_about_guard g(g_job_lock);
            if (!g_job.worker_alive)
                return true;
        }
        const uint64_t elapsed_ms = (now_us() - start) / 1000ull;
        if (elapsed_ms >= wait_ms)
            return false;
        kthread_sleep(kWaitStepUs);
    }
}

// ── 前端注册回调（非阻塞、会话线程上下文）──────────────────────────
bool job_frontend_pending(void*)
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return g_job.worker_alive;
}

int job_frontend_result(void*)
{
    spinlock_interrupt_about_guard g(g_job_lock);
    if (g_job.state == job_state_t::pending) return 0;
    return (g_job.state == job_state_t::failed) ? -1 : 0;
}

/// 1 Gbps 线速推断：线上时间 ≈ n × (len + 24) × 8 / 1e9 秒，
/// 等待预算 = 线上时间 × 1.5 + 5 s（`Docs/r8169/tx_rx_stress_draft.md` §3.2）。
uint32_t default_wait_ms(uint32_t len, uint32_t n)
{
    const uint64_t wire_us =
        (static_cast<uint64_t>(n) * (static_cast<uint64_t>(len) + 24ull) * 8ull)
        / 1000ull;
    uint64_t ms = wire_us / 1000ull;
    ms = ms * 3ull / 2ull + 5000ull;
    if (ms < 1000ull)   ms = 1000ull;
    if (ms > 600000ull) ms = 600000ull;
    return static_cast<uint32_t>(ms);
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// 对命令面暴露的入口
// ════════════════════════════════════════════════════════════════

bool job_busy()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return g_job.worker_alive;
}

/**
 * 起作业 → 有界等待 → verdict。逐帧（`tx burst`）与批量（`tx batch`）
 * 共用这一份收尾逻辑，只有 `tag` 与 `batch_max` 不同。
 *
 * 等待纪律不变：命令只 `kthread_sleep` 分片等，不做任何 TX 等待 ——
 * 无界的 `tx_wait_on` 一定在作业线程里。没在预算内收尾就判失败，不把
 * 「挂死」说成「还在跑」。
 */
static KURD_t run_tx_job(const char* tag, uint32_t len, uint32_t n,
                  uint32_t wait_ms, uint32_t auto_wait_ms,
                  uint32_t batch_max, exec_log_slice& out)
{
    r8169_v1* dev = device();
    uint32_t id = 0;
    if (!job_launch_burst(len, n, wait_ms, batch_max, &out, &id, out))
        return set_result_fail_and_error_level(KURD_t{});

    out.print(klog::level::NOTICE,
              "[r8169] %s: start id=%u len=%u n=%u wait_ms=%u "
              "auto_wait_ms=%u batch_max=%u mode=%s\n",
              tag,
              static_cast<unsigned>(id), static_cast<unsigned>(len),
              static_cast<unsigned>(n), static_cast<unsigned>(wait_ms),
              static_cast<unsigned>(auto_wait_ms),
              static_cast<unsigned>(batch_max),
              (batch_max > 1u) ? "batch (fill ring, block on batch tail)"
                               : "blocking (send_frame_async + tx_wait_on)");

    // shell 观测位：睡着等，不 join、不参与 TX。
    const bool finished = job_wait_finished(wait_ms);

    const job_slot_t s = job_snapshot();

    // 先交还打印器，再打结论 —— 之后切片上只有命令线程一个写者。
    job_printer_detach();

    const uint32_t elapsed_ms = (s.end_us != 0 && s.start_us != 0)
        ? static_cast<uint32_t>((s.end_us - s.start_us) / 1000ull)
        : static_cast<uint32_t>((now_us() - s.start_us) / 1000ull);

    if (!finished || s.state != job_state_t::done) {
        const bool timed_out = !finished;
        if (timed_out) {
            spinlock_interrupt_about_guard g(g_job_lock);
            g_job.timeout_declared = true;
            g_job.state = job_state_t::failed;
            g_job.rc = static_cast<uint64_t>(SRC_LOC());
        }
        out.print(klog::level::ERROR,
                  "[r8169] %s: %s id=%u len=%u n=%u frames=%lu/%u "
                  "elapsed=%u ms wait_ms=%u worker_alive=%u rc=0x%lx "
                  "tx_head_opts1=0x%08x intr=0x%04x mask=0x%04x\n",
                  tag,
                  timed_out ? "FAILED timeout" : "FAILED",
                  static_cast<unsigned>(s.id),
                  static_cast<unsigned>(s.len), static_cast<unsigned>(s.n),
                  static_cast<unsigned long>(s.frames_done),
                  static_cast<unsigned>(s.n),
                  static_cast<unsigned>(elapsed_ms),
                  static_cast<unsigned>(wait_ms),
                  s.worker_alive ? 1u : 0u,
                  static_cast<unsigned long>(s.rc),
                  static_cast<unsigned>(dev->tx_head_opts1()),
                  static_cast<unsigned>(dev->hw_intr_status()),
                  static_cast<unsigned>(dev->hw_intr_mask()));
        return set_result_fail_and_error_level(KURD_t{});
    }

    out.print(klog::level::NOTICE,
              "[r8169] %s: PASS id=%u len=%u n=%u frames=%lu/%u "
              "elapsed=%u ms wait_ms=%u\n",
              tag,
              static_cast<unsigned>(s.id),
              static_cast<unsigned>(s.len), static_cast<unsigned>(s.n),
              static_cast<unsigned long>(s.frames_done),
              static_cast<unsigned>(s.n),
              static_cast<unsigned>(elapsed_ms),
              static_cast<unsigned>(wait_ms));
    return KURD_t{};
}

/**
 * `r8169 tx burst <len> <n> [wait_ms]` —— 逐帧阻塞压测。
 *
 * 每帧一次 `send_frame_async(1)` + `tx_wait_on`，把「阻塞等待被唤醒」这条
 * 路径走满 n 次。
 *
 * 等待预算：默认按 1 Gbps 线速推断（线上时间 × 1.5 + 5 s），可用第 4 个
 * 参数显式覆盖（外部控制）。
 */
KURD_t do_tx_burst(const line_t& line, exec_log_slice& out)
{
    r8169_v1* dev = device();
    if (dev == nullptr || dev->phase() != r8169_v1::phase_t::tx_ready) {
        out.print(klog::level::ERROR,
                  "[r8169] tx burst: device not tx_ready (run online first)\n");
        return set_result_fail_and_error_level(KURD_t{});
    }

    if (line.token_count < 5) {
        out.print(klog::level::ERROR,
                  "[r8169] usage: r8169 tx burst <len> <n> [wait_ms]\n");
        return set_result_fail_and_error_level(KURD_t{});
    }

    uint64_t len64 = 0;
    if (!token_to_uint64(line.tokens[3], &len64) ||
        len64 < 60ull ||
        len64 > r8169_v1::default_max_frame_bytes) {
        out.print(klog::level::ERROR,
                  "[r8169] tx burst: len must be 60..%u\n",
                  static_cast<unsigned>(r8169_v1::default_max_frame_bytes));
        return set_result_fail_and_error_level(KURD_t{});
    }

    uint64_t n64 = 0;
    if (!token_to_uint64(line.tokens[4], &n64) || n64 == 0 || n64 > 1000000ull) {
        out.print(klog::level::ERROR,
                  "[r8169] tx burst: n must be 1..1000000\n");
        return set_result_fail_and_error_level(KURD_t{});
    }

    const uint32_t len = static_cast<uint32_t>(len64);
    const uint32_t n   = static_cast<uint32_t>(n64);

    uint32_t wait_ms = default_wait_ms(len, n);
    const uint32_t auto_wait_ms = wait_ms;
    if (line.token_count >= 6) {
        uint64_t w = 0;
        if (!token_to_uint64(line.tokens[5], &w) ||
            w < 1000 || w > 600000) {
            out.print(klog::level::ERROR,
                      "[r8169] tx burst: wait_ms must be 1000..600000\n");
            return set_result_fail_and_error_level(KURD_t{});
        }
        wait_ms = static_cast<uint32_t>(w);
    }

    return run_tx_job("tx burst", len, n, wait_ms, auto_wait_ms, 1u, out);
}

/**
 * `r8169 tx batch <len> <wire_s> [wait_ms]` —— 批量提交压测。
 *
 * 帧数不手填：按 1 Gbps 线速（含 FCS 4 + 前导码/SFD 8 + 帧间 gap 12）
 * 算出「在线上占满 `wire_s` 秒」所需的帧数。等待预算默认 15000 ms。
 *
 * 作业体每轮按当前空闲槽数尽量灌满环（上限 `tx_desc_count - 1` = 255），
 * 整批一次 `send_frame_async`，然后阻塞在这批最后一个描述符上等唤醒。
 */
KURD_t do_tx_batch(const line_t& line, exec_log_slice& out)
{
    r8169_v1* dev = device();
    if (dev == nullptr || dev->phase() != r8169_v1::phase_t::tx_ready) {
        out.print(klog::level::ERROR,
                  "[r8169] tx batch: device not tx_ready (run online first)\n");
        return set_result_fail_and_error_level(KURD_t{});
    }

    if (line.token_count < 5) {
        out.print(klog::level::ERROR,
                  "[r8169] usage: r8169 tx batch <len> <wire_s> [wait_ms]\n");
        return set_result_fail_and_error_level(KURD_t{});
    }

    uint64_t len64 = 0;
    if (!token_to_uint64(line.tokens[3], &len64) ||
        len64 < 60ull ||
        len64 > r8169_v1::default_max_frame_bytes) {
        out.print(klog::level::ERROR,
                  "[r8169] tx batch: len must be 60..%u\n",
                  static_cast<unsigned>(r8169_v1::default_max_frame_bytes));
        return set_result_fail_and_error_level(KURD_t{});
    }

    uint64_t wire_s = 0;
    if (!token_to_uint64(line.tokens[4], &wire_s) ||
        wire_s == 0ull || wire_s > 60ull) {
        out.print(klog::level::ERROR,
                  "[r8169] tx batch: wire_s must be 1..60\n");
        return set_result_fail_and_error_level(KURD_t{});
    }

    const uint32_t len = static_cast<uint32_t>(len64);

    // n = wire_s × 1e9 / ((len + 24) × 8)，不手填、不四舍五入到「整批」。
    const uint64_t n64 = frames_for_wire_ms(len, wire_s * 1000ull);
    if (n64 == 0ull || n64 > 100000000ull) {
        out.print(klog::level::ERROR,
                  "[r8169] tx batch: frames out of range (%lu)\n",
                  static_cast<unsigned long>(n64));
        return set_result_fail_and_error_level(KURD_t{});
    }
    const uint32_t n = static_cast<uint32_t>(n64);

    uint32_t wait_ms = 15000u;
    const uint32_t auto_wait_ms = wait_ms;
    if (line.token_count >= 6) {
        uint64_t w = 0;
        if (!token_to_uint64(line.tokens[5], &w) ||
            w < 1000 || w > 600000) {
            out.print(klog::level::ERROR,
                      "[r8169] tx batch: wait_ms must be 1000..600000\n");
            return set_result_fail_and_error_level(KURD_t{});
        }
        wait_ms = static_cast<uint32_t>(w);
    }

    out.print(klog::level::INFO,
              "[r8169] tx batch: wire_s=%lu len=%u overhead=%lu B/frame "
              "n=%u (= wire_s × 1e9 / ((len+24) × 8))\n",
              static_cast<unsigned long>(wire_s),
              static_cast<unsigned>(len),
              static_cast<unsigned long>(kWireOverheadBytes),
              static_cast<unsigned>(n));

    return run_tx_job("tx batch", len, n, wait_ms, auto_wait_ms,
                      kBatchMax, out);
}

/**
 * `r8169 tx job` —— 只读快照（作业日志由 `tx burst` 自己带回，不再有
 * 独立的静态环可收割）。用途：交互式地再看一眼 / 在超时之后复查作业
 * 是否最终收尾。
 */
KURD_t do_tx_job(exec_log_slice& out)
{
    const job_slot_t s = job_snapshot();

    if (s.state == job_state_t::idle) {
        out.print(klog::level::INFO,
                  "[r8169] tx job: idle (no burst has been launched)\n");
        return KURD_t{};
    }

    const uint32_t elapsed_ms = (s.start_us != 0)
        ? static_cast<uint32_t>(((s.end_us != 0 ? s.end_us : now_us())
                                 - s.start_us) / 1000ull)
        : 0;

    out.print(s.state == job_state_t::done ? klog::level::NOTICE
                                           : klog::level::ERROR,
              "[r8169] tx job: id=%u state=%s len=%u n=%u frames=%lu/%u "
              "elapsed=%u ms wait_ms=%u worker_alive=%u timeout=%u rc=0x%lx "
              "tx_head_opts1=0x%08x intr=0x%04x mask=0x%04x\n",
              static_cast<unsigned>(s.id), job_state_name(s.state),
              static_cast<unsigned>(s.len), static_cast<unsigned>(s.n),
              static_cast<unsigned long>(s.frames_done),
              static_cast<unsigned>(s.n),
              static_cast<unsigned>(elapsed_ms),
              static_cast<unsigned>(s.wait_ms),
              s.worker_alive ? 1u : 0u, s.timeout_declared ? 1u : 0u,
              static_cast<unsigned long>(s.rc),
              static_cast<unsigned>(device() != nullptr
                                        ? device()->tx_head_opts1() : 0u),
              static_cast<unsigned>(device() != nullptr
                                        ? device()->hw_intr_status() : 0u),
              static_cast<unsigned>(device() != nullptr
                                        ? device()->hw_intr_mask() : 0u));

    if (s.state == job_state_t::done)
        return KURD_t{};
    if (s.state == job_state_t::pending && !s.timeout_declared)
        return KURD_t{};    // 还在预算内：这是快照，不是失败
    return set_result_fail_and_error_level(KURD_t{});
}

void register_job_frontend()
{
    const kshell_v2_job_ops ops{ "r8169", job_frontend_pending,
                                 job_frontend_result, nullptr };
    (void)kshell_v2_job_register(ops);
}

}  // namespace r8169_shell
