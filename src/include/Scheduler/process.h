#pragma once

#include <stdint.h>

#include "memory/memory_base.h"   // vaddr_t / phyaddr_t
#include "Scheduler/obs.h"        // mem_obs：匿名页账本
#include "util/lock.h"            // spinlock_cpp_t（线程集合锁）
#include "lib/rb_map.h"           // rb_map<uint32_t, file_t*>（fd 表）
#include "lib/Ktemplats.h"        // RBIntrusiveNode（进程登记树钩子）
#include "Scheduler/sleep_sync.h" // kmutex（fd_lock：可睡眠叶锁）
#include "vfs/path.h"             // path_t（cwd：mnt + dentry 引用）

class AddressSpace;
class process_vm_table;
class task;
struct file_t;
struct inode_t;
struct vfs_view_t;

/* ────────────────────────────────────────────────────────────────────────
 * Scheduler/process.h — 用户进程 PCB（数据优先）
 *
 * 定位：只描述「这个进程持有什么」，不承载行为；默认成员全 public。
 * 执行流 / 调度 / 内核栈 / 用户 uctx 属于 task（TCB），这里不复制。
 *
 * 0.1 = 1 process : N task（leader 是线程组首线程，其余线程经 threads 侵入式
 * 单链表挂接，next_thread 字段在 task 上）。线程共享 as / vm / image_inode / fds / cwd。
 *
 * 所有权：as / vm / image_inode（VFS 引用）/ leader（及其线程链上的每个 task）
 * 都由 reaper（release_user_process）单点释放；image_inode 的 put 必须在 interval
 * teardown（解绑 inode host / private_file_t 源 inode）之后、view put 之前。
 * 本结构体禁止按值拷贝（拷贝 = 双释放）。
 * ──────────────────────────────────────────────────────────────────────── */

/* 终止原因（v0.0.0.2）：区分「exit 正常退出」与「ring3 异常被斩杀」。
 * 这是 process 的权威字段；exit_status 只是给 wait/日志看的数值。 */
enum class termination_kind_t : uint8_t {
    running = 0,   // 还没终止（创建时）
    exited  = 1,   // exit(nr=60) / exit_group 发起者
    fault   = 2,   // ring3 硬件异常（进程级，组终止）
    killed  = 3,   // 被组终止连坐的兄弟线程（per-thread 码 128+65/128+vec）
};

struct termination_record_t {
    uint8_t  kind     = 0;   // termination_kind_t
    uint8_t  vector   = 0;   // fault 向量号；exited 时为 0
    uint16_t reserved = 0;
    uint32_t errcode  = 0;   // 硬件错误码（#PF/#GP/#TS；无则 0）
    uint64_t address  = 0;   // #PF 的 CR2；其余为 0
    uint64_t rip      = 0;   // 故障指令 RIP

    /* ── 故障 kill 诊断（WP 9B-O，2026-12-22）──
     * 只用于留证，不参与控制流：
     *   kill_tag : 斩杀标签的静态字符串字面量（"PF-user" / "PF-retry" /
     *              "GP-user" / ...）；nullptr = 非 kill 路径或未记录。
     *              只存字面量指针，不持所有权、不引入动态生命周期。
     *   kill_why : 负 errno（ummu 补页 handler 返回的失败码）或分类码
     *              （PF-retry 耗尽 = -EIO，分类拒绝 = -EFAULT）；0 = 无。
     *   reserved2: 对齐占位，保持 8 字节对齐（sizeof = 40）。 */
    const char* kill_tag = nullptr;
    int32_t     kill_why = 0;
    uint32_t    reserved2 = 0;
};

static_assert(sizeof(termination_record_t) == 40,
              "termination_record_t layout is part of the diagnostic contract");

/* 天子门生标记位（D6）：只有 kshell 创生且带此 flag 的岛允许 kshell kill。
 * 常量放这里（与 PCB 的 proc_flags 同处），不另开 process_flags.h。 */
inline constexpr uint32_t PROC_FLAG_KSH_SPAWNED = 1u << 0;

/* 进程登记树钩子（D5，2026-12-18）：全局侵入式红黑树按主线程 tid 排序。
 * reg_node 内嵌在 PCB 里（零分配）；值初始化 = 未入树（queued=false）。
 * pid / proc_flags / path 一旦插入即只读；erase_node 幂等。
 *
 * 为什么和 task_sched_links 一样用标准布局基类：process 有 kmutex/rb_map 等
 * 非平凡成员，不是 standard-layout；offsetof(process, reg_node) 会触发
 * -Winvalid-offsetof。节点放标准布局基类后，owner() 在基类上做 offsetof
 * 再 static_cast 下转回 process（与 task.h 同款手法，零告警、零成本）。 */
struct process_reg_links {
    Ktemplats::RBIntrusiveNode reg_node{};
};

struct process : process_reg_links {
    // ── 身份 ──
    uint64_t pid           = 0;       // = leader->get_tid()（保留旧语义）
    uint64_t tgid          = 0;       // 线程组 id；v1 恒等于 pid
    task*    leader        = nullptr; // 线程组首线程；解绑 / 回收前始终有效

    // ── 进程登记树字段（D5/D6）──
    uint32_t proc_flags    = 0;       // bit0 = PROC_FLAG_KSH_SPAWNED
    char*    path          = nullptr; // 深拷贝的 view 内绝对路径（procs 展示）
    uint64_t launch_us     = 0;       // 创建时刻（procs elapsed）

    // ── 线程集合（1:N，0.1）──
    // 侵入式单链表，节点 = task::next_thread。表头 + 计数由 threads_lock 保护；
    // 退出线程只置 zombie、不从链表摘除（收尸遍历需要看到全部 TCB），
    // thread_count 用原子递减，归零者才写 process zombie（见 do_thread_exit）。
    task*    threads       = nullptr; // 链表头（含 leader）
    uint32_t thread_count  = 0;       // 原子读 / 原子递减；0 ⇒ process zombie
    bool     zombie        = false;   // 最后一个线程退出时置位（threads_lock 保护）
    // D6 进程级 kill pending（草案 §7.1）：kshell `kill <tid>` 在 threads_lock 内
    // 置位，仅表示「停止请求已登记」；不替代 task 级 SIGNAL_TERMINATE 位图，
    // 也不远程改任务状态。只写一次，进程回收即随 PCB 消失。
    bool     kill_pending  = false;   // threads_lock 保护
    // 进程终止码已被「权威终止者」（exit_group 发起者 / fault 处理器）钉死。
    // 最后一个线程退出时只置 zombie，不再覆盖 exit_status / termination。
    // threads_lock 保护。见 Docs/SparrowOS_user_call/user_terminate_signal_draft.md §7.2。
    bool     termination_locked = false;
    spinlock_cpp_t threads_lock;      // 保护 threads / zombie（叶锁，不与 task_lock 嵌套）

    // ── 地址空间 ──
    AddressSpace*     as   = nullptr; // 拥有；reap 时先撤映射再销毁
    process_vm_table* vm   = nullptr; // 拥有；PT_LOAD + 栈 + mmap 的 interval/proxy
                                      // 用户 VA 的空洞分配由 vm->alloc_available_space() 吞噬

    // ── 装载文件 inode（H-5：RO 段 inode host / RW 段 private_file 的源）──
    //   持 1 个 VFS 引用（vfs_inode_get）；teardown 在 interval unbind 之后
    //   vfs_inode_put。不再有 FPA 整份镜像物理块。
    inode_t* image_inode   = nullptr;

    // ── 用户栈：独立 8 MiB interval（0.0.1 起；懒分配，实际只驻留被触碰页）
    //    + 唯一 anon proxy ──
    vaddr_t  stack_vbase   = 0;       // 栈区间硬下限；[stack_vbase, stack_vbase + 8 MiB)
    uint64_t stack_pages   = 0;       // 栈区间上限页数（2048），不是已驻留页数

    // ── brk / heap（0.0.2）──
    //   start_brk = align_up(max(PT_LOAD vend))，由加载器设定、终生不变；
    //   brk       = 用户可见的精确 break（可非页对齐），heap VMA 的 vend 是
    //               align_up(brk)。初始不建 heap interval/proxy，首次跨页增长
    //               时才创建（见 ummu_proxy_binding_draft.md §15）。
    uint64_t start_brk = 0;
    uint64_t brk       = 0;

    // ── 退出 / 终止 ──
    uint64_t exit_status   = 0;       // exit(rdi) / 128+vec(异常斩杀)；低 8 位为 wait 可见状态
    termination_record_t termination; // 权威原因：exited / fault + 现场

    /* ── fd 表（0.2.0.1 D11；fd 数暂定无限，2026-12-14）：fd → file_t* ──
     * 节点里存 file_t*（不是内嵌 file_t），两个表项可共享同一个 file_t；
     * 每个表项各持 1 个 f_count；0/1/2 是普通表项（stdin/stdout/stderr 文件）。
     * **不设每进程 fd 上限**：编号只受 int 的 2^31 物理边界约束，因此没有
     * 「表满 → EMFILE」的常规路径；每进程上限留给 RLIMIT_NOFILE 世代。
     * fd_lock 是 kmutex（可睡眠）：锁内允许分配 rb 节点，只做树操作 + vfs_file_get。
     * 见 src/include/vfs/fd_table.h。 */
    rb_map<uint32_t, file_t*> fds;
    kmutex                    fd_lock;

    /* 0.2.0.1：进程的 namespace（0.2.0.1 来自 kshell_view；0.2.1 起换成
     * initramfs 根）。持 1 个引用，收尸时 vfs_view_put。nullptr = 无 view。 */
    vfs_view_t* view = nullptr;

    /* cwd：0.2.0.x 起真实工作目录，初始 = 进程 view 的根 `/`。
     * cwd_lock（已在 LockDiscipline 登记）保护替换；walk 时必须先 path_get 快照。
     * 锁内只做 `old = cwd; cwd = new;`；walk / path_get / path_put 全在锁外。 */
    path_t        cwd;
    spinlock_cpp_t cwd_lock;   // 保护 cwd 的替换；短持有，锁内只做结构体换出

    // ── 观测账本（anon 页；reap 打印在 release 之前）──
    mem_obs mem = {};
};
