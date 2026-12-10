// ════════════════════════════════════════════════════════════════
// sched_kshell_commands.cpp —— kshell_v2 调度器诊断命令
//
// 当前只有 ps：列出每核正在执行的任务，以及 task_pool 里的
// (tid / 线程名 / 状态 / 所属核 / 上下文类型) 全量快照。
//
// 并发口径：
//   · 全量列表走 task_pool::snapshot()，只在池读锁内拷贝字段，
//     出锁后再格式化打印（不在 IF=0 临界区里做堆分配/输出）；
//   · 每核 running 登记（each_cpu_sched_cmplx::running）是无锁只读登记：登记中的 task 不会被释放
//     （释放路径会等 sched_owner_cpu 清空），因此这里直接读字段安全；
//     读到 nullptr 表示该核尚无登记（启动早期或空闲）。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/sched_handoff.h"
#include "Scheduler/each_cpu_sched_cmplx.h"    // 收归跳 1：每核结构体 / each_cpu_at
#include "Scheduler/kthread_abi.h"        // creat_kthread / kthread_sleep_hres / zombie_observe
#include "arch/x86_64/cpuid_intel.h"      // fast_get_processor_id
#include "arch/x86_64/mem_init.h"         // logical_processor_count
#include "log/vprintkv2.h"                // klog::format_to（线程名）
#include "user/uexec.h"
#include "Scheduler/sched_kshell_commands.h"                   // user_uexec_run（WP4 加载器）

namespace {

const char* task_state_name(uint8_t s)
{
    switch (static_cast<task_state_t>(s)) {
    case task_state_t::init:    return "init";
    case task_state_t::ready:   return "ready";
    case task_state_t::running: return "running";
    case task_state_t::blocked: return "blocked";
    case task_state_t::zombie:  return "zombie";
    case task_state_t::dead:    return "dead";
    }
    return "?";
}

const char* ctx_name(uint8_t c)
{
    switch (static_cast<task::ctx_choose>(c)) {
    case task::ctx_choose::priv:  return "priv";
    case task::ctx_choose::u_ctx: return "u_ctx";
    case task::ctx_choose::vCPU:  return "vCPU";
    }
    return "?";
}

const char* task_name_or(const char* name)
{
    return (name != nullptr && name[0] != '\0') ? name : "(unnamed)";
}

} // namespace

KURD_t sched_cmd_fail()
{
    return KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                  Scheduler::SCHEDULER, 0,
                  level_code::ERROR, err_domain::CORE_MODULE);
}

KURD_t cmd_ps(const line_t* /*line*/, exec_log_slice& out)
{
    // ── 每核当前执行者 ──
    out.print(klog::level::INFO, "== running per cpu ==\n");
    const uint32_t ncpu = g_each_cpu_sched_cmplx_ncpu;
    if (ncpu == 0) {
        out.print(klog::level::INFO, "  (sched_handoff not initialized)\n");
    } else {
        for (uint32_t c = 0; c < ncpu; ++c) {
            task* t = each_cpu_at(c).running;
            if (t == nullptr) {
                out.print(klog::level::INFO, "  cpu%-2u  (no registration)\n", c);
            } else {
                out.print(klog::level::INFO, "  cpu%-2u  tid=%llu  %s\n", c,
                          (unsigned long long)t->get_tid(),
                          task_name_or(t->get_name()));
            }
        }
    }

    // ── task_pool 全量快照 ──
    const uint32_t total = task_pool::snapshot(nullptr, 0);
    out.print(klog::level::INFO, "\n== tasks (%u) ==\n", total);
    if (total == 0) {
        out.print(klog::level::INFO, "  (empty)\n");
        return KURD_t{};
    }

    task_pool_snapshot_t* rows = new task_pool_snapshot_t[total];
    if (rows == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] no memory for %u task rows\n", total);
        return KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                      Scheduler::TASK_POOL, 0,
                      level_code::ERROR, err_domain::CORE_MODULE);
    }

    const uint32_t got = task_pool::snapshot(rows, total);
    out.print(klog::level::INFO, "  tid    state    cpu  ctx    name\n");
    for (uint32_t i = 0; i < got; ++i) {
        const task_pool_snapshot_t& r = rows[i];
        out.print(klog::level::INFO, "  %5llu  %-7s  %3u  %-5s  %s\n",
                  (unsigned long long)r.tid,
                  task_state_name(r.state),
                  r.cpu,
                  ctx_name(r.ctx),
                  task_name_or(r.name));
    }
    if (got < total) {
        out.print(klog::level::WARNING,
                  "  ... %u more task(s) appeared during snapshot\n", total - got);
    }

    delete[] rows;
    return KURD_t{};
}

// ── sleep_hres —— 高精度睡眠（10 号调用）的端到端时延 ──────────
//
// 目的：把「唤醒精度受不受 20 ms 时间片兜底限制」变成可测数字。
// 老 1 号 sleep（唤醒只看调度点，量级 ~20 ms）已于 2026-12-07 退役，现在
// 全仓库只剩这一条睡眠路径；历史对照数字留在
// Docs/Sched/per_cpu_timer_draft.md 与 commit message 里。
// 只做观测、不设硬门禁：TCG 是虚拟时钟，抖动量级不可控；KVM / 真机才看具体数字。
// 用法：sleep_hres [req_us=1000] [iters=20]
KURD_t cmd_sleep_hres(const line_t* line, exec_log_slice& out)
{
    uint64_t req_us = 1000;
    uint64_t iters  = 20;
    if (line != nullptr && line->token_count >= 2 &&
        !token_to_uint64(line->tokens[1], &req_us)) {
        out.print(klog::level::ERROR, "usage: sleep_hres [req_us 1..1000000] [iters 1..1000]\n");
        return sched_cmd_fail();
    }
    if (line != nullptr && line->token_count >= 3 &&
        !token_to_uint64(line->tokens[2], &iters)) {
        out.print(klog::level::ERROR, "usage: sleep_hres [req_us] [iters]\n");
        return sched_cmd_fail();
    }
    if (req_us == 0)      req_us = 1;
    if (req_us > 1000000) req_us = 1000000;
    if (iters == 0)       iters  = 1;
    if (iters > 1000)     iters  = 1000;

    uint64_t min_ov = ~0ull, max_ov = 0, sum_ov = 0;
    for (uint64_t i = 0; i < iters; ++i) {
        const uint64_t t0 = ktime::get_microsecond_stamp();
        kthread_sleep_hres(req_us);
        const uint64_t t1 = ktime::get_microsecond_stamp();
        const uint64_t el = (t1 >= t0) ? (t1 - t0) : 0;
        const uint64_t ov = (el >= req_us) ? (el - req_us) : 0;
        if (ov < min_ov) min_ov = ov;
        if (ov > max_ov) max_ov = ov;
        sum_ov += ov;
    }
    const uint64_t avg_ov = sum_ov / iters;
    /* 与 20 ms 兜底对比：avg 明显更小 = 唤醒确实来自 deadline 队列本身。 */
    const bool hres = (avg_ov < 5000);

    out.print(klog::level::INFO,
              "SLEEP_HRES req_us=%llu iters=%llu min_ov_us=%llu avg_ov_us=%llu "
              "max_ov_us=%llu hint=%s\n",
              (unsigned long long)req_us, (unsigned long long)iters,
              (unsigned long long)min_ov, (unsigned long long)avg_ov,
              (unsigned long long)max_ov, hres ? "hres" : "coarse");
    return KURD_t{};
}

// ── sleep —— 一次节拍原语（脚本显式时序控制）──────────────────
//
// 与 sleep_hres 的严格分工（见 Docs/Sched/kthread_kill_draft.md §8.1）：
//   · sleep_hres = 时延探针（循环 + min/avg/max 统计）；
//   · sleep      = 一次节拍，只睡一次，回显实际耗时。
// 后端是 kthread_sleep_hres：kshell 本体跑在 kshell_engine kthread 上，
// 走内核高精度睡眠，不是用户态 nanosleep（后者服务 u_ctx 任务，kshell 到不了）。
// 语义：
//   · 参数必须正好 2 个（tokens[0] 是命令名），否则 usage + fail；
//   · 非数字 token → fail（脚本的 failed= 才抓得到）；
//   · 上限 60 s（探针那条只到 1 s，节拍器放宽）；
//   · sleep 0 = no-op 成功，不调后端。
// 用法：sleep <us 0..60000000>
KURD_t cmd_sleep(const line_t* line, exec_log_slice& out)
{
    const char* usage = "usage: sleep <us 0..60000000>\n";
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR, usage);
        return sched_cmd_fail();
    }

    uint64_t us = 0;
    if (!token_to_uint64(line->tokens[1], &us)) {
        out.print(klog::level::ERROR, usage);
        return sched_cmd_fail();
    }
    if (us > 60000000ull) { // 60 s 上限
        out.print(klog::level::ERROR, usage);
        return sched_cmd_fail();
    }

    if (us == 0) { // no-op 成功：不调后端
        out.print(klog::level::INFO, "SLEEP done us=0\n");
        return KURD_t{};
    }

    const uint64_t t0 = ktime::get_microsecond_stamp();
    kthread_sleep_hres(us);
    const uint64_t t1 = ktime::get_microsecond_stamp();
    out.print(klog::level::INFO, "SLEEP done us=%llu\n",
              (unsigned long long)(t1 - t0));
    return KURD_t{};
}

// ── timer_selftest —— 通用定时事件（timer_register / timer_cancel_sync）──
//
// 判据（硬门禁，失败即命令失败）：
//   ① 4 个 generic 事件都在各自 deadline 之后触发，且触发顺序与 deadline 一致；
//   ② 「注册后立刻取消」的事件一次都不触发（cancelled）；
//   ③ 对已经到期的事件再 cancel → already_fired。
// 回调跑在时钟 ISR 里：只写内存、不打印、不取锁（契约见 ktime.h）。
namespace {

constexpr uint32_t TS_N = 4;

ktime::timer_node g_ts_node[TS_N];
uint64_t          g_ts_deadline[TS_N];
uint64_t          g_ts_fire[TS_N];
uint32_t          g_ts_fired;

ktime::timer_node g_ts_cancel_node;
uint32_t          g_ts_cancel_fired;

uint64_t ts_fire_cb(void* ctx)
{
    const uint32_t i = (uint32_t)(uintptr_t)ctx;
    if (i < TS_N) {
        g_ts_fire[i] = ktime::get_microsecond_stamp();
        __atomic_fetch_add(&g_ts_fired, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

uint64_t ts_cancel_cb(void* /*ctx*/)
{
    __atomic_fetch_add(&g_ts_cancel_fired, 1, __ATOMIC_RELAXED);
    return 0;
}

} // namespace

KURD_t cmd_timer_selftest(const line_t* /*line*/, exec_log_slice& out)
{
    g_ts_fired        = 0;
    g_ts_cancel_fired = 0;
    for (uint32_t i = 0; i < TS_N; ++i) g_ts_fire[i] = 0;

    const uint64_t now = ktime::get_microsecond_stamp();

    for (uint32_t i = 0; i < TS_N; ++i) {
        g_ts_deadline[i] = now + 1000ull * (i + 1);
        if (!ktime::timer_register(g_ts_node[i], g_ts_deadline[i], ts_fire_cb,
                                   (void*)(uintptr_t)i)) {
            out.print(klog::level::ERROR, "TIMER_SELFTEST FAIL register i=%u\n", i);
            return sched_cmd_fail();
        }
    }

    /* 注册后立刻取消：绝不能触发。 */
    if (!ktime::timer_register(g_ts_cancel_node, now + 1000000ull, ts_cancel_cb, nullptr)) {
        out.print(klog::level::ERROR, "TIMER_SELFTEST FAIL register cancel-node\n");
        return sched_cmd_fail();
    }
    const ktime::cancel_result cr = ktime::timer_cancel_sync(g_ts_cancel_node);
    const bool cancel_ok = (cr == ktime::cancel_result::cancelled);

    /* 等所有 deadline 过去（最晚 +4 ms，留 20 ms 余量）。 */
    kthread_sleep_hres(20000);

    bool order_ok = true;
    for (uint32_t i = 0; i < TS_N; ++i) {
        if (g_ts_fire[i] < g_ts_deadline[i]) order_ok = false;
        if (i > 0 && g_ts_fire[i] < g_ts_fire[i - 1]) order_ok = false;
    }

    const ktime::cancel_result cr2 = ktime::timer_cancel_sync(g_ts_node[0]);
    const bool already_ok = (cr2 == ktime::cancel_result::already_fired);

    const bool pass = cancel_ok && (g_ts_cancel_fired == 0) &&
                      (g_ts_fired == TS_N) && order_ok && already_ok;

    out.print(pass ? klog::level::INFO : klog::level::ERROR,
              "TIMER_SELFTEST %s fired=%u/%u cancel=%s cancel_fired=%u order=%s already=%s\n",
              pass ? "PASS" : "FAIL",
              g_ts_fired, TS_N,
              cancel_ok ? "cancelled" : "WRONG",
              g_ts_cancel_fired,
              order_ok ? "ok" : "BAD",
              already_ok ? "already_fired" : "WRONG");

    if (!pass) return sched_cmd_fail();
    return KURD_t{};
}

// ── uexec —— 加载并运行 initramfs 内的严格 ABI 用户 ELF ──────────
//
// 用法：uexec <initramfs_abs_path> <timeout_us>
//   · path 必须以 '/' 开头，长度 ≤ 255（复制到本地 NUL 缓冲防 token 非 NUL 结尾）；
//   · timeout_us 是观察窗口上限：每 2 ms 轮询 zombie_observe，进程提前退出
//     立刻收尸，超时才按 still alive 处理；日志里的 after_us 是实际等待时长；
//   · 失败 reason 为 errno（8=ENOEXEC 等），日志里同时打可读文本。
KURD_t cmd_uexec(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "usage: uexec <initramfs_abs_path> <timeout_us>\n");
        return sched_cmd_fail();
    }

    const token_t& pt = line->tokens[1];
    if (pt.str == nullptr || pt.len == 0 || pt.len > 255 || pt.str[0] != '/') {
        out.print(klog::level::ERROR,
                  "uexec: path must be absolute (/...) and length <= 255\n");
        return sched_cmd_fail();
    }
    char path[256];
    for (size_t i = 0; i < pt.len; ++i) path[i] = pt.str[i];
    path[pt.len] = '\0';

    uint64_t timeout_us = 0;
    if (!token_to_uint64(line->tokens[2], &timeout_us)) {
        out.print(klog::level::ERROR, "uexec: bad timeout_us token\n");
        return sched_cmd_fail();
    }

    return user_uexec_run(path, timeout_us, out);
}

// ── 注册 ──────────────────────────────────────────────────────
static const kshell_v2_cmd_t g_sched_v2_command_table[] = {
    {"ps", "List tasks: tid / state / cpu / ctx / name",
        cmd_ps, command_risk_level_t::SAFE, false},
    {"affinity_stress", "Mixed free/pinned scheduler stress: affinity_stress <budget_ms> [max_workers]",
        cmd_affinity_stress, command_risk_level_t::WARNING, false},
    {"sleep_hres", "High-res sleep latency probe: sleep_hres [req_us] [iters]",
        cmd_sleep_hres, command_risk_level_t::SAFE, false},
    {"sleep", "One-shot pacing sleep: sleep <us 0..60000000>",
        cmd_sleep, command_risk_level_t::SAFE, false},
    {"timer_selftest", "Generic timer events: register / cancel_sync self-test",
        cmd_timer_selftest, command_risk_level_t::SAFE, false},
    {"uexec", "Run strict-ABI user ELF from initramfs: uexec <path> <timeout_us>",
        cmd_uexec, command_risk_level_t::WARNING, false},
};

static constexpr size_t SCHED_V2_CMD_COUNT =
    sizeof(g_sched_v2_command_table) / sizeof(g_sched_v2_command_table[0]);

void register_sched_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_sched_v2_command_table, SCHED_V2_CMD_COUNT);
}
