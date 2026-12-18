/* ════════════════════════════════════════════════════════════════════════
 * user/uexec.cpp — kshell `uexec` 后端：观察窗口 + 收尸（WP4 的 kshell 面）
 *
 * 定位（2026-12-08 拆分后）：
 *   · 进程的「一条龙创建 + 目标核入队」已抽到 user/process_create.cpp
 *     （creat_user_process_exec，对标 creat_kthread，不依赖 kshell）；
 *   · 本文件只剩 kshell 交互需要的三件事：
 *       启动 → 轮询 zombie_observe（timeout_us 是上限）→ 打印凭证 + 收尸。
 *
 * 依据：
 *   Docs/SparrowOS_user_call/v0.0.0_implementation_plan_draft.md  §WP4
 *   Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md
 *   Docs/SparrowOS_user_call/process_pcb_draft.md
 *   Docs/SparrowOS_user_call/user_process_exit_reap_draft.md
 *
 * 观测通道：本文件（且只有本文件）写 exec_log_slice& out —— 它是 kshell 会话
 * 线程的切片，不能在别的线程 / IRQ 上碰。创建期的细节日志走内核 pr_*，
 * 由 dmesg 环承载。
 *
 * 纪律：
 *   · 零 STL / 零全局构造。
 *   · KURD 失败表达：module_code::USER_KERNEL_ABI + errno（2=ENOENT / 8=ENOEXEC
 *     / 12=ENOMEM / 16=EBUSY ...）。拓扑待设计方正式编排。
 *   · 日志只在未持锁时写 out。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/uexec.h"

#include <stdint.h>

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/per_processor_scheduler.h"       // scheduler_valid_cpu_mask

#include "memory/FreePagesAllocator.h"

#include "arch/x86_64/cpuid_intel.h"                 // fast_get_processor_id
#include "arch/x86_64/Interrupt_system/exc_stats.h"  // vector_name
#include "ktime.h"                                   // 观察窗口计时

#include "log/printk.h"
#include "log/exec_log_slice.h"
#include "log/vprintkv2.h"                           // klog::format_to（行拼装）

#include "user/process_create.h"                     // creat_user_process_exec
#include "user/cpu_mask.h"                           // 掩码校验/落点选择
#include "user/proc_report.h"                       // 证据打印 / stdio dump 公共 helper

#include "vfs/kshell_view.h"                         // vfs_kshell_view_acquire
#include "vfs/view.h"                                // vfs_view_t / vfs_view_put
#include "vfs/mount.h"                               // vfsmount_t（view->root）
#include "vfs/superblock.h"                          // superblock_t->s_dev
#include "vfs/open.h"                                // vfs_open / vfs_read（D-3 dump）
#include "vfs/file.h"                                // file_t / vfs_file_put
#include "abi/usercall_abi.h"                        // O_RDONLY

namespace {

constexpr uint16_t UEXEC_ESRCH   = 3;
constexpr uint16_t UEXEC_EIO     = 5;
constexpr uint16_t UEXEC_ENOENT  = 2;
constexpr uint16_t UEXEC_ENOMEM  = 12;
constexpr uint16_t UEXEC_EINVAL  = 22;
constexpr uint16_t UEXEC_EBUSY   = 16;

/* 本文件自用事件码（与 errno 的 reason 组成可检索的 KURD） */
namespace uexec_ev {
constexpr uint8_t LOOKUP  = 1;
constexpr uint8_t LAUNCH  = 7;
constexpr uint8_t RUN     = 8;
constexpr uint8_t REAP    = 9;
}  // namespace uexec_ev

KURD_t uexec_mk(uint16_t result, uint16_t reason, uint8_t ev, uint8_t level)
{
    return KURD_t(result, reason, module_code::USER_KERNEL_ABI, 0,
                  ev, level, err_domain::USER);
}

KURD_t uexec_fail(uint16_t reason, uint8_t ev)
{
    return uexec_mk(result_code::FAIL, reason, ev, level_code::ERROR);
}

KURD_t uexec_ok(uint8_t ev)
{
    return uexec_mk(result_code::SUCCESS, 0, ev, level_code::INFO);
}

const char* uexec_errno_name(uint16_t reason)
{
    switch (reason) {
    case 2:   return "ENOENT";
    case UEXEC_ESRCH:  return "ESRCH";
    case UEXEC_EIO:    return "EIO";
    case 8:   return "ENOEXEC";
    case UEXEC_ENOMEM: return "ENOMEM";
    case UEXEC_EBUSY:  return "EBUSY";
    case UEXEC_EINVAL: return "EINVAL";
    default:           return "E?";
    }
}

const char* task_event_name(uint8_t e)
{
    switch (e) {
    case task::event_type_t::init:        return "init";
    case task::event_type_t::run_kthread: return "run_kthread";
    case task::event_type_t::run_uthread: return "run_uthread";
    case task::event_type_t::run_vCPU:    return "run_vCPU";
    case task::event_type_t::offline:     return "offline";
    case task::event_type_t::sleep:       return "sleep";
    case task::event_type_t::wait_io:     return "wait_io";
    case task::event_type_t::wait_other:  return "wait_other";
    case task::event_type_t::wait_mutex:  return "wait_mutex";
    default:                              return "?";
    }
}

const char* termination_kind_name(uint8_t kind)
{
    switch (kind) {
    case (uint8_t)termination_kind_t::running: return "running";
    case (uint8_t)termination_kind_t::exited:  return "exited";
    case (uint8_t)termination_kind_t::fault:   return "fault";
    default:                                   return "?";
    }
}

/* 按 tid 取 PCB（只读）。任务已离池 / 尚无 uctx 时返回 nullptr。 */
process* find_process(uint64_t tid)
{
    KURD_t fk{};
    task* t = task_pool::get_by_tid(tid, fk);
    if (t == nullptr || t->uctx == nullptr) return nullptr;
    return t->uctx->proc;
}

}  // namespace

/* ════════════════════════════════════════════════════════════════════════
 * user_uexec_run — kshell `uexec` 后端：启动 + 观察 + 收尸
 *
 * 创建走 creat_user_process_exec（原子、发布到本核 ready_queue）；本函数只负责
 * kshell 会话需要的人读证据与物理回收。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t user_uexec_run(const char* path, uint64_t timeout_us, exec_log_slice& out,
                      uint64_t mt_cpu_mask)
{
    if (path == nullptr || path[0] != '/') {
        out.print(klog::level::ERROR, "[uexec] path must be absolute (/...)\n");
        return uexec_fail(UEXEC_EINVAL, uexec_ev::LOOKUP);
    }

    const uint64_t valid_cpu_mask = scheduler_valid_cpu_mask();
    if (!usys_aff::mask_valid(mt_cpu_mask, valid_cpu_mask)) {
        out.print(klog::level::ERROR,
                  "[uexec] mt_cpu_mask=0x%llx out of valid=0x%llx\n",
                  static_cast<unsigned long long>(mt_cpu_mask),
                  static_cast<unsigned long long>(valid_cpu_mask));
        return uexec_fail(UEXEC_EINVAL, uexec_ev::LAUNCH);
    }

    const uint64_t fpa_pages_before = FreePagesAllocator::get_free_bytes() >> 12;

    /* ── namespace：取 kshell_view 的一个引用交给进程 ──
     * H-5 起 path 是 view 内的绝对路径（例如 `/tests/uhello`，B3 已溶解进
     * tmpfs 根），不再是 initramfs 扁平路径；装载由 process_create 经 VFS 完成。
     * 拿不到 view（初始化失败）→ 明确失败（ENOENT），用户程序后续 open 类调用
     * 返回 -ENOENT。 */
    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        out.print(klog::level::ERROR,
                  "[uexec] no kshell view (vfs_kshell_view_init failed?)\n");
        return uexec_fail(UEXEC_ENOENT, uexec_ev::LOOKUP);
    }

    user_process_creating_package pkg{};
    pkg.path       = path;
    /* mask==0 保持当前核；非 0 当前核在掩码内用当前核，否则最低置位核。 */
    pkg.launch_pid = usys_aff::pick_uexec_cpu(
        mt_cpu_mask, fast_get_processor_id(), valid_cpu_mask);
    pkg.affinity   = mt_cpu_mask;
    pkg.name       = nullptr;
    pkg.view       = view;   /* 借入：创建成功时进程自取一份，失败不消费 */
    pkg.proc_flags = PROC_FLAG_KSH_SPAWNED;   /* D6：kshell 天子门生标记 */
    /* D2：本跳不传显式 args/env → 内核落默认 argc=1 argv[0]=path、envc=0。 */
    pkg.argv       = nullptr;
    pkg.argc       = 0;
    pkg.envp       = nullptr;
    pkg.envc       = 0;

    KURD_t ck{};
    const uint64_t tid = creat_user_process_exec(&pkg, &ck);

    /* 归还 uexec 自己这份引用：成功时进程已持自己的引用，失败时进程未消费。
     * 读 view_id / root_dev 在 put 之前——此刻 view 至少还被我们引用着。 */
    const uint32_t view_id   = view->view_id;
    const uint64_t root_dev  = view->root->mnt_sb->s_dev;
    vfs_view_put(view);      /* 只剩 kshell 的引用（+ 进程成功时的引用） */

    if (tid == INVALID_TID) {
        out.print(klog::level::ERROR,
                  "[uexec] create %s failed reason=%u(%s) raw=0x%llx\n",
                  path,
                  static_cast<unsigned>(ck.reason),
                  uexec_errno_name(ck.reason),
                  static_cast<unsigned long long>(kurd_get_raw(ck)));
        return ck;
    }

    /* 可检索的 namespace 证据（走 kshell 切片，不靠 dmesg 环）。
     * 顺带打印根 tmpfs 上限（D16：boot.cfg vfs.kshell.* 的可观测面）。 */
    uint64_t root_pages = 0;
    uint64_t root_inodes = 0;
    (void)vfs_kshell_view_limits(&root_pages, &root_inodes);
    out.print(klog::level::NOTICE,
              "[uexec] view id=%u root_dev=%llu root_pages=%llu root_inodes=%llu\n",
              static_cast<unsigned>(view_id),
              static_cast<unsigned long long>(root_dev),
              static_cast<unsigned long long>(root_pages),
              static_cast<unsigned long long>(root_inodes));

    out.print(klog::level::NOTICE,
              "[uexec] launched tid=%llu cpu=%u affinity=0x%llx\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned>(pkg.launch_pid),
              static_cast<unsigned long long>(mt_cpu_mask));

    /* ── 观察窗口（轮询）→ zombie_observe → reap ──
     * timeout_us 是**上限**而不是固定睡眠：进程提前变 zombie 就立刻收尸。
     * 于是 after_us 能反映用户程序自身的运行/睡眠时长 —— v0.0.0.1 的
     * nanosleep 验收就靠它把「真的睡满了」变成串口可见的证据。 */
    const uint64_t t_launch = ktime::get_microsecond_stamp();
    constexpr uint64_t POLL_US = 1000;

    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    uint64_t code = INVALID_TID;
    for (;;) {
        code = zombie_observe(tid, &zr);
        if (zr != ZOMBIE_ALIVE) break;
        const uint64_t now = ktime::get_microsecond_stamp();
        if (now - t_launch >= timeout_us) break;
        kthread_sleep_hres(POLL_US);
    }
    const uint64_t after_us = ktime::get_microsecond_stamp() - t_launch;

    if (zr == ZOMBIE_DEAD) {
        /* 收尸前只做「读 PCB 权威字段」的打印；用户输出已经在 reap 之后
         * 从 /stdout.<tid>.txt、/stderr.<tid>.txt dump（见下方 D1 段）。 */
        process* p = find_process(tid);

        out.print(klog::level::NOTICE,
                  "[uexec] tid=%llu state=zombie exit=%llu after_us=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(after_us));

        /* 运行凭证：run_uthread / sleep / offline 的累计时长与切换次数。
         * 必须在 reap 之前读，reap 会把 task 节点从池里摘掉。 */
        proc_report_task_time_bank(out, "uexec", tid);

        /* 终止原因：exited（exit nr=60）还是 fault（ring3 异常斩杀）。
         * 同样是 PCB 权威字段，必须在 release_user_process 之前读。 */
        proc_report_termination(out, "uexec", tid, p);
        proc_report_obs(out, "uexec", tid, p);
        /* 逐线程证据：进程 zombie 成立即 thread_count==0，此处应看到
         * total==zombie（全体 zombie）。必须在 release 之前读，之后 TCB 全没。 */
        proc_report_threads(out, "uexec", p);

        ckurd raw = release_user_process(tid);
        KURD_t rk = raw_analyze(raw);
        const uint64_t fpa_pages_after = FreePagesAllocator::get_free_bytes() >> 12;

        if (error_kurd(rk)) {
            out.print(klog::level::ERROR,
                      "[uexec] release_user_process failed raw=0x%llx "
                      "fpa=%llu->%llu\n",
                      static_cast<unsigned long long>(raw),
                      static_cast<unsigned long long>(fpa_pages_before),
                      static_cast<unsigned long long>(fpa_pages_after));
            return uexec_fail(UEXEC_EIO, uexec_ev::REAP);
        }

        out.print(klog::level::NOTICE,
                  "[uexec] reaped tid=%llu exit=%llu fpa_pages=%llu->%llu "
                  "delta=%lld\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(fpa_pages_before),
                  static_cast<unsigned long long>(fpa_pages_after),
                  static_cast<long long>(fpa_pages_after) -
                      static_cast<long long>(fpa_pages_before));

        /* ── D1：用户输出从 /stdout.<tid>.txt、/stderr.<tid>.txt 重放 ──
         * 必须在收尸完成之后：此时进程 fd 已全部关闭，文件只剩 view 根里的
         * 名字引用；tid 不复用，下一任 spawn 不会覆盖本文件。
         * 拿不到 view（初始化失败）或标准文件没建好 → 跳过 dump，不报错：
         * 进程本身已经成功收尸，输出通道的缺失已由 kshell_view 的 WARNING
         * + stdio UNAVAILABLE 行暴露过。 */
        if (vfs_kshell_view_stdio_ready()) {
            vfs_view_t* dv = vfs_kshell_view_acquire();
            if (dv != nullptr) {
                char stdout_path[64];
                char stderr_path[64];
                user_stdio_file_path(stdout_path, sizeof(stdout_path), 1, tid);
                user_stdio_file_path(stderr_path, sizeof(stderr_path), 2, tid);
                proc_report_dump_std_file(out, "uexec", dv, "stdout", stdout_path);
                proc_report_dump_std_file(out, "uexec", dv, "stderr", stderr_path);
                vfs_view_put(dv);
            }
        }

        return uexec_ok(uexec_ev::RUN);
    }

    if (zr == ZOMBIE_ALIVE) {
        /* M0 的 while(1) 自旋程序会走到这里。不做危险 kill（没有强制退出路径），
         * 只留证并返回失败；任务与资源原样保留，待设计方决定强制 exit 方案。 */
        out.print(klog::level::WARNING,
                  "[uexec] WARN tid=%llu still alive after %llu us "
                  "(no force-kill in v0.0.0; resources not reaped)\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(after_us));
        return uexec_fail(UEXEC_EBUSY, uexec_ev::RUN);
    }

    out.print(klog::level::ERROR,
              "[uexec] tid=%llu zombie_observe: TID_NOT_FOUND\n",
              static_cast<unsigned long long>(tid));
    return uexec_fail(UEXEC_ESRCH, uexec_ev::RUN);
}
