/**
 * r8169_kshell_job.cpp — `r8169 tx burst` 后台作业（阻塞 TX 压测）
 *
 * 设计方口径（2026-12-01）：
 *   · 压测必须走真实数据面语义：`send_frame_async` + `tx_wait_on`（真睡、
 *     等中断唤醒、没有超时出口）；
 *   · 服从 kshell 隔离铁律：**阻塞动作只跑在独立 kthread**，shell 是观测位；
 *   · 完成就收尸（作业体自己回收环 + 释放帧缓冲，`r8169 tx job` 收割日志）；
 *   · 不完成就宣告失败（作业带预算，shell 侧超预算直接判失败并打现场，
 *     不让脚本把「挂死」误读成「还在跑」）。
 *
 * 为什么不能用 handler 直接跑：`tx_wait_on` 无超时。3000 帧的阻塞等待一旦
 * 撞上丢失唤醒，handler 所在 kshell 线程会永久睡死 —— 脚本从此无法执行
 * 任何后续取证命令。把等待放进作业线程后，shell 仍能继续跑、继续落盘。
 *
 * 形态照 `e1000e_kshell_job.cpp` / `e1000e_kshell_hello.cpp`：
 *   单设备单作业（idle/pending/done/failed），新命令遇 pending 直接 BUSY；
 *   作业日志 = klog 持久环一份 + 8 KiB 静态环一份，由 `r8169 tx job` 收割。
 */

#include "r8169_kshell_internal.hpp"

#include <stdarg.h>

#include "Scheduler/kthread_abi.h"                   // creat_kthread / INVALID_TID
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
// 作业日志：8 KiB 静态文本环（单写单读，整行入整行出）
// ════════════════════════════════════════════════════════════════

constexpr uint32_t kJobLogBytes = 8192;

struct job_log_t
{
    spinlock_cpp_t lock;
    uint32_t       rd   = 0;
    uint32_t       wr   = 0;
    uint32_t       used = 0;
    char           buf[kJobLogBytes];
};

job_log_t g_job_log;

/// 追加一整行（含 '\n'）；满时整行丢弃最老的一条，避免读侧看到半行。
void job_log_append(const char* body, uint32_t len)
{
    if (body == nullptr || len == 0)
        return;
    if (len > kJobLogBytes)
        len = kJobLogBytes;

    spinlock_interrupt_about_guard g(g_job_log.lock);
    while (g_job_log.used + len > kJobLogBytes && g_job_log.used > 0)
    {
        uint32_t skip = 0;
        while (skip < g_job_log.used &&
               g_job_log.buf[(g_job_log.rd + skip) % kJobLogBytes] != '\n')
            ++skip;
        if (skip < g_job_log.used) ++skip;
        else skip = g_job_log.used;
        g_job_log.rd = (g_job_log.rd + skip) % kJobLogBytes;
        g_job_log.used -= skip;
    }

    uint32_t pos = g_job_log.wr;
    uint32_t src = 0;
    uint32_t left = len;
    while (left > 0)
    {
        const uint32_t chunk =
            (kJobLogBytes - pos < left) ? (kJobLogBytes - pos) : left;
        for (uint32_t i = 0; i < chunk; ++i)
            g_job_log.buf[pos + i] = body[src + i];
        pos = (pos + chunk) % kJobLogBytes;
        src += chunk;
        left -= chunk;
    }
    g_job_log.wr = pos;
    g_job_log.used += len;
}

/// 取一行（整行消费，含 '\n'）；返回拷贝字节数，0 = 环空。
uint32_t job_log_pop_line(char* dst, uint32_t cap)
{
    if (dst == nullptr || cap < 2)
        return 0;

    spinlock_interrupt_about_guard g(g_job_log.lock);
    if (g_job_log.used == 0)
        return 0;

    uint32_t span = 0;
    while (span < g_job_log.used &&
           g_job_log.buf[(g_job_log.rd + span) % kJobLogBytes] != '\n')
        ++span;
    const uint32_t take = (span < g_job_log.used) ? span + 1u : span;

    uint32_t n = (take < cap - 1u) ? take : cap - 1u;
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = g_job_log.buf[(g_job_log.rd + i) % kJobLogBytes];
    if (n > 0 && dst[n - 1] != '\n')
        dst[n - 1] = '\n';
    dst[n] = '\0';

    g_job_log.rd = (g_job_log.rd + take) % kJobLogBytes;
    g_job_log.used -= take;
    return n;
}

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
    uint32_t    budget_ms = 0;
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

/// 作业日志出口：先持久环（真机以落盘为准），再静态环（shell 收割）。
void job_emit(uint8_t level, const char* fmt, va_list ap)
{
    if (fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= static_cast<uint32_t>(sizeof(body)))
        n = static_cast<uint32_t>(sizeof(body)) - 1u;
    body[n] = '\0';

    klog::printk(static_cast<klog::level_t>(level), "%s", body);
    job_log_append(body, n);
}

void job_note(uint8_t level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void job_note(uint8_t level, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    job_emit(level, fmt, ap);
    va_end(ap);
}

/// 收尾：先写日志（调用方已写完），再翻状态 —— observer 看到 done 时
/// 对应的汇总行一定已经在环里。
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

/// 单帧缓冲：16 KiB 页对齐，容得下 9014 B 帧。
constexpr uint64_t kFramePoolBytes = 16384;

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

/// `r8169 tx burst <len> <n>` 的作业体。
///
/// 每帧一次 `send_frame_async(1 描述符)` + `tx_wait_on`。**故意不合并批**：
/// 本作业要压的就是「阻塞等待被唤醒」这条路径，按帧等才能把 `tx_wait_on`
/// 走满 n 次；合并批只会把等待次数压到 n/255。
KURD_t tx_burst_body(void*)
{
    const job_slot_t snap = job_snapshot();
    const uint32_t len = snap.len;
    const uint32_t n   = snap.n;

    r8169_v1* dev = device();
    job_note(klog::level::INFO,
             "[r8169] tx burst: start id=%u len=%u n=%u budget_ms=%u\n",
             static_cast<unsigned>(snap.id), static_cast<unsigned>(len),
             static_cast<unsigned>(n), static_cast<unsigned>(snap.budget_ms));

    if (dev == nullptr || dev->phase() != r8169_v1::phase_t::tx_ready) {
        job_note(klog::level::ERROR,
                 "[r8169] tx burst: device not tx_ready (run online first)\n");
        job_mark_finished(static_cast<uint64_t>(SRC_LOC()), 0);
        return KURD_t{};
    }

    uint8_t mac[6] = {0};
    if (!dev->station_mac(mac)) {
        job_note(klog::level::ERROR,
                 "[r8169] tx burst: station MAC unknown\n");
        job_mark_finished(static_cast<uint64_t>(SRC_LOC()), 0);
        return KURD_t{};
    }

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kFramePoolBytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        job_note(klog::level::ERROR,
                 "[r8169] tx burst: frame buffer alloc failed bytes=%lu\n",
                 static_cast<unsigned long>(kFramePoolBytes));
        job_mark_finished(static_cast<uint64_t>(SRC_LOC()), 0);
        return KURD_t{};
    }
    auto* buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(PHYACC_VA(pa)));

    job_note(klog::level::INFO,
             "[r8169] tx burst: frame pool pa=0x%lx bytes=%lu src=%02x:%02x:%02x:%02x:%02x:%02x\n",
             static_cast<unsigned long>(pa),
             static_cast<unsigned long>(kFramePoolBytes),
             static_cast<unsigned>(mac[0]), static_cast<unsigned>(mac[1]),
             static_cast<unsigned>(mac[2]), static_cast<unsigned>(mac[3]),
             static_cast<unsigned>(mac[4]), static_cast<unsigned>(mac[5]));

    const r8169_v1::stats_t before = dev->stats();

    loc_code_t rc = 0;
    uint64_t done = 0;
    uint64_t last_progress = 0;

    for (uint32_t i = 0; i < n; ++i) {
        build_frame(buf, len, mac, i + 1u);

        r8169_frame_descriptor_t fd{};
        fd.frame_base = pa;
        fd.len = static_cast<uint16_t>(len);

        uint64_t token = 0;
        const loc_code_t src = dev->send_frame_async(&fd, 1, &token);
        if (src != 0) {
            job_note(klog::level::ERROR,
                     "[r8169] tx burst: submit rejected frame=%u/%u phase=%u "
                     "free=%u src=0x%lx\n",
                     static_cast<unsigned>(i + 1u), static_cast<unsigned>(n),
                     static_cast<unsigned>(dev->phase()),
                     static_cast<unsigned>(dev->tx_free_slots()),
                     static_cast<unsigned long>(src));
            rc = src;
            break;
        }

        // 真实阻塞等待：真睡、等中断唤醒、无超时出口。
        const loc_code_t wrc = dev->tx_wait_on(token);
        if (wrc != 0) {
            job_note(klog::level::ERROR,
                     "[r8169] tx burst: wait failed frame=%u/%u handle=0x%lx "
                     "phase=%u head_opts1=0x%08x intr=0x%04x mask=0x%04x\n",
                     static_cast<unsigned>(i + 1u), static_cast<unsigned>(n),
                     static_cast<unsigned long>(token),
                     static_cast<unsigned>(dev->phase()),
                     static_cast<unsigned>(dev->tx_head_opts1()),
                     static_cast<unsigned>(dev->hw_intr_status()),
                     static_cast<unsigned>(dev->hw_intr_mask()));
            rc = wrc;
            break;
        }

        ++done;
        job_set_progress(done);

        if (done - last_progress >= 512u || done == n) {
            job_note(klog::level::INFO,
                     "[r8169] tx burst: progress done=%lu/%u\n",
                     static_cast<unsigned long>(done),
                     static_cast<unsigned>(n));
            last_progress = done;
        }
    }

    // 收尸：把可能残留的完成事件再扫一遍，确认环回到空闲。
    const uint64_t reclaimed = dev->tx_reclaim();
    const uint16_t free_slots = dev->tx_free_slots();
    const r8169_v1::stats_t after = dev->stats();

    (void)FreePagesAllocator::free(pa, kFramePoolBytes);

    job_note(rc == 0 ? klog::level::NOTICE : klog::level::ERROR,
             "[r8169] tx burst: %s id=%u len=%u n=%u frames=%lu/%u "
             "reclaimed=%lu free=%u elapsed_ms=%lu\n",
             rc == 0 ? "done" : "failed",
             static_cast<unsigned>(snap.id), static_cast<unsigned>(len),
             static_cast<unsigned>(n),
             static_cast<unsigned long>(done), static_cast<unsigned>(n),
             static_cast<unsigned long>(reclaimed),
             static_cast<unsigned>(free_slots),
             static_cast<unsigned long>((now_us() - snap.start_us) / 1000ull));

    job_note(klog::level::INFO,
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

bool job_launch_burst(uint32_t len, uint32_t n, uint32_t budget_ms,
                      uint32_t* out_id, exec_log_slice& out)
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
        g_job.budget_ms = budget_ms;
        g_job.start_us = now_us();
        g_job.end_us = 0;
        g_job.frames_done = 0;
        g_job.worker_alive = true;
        g_job.timeout_declared = false;
    }

    kthread_creating_package pkg{};
    pkg.func_raw = reinterpret_cast<uint64_t>(&tx_burst_body);
    pkg.launch_pid = fast_get_processor_id();

    KURD_t kurd{};
    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd)) {
        spinlock_interrupt_about_guard g(g_job_lock);
        g_job.state = job_state_t::idle;
        g_job.worker_alive = false;
        out.print(klog::level::ERROR,
                  "[r8169] tx burst: creat_kthread failed\n");
        return false;
    }

    (void)kshell_v2_job_reset_wait("r8169");
    if (out_id != nullptr)
        *out_id = g_job_next_id;
    return true;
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

void drain_job_log(exec_log_slice& out)
{
    char line[256];
    while (job_log_pop_line(line, static_cast<uint32_t>(sizeof(line))) > 0)
        out.print(klog::level::INFO, "%s", line);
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
                  "[r8169] usage: r8169 tx burst <len> <n> [budget_ms]\n");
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

    uint64_t budget64 = 30000;
    if (line.token_count >= 6) {
        if (!token_to_uint64(line.tokens[5], &budget64) ||
            budget64 < 1000 || budget64 > 600000) {
            out.print(klog::level::ERROR,
                      "[r8169] tx burst: budget_ms must be 1000..600000\n");
            return set_result_fail_and_error_level(KURD_t{});
        }
    }

    uint32_t id = 0;
    if (!job_launch_burst(static_cast<uint32_t>(len64),
                          static_cast<uint32_t>(n64),
                          static_cast<uint32_t>(budget64), &id, out))
        return set_result_fail_and_error_level(KURD_t{});

    out.print(klog::level::NOTICE,
              "[r8169] tx burst: start id=%u len=%u n=%u budget_ms=%u "
              "mode=blocking (send_frame_async + tx_wait_on)\n",
              static_cast<unsigned>(id), static_cast<unsigned>(len64),
              static_cast<unsigned>(n64), static_cast<unsigned>(budget64));
    return KURD_t{};
}

KURD_t do_tx_job(exec_log_slice& out)
{
    job_slot_t s = job_snapshot();

    uint32_t elapsed_ms = 0;
    if (s.start_us != 0) {
        const uint64_t end = (s.end_us != 0) ? s.end_us : now_us();
        elapsed_ms = static_cast<uint32_t>((end - s.start_us) / 1000ull);
    }

    bool just_declared = false;
    if (s.state == job_state_t::pending && s.worker_alive &&
        !s.timeout_declared && elapsed_ms >= s.budget_ms) {
        spinlock_interrupt_about_guard g(g_job_lock);
        if (g_job.state == job_state_t::pending && g_job.worker_alive &&
            !g_job.timeout_declared && elapsed_ms >= g_job.budget_ms) {
            g_job.timeout_declared = true;
            g_job.state = job_state_t::failed;
            g_job.rc = static_cast<uint64_t>(SRC_LOC());
            just_declared = true;
        }
        s = g_job;
    }

    if (s.state == job_state_t::idle) {
        out.print(klog::level::INFO,
                  "[r8169] tx job: idle (no burst has been launched)\n");
        return KURD_t{};
    }

    if (just_declared) {
        out.print(klog::level::ERROR,
                  "[r8169] tx job: FAILED timeout id=%u len=%u n=%u "
                  "frames=%lu/%u elapsed=%u ms budget=%u — worker still blocked "
                  "in tx_wait_on; declaring failure instead of pretending it runs\n",
                  static_cast<unsigned>(s.id), static_cast<unsigned>(s.len),
                  static_cast<unsigned>(s.n),
                  static_cast<unsigned long>(s.frames_done),
                  static_cast<unsigned>(s.n),
                  static_cast<unsigned>(elapsed_ms),
                  static_cast<unsigned>(s.budget_ms));
    }

    out.print(s.state == job_state_t::done ? klog::level::NOTICE
                                           : klog::level::ERROR,
              "[r8169] tx job: id=%u state=%s len=%u n=%u frames=%lu/%u "
              "elapsed=%u ms budget=%u worker_alive=%u timeout=%u rc=0x%lx "
              "tx_head_opts1=0x%08x intr=0x%04x mask=0x%04x\n",
              static_cast<unsigned>(s.id), job_state_name(s.state),
              static_cast<unsigned>(s.len), static_cast<unsigned>(s.n),
              static_cast<unsigned long>(s.frames_done),
              static_cast<unsigned>(s.n),
              static_cast<unsigned>(elapsed_ms),
              static_cast<unsigned>(s.budget_ms),
              s.worker_alive ? 1u : 0u, s.timeout_declared ? 1u : 0u,
              static_cast<unsigned long>(s.rc),
              static_cast<unsigned>(device() != nullptr
                                        ? device()->tx_head_opts1() : 0u),
              static_cast<unsigned>(device() != nullptr
                                        ? device()->hw_intr_status() : 0u),
              static_cast<unsigned>(device() != nullptr
                                        ? device()->hw_intr_mask() : 0u));

    drain_job_log(out);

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
