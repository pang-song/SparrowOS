/* ════════════════════════════════════════════════════════════════════════
 * user/usys_process.cpp — exit / exit_group / nanosleep / thread_spawn
 *
 * 从 syscall.cpp 拆出：进程/线程生命周期与睡眠类系统调用业务体；含
 * user_thread_exit 全局薄包装供 group_terminate.cpp 调用。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>
#include <cerrno>

#include "abi/usercall_abi.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "log/printk.h"
#include "boot/panic_v2.h"
#include "Scheduler/task.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/futex.h"
#include "Scheduler/process.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/scheduler_types.h"
#include "Scheduler/kill_waiter.h"
#include "user/group_terminate.h"
#include "user/cpu_mask.h"
#include "user/user_mem.h"
#include "user/usys_ops.h"
#include "memory/all_pages_arr.h"
#include "ktime.h"
#include "util/OS_utils.h"
#include "util/lock.h"

namespace usys_proc {

/* ════════════════════════════════════════════════════════════════════════
 * exit — nr=60 / class=2（0.1 线程语义，T1）
 *
 * 只退**调用线程**：
 *   · 记录本线程退出码；clear_child_tid 只写 0（T1 无 futex，不唤醒）；
 *   · 本线程置 zombie；
 *   · 原子递减 process->thread_count；**只有减到 0 的那个线程**才写
 *     process->exit_status / termination 并置 process zombie；
 *   · 释放本线程的 AddressSpace 引用；切走。
 *
 * 不释放 AddressSpace / 页表 / 内核栈 / TCB：它们由收尸者
 * release_user_process 在整组线程离核后统一处理（线程跑在自己的内核栈上，
 * 不能自己释放自己）。
 * 本函数永不返回：切走后若调度器返回则是内核 bug → panic。
 * ════════════════════════════════════════════════════════════════════════ */
[[noreturn]] void do_thread_exit(task* t, process* p, x64_standard_context_v2* frame,
                                 uint64_t status)
{
    /* 退出码：本线程 + 已保存的用户上下文副本（收尸/诊断读）。 */
    t->exit_status       = status;
    t->priv_ctx.rdi      = status;
    if (t->uctx != nullptr) t->uctx->xtd_ctx.rdi = status;

    /* clear_child_tid：写 0 后 futex_wake(addr, 1)（0.1 v1 join）。
     * 写失败（页面不可写）不影响线程退出——join 侧最多轮询超时。
     * 本函数在带 clear_child_tid 的普通 exit 路径上由 priv shadow（IF=1）调用；
     * 组终止路径同样已在 priv_stack。 */
    if (t->clear_child_tid != 0) {
        const int mk = user_mem::write_u64(p, t->clear_child_tid, 0);
        if (mk < 0) {
            pr_warn("[usys] exit tid=%llu clear_child_tid=0x%llx write failed\n",
                    (unsigned long long)t->get_tid(),
                    (unsigned long long)t->clear_child_tid);
        } else {
            (void)futex_wake_internal(p, t->clear_child_tid, 1);
        }
    }

    bool ok = false;
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        ok = t->set_zombie();
    }
    if (!ok) {
        panic_v2(frame, "user syscall exit: set_zombie() rejected state");
    }

    /* 死亡统一出口：唤醒「杀了等它死」的等待者（task_lock 已释放）。 */
    kill_waiter_on_death(t);

    /* 进程级判定：thread_count 原子递减，归零者唯一宣布 process zombie。
     * zombie 标志由 threads_lock 保护；thread_count 本身用原子，读侧
     * （thread_spawn 拒绝 / zombie_observe）不需要 seq 一致。 */
    bool last = false;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        const uint32_t rem = __atomic_sub_fetch(&p->thread_count, 1u,
                                                __ATOMIC_ACQ_REL);
        if (rem == 0) {
            /* 进程终止码已被权威终止者（exit_group / fault）钉死时，最后一个
             * 线程只置 zombie，不覆盖 exit_status / termination（§7.2 的闸）。 */
            if (!p->termination_locked) {
                p->exit_status      = status;
                p->termination.kind = (uint8_t)termination_kind_t::exited;
            }
            p->zombie = true;
            last = true;
        }
    }

    /* 释放本线程的 AS 引用（最后一个线程退出后 refcount 归零，但真正 delete
     * 仍留给 reaper；先退出的线程绝不能析构别的核还在用的 AS）。 */
    if (t->uctx != nullptr && t->uctx->as_ref_held) {
        t->uctx->as_ref_held = false;
        t->uctx->as->put_ref();
    }

    if (last) {
        pr_info("[usys] exit tid=%llu pid=%llu status=%llu -> last thread, process zombie\n",
                (unsigned long long)t->get_tid(),
                (unsigned long long)p->pid,
                (unsigned long long)status);
    } else {
        pr_info("[usys] exit tid=%llu pid=%llu status=%llu -> thread zombie (count=%u)\n",
                (unsigned long long)t->get_tid(),
                (unsigned long long)p->pid,
                (unsigned long long)status,
                (unsigned)__atomic_load_n(&p->thread_count, __ATOMIC_ACQUIRE));
    }

    get_self_scheduler()->next_task_with_routine();

    /* 走到这里说明调度器在当前栈上返回了（v0.0.0 不应发生：
     * 切走路径会换栈/换帧）。不能 iretq 回用户态继续跑一个 zombie。 */
    panic_v2(frame, "user syscall exit: scheduler returned to exit path");
}

/* exit_group — nr=231 / class=2：组终止（同组所有线程一起死）。
 *
 * 与 ring3 致命 fault 共用 do_group_terminate（见 user/group_terminate.h 与
 * user_terminate_signal_draft.md §7），但**不在 int-227 直通栈上广播**：
 * 本入口运行在每核 TSS.rsp0 共享栈、IF=0；广播要跨核摘兄弟的 deadline 节点
 * （returnable IPI 要求 IF=1），而一旦在此栈上开中断被抢占，保存现场会因
 * rsp 不在任务 priv_stack 而触发 kthread_common_save OOR（2026-12-10 TCG
 * 间歇性 panic 的根因）。
 *
 * 因此这里只做「登记自发起状态 + 落 priv shadow」：与 fault 同一条跳板，
 * 由 group_terminate_main 在 priv_stack（IF=1、可安全抢占）上发起广播。 */
[[noreturn]] void do_exit_group(task* t, process* p, x64_standard_context_v2* frame,
                                uint64_t status)
{
    (void)frame;
    (void)p;
    t->self_exit_status  = status;
    t->self_exit_pending = true;

    user_prepare_group_terminate_redirect(t);
    asm volatile("cli" ::: "memory");   // 切栈前关中断（原子加载桩内亦有 cli 兜底）
    t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry

    panic_v2(frame, "exit_group shadow atomic_load returned (status=%llu)",
             (unsigned long long)status);
}

/* 兼容包装：旧调用点仍写 do_exit，语义 = 线程退出。
 *
 * 带 clear_child_tid 的普通 exit 必须落到 priv shadow（IF=1）才能安全
 * `timer_cancel_sync`（join 等待者可能带 futex 超时）。没有 clear_child_tid
 * 时保持原直通路径，零额外代价。 */
[[noreturn]] void do_exit(task* t, process* p, x64_standard_context_v2* frame,
                          uint64_t status)
{
    if (t->clear_child_tid != 0) {
        t->self_thread_exit_status  = status;
        t->self_thread_exit_pending = true;
        user_prepare_thread_exit_redirect(t);
        asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
        t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry
        panic_v2(frame, "thread_exit shadow atomic_load returned (status=%llu)",
                 (unsigned long long)status);
    }
    do_thread_exit(t, p, frame, status);
}

/* ════════════════════════════════════════════════════════════════════════
 * nanosleep — nr=35 / class=2（v0.0.0.1）
 *
 * 参数：rdi = 相对纳秒（标量，不读用户内存；见 usercall_abi.h 头注）。
 * 返回：0 = 睡满醒来；> SPARROW_NANOSLEEP_MAX_NS → -EINVAL。
 *
 * 执行：dispatcher 已把用户帧存进 uctx 并置 choose=u_ctx；这里只把返回值
 * 写进 frame->rax，再由 user_task_sleep_hres 置 blocked + 挂 deadline 队列
 * 并切走。到点由时钟 ISR 唤醒，sched() 按 choose==u_ctx 从 uctx iret 回
 * 用户态 —— 那就是 int 227 的返回现场，rax 是这里写下的 0。
 *
 * 为什么不直接调 kthread_sleep_hres：那个入口从 context->rdi 取微秒，并把
 * 帧存进 priv_ctx；本路径必须存进 uctx（CS.RPL 分流在共享的
 * sleep_hres_commit -> kthread_common_save 内完成）。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_nanosleep(task* t, x64_standard_context_v2* frame)
{
    const uint64_t ns = frame->rdi;
    if (ns > SPARROW_NANOSLEEP_MAX_NS) {
        pr_warn("[usys] nanosleep: ns=%llu over cap=%llu -> EINVAL\n",
                (unsigned long long)ns,
                (unsigned long long)SPARROW_NANOSLEEP_MAX_NS);
        return -EINVAL;
    }

    /* 向上取整：1..999 ns 也要睡到下一个 µs，不能退化成「不睡」。 */
    const uint64_t us = (ns + (SPARROW_NS_PER_US - 1)) / SPARROW_NS_PER_US;

    /* NOTICE 级：串口只放行 NOTICE 及以上，INFO 会停在环里。
     * now/deadline 是为了事后从日志核对「确实睡满」，不依赖用户态时钟。 */
    const uint64_t now_us = ktime::get_microsecond_stamp();
    pr_notice("[usys] nanosleep tid=%llu req_us=%llu now_us=%llu deadline_us=%llu -> block\n",
              (unsigned long long)t->get_tid(), (unsigned long long)us,
              (unsigned long long)now_us, (unsigned long long)(now_us + us));

    frame->rax = 0;                       // 醒来看到的是 uctx 里这一份
    user_task_sleep_hres(t, frame, us);   // 成功路径永不返回
    return 0;                             // 不可达：仅给编译器一个出口
}

/* ════════════════════════════════════════════════════════════════════════
 * thread_spawn — nr 0x1020 / class 1 SHADOW（0.1 真内核多线程，WP2）
 *
 * 参数：rdi = const struct sparrow_thread_ctx*（用户指针），rsi = flags。
 * 返回：新线程 tid（>0）/ -errno。
 *
 * 原子创建、失败零残留：
 *   · 先把 thread_ctx 拷进内核、校验地址（canonical + 低半区 + rip/rsp 非 0；
 *     不在 syscall 里 walk 页表，首访留给 #PF）；
 *   · 每线程资源：uctx + 独立内核栈；AS/VM/镜像/输出环共享，AS 引用 +1；
 *   · task 离线构造完成后由 task_pool::commit 在池写锁内「取号 + 插入」，
 *     随后挂进 process->threads，最后 set_ready + 入目标核就绪队列
 *     （cpu_mask==0 落 CPU0；非 0 选掩码内当前核或最低置位核）；
 *   · 任一步失败：摘链、减 thread_count、put AS 引用、还内核栈、删 uctx、
 *     从池里摘节点，对外只看到一个 errno。
 *
 * FPU：xsave_area 保持 nullptr（首条 FPU 指令 #NM 懒分配，见 fpu_switch）。
 * clear_child_tid：只记录，退出时写 0（T1 不做 futex 唤醒）。
 * ════════════════════════════════════════════════════════════════════════ */

/* 用户地址只能是 4 级分页低半区（bit47=0）。与 arch_prctl 的
 * is_user_low_addr 同口径；rip/rsp 另要求非 0。 */
inline bool thread_ctx_user_addr(uint64_t v)
{
    return (v >> 47) == 0;
}

int64_t do_thread_spawn(task* cur, process* p, x64_standard_context_v2* frame)
{
    (void)cur;
    const uint64_t ctx_uva = frame->rdi;
    const uint64_t flags   = frame->rsi;

    if (p == nullptr || p->as == nullptr) {
        pr_err("[usys] thread_spawn: process has no as\n");
        return -EINVAL;
    }

    sparrow_thread_ctx sc;
    const int ck = user_mem::read_span(p, ctx_uva, &sc, sizeof sc);
    if (ck < 0) {
        pr_warn("[usys] thread_spawn: read thread_ctx @0x%llx -> EFAULT\n",
                (unsigned long long)ctx_uva);
        return -EFAULT;
    }

    /* flags / reserved：v1 认 SPAWN_DETACHED | SPAWN_IMMEDIATE。
     * 两处都接受（rsi 与结构内 flags），沿用 DETACHED 的既有口径。 */
    const uint64_t known_flags =
        (uint64_t)SPARROW_SPAWN_DETACHED | (uint64_t)SPARROW_SPAWN_IMMEDIATE;
    if ((flags & ~known_flags) != 0 ||
        (sc.flags & ~(uint32_t)known_flags) != 0 ||
        sc.reserved != 0) {
        pr_warn("[usys] thread_spawn: bad flags=0x%llx/0x%x reserved=0x%x -> EINVAL\n",
                (unsigned long long)flags, (unsigned)sc.flags,
                (unsigned)sc.reserved);
        return -EINVAL;
    }

    /* CPU 掩码：只有 [0, logical_processor_count) 位有意义（与
     * creat_kthread / creat_user_process_exec 同口径）；0 = 不限制，合法。 */
    const uint64_t valid_cpu_mask = scheduler_valid_cpu_mask();
    if (!usys_aff::mask_valid(sc.cpu_mask, valid_cpu_mask)) {
        pr_warn("[usys] thread_spawn: cpu_mask=0x%llx out of valid=0x%llx -> EINVAL\n",
                (unsigned long long)sc.cpu_mask,
                (unsigned long long)valid_cpu_mask);
        return -EINVAL;
    }

    if (sc.rip == 0 || sc.rsp == 0 ||
        !thread_ctx_user_addr(sc.rip) || !thread_ctx_user_addr(sc.rsp) ||
        (sc.fs_base != 0 && !thread_ctx_user_addr(sc.fs_base)) ||
        (sc.gs_base != 0 && !thread_ctx_user_addr(sc.gs_base)) ||
        (sc.clear_child_tid != 0 && !thread_ctx_user_addr(sc.clear_child_tid))) {
        pr_warn("[usys] thread_spawn: bad ctx rip=0x%llx rsp=0x%llx "
                "fs=0x%llx gs=0x%llx cctid=0x%llx -> EINVAL\n",
                (unsigned long long)sc.rip, (unsigned long long)sc.rsp,
                (unsigned long long)sc.fs_base, (unsigned long long)sc.gs_base,
                (unsigned long long)sc.clear_child_tid);
        return -EINVAL;
    }

    /* 进程已宣布 zombie（最后一个线程刚退出）时不允许再拉新线程。 */
    {
        bool proc_zombie = false;
        {
            spinlock_interrupt_about_guard g(p->threads_lock);
            proc_zombie = p->zombie;
        }
        if (proc_zombie) return -EINVAL;
    }

    u_ctx_t* u = new u_ctx_t{};
    if (u == nullptr) {
        pr_err("[usys] thread_spawn: uctx alloc failed -> ENOMEM\n");
        return -ENOMEM;
    }

    vaddr_t stack = 0;
    int stack_rc = stack_alloc(&stack, DEFAULT_PRIVSTACK_PGS_COUNT,
                               "uthread_priv_stack");
    if (stack_rc < 0 || stack == 0) {
        pr_err("[usys] thread_spawn: priv stack alloc failed rc=%d -> ENOMEM\n",
               stack_rc);
        delete u;
        return -ENOMEM;
    }

    /* 离线构造完整 task（tid 由 commit 在池锁内分配）。 */
    task tmp;
    char namebuf[40];
    {
        const char prefix[] = "uthread:";
        uint32_t n = 0;
        for (uint32_t i = 0; prefix[i] != '\0' && n + 1 < sizeof(namebuf); ++i)
            namebuf[n++] = prefix[i];
        n += (uint32_t)format_num_to_buffer(namebuf + n, p->pid,
                                            num_format_t::u64,
                                            numer_system_select::DEC);
        namebuf[n] = '\0';
    }
    tmp.name              = task::name_deep_copy(namebuf);
    tmp.priv_stack_base   = stack;
    tmp.priv_stack_pages  = DEFAULT_PRIVSTACK_PGS_COUNT;
    tmp.uctx              = u;
    tmp.choose            = task::ctx_choose::u_ctx;
    tmp.task_class        = task::task_class_t::user;
    tmp.clear_child_tid   = sc.clear_child_tid;
    tmp.exit_status       = 0;
    /* [affinity] 创建期写入；必须早于 task_pool::commit / user_task_launch
     * （发布后调度器只读；launch 会校验 launch_pid ∈ 掩码）。 */
    tmp.affinity          = sc.cpu_mask;

    u->as           = p->as;
    u->proc         = p;
    u->fs_base      = sc.fs_base;
    u->gs_base      = sc.gs_base;
    u->xsave_area   = nullptr;
    u->xsave_size   = 0;
    u->as_ref_held  = false;   // 挂链成功后才置 true 并 add_ref

    task_build_user_entry_frame(&tmp, &sc, fred_support_catch_bit);

    task* t = task_pool::commit(tmp);
    if (t == nullptr) {
        pr_err("[usys] thread_spawn: task_pool commit failed -> ENOMEM\n");
        /* tmp 析构负责 name；栈与 uctx 归我们。 */
        (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(stack),
                                  DEFAULT_PRIVSTACK_PGS_COUNT);
        delete u;
        return -ENOMEM;
    }
    tmp.name = nullptr;    // 名字所有权已转给池节点
    const uint64_t tid = t->get_tid();

    /* 挂进进程线程集合 + 持一份 AS 引用（同一临界区，防与 do_thread_exit
     * 的 thread_count 归零判定交错）。 */
    bool linked = false;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        if (!p->zombie) {
            p->as->add_ref();
            u->as_ref_held = true;
            t->next_thread = p->threads;
            p->threads = t;
            __atomic_add_fetch(&p->thread_count, 1u, __ATOMIC_ACQ_REL);
            linked = true;
        }
    }
    if (!linked) {
        (void)task_pool::release(tid);
        (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(stack),
                                  DEFAULT_PRIVSTACK_PGS_COUNT);
        delete u;
        return -EINVAL;
    }

    /* 启动策略：SPAWN_IMMEDIATE 要求入队后立刻踢目标核。
     * 与落点正交：只影响唤醒时机；见 Scheduler::LAUNCH_PREEMPT。 */
    const bool kick_immediate =
        (((uint32_t)flags | sc.flags) & SPARROW_SPAWN_IMMEDIATE) != 0;

    /* 初始落点：mask==0 保持旧行为 CPU0；非 0 时当前核在掩码内用当前核，
     * 否则用掩码最低置位核（保证 user_task_launch 的 launch_pid ∈ affinity）。 */
    const uint32_t current_cpu = fast_get_processor_id();
    const uint32_t launch_pid =
        usys_aff::pick_thread_launch_cpu(sc.cpu_mask, current_cpu, valid_cpu_mask);
    int lk = user_task_launch(t, launch_pid, kick_immediate);
    if (lk < 0) {
        pr_err("[usys] thread_spawn: launch failed rc=%d -> ENOMEM\n", lk);
        /* 全量回滚：摘链 → 减计数 → 还 AS 引用 → 还栈/uctx → 摘池节点。 */
        {
            spinlock_interrupt_about_guard g(p->threads_lock);
            task** pp = &p->threads;
            while (*pp != nullptr && *pp != t) pp = &(*pp)->next_thread;
            if (*pp == t) *pp = t->next_thread;
            __atomic_sub_fetch(&p->thread_count, 1u, __ATOMIC_ACQ_REL);
        }
        if (u->as_ref_held) {
            u->as_ref_held = false;
            p->as->put_ref();
        }
        (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(stack),
                                  DEFAULT_PRIVSTACK_PGS_COUNT);
        delete u;
        (void)task_pool::release(tid);
        return -ENOMEM;
    }

    pr_notice("[usys] thread_spawn tid=%llu pid=%llu rip=0x%llx rsp=0x%llx "
              "fs=0x%llx gs=0x%llx cctid=0x%llx flags=0x%llx "
              "affinity=0x%llx launch_cpu=%u\n",
              (unsigned long long)tid, (unsigned long long)p->pid,
              (unsigned long long)sc.rip, (unsigned long long)sc.rsp,
              (unsigned long long)sc.fs_base, (unsigned long long)sc.gs_base,
              (unsigned long long)sc.clear_child_tid,
              (unsigned long long)flags,
              (unsigned long long)sc.cpu_mask,
              (unsigned)launch_pid);
    return (int64_t)tid;
}


} // namespace usys_proc

/* 全局薄包装：把 usys_proc 内部的 do_thread_exit 暴露给
 * user/group_terminate.cpp（组终止核心）。语义与 do_thread_exit 一致。 */
[[noreturn]] void user_thread_exit(task* t, process* p, uint64_t status)
{
    usys_proc::do_thread_exit(t, p, nullptr, status);
}
