/* ============================================================================
 * 调度器中断入口 — 执行流纪律
 *
 * 本文件的所有 kthread_*_cppenter / block_*_cppenter 函数都是中断入口。
 * 它们最终调用 scheduler.sched() 切换执行流，调用后永不返回（context switch
 * 通过 atomic_load 跳到新任务的 iretq 恢复点）。
 *
 * ── scheduler.sched() ──
 *   执行流飞走性调用。取下一个任务 → atomic_load → iretq 跳到新任务。
 *   调用前必须释放所有 RAII 锁守卫（spinlock_guard / spinlock_interrupt_about_guard），
 *   否则锁在析构前就飞走，永久泄漏。
 *
 * ── 睡眠到期不再在这里处理 ──
 *   老 sleep_queue 与 sleep_tasks_wake() 已于 2026-12-07 退役：睡眠节点现在挂在
 *   ktime 的每核 deadline 队列上，由时钟 ISR（ktime::timer_tick）按队首唤醒，
 *   回调 sched_timer_wake_task 只做「set_ready + 入就绪队列」，不扫描、不分配。
 * ========================================================================== */

#include <cerrno>
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/kthread_abi.h"
#include "arch/x86_64/abi/kthread_abi_x64.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/process.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/cpuid_intel.h"
#include "log/printk.h"
#include "memory/FreePagesAllocator.h"
#include "debug/wraith_probe.h"   // WRAITH 首爆取证：帧自证 / 留证环
#include "Scheduler/sched_handoff.h" // [FIX-F3/F4/F5] 跨核 handoff 登记 / 调度门
#include "Scheduler/kill_waiter.h"   // 死亡唤醒：单等待者（terminate §7.4）
#include "Scheduler/each_cpu_sched_cmplx.h" // 收归跳 1：每核 in_sched 门（GS 槽 6）
#include "arch/x86_64/Interrupt_system/Interrupt.h"              // TOKEN_FLAG_MASK_TOKEN_SCHEDULE
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"   // send_resched_ipi
namespace {
constexpr uint64_t kthread_yield_saved_stack_delta = 16 * sizeof(uint64_t);
spinlock_cpp_t global_tid_lock;
uint64_t global_tid_counter = 0;


[[noreturn]] static inline void panic_state_failed(x64_standard_context_v2* frame,
                                                    const char* what)
{
    panic_v2(frame, "%s: set_state failed", what);
}

[[noreturn]] static inline void panic_state_failed(const char* what)
{
    panic_v2(nullptr, "%s: set_state failed", what);
}

} // namespace

// v0.0.0：用户上下文 = GPRs + iret 帧，和内核态同法保存；
// 不碰 FPU / FS / GS / DR（0.1 libc 代再解禁）。
// 公共入口：raw #PF body → uctx（懒 #PF upcall 落地前先把用户现场落账，
// 再由 priv_ctx iret 到 ummu_fault_entry_stub；见 Scheduler/kthread_abi.h）。
void save_user_frame_to_uctx(task* task_ptr, x64_standard_context_v2* frame)
{
    if (task_ptr == nullptr || frame == nullptr || task_ptr->uctx == nullptr) {
        panic_v2(frame, "save_user_frame_to_uctx: null uctx");
    }
    task_ptr->uctx->xtd_ctx = *frame;
    task_ptr->choose = task::ctx_choose::u_ctx;
}
void kthread_common_save(x64_standard_context_v2*frame,bool expect_running,task* task_ptr)
{
    if (!task_ptr) {
        WRAITH_LOG("KS0 null-task pid=%u cs=%llx rip=%llx rsp=%llx gs=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)frame->core_ctx.idtctx.iret.cs,
            (unsigned long long)frame->core_ctx.idtctx.iret.rip,
            (unsigned long long)frame->core_ctx.idtctx.iret.rsp,
            (unsigned long long)wraith::gs_now());
        panic_v2(frame, "kthread_common_save: null running task");
    }
    if (expect_running && task_ptr->get_state() != task_state_t::running) {
        WRAITH_LOG("KS1 bad-state pid=%u tsk=%llx cs=%llx rip=%llx rsp=%llx gs=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)(uint64_t)task_ptr,
            (unsigned long long)frame->core_ctx.idtctx.iret.cs,
            (unsigned long long)frame->core_ctx.idtctx.iret.rip,
            (unsigned long long)frame->core_ctx.idtctx.iret.rsp,
            (unsigned long long)wraith::gs_now());
        panic_v2(frame, "kthread_common_save: not running");
    }
    task_ptr->task_event_shift(task::event_type_t::offline);
    
    bool is_from_vm=!!(frame->core_ctx.fred.errcode&0x8000000000000000ull);
    if(is_from_vm){
        // panic，以其完全不支持的原因
    }else{
        if((frame->core_ctx.fred.cs & 0x3)==3){
            // v0.0.0：用户帧只保存 GPRs + iret 到 uctx；不碰 FPU/FS/GS。
            save_user_frame_to_uctx(task_ptr, frame);
        }else{
            vaddr_t stack_bottom = task_ptr->priv_stack_base+(task_ptr->priv_stack_pages<<12)-64;
            vaddr_t stack_top   = task_ptr->priv_stack_base;
            vaddr_t rsp=frame->core_ctx.fred.rsp;
            if (rsp > stack_bottom || rsp < stack_top) {
                // 栈指针越界 = 上下文已被踩（WRAITH 受害链常见首爆）——先落证再 panic。
                WRAITH_LOG("KS2 STACK-OOR pid=%u tsk=%llx rsp=%llx sbase=%llx spg=%u top=%llx bot=%llx rip=%llx cs=%llx gs=%llx\n",
                    (unsigned)fast_get_processor_id(),
                    (unsigned long long)(uint64_t)task_ptr,
                    (unsigned long long)rsp,
                    (unsigned long long)stack_top,
                    (unsigned)task_ptr->priv_stack_pages,
                    (unsigned long long)stack_top,
                    (unsigned long long)stack_bottom,
                    (unsigned long long)frame->core_ctx.idtctx.iret.rip,
                    (unsigned long long)frame->core_ctx.idtctx.iret.cs,
                    (unsigned long long)wraith::gs_now());
             panic_v2(frame, "kthread_common_save: stack ptr OOR");
            }
            task_ptr->priv_ctx = *frame;
            task_ptr->priv_ctx.core_ctx.idtctx.iret.cs&=0xffff;
            task_ptr->priv_ctx.core_ctx.idtctx.iret.ss&=0xffff;
        }
    }
}
// ── 启动提交公共尾段（task_launch / user_task_launch 共用）────────────────
// 2026-12-10：两条创建路径此前是逐行复制的同构代码（tid/身份/地址/掩码校验之后
// 的三步完全相同）。校验口径不同（内核地址 vs ring3 地址 + CS.RPL + 16B 对齐），
// 所以只抽"状态迁移 + 入队 + 可选踢核"这一半，校验留在各自函数里。
//
// kick_immediate 为什么必须发在入队之后：目标核收到 IPI 会立刻进 sched()，
// 若此刻 ready_queue 里还没有它，目标核会选空、回去 hlt，反而把首发性拖到
// 下一个 tick —— IPI 白费。顺序即正确性。
//
// 同核不投：调用者本身就在这颗核上，它返回路径（系统调用返回 / 内核线程
// 继续执行）迟早经过调度点，再发 IPI 只是给本核插一个无意义的中断。
int task_publish_ready(task* t, uint32_t pid, bool kick_immediate)
{
    per_processor_scheduler* target = get_other_scheduler(pid);

    // ⑥ 状态机：init → ready。发布点之前完成，失败则任务停在 init，不误入队。
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        if (!t->set_ready()) return -EIO;
    }

    // ⑦ 插入目标 ready_queue。入队失败原样返回。
    int rc = 0;
    {
        spinlock_interrupt_about_guard g(target->sched_lock);
        rc = target->insert_ready_task(t, false);
    }
    if (rc < 0) return rc;

    // ⑧ 可选：立刻踢目标核。放在两把锁之外 —— send_resched_ipi 只写 ICR 不等结果，
    //    没必要在 task_lock/sched_lock 临界区里做 MMIO（与 bq_flush_pending 同纪律）。
    if (kick_immediate && pid != fast_get_processor_id())
        send_resched_ipi(pid);

    return 0;
}

int task_launch(task *t, uint32_t pid, bool kick_immediate)
{//还是要符合从内核上下文线程开始，以及基础iret_complex校验的
    if (t == nullptr) return -EINVAL;

    // ① TID 有效性
    if(t->get_tid()==INVALID_TID){
        return -EINVAL;
    }

    // ①' 身份必须已声明（fail-safe：漏写身份的线程不发布）
    if (t->task_class == task::task_class_t::unset) {
        return -EINVAL;
    }

    // ② rip、rsp 必须在内核地址空间
    if(!is_addr_kernel_address((void*)t->priv_ctx.core_ctx.idtctx.iret.rip)||
       !is_addr_kernel_address((void*)t->priv_ctx.core_ctx.idtctx.iret.rsp)){
        return -EINVAL;
    }

    // ③ 初始上下文必须是从内核态开始的 priv 上下文
    if(t->choose!=task::ctx_choose::priv){
        return -EINVAL;
    }

    // ④ [affinity] 创建期亲和：掩码非 0 时，首发目标核必须在掩码内。
    //    校验放在状态迁移之前——拒绝时任务仍停在 init，不被误发布。
    //    掩码本身的高位合法性由 creat_kthread 提前拒绝；这里只需查成员关系。
    if (t->affinity != 0) {
        if (pid >= 64 || (t->affinity & (1ull << pid)) == 0) {
            return -EINVAL;
        }
    }

    // ⑤~⑦ 目标处理器发布：init → ready → 插入其 ready_queue。
    //     （尾段与 user_task_launch 共用，见 task_publish_ready）
    return task_publish_ready(t, pid, kick_immediate);
}
extern "C" void resched(x64_standard_context_v2 *frame)
{
    const uint32_t sched_cpu = fast_get_processor_id();
    // [FIX-F3 / MS-2/14] 每核调度不可重入门：本核已在调度中（next_task_with_routine/sched
    // 尚未提交切换）→ 跳过本次 resched，直接返回让【进行中的】那次调度在 sched() 提交
    // （iretq 飞走）时完成切换。
    //   · 不丢调度：进行中的调度会切走到某个任务；本次中断里的设备处理（唤醒/入队）
    //     已经在其 handler 里完成，被唤醒的任务已在 ready 队列，下一次调度必然取到。
    //   · 同核重入本被中断门(IF=0)挡住，此门为防御性双保险。
    if (each_cpu_self().in_sched) {
        WRAITH_TRACE("R2 resched-skip pid=%u rsp=%llx gs=%llx tsk=%llx\n",
            (unsigned)sched_cpu,
            (unsigned long long)wraith::rsp_now(),
            (unsigned long long)wraith::gs_now(),
            (unsigned long long)wraith::now_running_task());
        return;
    }
    each_cpu_self().in_sched = 1;
    // ── WRAITH 首爆取证：中断内嵌套调度的「首入口」指纹 ──
    // 报告 w22：NVMe CQ 中断 → idt_vec_demux_entry(默认分支) → resched(raw_frame)。
    // 记录被中断上下文的 iret.cs/rip/rsp + 当前 rsp/gs，并断言 iret.cs 合法；
    // 另给「帧内 rsp / 当前 rsp 是否落在当前 task 私栈」自证位（栈被踩的自证指纹）。
    const uint64_t rcs   = frame->core_ctx.idtctx.iret.cs;
    const uint64_t rlo   = rcs & 0x3ULL;
    const uint64_t rrip  = frame->core_ctx.idtctx.iret.rip;
    const uint64_t rirsp = frame->core_ctx.idtctx.iret.rsp;
    const uint64_t cur_rsp = wraith::rsp_now();
    task* const cur_task = (task*)wraith::now_running_task();
    uint64_t sb = 0; uint32_t sp = 0;
    if (cur_task && (uint64_t)cur_task >= 0xFFFF800000000000ULL) {
        sb = cur_task->priv_stack_base;
        sp = cur_task->priv_stack_pages;
    }
    WRAITH_TRACE("R0 resched pid=%u cs=%llx rip=%llx irsp=%llx rsp=%llx gs=%llx tsk=%llx sbase=%llx spg=%u irsp_in=%u rsp_in=%u\n",
        (unsigned)fast_get_processor_id(),
        (unsigned long long)rcs,
        (unsigned long long)rrip,
        (unsigned long long)rirsp,
        (unsigned long long)cur_rsp,
        (unsigned long long)wraith::gs_now(),
        (unsigned long long)(uint64_t)cur_task,
        (unsigned long long)sb, (unsigned)sp,
        (unsigned)wraith::in_range(rirsp, sb, sp),
        (unsigned)wraith::in_range(cur_rsp, sb, sp));
    if (rlo != 0 && rlo != 3) {
        // iret.cs 低位既非内核(0) 也非用户(3) ⇒ 中断帧已被踩坏（w22 首爆的形态）。
        // 不修时序，只把「本该静默地 iretq 回野帧」变成「留证 + panic」。
        WRAITH_LOG("R1 BAD-FRAME-CS pid=%u cs=%llx lo=%llx rip=%llx irsp=%llx rsp=%llx gs=%llx tsk=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)rcs, (unsigned long long)rlo,
            (unsigned long long)rrip,
            (unsigned long long)rirsp,
            (unsigned long long)cur_rsp,
            (unsigned long long)wraith::gs_now(),
            (unsigned long long)(uint64_t)cur_task);
        panic_v2(frame, "resched: iret.cs corrupted (interrupt frame clobbered)");
    }
    per_processor_scheduler&scheduler=*get_self_scheduler();
    task* interrupted_task=(task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    /* 被中断的任务可能已经不在 running：退出/阻塞路径「改状态之后、真正
     * next_task_with_routine 之前」存在可被时钟中断命中的窗口（set_zombie /
     * set_blocked 的锁已释放、还没切走）。此时绝不能 common_save（会因
     * expect_running 不符而 panic），也不能把它重新入 ready。它自己马上会切走，
     * 本次抢占直接跳过即可。2026-12-10 kill_waiter 扩大退出窗口后暴露。 */
    if (interrupted_task == nullptr ||
        interrupted_task->get_state() != task_state_t::running) {
        WRAITH_TRACE("R3 resched-skip-nonrunning pid=%u tsk=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)(uint64_t)interrupted_task);
        each_cpu_self().in_sched = 0;
        return;
    }

    {
        spinlock_interrupt_about_guard g(interrupted_task->task_lock);
        // 内核帧 -> priv_ctx；用户帧 -> uctx（kthread_common_save 内部按 CS.RPL 分流）。
        kthread_common_save(frame,true,interrupted_task);
        if (!interrupted_task->set_ready())
            panic_state_failed(frame, "resched");
    }
    if(!scheduler.is_the_idle_task(interrupted_task))
    {
        spinlock_interrupt_about_guard g(scheduler.sched_lock);
        scheduler.insert_ready_task(interrupted_task);
    }
    scheduler.next_task_with_routine();
}
int wakeup_thread(uint64_t tid, bool front_insert){
    interrupt_guard g;
    int find_rc = 0;
    task*task_ptr=task_pool::get_by_tid(tid,find_rc);
    if (!task_ptr) {
        return find_rc;
    }
    spinlock_interrupt_about_guard l(task_ptr->task_lock);
    // [affinity] 唤醒落点按掩码选：0（随波逐流）→ 上次核（软亲和）；
    // 非 0 → 优先上次核（若在掩码内），否则最低置位核。保证入队核一定允许该任务。
    const uint32_t target_cpu = task_pick_cpu(task_ptr,
                                              task_ptr->belonged_processor_id,
                                              fast_get_processor_id());
    per_processor_scheduler*target_scheduler=get_other_scheduler(target_cpu);
    if(task_ptr->get_state()==task_state_t::ready||
    task_ptr->get_state()==task_state_t::running){
        return 0;
    }else if(task_ptr->get_state()==task_state_t::blocked){
        if(task_ptr->on_blockers_queue_bit){
            return -EBUSY;
        }
        // [FIX-F4 / MS-4] 仍在别核执行（未真正切离本栈）→ 延后唤醒，不 set_ready/入队。
        // 拥有核会在 sched() 交接点补投（见 per_processor_scheduler::sched）。
        if (sched_owner_cpu(task_ptr) >= 0) {
            task_ptr->wake_pending = true;
            task_ptr->wake_pending_rax = task_ptr->priv_ctx.rax;
            return 0;
        }
        if (!task_ptr->set_ready())
            panic_state_failed("wakeup_thread");
        {
            spinlock_interrupt_about_guard h(target_scheduler->sched_lock);
            return target_scheduler->insert_ready_task(task_ptr, front_insert);
        }
    }else{
        return -EINVAL;
    }
}
// ── 高精度睡眠（调用号 10）──
//
// 到点唤醒回调：由本核时钟 ISR（ktime::timer_tick）在 IF=0、不持任何时钟队列锁
// 的上下文里调用。契约：O(1)、不睡眠、不分配；只按「task_lock → 目标核
// sched_lock」各取一次，两者不嵌套（一次只持一把锁）。
uint64_t sched_timer_wake_task(void* ctx)
{
    task* w = (task*)ctx;
    if (w == nullptr) return 0;

    {
        spinlock_interrupt_about_guard g(w->task_lock);
        if (w->get_state() != task_state_t::blocked) {
            /* 已被别的路径唤醒（IO / 信号 / 老 sleep 路径）：幂等空转。 */
            return 0;
        }
        w->on_blockers_queue_bit = false;
        if (!w->set_ready())
            panic_state_failed("hres timer");
    }

    /* [affinity] 落点按掩码选：本核在掩码内就回本核，否则交给允许的核。 */
    const uint32_t self_cpu   = fast_get_processor_id();
    const uint32_t target_cpu = task_pick_cpu(w, w->belonged_processor_id, self_cpu);
    per_processor_scheduler* target = get_other_scheduler(target_cpu);
    {
        spinlock_interrupt_about_guard g(target->sched_lock);
        int rc = target->insert_ready_task(w);
        if (rc < 0)
            panic_v2(nullptr, "hres timer: insert_ready_task failed rc=%d", rc);
    }
    /* 目标在别的核时别让它等到下一个 20 ms 兜底 tick。 */
    if (target_cpu != self_cpu) send_resched_ipi(target_cpu);

    return TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
}

int kthread_init(task *t, kthread_creating_package *p)
{
    // 身份闸：unset 拒绝启动，且必须在栈分配之前——拒绝后不留已分配未回收的栈。
    if (t->task_class == task::task_class_t::unset) {
        return -EINVAL;
    }
    t->priv_ctx.core_ctx.idtctx.iret.cs = K_cs_idx << 3;
    t->priv_ctx.core_ctx.idtctx.iret.ss = K_ds_ss_idx << 3;
    t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;
    t->priv_ctx.rdi = (uint64_t)p->func_raw;
    t->priv_ctx.rsi = p->args[0];
    t->priv_ctx.rdx = p->args[1];
    t->priv_ctx.rcx = p->args[2];
    t->priv_ctx.r8  = p->args[3];
    t->priv_ctx.r9  = p->args[4];
    if (!t->priv_stack_base) {
        char stack_name[96];
        const char* thread_name = t->get_name();
        if (thread_name != nullptr) {
            // 命名跟着线程名走：<thread_name>_priv_stack（可读，不依赖 tid）。
            klog::format_to(stack_name, sizeof(stack_name),
                            "%s_priv_stack", thread_name);
        } else {
            interval_name_with_id(stack_name, sizeof(stack_name),
                                  "priv_stack_of_", t->get_tid());
        }
        vaddr_t stack = 0;
        int stack_rc = stack_alloc(&stack, DEFAULT_PRIVSTACK_PGS_COUNT, stack_name);
        if (stack_rc < 0 || stack == 0) return -ENOMEM;
        t->priv_stack_base = stack;
        t->priv_stack_pages = DEFAULT_PRIVSTACK_PGS_COUNT;
    }
    t->priv_ctx.core_ctx.idtctx.iret.rsp = t->priv_stack_base + (t->priv_stack_pages << 12) - 64;
    t->priv_ctx.core_ctx.idtctx.iret.rip = (uint64_t)&allkthread_true_enter;
    t->choose = task::ctx_choose::priv;
    return 0;
}

uint64_t creat_kthread(kthread_creating_package *p, int* rc)
{
    if (p == nullptr || rc == nullptr) {
        if (rc != nullptr) *rc = -EINVAL;
        return INVALID_TID;
    }

    // [affinity] 掩码本身先校验：只有 [0, logical_processor_count) 位有意义。
    // 高位为 1 会两种坏结果——被静默裁掉（用户以为绑了）或让 pick_cpu 选中不存在的核；
    // 因此直接拒绝，不分配任务。affinity==0（随波逐流）永远合法。
    if (p->affinity & ~scheduler_valid_cpu_mask()) {
        *rc = -EINVAL;
        return INVALID_TID;
    }

    // [launch] 策略位同样先校验：未定义位一律拒绝，不静默裁掉（拼错的策略位
    // 若被忽略，调用方会以为"立刻启动"已生效，实际回到默认只入队）。
    if (p->launch_flags & ~Scheduler::LAUNCH_PREEMPT) {
        *rc = -EINVAL;
        return INVALID_TID;
    }

    task* t=task::basic_constructor(p->name);
    uint64_t tid=t->get_tid();
    // [affinity] 创建期写入；必须早于 task_launch（后者把任务发布到 ready_queue 后，
    // 调度器即开始无锁读取本字段）。task_launch 会再校验 launch_pid ∈ 掩码。
    t->affinity = p->affinity;
    // 身份写死为 kernel（v1 内核子系统专用，不扩创建包）；必须在 kthread_init
    // 之前写入，否则 kthread_init 的 unset 闸会拒绝启动。
    t->task_class = task::task_class_t::kernel;
    *rc = kthread_init(t, p);
    if (*rc < 0) return INVALID_TID;
    *rc = task_launch(t, p->launch_pid,
                      (p->launch_flags & Scheduler::LAUNCH_PREEMPT) != 0);
    if (*rc < 0) return INVALID_TID;
    return tid;
}
int release_kthread(uint64_t tid)
{
    int find_rc = 0;
    task*t=task_pool::get_by_tid(tid,find_rc);
    if(t==nullptr){
        return find_rc;
    }
    if(t->get_state()!=task_state_t::zombie){
        return -EAGAIN;
    }
    // [FIX-F5 / MS-3] 退出者可能仍在本核/别核的栈上跑完 next_task_with_routine→sched（
    // kthread_exit 先 set_zombie 发布、之后才切走）。只要它还登记在任一核的 running 登记里，
    // 就绝不能被回收其内核栈（否则栈 UAF / 物理页被二次分配为另一任务的栈）。
    // 拥有核的 sched() 交接点必然把它换出登记，且不需要本核做任何事（不会死锁）→ 有界自旋等待。
    if (sched_owner_cpu(t) >= 0) {
        for (uint32_t relax = 0; relax < 2000000u; ++relax) {
            if (sched_owner_cpu(t) < 0) break;
            asm volatile("pause" ::: "memory");
        }
    }
    if (sched_owner_cpu(t) >= 0) {
        // 极端情况仍未切离（不应发生）：本轮不释放，返回可重试——绝不在其仍占栈时 vfree。
        return -EBUSY;
    }
    int vk = __wrapped_pgs_vfree((void*)t->priv_stack_base,t->priv_stack_pages);
    if (vk < 0) return -EIO;
    (void)task_pool::release(tid);
    return 0;
}

// 内部斩杀请求（Docs/Sched/kthread_kill_draft.md §四.1/§四.2）。
// 只置 target->pending_signals 的 SIGNAL_KILL 位，绝不远程 set_zombie：
// 自裁由 victim 在调度点完成。
// 成对谓词 kill_allowed(killer, target)：target.task_class == kernel &&
// killer.task_class == kernel && target != killer。idle 的 task_class 是
// unset（idle_specified_constructor），因此天然被拒，无需显式判 &idle。
bool request_kill(task* target)
{
    if (target == nullptr) return false;
    task* self = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    if (self == nullptr || self == target) return false;
    // 身份成对判定（task_class 创建后只读，无锁读安全）：
    // v1 只允许 kernel 杀 kernel；user/unset（含 idle）一律拒绝。
    if (self->task_class != task::task_class_t::kernel) return false;
    if (target->task_class != task::task_class_t::kernel) return false;

    int ipi_cpu = -1;
    {
        spinlock_interrupt_about_guard g(target->task_lock);
        target->pending_signals |= SIGNAL_KILL;
        // 目标正 running（登记在某核）时补一发定向 resched IPI，把它从当前
        // 长任务/自旋里立刻踢到调度点（检查点 B），而不是等下一个 20 ms
        // 定时心跳。ready 不投（迟早被选中，选中时 B 自裁）；blocked 投了也
        // 叫不醒（§6 边界，只能等它自然被唤醒）。同核不投——我们正占着本核，
        // target 不可能在本核 running。
        if (target->get_state() == task_state_t::running) {
            const int owner = sched_owner_cpu(target);
            if (owner >= 0 && owner != (int)fast_get_processor_id())
                ipi_cpu = owner;
        }
    }
    // 锁外发 IPI：只写 ICR、不等待，但没必要在 task_lock 临界区里做 MMIO。
    if (ipi_cpu >= 0) send_resched_ipi((uint32_t)ipi_cpu);
    return true;
}
