// ════════════════════════════════════════════════════════════════
// kshell_proc_commands.cpp — kshell 群岛进程容器命令（跳 3）
//
// 需求来源：Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md
//   §3 命令集、§5 per-tid stdio、§7 wait 口径、§9【跳 3】。
//
// 命令（旧 uexec 已于跳 4 退役，命令面只剩本文件）：
//   · run <path> [args...] [--mt_cpu_mask 0x<hex>]  — WARNING
//       异步造岛：装载 + 入队后立即返回 `RUN tid=.. path=..`；不等待不收尸。
//       路径 view 内绝对路径 ≤255；argv[0]=path；envp 来自会话环境表现场快照
//       （>32 条拒绝）；proc_flags=PROC_FLAG_KSH_SPAWNED。
//   · wait <tid> <max_us> — SAFE
//       token_count==3 严格校验；max_us 必填、上限 10 min、0=nop。
//       轮询 zombie_observe + kthread_sleep_hres(≤1ms)；死了打印证据 →
//       release → dump /stdout.<tid>.txt / /stderr.<tid>.txt；超时打印
//       `WAIT timeout tid=.. after_us=..` 并返回失败（可反复 wait）。
//   · procs — SAFE
//       中序遍历进程登记树，只列 PROC_FLAG_KSH_SPAWNED 的岛。
//   · logs <tid> — SAFE
//       按 tid 读 /stdout.<tid>.txt / /stderr.<tid>.txt 并 dump（运行中可读）。
//   · kill <tid> — WARNING
//       只对登记树中带 PROC_FLAG_KSH_SPAWNED 的岛；置 PCB kill_pending +
//       逐线程 send_pending(kind=killed)（阻塞唤醒 + running IPI），异步打印
//       `KILL tid=.. pending` 即返回，不远程拆资源、不收尸、不删日志。
//
// 并发口径：命令都在 kshell_engine 单线程跑；登记树快照在
// process_registry_lock 内只拷贝字段，出锁后再打印/释放。证据 helper 来自
// user/proc_report.cpp（原 uexec 拆出的公共实现，tag 不同）。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "shell/kshell_env.h"
#include "shell/kshell_cwd.h"

#include <stdint.h>

#include "log/exec_log_slice.h"
#include "log/printk.h"

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/process_registry.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/scheduler_types.h"
#include "Scheduler/per_processor_scheduler.h"  // scheduler_valid_cpu_mask

#include "memory/FreePagesAllocator.h"

#include "arch/x86_64/cpuid_intel.h"           // fast_get_processor_id

#include "ktime.h"

#include "user/process_create.h"               // creat_user_process_exec / INIT_STACK_MAX_*
#include "user/process_map.h"                  // INIT_STACK_MAX_ARGV
#include "user/cpu_mask.h"                     // mask_valid / pick_run_cpu
#include "user/proc_report.h"                  // 证据打印 / stdio dump
#include "user/cmd_arg_util.h"                 // parse_hex_mask / token_equals
#include "user/group_terminate.h"              // send_pending / TERMINATE_CODE
#include "user/uproc.h"                        // uproc::errno_name

#include "vfs/kshell_view.h"                   // kshell_view acquire / stdio ready
#include "vfs/view.h"                          // vfs_view_t / vfs_view_put
#include "vfs/mount.h"                         // vfsmount_t -> mnt_sb
#include "vfs/superblock.h"                    // superblock_t -> s_dev
#include "vfs/path.h"                          // path_t / VFS_PATH_MAX
#include "vfs/namei.h"                         // vfs_path_walk
#include "vfs/cwd.h"                           // vfs_path_to_string

namespace {

constexpr uint16_t PROC_EPERM      = 1;
constexpr uint16_t PROC_ESRCH      = 3;
constexpr uint16_t PROC_EIO        = 5;
constexpr uint16_t PROC_ENOENT     = 2;
constexpr uint16_t PROC_ENOMEM     = 12;
constexpr uint16_t PROC_EBUSY      = 16;
constexpr uint16_t PROC_EINVAL     = 22;
constexpr uint16_t PROC_ETIMEDOUT  = 110;

/* wait 上限：10 min（与 sleep 的 60 s 不对齐；超上限拒绝不钳位）。 */
constexpr uint64_t WAIT_MAX_US     = 600000000ull;
constexpr uint64_t WAIT_POLL_US    = 1000ull;

namespace proc_ev {
constexpr uint8_t LOOKUP = 1;
constexpr uint8_t LAUNCH = 7;
constexpr uint8_t RUN    = 8;
constexpr uint8_t REAP   = 9;
constexpr uint8_t WAIT   = 10;
constexpr uint8_t LIST   = 11;
constexpr uint8_t LOGS   = 12;
constexpr uint8_t KILL   = 13;
}  // namespace proc_ev

KURD_t proc_mk(uint16_t result, uint16_t reason, uint8_t ev, uint8_t level)
{
    return KURD_t(result, reason, module_code::USER_KERNEL_ABI, 0,
                  ev, level, err_domain::USER);
}

KURD_t proc_fail(uint16_t reason, uint8_t ev)
{
    return proc_mk(result_code::FAIL, reason, ev, level_code::ERROR);
}

KURD_t proc_ok(uint8_t ev)
{
    return proc_mk(result_code::SUCCESS, 0, ev, level_code::INFO);
}

bool token_is(const token_t& tk, const char* lit)
{
    usys_cmd::token_view v{tk.str, tk.len};
    return usys_cmd::token_equals(v, lit);
}

/* 带 TASK_STILL_ON_CPU 有界重试的 kthread 收尸（同 kill_test 口径）。 */
KURD_t release_kthread_retry(uint64_t tid)
{
    KURD_t rk{};
    namespace fr = Scheduler::KTHREADS_EVENTS::release_kthread_results::FAIL_REASONS;
    for (uint32_t attempt = 0; attempt < 50; ++attempt) {
        rk = raw_analyze(release_kthread(tid));
        if (!error_kurd(rk)) return rk;
        if (rk.reason != fr::TASK_STILL_ON_CPU) return rk;
        kthread_sleep_hres(2000);
    }
    return rk;
}

KURD_t release_user_retry(uint64_t tid)
{
    KURD_t rk{};
    namespace fr =
        Scheduler::KTHREADS_EVENTS::release_user_process_results::FAIL_REASONS;
    for (uint32_t attempt = 0; attempt < 50; ++attempt) {
        rk = raw_analyze(release_user_process(tid));
        if (!error_kurd(rk)) return rk;
        if (rk.reason != fr::TASK_STILL_ON_CPU) return rk;
        kthread_sleep_hres(2000);
    }
    return rk;
}

/* dump 一个 tid 的 stdout/stderr（wait 收尸后 / logs 运行中都用同一路径）。 */
void dump_tid_stdio(exec_log_slice& out, const char* tag, uint64_t tid)
{
    if (!vfs_kshell_view_stdio_ready()) return;
    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) return;

    char stdout_path[64];
    char stderr_path[64];
    user_stdio_file_path(stdout_path, sizeof(stdout_path), 1, tid);
    user_stdio_file_path(stderr_path, sizeof(stderr_path), 2, tid);
    proc_report_dump_std_file(out, tag, view, "stdout", stdout_path);
    proc_report_dump_std_file(out, tag, view, "stderr", stderr_path);
    vfs_view_put(view);
}

}  // namespace

/* ── run <path> [args...] [--mt_cpu_mask 0x<hex>] ────────────── */
KURD_t cmd_run(const line_t* line, exec_log_slice& out)
{
    const char* usage =
        "usage: run <path> [args...] [--mt_cpu_mask 0x<hex>]\n"
        "       run [--mt_cpu_mask 0x<hex>] <path> [args...]\n";
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
    }

    const char* path = nullptr;
    bool have_path = false;
    const char* argv[INIT_STACK_MAX_ARGV];
    uint32_t argc = 0;
    uint64_t mt_cpu_mask = 0;
    bool have_mask = false;

    for (uint32_t i = 1; i < line->token_count; ++i) {
        const token_t& tk = line->tokens[i];
        if (tk.len >= 2 && tk.str != nullptr &&
            tk.str[0] == '-' && tk.str[1] == '-') {
            if (!token_is(tk, "--mt_cpu_mask")) {
                out.print(klog::level::ERROR,
                          "run: unknown option (only --mt_cpu_mask supported)\n");
                out.print(klog::level::ERROR, "%s", usage);
                return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
            }
            if (have_mask) {
                out.print(klog::level::ERROR,
                          "run: --mt_cpu_mask may appear only once\n");
                return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
            }
            if (i + 1 >= line->token_count) {
                out.print(klog::level::ERROR,
                          "run: --mt_cpu_mask requires 0x<hex>\n");
                return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
            }
            const token_t& mv = line->tokens[++i];
            uint64_t mask = 0;
            if (!usys_cmd::parse_hex_mask(mv.str, mv.len, &mask)) {
                out.print(klog::level::ERROR,
                          "run: bad --mt_cpu_mask (expect 0x<1..16 hex digits>)\n");
                return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
            }
            mt_cpu_mask = mask;
            have_mask = true;
            continue;
        }

        if (!have_path) {
            /* 第 2 个参数是路径：允许绝对/相对（相对按会话 cwd 解析，K4）；
             * token 长度 ≤ VFS_PATH_MAX-1。parse_line 已在原地把分隔符换成
             * NUL，tk.str 可直接当 C 串借用（整个 handler 期间 raw_buffer 有效）。 */
            if (tk.len == 0 || tk.len > VFS_PATH_MAX - 1 || tk.str == nullptr) {
                out.print(klog::level::ERROR,
                          "run: path must be non-empty and length <= %u\n",
                          static_cast<unsigned>(VFS_PATH_MAX - 1));
                return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
            }
            path = tk.str;
            argv[0] = nullptr;     /* 归一化后填 canon */
            argc = 1;
            have_path = true;
            continue;
        }

        /* 用户参数（argv[1..]）。总 argv ≤ 16，单串含 NUL ≤ 256 B。 */
        if (argc >= INIT_STACK_MAX_ARGV) {
            out.print(klog::level::ERROR,
                      "run: too many arguments (argv max %u incl. argv[0])\n",
                      static_cast<unsigned>(INIT_STACK_MAX_ARGV));
            return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
        }
        if (tk.str == nullptr || tk.len == 0 || tk.len > 255) {
            out.print(klog::level::ERROR,
                      "run: argument too long (max 255 bytes) or empty\n");
            return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
        }
        /* parse_line 已把分隔符原地改成 NUL，token.str 可作 C 串借用。 */
        argv[argc++] = tk.str;
    }

    if (!have_path) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
    }

    const uint64_t valid_cpu_mask = scheduler_valid_cpu_mask();
    if (!usys_aff::mask_valid(mt_cpu_mask, valid_cpu_mask)) {
        out.print(klog::level::ERROR,
                  "run: mt_cpu_mask=0x%llx out of valid=0x%llx\n",
                  static_cast<unsigned long long>(mt_cpu_mask),
                  static_cast<unsigned long long>(valid_cpu_mask));
        return proc_fail(PROC_EINVAL, proc_ev::LAUNCH);
    }

    /* 会话环境表现场快照（借用，仅本次创建调用期间有效）。 */
    kshell_env::envp_snapshot snap{};
    const kshell_env::op_result er = kshell_env::kshell_session_env_snapshot(&snap);
    if (er != kshell_env::op_result::ok) {
        if (er == kshell_env::op_result::too_many_for_spawn) {
            out.print(klog::level::ERROR,
                      "run: environment table has %u entries (envp max %u)\n",
                      static_cast<unsigned>(kshell_env::kshell_session_env_table().count),
                      static_cast<unsigned>(kshell_env::SPAWN_ENVP_MAX));
        } else {
            out.print(klog::level::ERROR, "run: environment snapshot failed\n");
        }
        return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
    }

    /* namespace：取 kshell_view 的一个引用交给进程。 */
    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        out.print(klog::level::ERROR,
                  "run: no kshell view (vfs_kshell_view_init failed?)\n");
        return proc_fail(PROC_ENOENT, proc_ev::LOOKUP);
    }

    /* 规范绝对路径缓冲放堆上：kshell_engine 私有栈 16 KiB，不把 4 KiB 大缓冲
     * 压进栈（见 kthread_ymir.cpp 的栈纪律）。 */
    char* canon = new char[VFS_PATH_MAX];
    if (canon == nullptr) {
        out.print(klog::level::ERROR, "run: no memory for resolved path\n");
        vfs_view_put(view);
        return proc_fail(PROC_ENOMEM, proc_ev::LOOKUP);
    }

    /* 会话 cwd 快照（借用指针；单线程下创建期间不会被 cd 改掉；创建路径
     * 自行 path_get 拷入 p->cwd）。相对路径无 cwd 时明确拒绝，不回退到 `/`。 */
    const path_t* spawn_cwd = kshell_cwd::borrow();
    if (path[0] != '/' && spawn_cwd == nullptr) {
        out.print(klog::level::ERROR,
                  "run: no session cwd (kshell view not ready)\n");
        delete[] canon;
        vfs_view_put(view);
        return proc_fail(PROC_ENOENT, proc_ev::LOOKUP);
    }

    /* 归一化（K4）：先 VFS walk（跟随最终符号链接），再规范绝对串。 */
    path_t resolved{};
    const int wret = vfs_path_walk(view, spawn_cwd, path, 0, &resolved);
    if (wret < 0) {
        const uint16_t wer = static_cast<uint16_t>(-wret);
        out.print(klog::level::ERROR,
                  "run: resolve %s failed: %s\n",
                  path, uproc::errno_name(wer));
        delete[] canon;
        vfs_view_put(view);
        return proc_fail(wer, proc_ev::LOOKUP);
    }

    uint64_t canon_len = 0;
    const int sret = vfs_path_to_string(view, resolved, canon, VFS_PATH_MAX, &canon_len);
    path_put(resolved);
    if (sret < 0) {
        const uint16_t ser = static_cast<uint16_t>(-sret);
        out.print(klog::level::ERROR,
                  "run: canonicalize %s failed: %s\n",
                  path, uproc::errno_name(ser));
        delete[] canon;
        vfs_view_put(view);
        return proc_fail(ser, proc_ev::LOOKUP);
    }

    /* argv[0]/AT_EXECFN/p->path 共享同一串，受初始栈单串 ≤256 B（含 NUL）约束：
     * canon_len 含结尾 NUL，故最大 255 字节路径 + NUL = 256。 */
    if (canon_len == 0 || canon_len > 256) {
        out.print(klog::level::ERROR,
                  "run: resolved path too long (max 255 bytes for argv[0])\n");
        delete[] canon;
        vfs_view_put(view);
        return proc_fail(PROC_EINVAL, proc_ev::LOOKUP);
    }

    argv[0] = canon;
    user_process_creating_package pkg{};
    pkg.path       = canon;
    pkg.launch_pid = usys_aff::pick_run_cpu(
        mt_cpu_mask, fast_get_processor_id(), valid_cpu_mask);
    pkg.affinity   = mt_cpu_mask;
    pkg.name       = nullptr;
    pkg.view       = view;
    pkg.cwd        = spawn_cwd;
    pkg.proc_flags = PROC_FLAG_KSH_SPAWNED;
    pkg.argv       = argv;
    pkg.argc       = argc;
    pkg.envp       = snap.ptrs;
    pkg.envc       = static_cast<uint32_t>(snap.count);

    KURD_t ck{};
    const uint64_t tid = creat_user_process_exec(&pkg, &ck);

    /* 归还本命令的 view 引用：成功时进程已持自己的引用，失败时未消费。 */
    const uint32_t view_id  = view->view_id;
    const uint64_t root_dev = view->root->mnt_sb->s_dev;
    vfs_view_put(view);

    if (tid == INVALID_TID) {
        out.print(klog::level::ERROR,
                  "[run] create %s failed reason=%u raw=0x%llx\n",
                  canon,
                  static_cast<unsigned>(ck.reason),
                  static_cast<unsigned long long>(kurd_get_raw(ck)));
        delete[] canon;
        return ck;
    }

    /* verify 可解析 marker：RUN tid=.. path=..（立即返回，不等待）。
     * 字段与顺序保持兼容，path 现为规范化绝对路径（canon）。 */
    out.print(klog::level::NOTICE, "RUN tid=%llu path=%s\n",
              static_cast<unsigned long long>(tid), canon);
    out.print(klog::level::NOTICE,
              "[run] launched tid=%llu cpu=%u affinity=0x%llx "
              "argc=%u envc=%u view=%u root_dev=%llu\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned>(pkg.launch_pid),
              static_cast<unsigned long long>(mt_cpu_mask),
              static_cast<unsigned>(argc),
              static_cast<unsigned>(snap.count),
              static_cast<unsigned>(view_id),
              static_cast<unsigned long long>(root_dev));
    delete[] canon;
    return proc_ok(proc_ev::RUN);
}

/* ── wait <tid> <max_us> ───────────────────────────────────────── */
KURD_t cmd_wait(const line_t* line, exec_log_slice& out)
{
    const char* usage = "usage: wait <tid> <max_us 0..600000000>\n";
    if (line == nullptr || line->token_count != 3) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::WAIT);
    }

    uint64_t tid = 0;
    uint64_t max_us = 0;
    if (!token_to_uint64(line->tokens[1], &tid) ||
        !token_to_uint64(line->tokens[2], &max_us)) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::WAIT);
    }
    if (max_us > WAIT_MAX_US) {
        out.print(klog::level::ERROR,
                  "wait: max_us=%llu exceeds limit %llu (10 min)\n",
                  static_cast<unsigned long long>(max_us),
                  static_cast<unsigned long long>(WAIT_MAX_US));
        return proc_fail(PROC_EINVAL, proc_ev::WAIT);
    }

    /* 轮询：zombie_observe + kthread_sleep_hres(min(1ms, remaining))。
     * max_us==0 = nop：只查一次状态，不睡。 */
    const uint64_t t0 = ktime::get_microsecond_stamp();
    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    uint64_t code = INVALID_TID;
    for (;;) {
        code = zombie_observe(tid, &zr);
        if (zr != ZOMBIE_ALIVE) break;
        const uint64_t now = ktime::get_microsecond_stamp();
        const uint64_t elapsed = now - t0;
        if (elapsed >= max_us) break;
        const uint64_t remaining = max_us - elapsed;
        const uint64_t sleep_us =
            (remaining < WAIT_POLL_US) ? remaining : WAIT_POLL_US;
        if (sleep_us == 0) break;
        kthread_sleep_hres(sleep_us);
    }
    const uint64_t after_us = ktime::get_microsecond_stamp() - t0;

    if (zr == ZOMBIE_TID_NOT_FOUND) {
        out.print(klog::level::ERROR,
                  "[wait] TID_NOT_FOUND tid=%llu\n",
                  static_cast<unsigned long long>(tid));
        return proc_fail(PROC_ESRCH, proc_ev::WAIT);
    }

    if (zr == ZOMBIE_ALIVE) {
        out.print(klog::level::ERROR,
                  "WAIT timeout tid=%llu after_us=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(after_us));
        return proc_fail(PROC_ETIMEDOUT, proc_ev::WAIT);
    }

    /* ZOMBIE_DEAD：拿 task / PCB 证据。 */
    KURD_t fk{};
    task* t = task_pool::get_by_tid(tid, fk);
    if (t == nullptr || error_kurd(fk)) {
        out.print(klog::level::ERROR,
                  "[wait] TID_NOT_FOUND tid=%llu raw=0x%llx\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(kurd_get_raw(fk)));
        return proc_fail(PROC_ESRCH, proc_ev::WAIT);
    }

    process* p = (t->uctx != nullptr) ? t->uctx->proc : nullptr;
    if (p == nullptr) {
        /* 内核线程 / 无 PCB 线程路径：zombie_observe 的 rdi 即退出码。 */
        out.print(klog::level::NOTICE,
                  "[wait] tid=%llu state=zombie exit=%llu after_us=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(after_us));
        proc_report_task_time_bank(out, "wait", tid);

        const KURD_t rk = release_kthread_retry(tid);
        if (error_kurd(rk)) {
            out.print(klog::level::ERROR,
                      "[wait] release_kthread failed tid=%llu raw=0x%llx\n",
                      static_cast<unsigned long long>(tid),
                      static_cast<unsigned long long>(kurd_get_raw(rk)));
            return proc_fail(PROC_EIO, proc_ev::REAP);
        }
        out.print(klog::level::NOTICE,
                  "[wait] reaped tid=%llu exit=%llu (kthread)\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code));
        out.print(klog::level::NOTICE,
                  "WAIT done tid=%llu exit=%llu after_us=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(after_us));
        return proc_ok(proc_ev::WAIT);
    }

    /* 用户进程：按 leader tid 从登记树取 PCB。 */
    const uint64_t leader_tid = p->pid;
    process* rp = process_registry_find(leader_tid);
    if (rp == nullptr) {
        out.print(klog::level::ERROR,
                  "[wait] TID_NOT_FOUND tid=%llu leader=%llu (not in registry)\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(leader_tid));
        return proc_fail(PROC_ESRCH, proc_ev::WAIT);
    }

    out.print(klog::level::NOTICE,
              "[wait] tid=%llu state=zombie exit=%llu after_us=%llu\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned long long>(code),
              static_cast<unsigned long long>(after_us));
    proc_report_task_time_bank(out, "wait", tid);
    proc_report_termination(out, "wait", leader_tid, rp);
    proc_report_obs(out, "wait", tid, rp);
    proc_report_threads(out, "wait", rp);

    const uint64_t fpa_pages_before = FreePagesAllocator::get_free_bytes() >> 12;
    const KURD_t rk = release_user_retry(tid);
    const uint64_t fpa_pages_after = FreePagesAllocator::get_free_bytes() >> 12;
    if (error_kurd(rk)) {
        out.print(klog::level::ERROR,
                  "[wait] release_user_process failed tid=%llu raw=0x%llx "
                  "fpa=%llu->%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(kurd_get_raw(rk)),
                  static_cast<unsigned long long>(fpa_pages_before),
                  static_cast<unsigned long long>(fpa_pages_after));
        return proc_fail(PROC_EIO, proc_ev::REAP);
    }

    out.print(klog::level::NOTICE,
              "[wait] reaped tid=%llu leader=%llu exit=%llu "
              "fpa_pages=%llu->%llu delta=%lld\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned long long>(leader_tid),
              static_cast<unsigned long long>(code),
              static_cast<unsigned long long>(fpa_pages_before),
              static_cast<unsigned long long>(fpa_pages_after),
              static_cast<long long>(fpa_pages_after) -
                  static_cast<long long>(fpa_pages_before));

    /* D1/D3：收尸完成后按 tid 重放 stdio 文件（tmpfs 文件持久保留）。 */
    dump_tid_stdio(out, "wait", leader_tid);

    out.print(klog::level::NOTICE,
              "WAIT done tid=%llu exit=%llu after_us=%llu\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned long long>(code),
              static_cast<unsigned long long>(after_us));
    return proc_ok(proc_ev::WAIT);
}

/* ── procs ─────────────────────────────────────────────────────── */
KURD_t cmd_procs(const line_t* line, exec_log_slice& out)
{
    if (line != nullptr && line->token_count != 1) {
        out.print(klog::level::ERROR, "usage: procs\n");
        return proc_fail(PROC_EINVAL, proc_ev::LIST);
    }

    const uint32_t total = process_registry_count();
    if (total == 0) {
        out.print(klog::level::INFO, "PROCS count=0\n");
        return proc_ok(proc_ev::LIST);
    }

    proc_reg_snapshot_t* rows = new proc_reg_snapshot_t[total];
    if (rows == nullptr) {
        out.print(klog::level::ERROR, "[procs] no memory for %u rows\n", total);
        return proc_fail(PROC_ENOMEM, proc_ev::LIST);
    }
    const uint32_t got = process_registry_snapshot(rows, total);
    const uint64_t now = ktime::get_microsecond_stamp();

    uint32_t shown = 0;
    for (uint32_t i = 0; i < got; ++i) {
        if ((rows[i].proc_flags & PROC_FLAG_KSH_SPAWNED) != 0) ++shown;
    }
    out.print(klog::level::INFO, "PROCS count=%u\n", shown);
    for (uint32_t i = 0; i < got; ++i) {
        const proc_reg_snapshot_t& r = rows[i];
        if ((r.proc_flags & PROC_FLAG_KSH_SPAWNED) == 0) continue;
        const uint64_t elapsed =
            (now >= r.launch_us) ? (now - r.launch_us) : 0;
        out.print(klog::level::INFO,
                  "  tid=%llu path=%s state=%s exit=%llu elapsed_us=%llu\n",
                  static_cast<unsigned long long>(r.pid),
                  r.path,
                  r.zombie ? "zombie" : "running",
                  static_cast<unsigned long long>(r.exit_status),
                  static_cast<unsigned long long>(elapsed));
    }
    if (got < total) {
        out.print(klog::level::WARNING,
                  "  ... %u more process(es) appeared during snapshot\n",
                  total - got);
    }

    delete[] rows;
    return proc_ok(proc_ev::LIST);
}

/* ── logs <tid> ────────────────────────────────────────────────── */
KURD_t cmd_logs(const line_t* line, exec_log_slice& out)
{
    const char* usage = "usage: logs <tid>\n";
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::LOGS);
    }
    uint64_t tid = 0;
    if (!token_to_uint64(line->tokens[1], &tid)) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::LOGS);
    }
    if (!vfs_kshell_view_stdio_ready()) {
        out.print(klog::level::ERROR,
                  "[logs] kshell view/stdio not ready\n");
        return proc_fail(PROC_ENOENT, proc_ev::LOGS);
    }

    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        out.print(klog::level::ERROR, "[logs] no kshell view\n");
        return proc_fail(PROC_ENOENT, proc_ev::LOGS);
    }
    char stdout_path[64];
    char stderr_path[64];
    user_stdio_file_path(stdout_path, sizeof(stdout_path), 1, tid);
    user_stdio_file_path(stderr_path, sizeof(stderr_path), 2, tid);
    proc_report_dump_std_file(out, "logs", view, "stdout", stdout_path);
    proc_report_dump_std_file(out, "logs", view, "stderr", stderr_path);
    vfs_view_put(view);
    return proc_ok(proc_ev::LOGS);
}

/* ── kill <tid> ────────────────────────────────────────────────── */
KURD_t cmd_kill(const line_t* line, exec_log_slice& out)
{
    const char* usage = "usage: kill <tid>\n";
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::KILL);
    }
    uint64_t tid = 0;
    if (!token_to_uint64(line->tokens[1], &tid)) {
        out.print(klog::level::ERROR, "%s", usage);
        return proc_fail(PROC_EINVAL, proc_ev::KILL);
    }

    /* 登记树按主线程 tid 查 PCB。process_registry_find 只在锁内查找并返回
     * 指针；指针的稳定性靠「PCB 只由 kshell 串行收尸」——本命令与 wait /
     * run 都在 kshell_engine 单线程执行，run 失败回滚与 wait 的
     * process_release_resources 不会与 kill 并发，故本命令期间 p 不会释放。
     * 权限判据（D6）：必须带 PROC_FLAG_KSH_SPAWNED，非天子门生一律拒绝。 */
    process* p = process_registry_find(tid);
    if (p == nullptr) {
        out.print(klog::level::ERROR,
                  "[kill] TID_NOT_FOUND tid=%llu\n",
                  static_cast<unsigned long long>(tid));
        return proc_fail(PROC_ESRCH, proc_ev::KILL);
    }
    if ((p->proc_flags & PROC_FLAG_KSH_SPAWNED) == 0) {
        out.print(klog::level::ERROR,
                  "[kill] EPERM tid=%llu (not kshell-spawned)\n",
                  static_cast<unsigned long long>(tid));
        return proc_fail(PROC_EPERM, proc_ev::KILL);
    }

    /* 1) PCB 进程级 kill_pending 置位（threads_lock 保护，草案 §7.1），
     *    2) 同一锁内快照线程链表（threads_lock 是叶锁，出锁后才逐个
     *       send_pending，不嵌套 task_lock）。链表节点直到 wait 收尸前
     *       一直挂在 p->threads 上，且本命令与收尸串行，快照指针有效。 */
    task* snap[64];
    uint32_t n = 0;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        p->kill_pending = true;
        for (task* x = p->threads; x != nullptr; x = x->next_thread) {
            if (n >= 64) break;
            snap[n++] = x;
        }
    }

    /* 3) 只发请求不远程行刑：send_pending 置 SIGNAL_TERMINATE（kind=killed）
     *    + 唤醒 hres/futex 阻塞者 + 对 running 线程发定向 resched IPI；
     *    victim 在安全点（sched 选主 / 阻塞唤醒 / shadow syscall 返回）落到
     *    group_terminate_main 自裁，资源回收仍归 wait。
     *    边界：只主动唤醒 hres/futex；对不可取消阻塞（kmutex/IO/其它等待）
     *    不强行拆栈，等它自然醒来/返回后再在安全点交付，wait 如实超时。 */
    const uint8_t kind = static_cast<uint8_t>(termination_kind_t::killed);
    const uint64_t status = 128ull + TERMINATE_CODE;
    for (uint32_t i = 0; i < n; ++i) {
        if (snap[i] != nullptr) (void)send_pending(snap[i], kind, status);
    }

    out.print(klog::level::NOTICE, "KILL tid=%llu pending\n",
              static_cast<unsigned long long>(tid));
    return proc_ok(proc_ev::KILL);
}

/* ── 注册 ──────────────────────────────────────────────────────── */
namespace {

const kshell_v2_cmd_t g_proc_v2_command_table[] = {
    {"run", "Spawn user island asynchronously: run <path> [args...] [--mt_cpu_mask 0x<hex>]",
     cmd_run, command_risk_level_t::WARNING, false},
    {"wait", "Wait for tid, print evidence, reap and dump stdio: wait <tid> <max_us>",
     cmd_wait, command_risk_level_t::SAFE, false},
    {"procs", "List kshell-spawned islands: tid / path / state / exit / elapsed",
     cmd_procs, command_risk_level_t::SAFE, false},
    {"logs", "Dump island stdout/stderr by tid: logs <tid>",
     cmd_logs, command_risk_level_t::SAFE, false},
    {"kill", "Request async stop for kshell-spawned island: kill <tid>",
     cmd_kill, command_risk_level_t::WARNING, false},
};

constexpr size_t PROC_V2_CMD_COUNT =
    sizeof(g_proc_v2_command_table) / sizeof(g_proc_v2_command_table[0]);

}  // namespace

void register_proc_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_proc_v2_command_table, PROC_V2_CMD_COUNT);
}
