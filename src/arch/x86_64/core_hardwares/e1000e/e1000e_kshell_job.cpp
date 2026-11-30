/**
 * e1000e_kshell_job.cpp — 单设备单作业状态机 + 8 KiB 静态文本环
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 为什么整体不可再拆：`g_job`（当前作业槽）、`g_job_next_id`、文本环都是
 * **单例状态**。拆到两个 TU 只会把它们变成跨 TU 可变全局，反而更难看住
 * 「先写日志再翻状态」这条顺序（见 `job_finish` 的头注）。
 *
 * 形态（设计方口径）：idle/pending/done/failed 四态，同时只允许一个作业；
 * 新命令遇 pending 直接 BUSY（不排队、不等待）。执行体 = per-job
 * `creat_kthread`，命令只启动 / 查询 / 放弃。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "Scheduler/kthread_abi.h"               // creat_kthread / INVALID_TID
#include "arch/x86_64/cpuid_intel.h"             // fast_get_processor_id
#include "log/printk.h"                          // klog::printk / vprintkv2
#include "shell/kshell_v2.h"                     // kshell_v2_job_reset_wait
#include "util/lock.h"                           // spinlock_cpp_t / guard

namespace e1000e_shell {

extern const char* const  kJobFrontendName = "e1000e";  // 前端作业表里的名字

namespace {

constexpr uint32_t kJobLogBytes = 8192;      // 静态文本环容量（整行入、整行出）

/// 静态文本环：单写单读，字节环 + 整行语义。
struct job_log_t
{
    spinlock_cpp_t lock;
    uint32_t       rd   = 0;   // 最老未读字节的环内下标
    uint32_t       wr   = 0;   // 下一个写入位置（环内下标）
    uint32_t       used = 0;   // 未读字节数
    char           buf[kJobLogBytes];
};

job_log_t g_job_log;        // 成员都有初值 → 常量初始化，无 .init_array
uint32_t  g_job_next_id = 0;

/// 单设备单作业的状态槽（写者 = shell 线程与作业线程，读者也包括 status）。
struct job_slot_t
{
    job_state_t state = job_state_t::idle;
    job_kind_t  kind  = job_kind_t::none;
    uint32_t    id    = 0;
    uint64_t    rc    = 0;     // 0 = 成功；非 0 = 失败（loc_code_t）
    uint32_t    len   = 0;     // tx / txhold 的参数
    uint32_t    n     = 0;
};

spinlock_cpp_t g_job_lock;
job_slot_t     g_job;


// ── 文本环：写侧整行入、读侧整行出 ──────────────────────────────────

/// 追加一整行（含 '\n'）。满时**整行**丢最老的（半行丢弃会让读侧看到半截正文）。
void job_log_append(const char* body, uint32_t len)
{
    if (body == nullptr || len == 0)
        return;
    if (len > kJobLogBytes)
        len = kJobLogBytes;                 // 单条比整个环还大：截断（不该发生）

    spinlock_interrupt_about_guard g(g_job_log.lock);

    while (g_job_log.used + len > kJobLogBytes && g_job_log.used > 0)
    {
        uint32_t skip = 0;
        while (skip < g_job_log.used &&
               g_job_log.buf[(g_job_log.rd + skip) % kJobLogBytes] != '\n')
            ++skip;
        if (skip < g_job_log.used) ++skip;  // 连换行一起丢
        else skip = g_job_log.used;         // 没有换行（不该发生）：全丢
        g_job_log.rd = (g_job_log.rd + skip) % kJobLogBytes;
        g_job_log.used -= skip;
    }

    uint32_t pos = g_job_log.wr;
    uint32_t src = 0;
    uint32_t left = len;
    while (left > 0)
    {
        const uint32_t chunk = (kJobLogBytes - pos < left) ? (kJobLogBytes - pos) : left;
        for (uint32_t i = 0; i < chunk; ++i)
            g_job_log.buf[pos + i] = body[src + i];
        pos = (pos + chunk) % kJobLogBytes;
        src  += chunk;
        left -= chunk;
    }
    g_job_log.wr   = pos;
    g_job_log.used += len;
}

}  // namespace

/// 取一行（整行消费，含 '\n'）。返回拷贝到 dst 的字节数；0 = 环空。
/// 行比 cap 长时截断，但仍然消费整行，并保证最后一个是 '\n'（不粘行）。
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
    const uint32_t take = (span < g_job_log.used) ? span + 1u : span;   // 含 '\n'

    uint32_t n = (take < cap - 1u) ? take : cap - 1u;
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = g_job_log.buf[(g_job_log.rd + i) % kJobLogBytes];
    if (n > 0 && dst[n - 1] != '\n')
        dst[n - 1] = '\n';                  // 截断时补换行：一行一条记录，不粘行
    dst[n] = '\0';

    g_job_log.rd = (g_job_log.rd + take) % kJobLogBytes;
    g_job_log.used -= take;
    return n;
}

namespace {

// ── 作业日志出口：持久环一份 + 静态环一份 ────────────────────────────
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

    // 顺序：先持久环（真机只认落盘日志），再静态环（shell 线程收割上串口）。
    klog::printk(static_cast<klog::level_t>(level), "%s", body);
    job_log_append(body, n);
}

/// device 侧 `e1000e_log_sink` 的作业实现（PHY 段等逐行日志）。
void job_log_sink_print(void* ud, uint8_t level, const char* fmt, ...)
{
    (void)ud;
    va_list ap;
    va_start(ap, fmt);
    job_emit(level, fmt, ap);
    va_end(ap);
}

}  // namespace


const char* job_kind_name(job_kind_t k)
{
    switch (k)
    {
    case job_kind_t::online: return "online";
    case job_kind_t::tx:     return "tx";
    case job_kind_t::txhold: return "txhold";
    case job_kind_t::hello:  return "hello";
    case job_kind_t::burst:  return "burst";
    case job_kind_t::rx:     return "rx";
    case job_kind_t::rx_d1:  return "rx_d1";
    case job_kind_t::rx_d2:  return "rx_d2";
    default:                 return "none";
    }
}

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

/// 作业体自己的行（与设备日志同一个出口，正文格式与命令路径一致）。
void job_note(uint8_t level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void job_note(uint8_t level, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    job_emit(level, fmt, ap);
    va_end(ap);
}

extern const e1000e_log_sink g_job_log_sink{ job_log_sink_print, nullptr };


// ── 作业状态：启动 / 完成 / 查询 ────────────────────────────────────


job_snapshot_t job_snapshot()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return job_snapshot_t{ g_job.state, g_job.kind, g_job.id, g_job.rc,
                           g_job.len, g_job.n };
}

bool job_is_pending()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return g_job.state == job_state_t::pending;
}

/// 占坑（pending）+ 记参数，返回本次作业 id。调用方必须先确认空闲。
///
/// 环内容**不擦**（保留旧行，只由 `status` 按读游标消费）：新作业沿用同一个环
/// 与同一个 `rd`，于是「上一次没来得及收割的日志」不会丢，也不会盖掉新的。
uint32_t job_start(job_kind_t kind, uint32_t len, uint32_t n)
{
    spinlock_interrupt_about_guard g(g_job_lock);
    ++g_job_next_id;
    g_job.state = job_state_t::pending;
    g_job.kind  = kind;
    g_job.id    = g_job_next_id;
    g_job.rc    = 0;
    g_job.len   = len;
    g_job.n     = n;
    return g_job.id;
}

/// creat_kthread 失败：把坑退回 idle（不能留一个永远 pending 的假作业）。
void job_rollback_start()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    g_job.state = job_state_t::idle;
    g_job.kind  = job_kind_t::none;
    g_job.rc    = 0;
}

/// 作业体收尾：先写日志（含 id/kind/rc），再翻状态 —— 于是「state 已翻」时
/// 那一行一定已经在环里，`status` 不会先看到 done 再补日志。
void job_finish(job_kind_t kind, uint32_t id, uint64_t rc)
{
    job_note(rc == 0 ? klog::level::INFO : klog::level::ERROR,
             "[e1000e] job: %s id=%u kind=%s rc=%lu\n",
             rc == 0 ? "done" : "failed",
             (unsigned)id, job_kind_name(kind), (unsigned long)rc);

    spinlock_interrupt_about_guard g(g_job_lock);
    g_job.state = (rc == 0) ? job_state_t::done : job_state_t::failed;
    g_job.rc    = rc;
}

// ── 前端注册用的两个回调（非阻塞，会话线程上下文）────────────────────
bool job_frontend_pending(void* ud)
{
    (void)ud;
    return job_is_pending();
}

int job_frontend_result(void* ud)
{
    (void)ud;
    spinlock_interrupt_about_guard g(g_job_lock);
    if (g_job.state == job_state_t::pending) return 0;   // 还没有结论
    return (g_job.state == job_state_t::failed) ? -1 : 0;
}

typedef KURD_t (*job_body_fn)(void*);

/// 起一个 per-job kthread。成功返回 true 并写 out_id；失败回滚为 idle。
bool job_launch(job_kind_t kind, job_body_fn body, uint32_t len, uint32_t n,
                uint32_t* out_id, exec_log_slice& out)
{
    const uint32_t id = job_start(kind, len, n);

    kthread_creating_package pkg{};
    pkg.func_raw   = (uint64_t)(uintptr_t)body;
    pkg.launch_pid = fast_get_processor_id();

    KURD_t kurd{};
    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd))
    {
        job_rollback_start();
        out.print(klog::level::ERROR,
                  "[e1000e] job: creat_kthread failed kind=%s\n", job_kind_name(kind));
        return false;
    }

    // 上一轮可能等超时过（前端本轮不再等它）；这是新作业，清掉标记，
    // 于是下一行命令前前端会重新做一次有界等待。
    (void)kshell_v2_job_reset_wait(kJobFrontendName);

    if (out_id != nullptr) *out_id = id;
    return true;
}

/// 作业 pending 时，会并行写硬件的命令一律 BUSY（不排队、不等待）。
bool refuse_if_job_busy(exec_log_slice& out, const char* what)
{
    const job_snapshot_t job = job_snapshot();
    if (job.state != job_state_t::pending)
        return false;
    out.print(klog::level::WARNING,
              "[e1000e] %s: BUSY — job id=%u kind=%s still pending "
              "(single device, single job; no queue, no wait)\n",
              what, (unsigned)job.id, job_kind_name(job.kind));
    return true;
}


}  // namespace e1000e_shell
