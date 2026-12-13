/* ════════════════════════════════════════════════════════════════════════
 * user/uexec.cpp — kshell `uexec` 后端：观察窗口 + 收尸（WP4 的 kshell 面）
 *
 * 定位（2026-12-08 拆分后）：
 *   · 进程的「一条龙创建 + 目标核入队」已抽到 user/process_create.cpp
 *     （creat_user_process，对标 creat_kthread，不依赖 kshell）；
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
#include "Scheduler/out_ring.h"                      // stdout/stderr 环（消费侧）
#include "Scheduler/bq_system.h"                     // bq_pop_all / bq_flush_pending

#include "memory/FreePagesAllocator.h"

#include "arch/x86_64/cpuid_intel.h"                 // fast_get_processor_id
#include "arch/x86_64/Interrupt_system/exc_stats.h"  // vector_name
#include "ktime.h"                                   // 观察窗口计时

#include "log/printk.h"
#include "log/exec_log_slice.h"
#include "log/vprintkv2.h"                           // klog::format_to（行拼装）

#include "user/process_create.h"                     // creat_user_process
#include "user/user_obs.h"                           // 观测账本打印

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

/* ── 环消费：逐 desc 打印到 kshell 会话切片（draft §7.3.1）── */

/* desc 数据暂存区。
 *
 * kshell 单线程，本消费函数是它唯一的用户；没有 IRQ / 重入路径会同时进来，
 * 所以一个文件级静态缓冲就够。存在它的意义：ring 锁是 IF=0 自旋锁，而
 * out.print 会做堆分配（exec_log_slice 每条记录一次）——绝不能持锁打印；
 * 出锁后槽位立刻可被生产者复用，所以必须在锁内拷走数据再出锁打印。 */
static uint8_t g_desc_data[OUT_DESC_DATA_MAX];

void emit_desc(exec_log_slice& out, const out_desc& d, const uint8_t* data)
{
    char buf[128];

    klog::format_to(buf, (uint32_t)sizeof(buf), "[uexec]   seq=%llu",
                    (unsigned long long)d.seq);
    out.print(klog::level::NOTICE, "%s\n", buf);

    klog::format_to(buf, (uint32_t)sizeof(buf), "[uexec]   t_us=%llu",
                    (unsigned long long)d.t_us);
    out.print(klog::level::NOTICE, "%s\n", buf);

    klog::format_to(buf, (uint32_t)sizeof(buf), "[uexec]   len=%u",
                    (unsigned)d.len);
    out.print(klog::level::NOTICE, "%s\n", buf);

    klog::format_to(buf, (uint32_t)sizeof(buf), "[uexec]   fd=%u",
                    (unsigned)d.fd);
    out.print(klog::level::NOTICE, "%s\n", buf);

    klog::format_to(buf, (uint32_t)sizeof(buf), "[uexec]   flags=0x%04x",
                    (unsigned)d.flags);
    out.print(klog::level::NOTICE, "%s\n", buf);

    klog::format_to(buf, (uint32_t)sizeof(buf), "[uexec]   hex len=%u:",
                    (unsigned)d.len);
    out.print(klog::level::NOTICE, "%s\n", buf);

    /* 16 字节/行 + 4 位偏移 + ASCII 旁注；末行按缺字节补 3 空格，使 ASCII 列对齐。 */
    for (uint32_t off = 0; off < d.len; off += 16) {
        uint32_t n = 0;
        n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n), "%04x  ", (unsigned)off);
        for (uint32_t i = 0; i < 16; ++i) {
            if (off + i < d.len) {
                n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n),
                                     "%02x ", (unsigned)data[off + i]);
            } else {
                n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n), "   ");
            }
        }
        n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n), " |");
        for (uint32_t i = 0; i < 16; ++i) {
            char c = ' ';
            if (off + i < d.len) {
                const uint8_t b = data[off + i];
                c = (b >= 0x20 && b < 0x7f) ? (char)b : '.';
            }
            n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n), "%c", c);
        }
        n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n), "|");
        out.print(klog::level::NOTICE, "%s\n", buf);
    }
}

/* drain 一条环：锁内取槽 + 拷贝 + 让出槽，锁外唤醒 + 打印（draft §7.2）。
 * 幂等：head == tail 即退出，可在一轮里被调用多次。
 *
 * 锁序（draft §6.2 / LockDiscipline）：先释放 ring->lock，再单独拿
 * waiters.lock 做「锁内 pop_all → 出锁 flush」。绝不把两把锁嵌套持有。 */
void drain_ring(exec_log_slice& out, out_ring* r)
{
    if (r == nullptr) return;
    for (;;) {
        out_desc d;
        {
            spinlock_interrupt_about_guard g(r->lock);   // IF=0
            if (r->head == r->tail) break;
            const uint32_t slot = r->tail % OUT_RING_DEPTH;
            d = r->descs[slot];
            if (d.len > OUT_DESC_DATA_MAX) d.len = OUT_DESC_DATA_MAX;  // 防御：坏 len 不越界
            __builtin_memcpy(g_desc_data, r->data + (uint64_t)slot * OUT_DESC_DATA_MAX, d.len);
            r->tail = r->tail + 1;
            r->space_gen = r->space_gen + 1;
        }                                                // ← ring->lock 已释放

        /* 让出一个槽：唤醒睡在 waiters 上的写者（两段式，锁内只搬）。
         * clamp 在栈上构造，batch_count 由构造函数清零。 */
        blocked_tasks_clamps_t clamp;
        {
            spinlock_interrupt_about_guard w(r->waiters.lock);
            bq_pop_all(&r->waiters, &clamp);
        }
        if (clamp.batch_count) bq_flush_pending(&clamp);

        emit_desc(out, d, g_desc_data);                  // 锁外打印
    }
}

/* 一轮消费（**D-3 起仅为兼容保留，D-4 删除**）：顺序固定——先 stderr(fd2, out[1])，
 * 再 stdout(fd1, out[0])。D-3 起用户 fd1/2 写 `/stdout.txt` / `/stderr.txt`，
 * 环里不再有用户字节，drain 恒空、`[uexec] stat` 会稳定显示 0。p 可能因竞态
 * 为空，安全跳过。 */
void drain_process_output(exec_log_slice& out, process* p)
{
    if (p == nullptr) return;
    drain_ring(out, p->out[1]);
    drain_ring(out, p->out[0]);
}

/* ── 0.2.0.x D-3：收尸后 dump 标准输出文件 ──
 * 用户 fd1/2 现在是 `/stdout.txt` / `/stderr.txt`（进程创建时装上、
 * spawn 前 truncate）。收尸完成（进程的 fd 已关、inode 只剩 view 根里的
 * 名字引用）后，kshell 线程在这里把内容重放到会话切片——这就是用户程序
 * 的可见输出通道，取代 0.1 的 out_ring drain。
 *
 * 两个细节：
 *   · **空文件不打印头**：避免每次 spawn 都留一行空的 `[uexec] stdout:`；
 *   · 读循环直到 `vfs_read` 返回 0/负值，不假定「块短读 = EOF」——tmpfs 可能
 *     在页边界短读，按短读收尾会截掉后续页。
 * 读的是本 view 根下的普通文件，走 vfs_read 的 i_rwsem 共享路径；本函数在
 * kshell 线程（IF=1）调用，可以睡眠。 */
void dump_std_file(exec_log_slice& out, vfs_view_t* view, const char* label,
                   const char* path)
{
    file_t* f = nullptr;
    const int oret = vfs_open(view, nullptr, path, O_RDONLY, 0, &f);
    if (oret != 0) {
        out.print(klog::level::WARNING, "[uexec] dump %s: open %s failed rc=%d\n",
                  label, path, oret);
        return;
    }

    char   buf[512];
    bool   header = false;
    for (;;) {
        const int64_t n = vfs_read(f, buf, sizeof(buf) - 1);
        if (n <= 0) break;
        buf[n] = '\0';
        if (!header) {
            header = true;
            out.print(klog::level::NOTICE, "[uexec] %s:\n", label);
        }
        out.print(klog::level::NOTICE, "%s", buf);
    }

    vfs_file_put(f);
}

/* PCB 的终止原因：exit 正常退出 vs ring3 异常斩杀（含向量/错误码/现场）。
 * 必须在 release_user_process 之前调用。 */
void print_termination(exec_log_slice& out, uint64_t tid, const process* p)
{
    if (p == nullptr) return;
    const termination_record_t& r = p->termination;

    if (r.kind == (uint8_t)termination_kind_t::fault) {
        out.print(klog::level::NOTICE,
                  "[uexec] termination tid=%llu kind=fault vec=%u(%s) err=0x%x "
                  "addr=0x%llx rip=0x%llx status=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned>(r.vector),
                  excstats::vector_name(r.vector),
                  static_cast<unsigned>(r.errcode),
                  static_cast<unsigned long long>(r.address),
                  static_cast<unsigned long long>(r.rip),
                  static_cast<unsigned long long>(p->exit_status));
        return;
    }

    out.print(klog::level::NOTICE,
              "[uexec] termination tid=%llu kind=%s status=%llu\n",
              static_cast<unsigned long long>(tid),
              termination_kind_name(r.kind),
              static_cast<unsigned long long>(p->exit_status));
}

/* 收尸前打印观测账本：syscall 次数 / rdtsc / nr 位图 / #PF / anon 页。
 * 必须在 release_user_process 之前调用 —— 之后 task 与 PCB 都没了。
 *
 * 字段口径：
 *   syscalls  —— 进入 dispatcher 的次数（含 exit 这类不返回的调用）
 *   cycles    —— rdtsc 累计，advisory（TCG 下与宿主机频率不同）
 *   pf=a/b/c  —— 进入 priv shadow / resume / handler 判决斩杀
 *   nr0/nr1   —— nr 0..63 / 64..127 的命中位图
 *   feat      —— 稳定功能位（OBS_FEAT_*），脚本可直接断言
 *   anon      —— 本进程当前/峰值/累计分配/累计释放的 anon 页数 */
void print_obs(exec_log_slice& out, uint64_t tid, const process* p)
{
    KURD_t fk{};
    task* t = task_pool::get_by_tid(tid, fk);
    if (t == nullptr || error_kurd(fk)) {
        out.print(klog::level::WARNING,
                  "[uexec] obs unavailable tid=%llu raw=0x%llx\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(kurd_get_raw(fk)));
        return;
    }

    const task_obs& o = t->obs;
    out.print(klog::level::NOTICE,
              "[uexec] obs tid=%llu syscalls=%llu cycles=%llu pf=%llu/%llu/%llu sh=%llu\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned long long>(o.syscall_count),
              static_cast<unsigned long long>(o.syscall_cycles),
              static_cast<unsigned long long>(o.pf_count),
              static_cast<unsigned long long>(o.pf_resolved),
              static_cast<unsigned long long>(o.pf_killed),
              static_cast<unsigned long long>(o.shadow_count));
    out.print(klog::level::NOTICE,
              "[uexec] obs nr0=0x%llx nr1=0x%llx feat=0x%llx\n",
              static_cast<unsigned long long>(o.nr_bitmap[0]),
              static_cast<unsigned long long>(o.nr_bitmap[1]),
              static_cast<unsigned long long>(obs_feature_mask(o)));

    if (p != nullptr) {
        const mem_obs& m = p->mem;
        out.print(klog::level::NOTICE,
                  "[uexec] obs anon cur=%llu peak=%llu total=%llu freed=%llu\n",
                  static_cast<unsigned long long>(m.anon_pages_cur),
                  static_cast<unsigned long long>(m.anon_pages_peak),
                  static_cast<unsigned long long>(m.anon_pages_total),
                  static_cast<unsigned long long>(m.anon_pages_freed));
    }
}

/* 收尸前打印 task 时间桶：用户程序「跑了多久、睡了几次、各占多少」。
 * 必须在 release_user_process 之前调用 —— 之后 task 节点就没了。
 * 当前事件那段尚未结算（task_event_shift 在切换点才结算），以 cur= 单列。 */
void print_task_time_bank(exec_log_slice& out, uint64_t tid)
{
    task_time_bank_t bank{};
    KURD_t bk = task_pool::time_bank(tid, &bank);
    if (error_kurd(bk)) {
        out.print(klog::level::WARNING,
                  "[uexec] time_bank unavailable tid=%llu raw=0x%llx\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(kurd_get_raw(bk)));
        return;
    }

    char buf[256];
    uint32_t n = 0;
    buf[0] = '\0';
    for (uint32_t i = 0; i < (uint32_t)task::event_type_COUNT; ++i) {
        if (bank.time_us[i] == 0 && bank.counters[i] == 0) continue;
        if (n + 1 >= sizeof(buf)) break;
        n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n),
                             " %s=%lluus/%llu",
                             task_event_name((uint8_t)i),
                             static_cast<unsigned long long>(bank.time_us[i]),
                             static_cast<unsigned long long>(bank.counters[i]));
    }

    out.print(klog::level::NOTICE,
              "[uexec] time_bank tid=%llu%s cur=%s+%lluus\n",
              static_cast<unsigned long long>(tid), buf,
              task_event_name(bank.current_event),
              static_cast<unsigned long long>(bank.current_elapsed_us));
}

/* 逐线程状态快照（诊断，只读）：进程 zombie 后、release 之前，p->threads 仍
 * 挂着全部 TCB。用于把「名下所有线程都 zombie」从构造保证变成串口可见证据。
 *
 * 锁：threads_lock 是叶锁（不与 task_lock 嵌套）；task::get_state() 只读一个
 *      字节字段，此刻线程全部已退出、状态不再变化，故锁内快照安全。
 * 纪律：本文件规定「日志只在未持锁时写 out」——这里先在锁内拷进栈数组，
 *      出锁后再打印。超过 MAX_THREAD_SNAPSHOT 只记 total，不刷屏。 */
const char* thread_state_name(uint8_t s)
{
    switch (s) {
    case task_state_t::init:    return "init";
    case task_state_t::ready:   return "ready";
    case task_state_t::running: return "running";
    case task_state_t::blocked: return "blocked";
    case task_state_t::zombie:  return "zombie";
    case task_state_t::dead:    return "dead";
    default:                    return "?";
    }
}

void print_threads(exec_log_slice& out, process* p)
{
    if (p == nullptr) return;
    constexpr uint32_t MAX_THREAD_SNAPSHOT = 32;

    struct snapshot { uint64_t tid; uint8_t state; uint64_t exit; };
    snapshot snaps[MAX_THREAD_SNAPSHOT];
    uint32_t n = 0;
    uint32_t total = 0;
    bool truncated = false;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        for (task* t = p->threads; t != nullptr; t = t->next_thread) {
            ++total;
            if (n < MAX_THREAD_SNAPSHOT) {
                snaps[n].tid   = t->get_tid();
                snaps[n].state = static_cast<uint8_t>(t->get_state());
                snaps[n].exit  = t->exit_status;
                ++n;
            } else {
                truncated = true;
            }
        }
    }

    uint32_t zombie = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (snaps[i].state == static_cast<uint8_t>(task_state_t::zombie)) ++zombie;
        out.print(klog::level::NOTICE,
                  "[uexec] thread tid=%llu state=%s exit=%llu\n",
                  static_cast<unsigned long long>(snaps[i].tid),
                  thread_state_name(snaps[i].state),
                  static_cast<unsigned long long>(snaps[i].exit));
    }
    out.print(klog::level::NOTICE,
              "[uexec] threads total=%u zombie=%u%s\n",
              static_cast<unsigned>(total), static_cast<unsigned>(zombie),
              truncated ? " (truncated)" : "");
}

}  // namespace

/* ════════════════════════════════════════════════════════════════════════
 * user_uexec_run — kshell `uexec` 后端：启动 + 观察 + 收尸
 *
 * 创建走 creat_user_process（原子、发布到本核 ready_queue）；本函数只负责
 * kshell 会话需要的人读证据与物理回收。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t user_uexec_run(const char* path, uint64_t timeout_us, exec_log_slice& out)
{
    if (path == nullptr || path[0] != '/') {
        out.print(klog::level::ERROR, "[uexec] path must be absolute (/...)\n");
        return uexec_fail(UEXEC_EINVAL, uexec_ev::LOOKUP);
    }

    const uint64_t fpa_pages_before = FreePagesAllocator::get_free_bytes() >> 12;

    /* ── namespace：取 kshell_view 的一个引用交给进程 ──
     * 0.2.0.1 的根是 kshell 启动时自动挂载的空 tmpfs（见 vfs/kshell_view.cpp）。
     * 拿不到 view（初始化失败）→ 明确失败，用户程序后续 open 类调用返回 -ENOENT。 */
    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        out.print(klog::level::ERROR,
                  "[uexec] no kshell view (vfs_kshell_view_init failed?)\n");
        return uexec_fail(UEXEC_ENOENT, uexec_ev::LOOKUP);
    }

    user_process_creating_package pkg{};
    pkg.path       = path;
    pkg.launch_pid = fast_get_processor_id();
    pkg.affinity   = 0;
    pkg.name       = nullptr;
    pkg.view       = view;   /* 借入：创建成功时进程自取一份，失败不消费 */

    KURD_t ck{};
    const uint64_t tid = creat_user_process(&pkg, &ck);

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
              "[uexec] launched tid=%llu cpu=%u\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned>(pkg.launch_pid));

    /* ── 观察窗口（轮询）→ zombie_observe → reap ──
     * timeout_us 是**上限**而不是固定睡眠：进程提前变 zombie 就立刻收尸。
     * 于是 after_us 能反映用户程序自身的运行/睡眠时长 —— v0.0.0.1 的
     * nanosleep 验收就靠它把「真的睡满了」变成串口可见的证据。 */
    const uint64_t t_launch = ktime::get_microsecond_stamp();
    constexpr uint64_t POLL_US = 1000;

    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    uint64_t code = INVALID_TID;
    for (;;) {
        /* 每轮先消费两条环（stderr 先、stdout 后），再判死。
         * 进程存活期间就开始消费，kshell 上边跑边看输出（draft §7.3）。 */
        drain_process_output(out, find_process(tid));

        code = zombie_observe(tid, &zr);
        if (zr != ZOMBIE_ALIVE) break;
        const uint64_t now = ktime::get_microsecond_stamp();
        if (now - t_launch >= timeout_us) break;
        kthread_sleep_hres(POLL_US);
    }
    const uint64_t after_us = ktime::get_microsecond_stamp() - t_launch;

    if (zr == ZOMBIE_DEAD) {
        /* 退出前最后一段输出可能刚写进环还没被上一轮捞到：先补 drain，
         * 再打 stat 汇总行（draft §9）；两者都必须在 reap 之前。
         * **D-3 起这套环统计仅为兼容保留，D-4 删除**：用户 fd1/2 已改走
         * /stdout.txt、/stderr.txt，stat 会稳定是 0。 */
        process* p = find_process(tid);
        drain_process_output(out, p);
        if (p != nullptr) {
            const out_ring* ro = p->out[0];
            const out_ring* re = p->out[1];
            out.print(klog::level::NOTICE,
                      "[uexec] stat stdout:writes=%llu bytes=%llu blocks=%llu "
                      "stderr:writes=%llu bytes=%llu blocks=%llu\n",
                      static_cast<unsigned long long>(ro ? ro->stat_writes : 0),
                      static_cast<unsigned long long>(ro ? ro->stat_bytes : 0),
                      static_cast<unsigned long long>(ro ? ro->stat_blocks : 0),
                      static_cast<unsigned long long>(re ? re->stat_writes : 0),
                      static_cast<unsigned long long>(re ? re->stat_bytes : 0),
                      static_cast<unsigned long long>(re ? re->stat_blocks : 0));
        }

        out.print(klog::level::NOTICE,
                  "[uexec] tid=%llu state=zombie exit=%llu after_us=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(after_us));

        /* 运行凭证：run_uthread / sleep / offline 的累计时长与切换次数。
         * 必须在 reap 之前读，reap 会把 task 节点从池里摘掉。 */
        print_task_time_bank(out, tid);

        /* 终止原因：exited（exit nr=60）还是 fault（ring3 异常斩杀）。
         * 同样是 PCB 权威字段，必须在 release_user_process 之前读。 */
        print_termination(out, tid, p);
        print_obs(out, tid, p);
        /* 逐线程证据：进程 zombie 成立即 thread_count==0，此处应看到
         * total==zombie（全体 zombie）。必须在 release 之前读，之后 TCB 全没。 */
        print_threads(out, p);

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

        /* ── D-3：用户输出从 /stdout.txt、/stderr.txt 重放 ──
         * 必须在收尸完成之后：此时进程 fd 已全部关闭，文件只剩 view 根里的
         * 名字引用；下一次 spawn 的 O_TRUNC 也在本函数返回之后才发生。
         * 拿不到 view（初始化失败）或标准文件没建好 → 跳过 dump，不报错：
         * 进程本身已经成功收尸，输出通道的缺失已由 kshell_view 的 WARNING
         * + stdio UNAVAILABLE 行暴露过。 */
        if (vfs_kshell_view_stdio_ready()) {
            vfs_view_t* dv = vfs_kshell_view_acquire();
            if (dv != nullptr) {
                dump_std_file(out, dv, "stdout", "/stdout.txt");
                dump_std_file(out, dv, "stderr", "/stderr.txt");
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
