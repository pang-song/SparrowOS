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
#include "Scheduler/kthread_abi.h"        // creat_kthread / kthread_sleep_hres / zombie_observe / request_kill
#include "util/OS_utils.h"                // strncmp_in_kernel（kill_test 场景名比较）
#include "arch/x86_64/cpuid_intel.h"      // fast_get_processor_id
#include "arch/x86_64/mem_init.h"         // logical_processor_count
#include "log/vprintkv2.h"                // klog::format_to（线程名）
#include "user/uexec.h"
#include "user/uexec_args.h"              // uexec 参数语法纯逻辑（宿主可测）
#include "Scheduler/sched_kshell_commands.h"                   // user_uexec_run（WP4 加载器）

// kill_test `queue` 场景的 e1000e 钩子（定义在
// `src/arch/x86_64/core_hardwares/e1000e/e1000e_kshell_hello.cpp`）。
// 设备句柄只在那边的私有头里，调度器侧只认这三个 C 链接入口。
extern "C" bool  e1000e_killtest_queue_ready();
extern "C" void* e1000e_killtest_queue_victim(void*, void*, void*, void*, void*);
extern "C" void  e1000e_killtest_queue_release_tx();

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

// 羔羊入口：返回 void*，签名 5 个 void*（creat_kthread 入口约定）。
typedef void* (*kill_victim_fn)(void*, void*, void*, void*, void*);

// 羔羊：IF=1 纯自旋。不持锁、不阻塞、不打印。IF=1 是默认
// （INIT_DEFAULT_RFLAGS=0x202），时钟抢占才能把它送进 sched() 的检查点 B。
static void* kill_test_spin_victim(void*, void*, void*, void*, void*)
{
    for (;;) asm volatile("pause" ::: "memory");
    return nullptr;
}

// 羔羊：反复高精度睡眠。走 kthread_sleep_hres → 检查点 A2（挂定时器前自检）。
// 若 pending 在它睡眠期间置位：下一次定时唤醒会把它送回 ready，再由
// 检查点 B 在 sched() 选中时自裁。二者都覆盖，KILL_OK。
static void* kill_test_sleep_victim(void*, void*, void*, void*, void*)
{
    for (;;) kthread_sleep_hres(1000);   // 1 ms
    return nullptr;
}

// 羔羊：关中断纯自旋（§6 边界）。时钟抢占被 IF=0 挡住，永远到不了
// 调度点，故预期 KILL_TIMEOUT——这是"自愿点 + 抢占点都够不着"的对照组。
// 注意：必须 pin 到非 kshell 核，否则 kshell 也会被冻死（见命令分发处）。
static void* kill_test_if0_victim(void*, void*, void*, void*, void*)
{
    asm volatile("cli" ::: "memory");
    for (;;) asm volatile("pause" ::: "memory");
    return nullptr;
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
// 用法：uexec <view_abs_path> <timeout_us> [--mt_cpu_mask 0x<hex>]
//       uexec --mt_cpu_mask 0x<hex> <view_abs_path> <timeout_us>
//   · path 必须以 '/' 开头，长度 ≤ 255（复制到本地 NUL 缓冲防 token 非 NUL 结尾）；
//   · timeout_us 是观察窗口上限：每 2 ms 轮询 zombie_observe，进程提前退出
//     立刻收尸，超时才按 still alive 处理；日志里的 after_us 是实际等待时长；
//   · --mt_cpu_mask：前后位置都接受，只能出现一次；hex 必须 0x/0X 前缀
//     （1..16 位 hex，不允许裸串），0 = 不限制；高位超出 online 核 → 失败；
//   · 失败 reason 为 errno（8=ENOEXEC 等），日志里同时打可读文本。
KURD_t cmd_uexec(const line_t* line, exec_log_slice& out)
{
    const char* usage =
        "usage: uexec <view_abs_path> <timeout_us> [--mt_cpu_mask 0x<hex>]\n"
        "       uexec --mt_cpu_mask 0x<hex> <view_abs_path> <timeout_us>\n";
    if (line == nullptr || line->token_count < 3) {
        out.print(klog::level::ERROR, "%s", usage);
        return sched_cmd_fail();
    }

    /* 语法最多 4 个参数（path, timeout, --mt_cpu_mask, 0x<hex>）。 */
    const size_t nargs = line->token_count - 1;
    if (nargs > 4) {
        out.print(klog::level::ERROR, "%s", usage);
        return sched_cmd_fail();
    }
    usys_uexec::token_view views[4];
    for (size_t i = 0; i < nargs; ++i) {
        views[i].str = line->tokens[i + 1].str;
        views[i].len = line->tokens[i + 1].len;
    }

    usys_uexec::parsed_args pa{};
    if (!usys_uexec::parse_args(views, nargs, &pa)) {
        out.print(klog::level::ERROR,
                  "uexec: bad arguments (expect path timeout and optional "
                  "--mt_cpu_mask 0x<hex>)\n");
        out.print(klog::level::ERROR, "%s", usage);
        return sched_cmd_fail();
    }

    if (pa.path.str == nullptr || pa.path.len == 0 || pa.path.len > 255 ||
        pa.path.str[0] != '/') {
        out.print(klog::level::ERROR,
                  "uexec: path must be absolute (/...) and length <= 255\n");
        return sched_cmd_fail();
    }
    char path[256];
    for (size_t i = 0; i < pa.path.len; ++i) path[i] = pa.path.str[i];
    path[pa.path.len] = '\0';

    uint64_t timeout_us = 0;
    if (!token_to_uint64(line->tokens[1 + pa.timeout_index], &timeout_us)) {
        out.print(klog::level::ERROR, "uexec: bad timeout_us token\n");
        return sched_cmd_fail();
    }

    return user_uexec_run(path, timeout_us, out, pa.mt_cpu_mask);
}

// ── kill_test —— kthread 斩杀 v1 自足验收 ─────────────────────
//
// Docs/Sched/kthread_kill_draft.md §8.4/§8.5：一条命令、零反馈、硬判据。
// 流程：spawn victim → arm 期睡眠（让 victim 真跑起来）→ request_kill 置
// kill_pending → 轮询 zombie_observe → release_kthread → ##KILL_TEST_DONE##。
// 按 tokens[1] 选场景（victim 入口函数）：
//   spin  → §5.2（sched() 选到候选、set_running 之前的检查点）
//           时钟抢占 → set_ready 入队 → sched() 选中 → 命中 kill_pending → 自裁。
//   sleep → §5.1（kthread_sleep_hres 挂定时器前的阻塞自愿点自检）。
//   queue → §6 边界对照：羔羊真阻塞在 e1000e TX 等待槽（block_if_equal_slot），
//           没人唤醒就到不了调度点。killer 先 request_kill（叫不醒它），再
//           放行 TXDW 让 ISR reclaim 唤醒 → 检查点 B 自裁 → KILL_OK。
//           前置：设备必须已 `e1000e online`。
//   if0   → §6 边界对照：羔羊 `cli` 纯自旋，IF=0 挡住时钟抢占，永远到不了
//           任何调度点 → 预期 KILL_TIMEOUT（failed++）。必须 pin 到非当前核，
//           否则同核 kshell 一起冻死。不进默认 CI（永久占住一颗核）。
//   wait  → kill_waiter 验收（terminate 草案 §7.4）：不轮询，登记为 victim 的
//           单等待者后阻塞，由 victim 的死亡唤醒；到达时间应接近一次调度延迟。
// 用法：kill_test <spin|sleep|queue|if0|wait> <arm_us> [poll_us=2000]
KURD_t cmd_kill_test(const line_t* line, exec_log_slice& out)
{
    const char* usage =
        "usage: kill_test <spin|sleep|queue|if0> <arm_us> [poll_us]\n";
    if (line == nullptr || line->token_count < 3) {
        out.print(klog::level::ERROR, usage);
        return sched_cmd_fail();
    }

    const token_t& scene = line->tokens[1];
    kill_victim_fn victim_fn = nullptr;
    bool is_queue = false;
    bool is_if0   = false;
    bool is_wait  = false;
    if (scene.len == 4 && strncmp_in_kernel(scene.str, "spin", 4) == 0) {
        victim_fn = kill_test_spin_victim;
    } else if (scene.len == 5 && strncmp_in_kernel(scene.str, "sleep", 5) == 0) {
        victim_fn = kill_test_sleep_victim;
    } else if (scene.len == 5 && strncmp_in_kernel(scene.str, "queue", 5) == 0) {
        victim_fn = e1000e_killtest_queue_victim;
        is_queue  = true;
    } else if (scene.len == 3 && strncmp_in_kernel(scene.str, "if0", 3) == 0) {
        victim_fn = kill_test_if0_victim;
        is_if0    = true;
    } else if (scene.len == 4 && strncmp_in_kernel(scene.str, "wait", 4) == 0) {
        // 睡眠羔羊：killer 登记 waiter 后阻塞，victim 下一次定时唤醒到
        // 检查点 B 自裁 → kill_waiter_on_death 唤醒 killer。
        victim_fn = kill_test_sleep_victim;
        is_wait   = true;
    } else {
        out.print(klog::level::ERROR, usage);
        return sched_cmd_fail();
    }

    // token 非 NUL 结尾：先复制到本地缓冲，供 %s 打印场景名。
    char scene_name[16];
    const size_t scene_len = scene.len < sizeof(scene_name) - 1
                                 ? scene.len : sizeof(scene_name) - 1;
    for (size_t i = 0; i < scene_len; ++i) scene_name[i] = scene.str[i];
    scene_name[scene_len] = '\0';

    uint64_t arm_us = 0;
    if (!token_to_uint64(line->tokens[2], &arm_us)) {
        out.print(klog::level::ERROR, usage);
        return sched_cmd_fail();
    }

    uint64_t poll_us = 2000;
    if (line->token_count >= 4) {
        if (!token_to_uint64(line->tokens[3], &poll_us) || poll_us == 0) {
            poll_us = 2000;
        }
    }

    // queue 场景要先确认设备在线：羔羊入口只认 g_dev，没 online 时它只能
    // 自旋，spawn 出来也验证不了阻塞语义。
    if (is_queue && !e1000e_killtest_queue_ready()) {
        out.print(klog::level::ERROR,
                  "kill_test queue: e1000e not online (run 'e1000e online' first)\n");
        return sched_cmd_fail();
    }

    kthread_creating_package pkg{};
    pkg.func_raw   = (uint64_t)victim_fn;
    pkg.launch_pid = fast_get_processor_id();
    pkg.name       = is_queue ? "kill_test_queue"
                             : (is_if0 ? "kill_test_if0"
                                       : (is_wait ? "kill_test_wait"
                                                  : "kill_test_victim"));
    pkg.affinity   = 0;
    if (is_if0) {
        // if0 羔羊 cli 自旋会永久占住一颗核。必须把它钉到"非当前核"：
        // kshell_engine 用 per-CPU 定时器睡眠，留在原核；把羔羊送到 other
        // 核，kshell 才不会被一起冻死，TIMEOUT 后 ps 仍能跑。
        if (logical_processor_count < 2) {
            out.print(klog::level::ERROR,
                      "kill_test if0: needs >=2 cpus (have %u)\n",
                      (unsigned)logical_processor_count);
            return sched_cmd_fail();
        }
        const uint32_t cur   = fast_get_processor_id();
        const uint32_t other = (cur + 1) % logical_processor_count;
        pkg.affinity   = 1ull << other;
        pkg.launch_pid = other;
        // 跨核首发：请求入队后立刻踢 other 核（它多半正 hlt 在 common_idle）。
        // 这是 LAUNCH_PREEMPT 的真实用例——本场景要的就是"羔羊马上在那边转起来"，
        // 否则要白等一个 tick 才占住核，与 arm 期窗口赛跑。
        pkg.launch_flags = Scheduler::LAUNCH_PREEMPT;
    }
    KURD_t k{};
    const uint64_t tid = creat_kthread(&pkg, &k);
    if (tid == INVALID_TID || error_kurd(k)) {
        out.print(klog::level::ERROR,
                  "kill_test: spawn failed raw=0x%llx\n",
                  (unsigned long long)kurd_get_raw(k));
        return sched_cmd_fail();
    }
    out.print(klog::level::NOTICE, "##KILL_TEST_SPAWNED## scene=%s tid=%llu\n",
              scene_name, (unsigned long long)tid);

    // arm 期：kshell 自己睡下去，给 victim 一个真正跑起来的时间窗。
    if (arm_us) kthread_sleep_hres(arm_us);

    KURD_t tk{};
    task* target = task_pool::get_by_tid(tid, tk);
    if (target == nullptr) {
        out.print(klog::level::ERROR,
                  "kill_test: get_by_tid(%llu) failed raw=0x%llx\n",
                  (unsigned long long)tid,
                  (unsigned long long)kurd_get_raw(tk));
        return sched_cmd_fail();
    }
    if (!request_kill(target)) {
        if (is_queue) e1000e_killtest_queue_release_tx();
        out.print(klog::level::ERROR,
                  "kill_test: request_kill rejected tid=%llu (not kernel/self)\n",
                  (unsigned long long)tid);
        return sched_cmd_fail();
    }

    // queue：kill_pending 叫不醒阻塞在 TX 槽上的羔羊，必须放行 TXDW 让
    // ISR reclaim 把它唤醒（随后检查点 B 自裁）。成败都要放行，否则设备
    // 停在 TXDW 被 mask 的状态，后续 e1000e 用例会失去中断。
    if (is_queue) e1000e_killtest_queue_release_tx();

    // 轮询只认 zr，绝不读 zombie_observe 的返回值（zombie 时那是 exit code）。
    constexpr uint64_t TIMEOUT_US = 2000000;  // 2 s
    const uint64_t t0 = ktime::get_microsecond_stamp();
    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    bool dead = false;

    if (is_wait) {
        // kill_waiter 路径：不睡不轮询，登记后阻塞到 victim 死亡唤醒。
        const uint64_t wr = kthread_wait_task_dead(target);
        (void)zombie_observe(tid, &zr);
        dead = (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND);
        if (wr == 2) {
            out.print(klog::level::ERROR,
                      "KILL_WAIT_BUSY tid=%llu (another waiter registered)\n",
                      (unsigned long long)tid);
        } else if (!dead) {
            out.print(klog::level::ERROR,
                      "KILL_WAIT_BADWAKE tid=%llu wr=%llu zr=%d\n",
                      (unsigned long long)tid, (unsigned long long)wr,
                      (int)zr);
        }
    } else {
        for (;;) {
            (void)zombie_observe(tid, &zr);
            if (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND) {
                dead = true;
                break;
            }
            if (ktime::get_microsecond_stamp() - t0 >= TIMEOUT_US) break;
            kthread_sleep_hres(poll_us);
        }
    }
    const uint64_t after_us = ktime::get_microsecond_stamp() - t0;

    if (!dead) {
        out.print(klog::level::ERROR,
                  "KILL_TIMEOUT tid=%llu after_us=%llu\n",
                  (unsigned long long)tid, (unsigned long long)after_us);
        out.print(klog::level::ERROR,
                  "##KILL_TEST_DONE## status=TIMEOUT tid=%llu after_us=%llu\n",
                  (unsigned long long)tid, (unsigned long long)after_us);
        return sched_cmd_fail();
    }

    // 回收：victim 可能仍登记在某核 running 里，release_kthread 返回
    // TASK_STILL_ON_CPU 时有界重试（最多 ~50 次 × 2 ms）。
    bool released = false;
    KURD_t rk{};
    for (uint32_t attempt = 0; attempt < 50; ++attempt) {
        rk = raw_analyze(release_kthread(tid));
        if (!error_kurd(rk)) {
            released = true;
            break;
        }
        if (rk.reason != Scheduler::KTHREADS_EVENTS::release_kthread_results::
                             FAIL_REASONS::TASK_STILL_ON_CPU) {
            break;
        }
        kthread_sleep_hres(2000);
    }
    if (!released) {
        out.print(klog::level::WARNING,
                  "kill_test: release_kthread(tid=%llu) not complete raw=0x%llx\n",
                  (unsigned long long)tid,
                  (unsigned long long)kurd_get_raw(rk));
    }

    out.print(klog::level::INFO, "KILL_OK tid=%llu after_us=%llu\n",
              (unsigned long long)tid, (unsigned long long)after_us);
    out.print(klog::level::INFO,
              "##KILL_TEST_DONE## status=OK tid=%llu after_us=%llu\n",
              (unsigned long long)tid, (unsigned long long)after_us);
    return KURD_t{};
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
    {"uexec", "Run strict-ABI user ELF from view: uexec <path> <timeout_us> [--mt_cpu_mask 0x<hex>]",
        cmd_uexec, command_risk_level_t::WARNING, false},
    {"kill_test", "Kill a kthread (self-contained): kill_test <spin|sleep|queue|if0> <arm_us> [poll_us]",
        cmd_kill_test, command_risk_level_t::WARNING, false},
};

static constexpr size_t SCHED_V2_CMD_COUNT =
    sizeof(g_sched_v2_command_table) / sizeof(g_sched_v2_command_table[0]);

void register_sched_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_sched_v2_command_table, SCHED_V2_CMD_COUNT);
}
