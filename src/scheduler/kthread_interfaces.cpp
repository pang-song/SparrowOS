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

#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/kthread_abi.h"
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


static inline KURD_t kthreads_default_kurd()
{
    return KURD_t(0, 0, module_code::SCHEDULER, Scheduler::KTHREADS, 0, 0, err_domain::CORE_MODULE);
}

static inline KURD_t make_kthreads_fatal(
    uint8_t event_code, 
    uint16_t reason
)
{
    KURD_t kurd = kthreads_default_kurd();
    kurd.event_code = event_code;
    kurd.reason = reason;
    return set_fatal_result_level(kurd);
}

static inline KURD_t make_kthreads_set_state_fatal()
{
    return make_kthreads_fatal(
        Scheduler::KTHREADS_EVENTS::EVENT_CODE_SET_STATE,
        Scheduler::KTHREADS_EVENTS::COMMON_FATAL_REASONS::STATE_TRANSITION_FAIL);
}

[[noreturn]] static inline void panic_with_kurd(x64_standard_context_v2 *frame, KURD_t kurd,char*message=nullptr)
{
    panic_v2(frame, "%s kurd=0x%llx",
             (message ? message : "(no message)"),
             (unsigned long long)kurd_get_raw(kurd));
}

[[noreturn]] static inline void panic_with_kurd(KURD_t kurd,char*message=nullptr)
{
    panic_v2(nullptr, "%s kurd=0x%llx",
             (message ? message : "(no message)"),
             (unsigned long long)kurd_get_raw(kurd));
}

} // namespace

// v0.0.0：用户上下文 = GPRs + iret 帧，和内核态同法保存；
// 不碰 FPU / FS / GS / DR（0.1 libc 代再解禁）。
// 公共入口：raw #PF body → uctx（懒 #PF upcall 落地前先把用户现场落账，
// 再由 priv_ctx iret 到 ummu_fault_entry_stub；见 Scheduler/kthread_abi.h）。
void save_user_frame_to_uctx(task* task_ptr, x64_standard_context_v2* frame)
{
    if (task_ptr == nullptr || frame == nullptr || task_ptr->uctx == nullptr) {
        KURD_t fatal = make_kthreads_fatal(
            Scheduler::KTHREADS_EVENTS::EVENT_CODE_KTHREAD_COMMON_SAVE,
            Scheduler::KTHREADS_EVENTS::COMMON_FATAL_REASONS::NULL_RUNNING_TASK);
        panic_with_kurd(frame, fatal, (char*)"save_user_frame_to_uctx: null uctx");
    }
    task_ptr->uctx->xtd_ctx = *frame;
    task_ptr->choose = task::ctx_choose::u_ctx;
}
void kthread_common_save(x64_standard_context_v2*frame,bool expect_running,task* task_ptr)
{
    if (!task_ptr) {
        KURD_t fatal = make_kthreads_fatal(
            Scheduler::KTHREADS_EVENTS::EVENT_CODE_KTHREAD_COMMON_SAVE,
            Scheduler::KTHREADS_EVENTS::COMMON_FATAL_REASONS::NULL_RUNNING_TASK);
        WRAITH_LOG("KS0 null-task pid=%u cs=%llx rip=%llx rsp=%llx gs=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)frame->core_ctx.idtctx.iret.cs,
            (unsigned long long)frame->core_ctx.idtctx.iret.rip,
            (unsigned long long)frame->core_ctx.idtctx.iret.rsp,
            (unsigned long long)wraith::gs_now());
        panic_with_kurd(frame, fatal, (char*)"kthread_common_save: null running task");
    }
    if (expect_running && task_ptr->get_state() != task_state_t::running) {
        KURD_t fatal = make_kthreads_fatal(
            Scheduler::KTHREADS_EVENTS::EVENT_CODE_KTHREAD_COMMON_SAVE,
            Scheduler::KTHREADS_EVENTS::COMMON_FATAL_REASONS::BAD_TASK_STATE);
        WRAITH_LOG("KS1 bad-state pid=%u tsk=%llx cs=%llx rip=%llx rsp=%llx gs=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)(uint64_t)task_ptr,
            (unsigned long long)frame->core_ctx.idtctx.iret.cs,
            (unsigned long long)frame->core_ctx.idtctx.iret.rip,
            (unsigned long long)frame->core_ctx.idtctx.iret.rsp,
            (unsigned long long)wraith::gs_now());
        panic_with_kurd(frame, fatal, (char*)"kthread_common_save: not running");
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
                KURD_t fatal = make_kthreads_fatal(
                    Scheduler::KTHREADS_EVENTS::EVENT_CODE_KTHREAD_COMMON_SAVE,
                    Scheduler::KTHREADS_EVENTS::COMMON_FATAL_REASONS::PRIVCTX_STACKPTR_OOR);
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
             panic_with_kurd(frame, fatal, (char*)"kthread_common_save: stack ptr OOR");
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
KURD_t task_publish_ready(task* t, uint32_t pid, bool kick_immediate,
                          const KURD_t& state_fail_kurd)
{
    per_processor_scheduler* target = get_other_scheduler(pid);

    // ⑥ 状态机：init → ready。发布点之前完成，失败则任务停在 init，不误入队。
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        if (!t->set_ready()) return state_fail_kurd;
    }

    // ⑦ 插入目标 ready_queue。入队失败原样返回（调用方 / 调用栈自行判 error_kurd）。
    KURD_t kurd;
    {
        spinlock_interrupt_about_guard g(target->sched_lock);
        kurd = target->insert_ready_task(t, false);
    }
    if (error_kurd(kurd)) return kurd;

    // ⑧ 可选：立刻踢目标核。放在两把锁之外 —— send_resched_ipi 只写 ICR 不等结果，
    //    没必要在 task_lock/sched_lock 临界区里做 MMIO（与 bq_flush_pending 同纪律）。
    if (kick_immediate && pid != fast_get_processor_id())
        send_resched_ipi(pid);

    return kurd;
}

KURD_t task_launch(task *t, uint32_t pid, bool kick_immediate)
{//还是要符合从内核上下文线程开始，以及基础iret_complex校验的
    namespace ev = Scheduler::KTHREADS_EVENTS;
    namespace fr = ev::task_launch_results::FAIL_REASONS;

    auto mkfail = [&]() -> KURD_t {
        KURD_t k = KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
            Scheduler::KTHREADS, ev::EVENT_CODE_TASK_LAUNCH,
            level_code::ERROR, err_domain::CORE_MODULE);
        return k;
    };

    // ① TID 有效性
    if(t->get_tid()==INVALID_TID){
        KURD_t k = mkfail();
        k.reason = fr::INVALID_TID;
        return k;
    }

    // ①' 身份必须已声明（fail-safe：漏写身份的线程不发布）
    if (t->task_class == task::task_class_t::unset) {
        KURD_t k = mkfail();
        k.reason = fr::TASK_CLASS_UNSET;
        return k;
    }

    // ② rip、rsp 必须在内核地址空间
    if(!is_addr_kernel_address((void*)t->priv_ctx.core_ctx.idtctx.iret.rip)||
       !is_addr_kernel_address((void*)t->priv_ctx.core_ctx.idtctx.iret.rsp)){
        KURD_t k = mkfail();
        k.reason = fr::TARGET_NOT_KERNEL_ADDR;
        return k;
    }

    // ③ 初始上下文必须是从内核态开始的 priv 上下文
    if(t->choose!=task::ctx_choose::priv){
        KURD_t k = mkfail();
        k.reason = fr::NOT_PRIV_CTX;
        return k;
    }

    // ④ [affinity] 创建期亲和：掩码非 0 时，首发目标核必须在掩码内。
    //    校验放在状态迁移之前——拒绝时任务仍停在 init，不被误发布。
    //    掩码本身的高位合法性由 creat_kthread 提前拒绝；这里只需查成员关系。
    if (t->affinity != 0) {
        if (pid >= 64 || (t->affinity & (1ull << pid)) == 0) {
            KURD_t k = mkfail();
            k.reason = fr::LAUNCH_CPU_NOT_IN_AFFINITY;
            return k;
        }
    }

    // ⑤~⑦ 目标处理器发布：init → ready → 插入其 ready_queue。
    //     （尾段与 user_task_launch 共用，见 task_publish_ready）
    KURD_t state_fail = mkfail();
    state_fail.reason = fr::STATE_TRANSITION_FAIL;
    return task_publish_ready(t, pid, kick_immediate, state_fail);
}
// 同任务就地落地（prev == to_run）时 next_task_with_routine() 会正常返回，
// 由 ivec 继续 iretq；因此本函数不能标 [[noreturn]]。
void kthread_yield_true_enter(x64_standard_context_v2*context)
{

    per_processor_scheduler&scheduler=*get_self_scheduler();
    task* yield_task=(task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    {
        spinlock_interrupt_about_guard g(yield_task->task_lock);
        kthread_common_save(context,true,yield_task);
        if (!yield_task->set_ready())
            panic_with_kurd(context, make_kthreads_set_state_fatal());
    }
    if(!scheduler.is_the_idle_task(yield_task))
    {
        spinlock_interrupt_about_guard g(scheduler.sched_lock);
        scheduler.insert_ready_task(yield_task);
    }
    scheduler.next_task_with_routine();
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
        panic_with_kurd(frame,
            make_kthreads_fatal(
                Scheduler::KTHREADS_EVENTS::EVENT_CODE_KTHREAD_COMMON_SAVE,
                Scheduler::KTHREADS_EVENTS::COMMON_FATAL_REASONS::BAD_TASK_STATE),
            (char*)"resched: iret.cs corrupted (interrupt frame clobbered)");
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
            panic_with_kurd(frame, make_kthreads_set_state_fatal());
    }
    if(!scheduler.is_the_idle_task(interrupted_task))
    {
        spinlock_interrupt_about_guard g(scheduler.sched_lock);
        scheduler.insert_ready_task(interrupted_task);
    }
    scheduler.next_task_with_routine();
}
[[noreturn]] void kthread_exit_cppenter(x64_standard_context_v2*context) 
{
    per_processor_scheduler&scheduler=*get_self_scheduler();
    task*exit_task=(task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    {
        spinlock_interrupt_about_guard g(exit_task->task_lock);
        kthread_common_save(context,true,exit_task);
        if (!exit_task->set_zombie())
            panic_with_kurd(context, make_kthreads_set_state_fatal());
    }
    /* 死亡统一出口：唤醒「杀了等它死」的等待者（出锁后做）。 */
    kill_waiter_on_death(exit_task);
    scheduler.next_task_with_routine();
    panic_with_kurd(context, make_kthreads_set_state_fatal(),
                    (char*)"scheduler returned after exit (zombie task)");
}
[[noreturn]] void kthread_self_blocked_cppenter(x64_standard_context_v2* context)
{
    per_processor_scheduler&scheduler=*get_self_scheduler();
    task* blocked_task=(task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    bool killed = false;
    {
        spinlock_interrupt_about_guard g(blocked_task->task_lock);
        kthread_common_save(context,true,blocked_task);
        // 自愿点：已被请求斩杀 → 不进入 blocked，直接自裁（kthread_kill_draft §5.1）。
        // 必须先 save 再判：kthread_common_save 要求 running 态，且自裁后
        // zombie_observe 要读 priv_ctx。pending_signals 的普通读在 task_lock 内，
        // 与 killer 的写互斥（LockDiscipline §五 task_lock 行）。
        if (blocked_task->has_pending(SIGNAL_KILL)) {
            if (!blocked_task->set_zombie())
                panic_with_kurd(context, make_kthreads_set_state_fatal());
            killed = true;
        } else if (!blocked_task->set_blocked()) {
            panic_with_kurd(context, make_kthreads_set_state_fatal());
        }
    }
    if (killed) kill_waiter_on_death(blocked_task);
    scheduler.next_task_with_routine();
    panic_with_kurd(context, make_kthreads_set_state_fatal(),
                    (char*)"scheduler returned after block (blocked task)");
}
ckurd wakeup_thread(uint64_t tid, bool front_insert){
    interrupt_guard g;
    namespace ev = Scheduler::KTHREADS_EVENTS;
    KURD_t success = KURD_t(result_code::SUCCESS, 0, module_code::SCHEDULER,
        Scheduler::KTHREADS, ev::EVENT_CODE_WAKEUP_THREAD,
        level_code::INFO, err_domain::CORE_MODULE);
    KURD_t fail = KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
        Scheduler::KTHREADS, ev::EVENT_CODE_WAKEUP_THREAD,
        level_code::ERROR, err_domain::CORE_MODULE);

    KURD_t kurd;
    task*task_ptr=task_pool::get_by_tid(tid,kurd);
    if(!success_all_kurd(kurd)){
        return kurd_get_raw(kurd);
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
        success.reason=ev::wakeup_thread_results::SUCCESS_REASONS::ALREADY_RUNNING_OR_WAKEUP;
        return kurd_get_raw(success);
    }else if(task_ptr->get_state()==task_state_t::blocked){
        if(task_ptr->on_blockers_queue_bit){
            fail.reason=ev::wakeup_thread_results::FAIL_REASONS::TASK_ON_BLOCK_QUEUE;
            return kurd_get_raw(fail);
        }
        // [FIX-F4 / MS-4] 仍在别核执行（未真正切离本栈）→ 延后唤醒，不 set_ready/入队。
        // 拥有核会在 sched() 交接点补投（见 per_processor_scheduler::sched）。
        if (sched_owner_cpu(task_ptr) >= 0) {
            task_ptr->wake_pending = true;
            task_ptr->wake_pending_rax = task_ptr->priv_ctx.rax;
            success.reason=ev::wakeup_thread_results::SUCCESS_REASONS::ALREADY_RUNNING_OR_WAKEUP;
            return kurd_get_raw(success);
        }
        if (!task_ptr->set_ready())
            panic_with_kurd(make_kthreads_set_state_fatal());
        {
            spinlock_interrupt_about_guard h(target_scheduler->sched_lock);
            kurd=target_scheduler->insert_ready_task(task_ptr, front_insert);
            return kurd_get_raw(kurd);
        }
    }else{
        fail.reason=ev::wakeup_thread_results::FAIL_REASONS::BAD_TASK_STATE;
        return kurd_get_raw(fail);
    }
}
// ── 高精度睡眠（调用号 10）──
//
// 到点唤醒回调：由本核时钟 ISR（ktime::timer_tick）在 IF=0、不持任何时钟队列锁
// 的上下文里调用。契约：O(1)、不睡眠、不分配；只按「task_lock → 目标核
// sched_lock」各取一次，两者不嵌套（一次只持一把锁）。
static uint64_t sched_timer_wake_task(void* ctx)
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
            panic_with_kurd(make_kthreads_set_state_fatal(),
                            (char*)"hres timer: set_ready failed on blocked task");
    }

    /* [affinity] 落点按掩码选：本核在掩码内就回本核，否则交给允许的核。 */
    const uint32_t self_cpu   = fast_get_processor_id();
    const uint32_t target_cpu = task_pick_cpu(w, w->belonged_processor_id, self_cpu);
    per_processor_scheduler* target = get_other_scheduler(target_cpu);
    {
        spinlock_interrupt_about_guard g(target->sched_lock);
        KURD_t kurd = target->insert_ready_task(w);
        if (error_kurd(kurd))
            panic_with_kurd(kurd, (char*)"hres timer: insert_ready_task failed");
    }
    /* 目标在别的核时别让它等到下一个 20 ms 兜底 tick。 */
    if (target_cpu != self_cpu) send_resched_ipi(target_cpu);

    return TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
}

/* 把「当前 running 任务」按微秒 deadline 睡下去。调用方必须已经确认：任务
 * 处于 running，且 frame 里的现场就是醒来后要恢复的现场。分流在
 * kthread_common_save 内按 CS.RPL 完成：内核帧 → priv_ctx，用户帧 → uctx。 */
[[noreturn]] static void sleep_hres_commit(task* sleeper_task,
                                           x64_standard_context_v2* frame,
                                           uint64_t us)
{
    per_processor_scheduler* scheduler = get_self_scheduler();
    ktime::per_cpu_timer_base& base = ktime::timer_base();
    bool killed = false;
    {
        spinlock_interrupt_about_guard g(sleeper_task->task_lock);
        kthread_common_save(frame, true, sleeper_task);
        // 自愿点：已被请求斩杀 → 不挂定时器、不进入 blocked，直接自裁
        // （kthread_kill_draft §5.1）。命中时下面一串「入队/挂表/事件记账」
        // 全部跳过，否则 zombie 会带着 on_blockers_queue_bit / timer_node
        // 的脏状态被回收。
        if (sleeper_task->has_pending(SIGNAL_KILL)) {
            if (!sleeper_task->set_zombie())
                panic_with_kurd(frame, make_kthreads_set_state_fatal());
            killed = true;
        } else {
            ktime::timer_node& n = sleeper_task->timer_node;
            n.ddline_us = ktime::get_microsecond_stamp() + us;
            n.seq       = base.next_seq();
            n.func      = &sched_timer_wake_task;
            n.ctx       = sleeper_task;
            n.kind      = ktime::node_kind::wake_task;
            // 属主核：本任务节点是**直接 insert** 的，不经过 timer_register，
            // 必须在这里自己盖戳。timer_cancel_sync 靠它判断「同核直摘 / 跨核
            // returnable IPI」；漏写会退化成「都以为是 cpu0」，去错误的红黑树
            // 里 erase → 树损坏（2026-12-10，组终止主动唤醒暴露）。
            n.owner_cpu = (uint8_t)fast_get_processor_id();
            n.next_due  = nullptr;
            if (!sleeper_task->set_blocked())
                panic_with_kurd(frame, make_kthreads_set_state_fatal());
            sleeper_task->on_blockers_queue_bit = true;
            sleeper_task->task_event_shift(task::event_type_t::sleep);
            /* 先置 blocked 再入队：否则 ISR 可能先摘走节点、而任务还没进入 blocked。 */
            if (!base.insert(n))
                panic_v2(frame, "hres sleep: duplicate timer node (task already queued)");
        }
    }
    /* 队首可能因这次插入变早 —— 立刻判一次是否需要重武装。
     * 命中斩杀时根本没插节点，重武装没有意义，跳过。 */
    if (!killed)
        base.arm_if_needed(ktime::get_microsecond_stamp());
    else
        kill_waiter_on_death(sleeper_task);

    scheduler->next_task_with_routine();
    panic_with_kurd(frame, make_kthreads_set_state_fatal(),
                    (char*)"scheduler returned after hres sleep (blocked task)");
}

[[noreturn]] void kthread_sleep_hres_cppenter(x64_standard_context_v2*context)
{
    task* sleeper_task = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    sleep_hres_commit(sleeper_task, context, context->rdi);
}

/* v0.0.0.1 class-2 用户睡眠：与 kthread_sleep_hres 同一条 deadline 队列，
 * 区别只在「保存到哪」—— 用户帧进 uctx，醒来由 sched() 按 choose==u_ctx
 * 直接 iret 回 ring3，不经过本函数的返回路径。 */
void user_task_sleep_hres(task* t, x64_standard_context_v2* frame, uint64_t us)
{
    sleep_hres_commit(t, frame, us);
}

// ── 指针版 block_if_equal（调用号 7，唯一的阻塞入口）──────────────────
// arg0 直接是等待队列本体（Ktemplats::locked_list<task*>*）：无全局容器、
// 无 bq_id_t 查表、无 container_lock 读锁 + rb_map::find。
//
// 契约：
//   1. 第 4 参 = task::event_type_t wait_type（走 rcx 进帧，见 yield.asm 桩注释），
//      直接记进任务的事件桶；不再有「从队列对象读事件类型」这条间接路径。
//   2. 无超时兜底（2026-11-06 决策，第 4 跳彻底删除 sweeper）：
//      丢唤醒 = 任务永久挂起，防线整体移交 CI。本原语没有第二道保险，
//      所以「判谓词 + 入队」必须与唤醒侧严格互斥（见 util/locked_list.h 头注）。
//   3. 返回值整字赋值、不做位运算。契约只有两个值：
//      0 = 谓词已翻、没等；1 = 阻塞后被唤醒。
static void block_if_equal_commit(x64_standard_context_v2 *context,
                                  Ktemplats::locked_list<task*>* q,
                                  uint64_t* check_address,
                                  uint64_t block_token,
                                  task::event_type_t wait_type,
                                  uint8_t wait_kind)
{
    per_processor_scheduler* scheduler = get_self_scheduler();
    task* blocked_task = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    if (q == nullptr) {
        // 队列指针由调用方给出：null = 调用方编程错误（队列必须先于等待者
        // 存在）。继续跑会把错误吞成「谓词命中、没等」的假成功。
        panic_v2(context, "block_if_equal: null wait queue");
    }

    bool should_block = false;
    bool killed = false;
    {
        // 判谓词与入队必须在同一个 q->lock 临界区内（见 util/locked_list.h 头注）：
        // 唤醒侧「锁内 bq_pop_all → 出锁 bq_flush_pending」与本段互斥，
        // 因此不存在「读到旧 token 且没被 pop 到」的丢唤醒窗口。
        spinlock_interrupt_about_guard g(q->lock);
        if (*check_address == block_token) {
            context->rax = 1;   // 返回值：1 = 已阻塞（醒来时由唤醒者覆写为 1）
            spinlock_interrupt_about_guard h(blocked_task->task_lock);
            kthread_common_save(context, true, blocked_task);
            // 自愿点：已被请求斩杀 → 不入队，直接自裁（kthread_kill_draft §5.1）。
            // 命中时绝不能 push 进 q：唤醒侧会 flush 到 zombie → set_ready panic。
            if (blocked_task->has_pending(SIGNAL_KILL)) {
                if (!blocked_task->set_zombie())
                    panic_with_kurd(context, make_kthreads_set_state_fatal());
                killed = true;
            } else {
                if (!blocked_task->set_blocked())
                    panic_with_kurd(context, make_kthreads_set_state_fatal());
                blocked_task->task_event_shift(wait_type);
                blocked_task->on_blockers_queue_bit = true;
                blocked_task->wait_kind = wait_kind;
                // 阻塞在等待队列上的任务不挂 deadline 队列，也不需要任何时间戳字段：
                // 它们只由唤醒者 pop + flush 叫醒（本原语无超时兜底）。
                if (!q->inner.push_back(blocked_task)) {
                    // 节点分配失败 = 任务已 blocked 却没进队：没有任何路径会来唤它，
                    // 而本原语无超时兜底 → 静默返回就是永久挂起，必须就地炸。
                    panic_v2(context, "block_if_equal: waiter node alloc failed");
                }
                should_block = true;
            }
        } else {
            // 谓词已翻（要等的东西已经到了）→ 不阻塞，整字清零返回。
            // 不能做位掩码：rax 进本函数时是调用号 7（0b111），清 bit0 会把
            // 「没等」返回成 3。旧句柄版正是踩了这个坑（res=6 被 NVMe 读成超时），
            // 历史现场见 Docs/Sched/block_if_equal_pointer_draft.md。
            context->rax = 0;
        }
    }
    if (killed) {
        // 两把锁都已释放，出锁再切走。
        kill_waiter_on_death(blocked_task);
        scheduler->next_task_with_routine();
        panic_with_kurd(context, make_kthreads_set_state_fatal(),
                        (char*)"scheduler returned after kill (zombie task)");
    }
    if (should_block) {
        scheduler->next_task_with_routine();
    }
}

void block_if_equal_cppenter(x64_standard_context_v2 *context)
{
    block_if_equal_commit(context,
                          (Ktemplats::locked_list<task*>*)context->rdi,
                          (uint64_t*)context->rsi,
                          context->rdx,
                          (task::event_type_t)context->rcx,
                          (uint8_t)sync_wait_kind_t::wait_generic);
}

// 调用号 8：与 7 同一段入队临界区，额外写入第 5 参等待标签。
// 标签只允许 none/generic/reader/writer；非法值属于调用方编程错误。
void block_if_equal_tagged_cppenter(x64_standard_context_v2 *context)
{
    const uint64_t kind = context->r8;
    if (kind > (uint64_t)sync_wait_kind_t::wait_writer)
        panic_v2(context, "block_if_equal_tagged: illegal wait_kind=%llu",
                 (unsigned long long)kind);
    block_if_equal_commit(context,
                          (Ktemplats::locked_list<task*>*)context->rdi,
                          (uint64_t*)context->rsi,
                          context->rdx,
                          (task::event_type_t)context->rcx,
                          (uint8_t)kind);
}

// ── 单槽版 block_if_equal（调用号 9）────────────────────────────────────
// 与 7 号只差「等待者放在哪里」：7 号挂进 locked_list（链表 + 队列自带锁），
// 9 号交给调用方「每 (对象, 槽号) 一格」的 task* 单槽，并用调用方提供的锁
// 让「判谓词 + 落槽」与唤醒侧互斥。不分配节点、不建表、不新增第二把锁。
//
// 契约（其余逐条与 7 号相同）：
//   1. lk 必须就是唤醒侧翻谓词、取槽时持有的那把锁——两侧不同锁即丢唤醒。
//   2. 落槽前槽位非空 = 同一槽出现第二个等待者（槽位复用 / 记账错误）：
//      后到者会被覆盖成永久挂起（本原语无超时兜底），故就地炸。
//   3. 返回值只有 0（谓词已翻、没等）/ 1（阻塞后被唤醒），与 7 号同义。
static void block_if_equal_slot_commit(x64_standard_context_v2 *context,
                                       spinlock_cpp_t* lk,
                                       task** slot,
                                       uint64_t* check_address,
                                       uint64_t block_token,
                                       task::event_type_t wait_type)
{
    per_processor_scheduler* scheduler = get_self_scheduler();
    task* blocked_task = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    if (lk == nullptr || slot == nullptr || check_address == nullptr)
        panic_v2(context, "block_if_equal_slot: null lock/slot/predicate");

    bool should_block = false;
    bool killed = false;
    {
        // 「读谓词 → set_blocked → 落槽」同一临界区（与 7 号同一纪律）：
        // 唤醒侧「锁内取槽 → 出锁 bq_flush_pending」与之互斥，
        // 因此不存在「读到旧哨兵且没被唤醒者看见」的丢唤醒窗口。
        spinlock_interrupt_about_guard g(*lk);
        if (*check_address == block_token) {
            if (*slot != nullptr)
                panic_v2(context, "block_if_equal_slot: waiter slot already occupied");
            context->rax = 1;   // 返回值：醒来时由唤醒者覆写为 1
            {
                spinlock_interrupt_about_guard h(blocked_task->task_lock);
                kthread_common_save(context, true, blocked_task);
                // 自愿点：已被请求斩杀 → 不落槽、不进入 blocked，直接自裁
                // （kthread_kill_draft §5.1）。命中时绝不能把 zombie 写进槽：
                // 唤醒侧 flush zombie → set_ready panic。
                if (blocked_task->has_pending(SIGNAL_KILL)) {
                    if (!blocked_task->set_zombie())
                        panic_with_kurd(context, make_kthreads_set_state_fatal());
                    killed = true;
                } else {
                    if (!blocked_task->set_blocked())
                        panic_with_kurd(context, make_kthreads_set_state_fatal());
                    blocked_task->task_event_shift(wait_type);
                    blocked_task->on_blockers_queue_bit = true;
                    blocked_task->wait_kind = (uint8_t)sync_wait_kind_t::wait_generic;
                }
            }
            if (!killed) {
                *slot = blocked_task;
                should_block = true;
            }
        } else {
            context->rax = 0;   // 谓词已翻：整字清零返回（同 7 号，不做位掩码）
        }
    }
    if (killed) {
        // 已出 lk 与 task_lock，出锁再切走。
        kill_waiter_on_death(blocked_task);
        scheduler->next_task_with_routine();
        panic_with_kurd(context, make_kthreads_set_state_fatal(),
                        (char*)"scheduler returned after kill (zombie task)");
    }
    if (should_block) {
        scheduler->next_task_with_routine();
    }
}

void block_if_equal_slot_cppenter(x64_standard_context_v2 *context)
{
    block_if_equal_slot_commit(context,
                               (spinlock_cpp_t*)context->rdi,
                               (task**)context->rsi,
                               (uint64_t*)context->rdx,
                               context->rcx,
                               (task::event_type_t)context->r8);
}

/* 等待目标 task 变 zombie（调用号 11，terminate 草案 §7.4）。
 * 返回通过 context->rax 交还：0 = 登记后阻塞、被死亡唤醒；1 = 已死；2 = busy。 */
static void wait_task_dead_commit(x64_standard_context_v2* context, task* target)
{
    per_processor_scheduler* scheduler = get_self_scheduler();
    task* self = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    if (target == nullptr)
        panic_v2(context, "wait_task_dead: null target");
    if (target == self)
        panic_v2(context, "wait_task_dead: self target tid=%llu",
                 (unsigned long long)self->get_tid());

    /* 先立反指再登记：victim 的 notify 只会在登记成功后看到本指针，
     * 因此两个写者（本地 / victim 清空）在时间上串行。登记失败要撤回。 */
    self->waiting_on = target;
    const kill_wait_reg r = kill_waiter_register(target, self);
    if (r == kill_wait_reg::already_dead) {
        self->waiting_on = nullptr;
        context->rax = 1;
        return;
    }
    if (r == kill_wait_reg::busy) {
        self->waiting_on = nullptr;
        context->rax = 2;
        return;
    }

    context->rax = 0;   // 醒来后的返回值 = 0（已等到）
    bool killed = false;
    {
        spinlock_interrupt_about_guard g(self->task_lock);
        kthread_common_save(context, true, self);
        // 自愿点：已被请求斩杀 → 不入 blocked，直接自裁（同其它阻塞原语）。
        if (self->has_pending(SIGNAL_KILL)) {
            if (!self->set_zombie())
                panic_with_kurd(context, make_kthreads_set_state_fatal());
            killed = true;
        } else {
            if (!self->set_blocked())
                panic_with_kurd(context, make_kthreads_set_state_fatal());
            self->task_event_shift(task::event_type_t::wait_other);
        }
    }
    if (killed) kill_waiter_on_death(self);

    scheduler->next_task_with_routine();
    panic_with_kurd(context, make_kthreads_set_state_fatal(),
                    (char*)"scheduler returned after wait_task_dead (blocked task)");
}

void kthread_call_cpp_enter(x64_standard_context_v2 *frame)
{
    switch(frame->rax){
        case kthread_call_num::exit:
        {
            kthread_exit_cppenter(frame);
            break;
        }
        case kthread_call_num::sleep_hres:
        {
            kthread_sleep_hres_cppenter(frame);
            break;
        }
        case kthread_call_num::yield:
        {
            kthread_yield_true_enter(frame);
            break;
        }
        case kthread_call_num::block:
        {
            kthread_self_blocked_cppenter(frame);
            break;
        }
        case kthread_call_num::block_if_equal:
        {
            block_if_equal_cppenter(frame);
            break;
        }
        case kthread_call_num::block_if_equal_tagged:
        {
            block_if_equal_tagged_cppenter(frame);
            break;
        }
        case kthread_call_num::block_if_equal_slot:
        {
            block_if_equal_slot_cppenter(frame);
            break;
        }
        case kthread_call_num::wait_task_dead:
        {
            wait_task_dead_commit(frame, (task*)frame->rdi);
            break;
        }
        default:
        {
            // 坏调用号以前静默 iret 返回，调用方会以为成功；ABI 扩展后必须显式炸。
            panic_v2(frame, "unknown kthread call number rax=0x%llx",
                     (unsigned long long)frame->rax);
        }
    }
}
ckurd kthread_init(task *t, kthread_creating_package *p)
{
    namespace ifr = Scheduler::KTHREADS_EVENTS::kthread_init_results::FAIL_REASONS;
    // 身份闸：unset 拒绝启动，且必须在栈分配之前——拒绝后不留已分配未回收的栈。
    if (t->task_class == task::task_class_t::unset) {
        KURD_t k = KURD_t(result_code::FAIL, ifr::TASK_CLASS_UNSET,
                          module_code::SCHEDULER, Scheduler::KTHREADS,
                          Scheduler::KTHREADS_EVENTS::EVENT_CODE_KTHREAD_INIT,
                          level_code::ERROR, err_domain::CORE_MODULE);
        return kurd_get_raw(k);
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
    KURD_t kurd;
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
        t->priv_stack_base = stack_alloc(&kurd, DEFAULT_PRIVSTACK_PGS_COUNT, stack_name);
        if (error_kurd(kurd)) return kurd_get_raw(kurd);
        t->priv_stack_pages = DEFAULT_PRIVSTACK_PGS_COUNT;
    }
    t->priv_ctx.core_ctx.idtctx.iret.rsp = t->priv_stack_base + (t->priv_stack_pages << 12) - 64;
    t->priv_ctx.core_ctx.idtctx.iret.rip = (uint64_t)&allkthread_true_enter;
    t->choose = task::ctx_choose::priv;
    return ckurd();
}

uint64_t creat_kthread(kthread_creating_package *p,KURD_t*kurd)
{
    namespace ev = Scheduler::KTHREADS_EVENTS;
    namespace fr = ev::task_launch_results::FAIL_REASONS;

    // [affinity] 掩码本身先校验：只有 [0, logical_processor_count) 位有意义。
    // 高位为 1 会两种坏结果——被静默裁掉（用户以为绑了）或让 pick_cpu 选中不存在的核；
    // 因此直接拒绝，不分配任务。affinity==0（随波逐流）永远合法。
    if (p->affinity & ~scheduler_valid_cpu_mask()) {
        *kurd = KURD_t(result_code::FAIL, fr::AFFINITY_MASK_INVALID,
                       module_code::SCHEDULER, Scheduler::KTHREADS,
                       ev::EVENT_CODE_TASK_LAUNCH,
                       level_code::ERROR, err_domain::CORE_MODULE);
        return INVALID_TID;
    }

    // [launch] 策略位同样先校验：未定义位一律拒绝，不静默裁掉（拼错的策略位
    // 若被忽略，调用方会以为"立刻启动"已生效，实际回到默认只入队）。
    if (p->launch_flags & ~Scheduler::LAUNCH_PREEMPT) {
        *kurd = KURD_t(result_code::FAIL, fr::LAUNCH_FLAGS_INVALID,
                       module_code::SCHEDULER, Scheduler::KTHREADS,
                       ev::EVENT_CODE_TASK_LAUNCH,
                       level_code::ERROR, err_domain::CORE_MODULE);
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
    ckurd kp=kthread_init(t,p);
    *kurd=raw_analyze(kp);
    if(error_kurd(*kurd))return INVALID_TID;
    *kurd=task_launch(t,p->launch_pid,
                      (p->launch_flags & Scheduler::LAUNCH_PREEMPT) != 0);
    return tid;
}
ckurd release_kthread(uint64_t tid)
{
    namespace ev = Scheduler::KTHREADS_EVENTS;
    KURD_t success = KURD_t(result_code::SUCCESS, 0, module_code::SCHEDULER,
        Scheduler::KTHREADS, ev::EVENT_CODE_RELEASE_KTHREAD,
        level_code::INFO, err_domain::CORE_MODULE);
    KURD_t fail = KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
        Scheduler::KTHREADS, ev::EVENT_CODE_RELEASE_KTHREAD,
        level_code::ERROR, err_domain::CORE_MODULE);

    KURD_t k;
    task*t=task_pool::get_by_tid(tid,k);
    if(t==nullptr){
        return kurd_get_raw(k);
    }
    if(t->get_state()!=task_state_t::zombie){
        fail.reason = ev::release_kthread_results::FAIL_REASONS::TASK_NOT_ZOMBIE;
        return kurd_get_raw(fail);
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
        fail.reason = ev::release_kthread_results::FAIL_REASONS::TASK_STILL_ON_CPU;
        return kurd_get_raw(fail);
    }
    k=__wrapped_pgs_vfree((void*)t->priv_stack_base,t->priv_stack_pages);
    if(error_kurd(k))return kurd_get_raw(k);
    task_pool::release(tid);
    return kurd_get_raw(success);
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
