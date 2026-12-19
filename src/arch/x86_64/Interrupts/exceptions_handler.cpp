#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "log/printk.h"
#include "util/OS_utils.h"
#include "panic.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/cpuid_intel.h"
#include "debug/wraith_probe.h"   // WRAITH 首爆取证：异常帧自证 + 留证环
#include "boot/panic_v2.h"        // panic_gate()：SMP panic 公共门闩
#include "Scheduler/task.h"       // task / u_ctx_t：用户 fault 现场只读取 pid
#include "Scheduler/process.h"    // process::pid（u_ctx->proc 反指）
#include "user/syscall.h"         // user_syscall_dispatch：int 227 直接系统调用
#include "arch/x86_64/Interrupt_system/user_fault.h"
#include "Scheduler/fpu_switch.h"                     // #NM 懒分配：#NM 路由用

#include "arch/x86_64/Interrupt_system/exc_stats.h"   // 每 CPU 异常计数 / 斩杀现场
#include "Scheduler/per_processor_scheduler.h"        // next_task_with_routine
#include "util/lock.h"                                // task_lock 守卫

#include "Scheduler/kthread_abi.h"                    // save_user_frame_to_uctx
#include "ummu/process_vm_table.h"                    // find_by_vaddr / vm->lock
#include "user/user_obs.h"                            // ring3 #PF 观测账本
#include "arch/x86_64/Interrupt_system/loacl_processor.h" // K_cs_idx / K_ds_ss_idx

// 懒 #PF upcall 的降落地（arch/x86_64/Interrupts/ummu_fault_entry.asm）
extern "C" char ummu_fault_entry_stub;

// ════════════════════════════════════════════════════════════════════════
// 用户态（ring3）异常策略 —— v0.0.0.2：留证 + 标死 task + 调度走
//
// v0.0.0 是「留证 + panic」，理由是当时没有安全的 kill 路径。v0.0.0.2 把
// 终止策略换掉，留证部分原样保留：
//   · 用户态异常 = 这个进程的失败，不是内核 bug，不应该停掉整机；
//   · 只要 CS.RPL==3，故障现场在用户 AS、故障 task 在 ring3 时没有持任何
//     内核锁，也没有半截的内核调用帧要恢复 —— 与 kthread exit 的处境同构；
//   · 所以可以安全地 set_zombie + next_task_with_routine()：放弃当前
//     TSS.rsp0 / IST 上的异常帧，由调度器从下一个任务的 uctx/priv_ctx iret。
//     之后由收尸者 release_user_process 拆 AS / 映射 / 内核栈。
//
// 仍然 panic 的两类（不是「用户程序的失败」）：
//   · #DF（Double Fault）：帧已不可信，继续跑就是拿损坏现场赌；
//   · 内核态（RPL==0）异常：真正的主人 bug。
// 用户态 #MC 也走斩杀：在模拟器语境里它是「这个 vCPU 上的进程吃到硬件错误」，
// 杀掉进程比停整机更符合 v0.0.0.2 的目标；真机语义要另开一笔重新评估。
//
// 计数器：每个架构异常向量在入口处先记账（excstats::count），所以
// excstat 命令看到的是「硬件确实发生过」的独立证据，不依赖日志是否被读。
// ════════════════════════════════════════════════════════════════════════ */

// tag       : 留证标签（PF-user / GP-user / DE-user / ...）
// vec       : 向量号（日志与遗言都要，方便与 IDT/FRED 表对照）
// errcode   : 硬件压入的错误码。无错误码向量一律传 0：IDT 无错误码帧在该
//             槽位是 asm 的 8 字节 filler（栈残值），FRED 无错误码事件该位
//             也无语义 —— 都不能当 errcode 打印。
// cr2_valid : 仅 #PF 为 true；false 时 cr2 打印为 ~0ULL（无 CR2 语义）
static void double_fault_handler(x64_standard_context_v2* frame,uint64_t errcode){
    excstats::count(x86_exceptions::DOUBLE_FAULT, (IDT_CS(frame) & 0x3) == 0x3);
    panic_v2(frame, "kernel_context cause #DF(Double Fault)");
}

/* ── ring3 #PF 分类：只看 errcode + VMA 权限 / 绑定宿主类别，不读 PTE ──
 * 返回非空 = 立刻终止的留证 tag；返回 nullptr = 可进 priv shadow（懒 #PF）。
 * S3b：P==1 && W==1 仅在 VMA 可写且绑定 host 是 CONTENT_PRIVATE_FILE 时放行
 * 到 handler（由 handler 验证 BORROWED alias 后做写时 CoW）；其余 present
 * fault（RSVD / 只读写 / 取指 / 保护位 / 非 private 宿主写）仍立即终止，
 * 留证 tag 维持原口径。 */
static const char* classify_ring3_pf(uint64_t errcode, const pgaccess& prot,
                                     bool bound, bool private_host)
{
    const bool present = (errcode & (1ull << 0)) != 0;   // P
    const bool write   = (errcode & (1ull << 1)) != 0;   // W/R
    const bool rsvd    = (errcode & (1ull << 3)) != 0;   // RSVD
    const bool ifetch  = (errcode & (1ull << 4)) != 0;   // I/D

    if (present) {
        if (rsvd) return "PF-rsvd";                      // 优先于其余 present 分类
        if (write) {
            if (!prot.is_writeable) return "PF-wronly";
            if (bound && private_host) return nullptr;   // S3b：私有文件写时 CoW
            return "PF-cow";
        }
        if (ifetch) return "PF-ifetch";
        return "PF-prot";
    }

    // P==0：VMA 完全无访问权 → 根本不该有绑定；无绑定 → 没东西可补。
    if (!prot.is_readable && !prot.is_writeable && !prot.is_executable)
        return "PF-prot-none";
    if (!bound) return "PF-unbound";
    return nullptr;
}

/* 三振 tick：同 (vaddr,rip) 连续缺页累加，故障键一变就归零。
 * 返回 true = 已超过 3 次 → 判定该 VMA 补不上，走终止。 */
static bool pf_retry_tick(task* t, uint64_t cr2, uint64_t rip)
{
    if (t->pf_retry_vaddr == cr2 && t->pf_retry_rip == rip) {
        ++t->pf_retry;
    } else {
        t->pf_retry_vaddr = cr2;
        t->pf_retry_rip = rip;
        t->pf_retry = 1;
    }
    return t->pf_retry > 3;
}

/* 读锁内取出的 VMA 只读快照：出锁后不再解引用 interval 的可变成员。 */
struct pf_vma_snapshot {
    ummu_interval_t* iv = nullptr;   // 命中的 VMA；nullptr = 无 VMA / 无 fault 回调
    ummu_fault_fn    fault = nullptr;
    pgaccess         prot{};
    bool             bound = false;  // cr2 落在某个 proxy binding 窗口内
    bool             private_host = false;  // 绑定 host 是 CONTENT_PRIVATE_FILE
};

static void page_fault_handler(x64_standard_context_v2* frame,uint64_t errcode,vaddr_t liner_addr){
    excstats::count(x86_exceptions::PAGE_FAULT, (IDT_CS(frame) & 0x3) == 0x3);
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态 #PF：先尝试懒 #PF（能补的映射补上 → 返回重试）；
        // 分类为不可补 / 三振 / 归属链不完整时，才回退到 v0.0.0.2 的
        // 留证 + 标死 task 兜底（user_fault_kill 原样保留）。
        const uint64_t cr2 = (uint64_t)liner_addr;

        // 与 user_fault_kill 同一条自证：GS 槽 → task → uctx → proc → vm。
        // 任一级缺失/野指针 = 没有可托付的用户现场，直接走斩杀兜底。
        const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
        task* t = nullptr;
        if (t_raw != 0 && wraith::kernel_va_ok((const void*)t_raw))
            t = (task*)t_raw;

        process* p = (t != nullptr && t->uctx != nullptr) ? t->uctx->proc : nullptr;
        process_vm_table* vm = (p != nullptr) ? p->vm : nullptr;

        /* 观测：进入 ring3 #PF 就计数（无论后面是补页还是斩杀）。
         * resolved / killed 分别在两个 terminal 里结算。 */
        obs_note_pf(t);

        if (t == nullptr || p == nullptr || vm == nullptr ||
            vm->address_space == nullptr ||
            t->priv_stack_base == 0 || t->priv_stack_pages == 0) {
            obs_note_pf_killed(t);
            user_fault_kill("PF-user", x86_exceptions::PAGE_FAULT,
                            frame, errcode, cr2, true);
        }

        // 先把用户现场冻结进 uctx：priv shadow 只从 uctx 读，不再碰异常帧。
        save_user_frame_to_uctx(t, frame);

        // 读锁只覆盖 find_vaddr / find_binding；快照取出即释放。
        // 绝不在持锁状态下调用任何 noreturn 路径（kill/atomic_load）。
        pf_vma_snapshot snap;
        {
            spinrwlock_interrupt_about_read_guard g(vm->lock);
            ummu_interval_t* iv = vm->find_by_vaddr(cr2);
            if (iv != nullptr && iv->fault != nullptr) {
                snap.iv    = iv;
                snap.fault = iv->fault;
                snap.prot  = iv->prot;
                binding_t* b = iv->find_binding(cr2);
                snap.bound = (b != nullptr);
                snap.private_host = (b != nullptr && b->host != nullptr &&
                                     b->host->klass == CONTENT_PRIVATE_FILE);
            }
        }

        if (snap.iv == nullptr) {
            // 无 VMA，或 VMA 声明「本区间不可缺页」→ 没有可调用的 handler。
            obs_note_pf_killed(t);
            user_fault_kill("PF-user", x86_exceptions::PAGE_FAULT,
                            frame, errcode, cr2, true);
        }

        const char* tag = classify_ring3_pf(errcode, snap.prot, snap.bound,
                                            snap.private_host);
        if (tag != nullptr) {
            obs_note_pf_killed(t);
            user_fault_kill(tag, x86_exceptions::PAGE_FAULT,
                            frame, errcode, cr2, true);
        }

        if (pf_retry_tick(t, cr2, IDT_RIP(frame))) {
            obs_note_pf_killed(t);
            user_fault_kill("PF-retry", x86_exceptions::PAGE_FAULT,
                            frame, errcode, cr2, true);
        }

        // ── 进入 priv shadow（RSP0 → priv_stack，iret 落到 asm 胶水）──
        if (t->fault_depth++ != 0) {
            panic_v2(frame,
                     "nested #PF in priv shadow (tid=%llx cr2=%llx rip=%llx)",
                     (unsigned long long)t->get_tid(),
                     (unsigned long long)cr2,
                     (unsigned long long)IDT_RIP(frame));
        }

        __builtin_memset(&t->pf_ctx, 0, sizeof t->pf_ctx);
        t->pf_ctx.vaddr    = cr2;
        t->pf_ctx.errcode  = errcode;
        t->pf_ctx.t        = t;
        t->pf_ctx.p        = p;
        t->pf_ctx.vm       = vm;
        t->pf_ctx.as       = vm->address_space;
        t->pf_ctx.interval = snap.iv;

        __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx);
        t->priv_ctx.rdi = (uint64_t)&t->pf_ctx;                 // 第 1 参：现场 + 归属链
        t->priv_ctx.rsi = (uint64_t)snap.fault;                 // 第 2 参：VMA handler
        t->priv_ctx.core_ctx.idtctx.iret.rip =
            (uint64_t)&ummu_fault_entry_stub;
        // 栈顶向下留 64 字节红区外的余量，asm 胶水还会压 rbp。
        t->priv_ctx.core_ctx.idtctx.iret.rsp =
            t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 64;
        t->priv_ctx.core_ctx.idtctx.iret.cs = (uint64_t)(K_cs_idx << 3);
        t->priv_ctx.core_ctx.idtctx.iret.ss = (uint64_t)(K_ds_ss_idx << 3);
        t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;

        asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
        t->choose = task::ctx_choose::priv;
        t->atomic_load();   // 不返回；priv 分支 iret 到 ummu_fault_entry_stub

        panic_v2(frame,
                 "priv shadow atomic_load returned (tid=%llx cr2=%llx)",
                 (unsigned long long)t->get_tid(), (unsigned long long)cr2);
    } else {
        // 内核态 panic；或 CS 低位【既非 0 也非 3】= 异常帧已被踩坏。
        // 原实现后者两个分支都不进 → 静默 iretq 回野帧（报告 w22：首爆 #PF 被吞的放大器）。
        // 现改为：先向中断黑匣子落证，再 panic（把「静默损坏」升级为「首爆即留证」）。
        wraith::log_exc_frame(lo == 0x0 ? "PF-kern" : "PF-CS-CLOBBERED",
                              frame, errcode, (uint64_t)liner_addr);
        char* msg = (char*)(lo == 0x0
            ? "kernel_context cause #PF(Page Fault)"
            : "kernel_context cause #PF(Page Fault) [FRAME-CLOBBERED: cs&3 not 0/3]");
        panic_v2(frame, msg);
    }
}

static void general_protection_handler(x64_standard_context_v2* frame,uint64_t errcode){
    excstats::count(x86_exceptions::GENERAL_PROTECTION_FAULT, (IDT_CS(frame) & 0x3) == 0x3);
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态 #GP：无「可修复的段/权限例外」语义，留证 + 斩杀。
        // 典型来源：ring3 执行特权指令（如 wbinvd / cli / hlt），errcode=0。
        user_fault_kill("GP-user", x86_exceptions::GENERAL_PROTECTION_FAULT,
                             frame, errcode, 0, false);
    } else {
        // 内核态 panic；或 CS 低位非 0/3（帧被踩）。同 #PF：先落证再 panic。
        // 报告 w22：#GP e=9d50 是「iretq 装野 CS」的次生伤——把次生现场也留证。
        wraith::log_exc_frame(lo == 0x0 ? "GP-kern" : "GP-CS-CLOBBERED",
                              frame, errcode, 0);
        char* msg = (char*)(lo == 0x0
            ? "kernel_context cause #GP(General Protection)"
            : "kernel_context cause #GP(General Protection) [FRAME-CLOBBERED: cs&3 not 0/3]");
        panic_v2(frame, msg);
    }
}

static void invalid_tss_handler(x64_standard_context_v2* frame,uint64_t errcode){
    excstats::count(x86_exceptions::INVALID_TSS, (IDT_CS(frame) & 0x3) == 0x3);
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态 #TS：v0.0.0 没有合法的用户态 TSS 例外，留证 + 终止。
        // （注意：内核态分支保持原样，含既有的 pr_fatal + panic_v2。）
        user_fault_kill("TS-user", x86_exceptions::INVALID_TSS,
                             frame, errcode, 0, false);
    } else {
        // 内核态 panic；或 CS 低位非 0/3（帧被踩）。先落证再 panic。
        wraith::log_exc_frame(lo == 0x0 ? "TS-kern" : "TS-CS-CLOBBERED",
                              frame, errcode, 0);
        pr_fatal("[PANIC] Invalid TSS (#TS), errcode: %llu\n", (unsigned long long)errcode);
        panic_v2(frame, "kernel_context cause #TS(Invalid TSS)");
    }
}

void div_by_zero_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::DIVIDE_ERROR, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #DE：直接留证 + 终止（无错误码）。
        user_fault_kill("DE-user", x86_exceptions::DIVIDE_ERROR,
                             frame, 0, 0, false);
    }else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态,panic
        panic_v2(frame, "kernel_context cause #DE");
    }
}

void debug_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::DEBUG, (IDT_CS(frame) & 0x3) == 0x3);
    // #DB（硬件断点/单步）：原实现全空 = 静默 iretq。
    // 用户态出现 #DB 且 v0.0.0 没有 ptrace 语义，一律留证 + 终止；
    // 内核态路径保持原行为（空），不在此处扩大改动面。
    if((IDT_CS(frame) & 0x3) == 0x3){
        user_fault_kill("DB-user", x86_exceptions::DEBUG,
                             frame, 0, 0, false);
    }
}

void nmi_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::NMI, (IDT_CS(frame) & 0x3) == 0x3);
    pr_info("NMI listening\n");
}

void breakpoint_cpp_enter(x64_standard_context_v2 *frame)
{
    const bool bp_from_user = (IDT_CS(frame) & 0x3) == 0x3;
    excstats::count(x86_exceptions::BREAKPOINT, bp_from_user);
    // 用户态 int3：v0.0.0.2 起按「进程级异常」斩杀，而不是把整机 cli/hlt
    // 停掉（旧行为会把一个用户程序的断点变成整机停机）。
    if (bp_from_user) {
        user_fault_kill("BP-user", x86_exceptions::BREAKPOINT,
                        frame, 0, 0, false);
    }
    // 原「魔法断点」outb(0xDB,0x80) 已拆除（2026-09-17）：
    //   该机制依赖打过补丁的 QEMU（ioport80 写 0xDB → vm_stop(DEBUG)），
    //   且 QEMU 侧补丁不随发行包走、易丢；现改为不依赖外部补丁的干净停机。
    //   kernel.elf 异常取证统一改走 #PF/#GP 入口的 FAULT_FREEZE 钩子
    //   （Sysdef_exception_entries.asm，编译期宏 SPDB_FAULT_FREEZE 门控）。
    (void)frame;
    for (;;) { asm volatile("cli; hlt"); }
}

void overflow_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::OVERFLOW, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #OF（INTO / into 指令）：留证 + 终止，不静默回跳。
        user_fault_kill("OF-user", x86_exceptions::OVERFLOW,
                             frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #OF(Overflow)");
    }
}

void invalid_opcode_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::INVALID_OPCODE, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #UD：#UD 的 rip 已指向下一条指令（不是故障指令），
        // 但 v0.0.0 不模拟非法指令，仍按统一策略留证 + 终止。
        user_fault_kill("UD-user", x86_exceptions::INVALID_OPCODE,
                             frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #UD(Invalid Opcode)");
    }
}

extern "C" void double_fault_cpp_enter(x64_errcode_exception_frame *frame)
{
    double_fault_handler((x64_standard_context_v2*)frame, frame->errcode);
}

extern "C" void invalid_tss_cpp_enter(x64_errcode_exception_frame *frame)
{
    invalid_tss_handler((x64_standard_context_v2*)frame, frame->errcode);
}

extern "C" void general_protection_cpp_enter(x64_errcode_exception_frame *frame)
{
    general_protection_handler((x64_standard_context_v2*)frame, frame->errcode);
}

extern "C" void page_fault_cpp_enter(x64_errcode_exception_frame *frame)
{
    vaddr_t linear_addr;
    asm volatile("mov %%cr2, %0" : "=r"(linear_addr));
    page_fault_handler((x64_standard_context_v2*)frame, frame->errcode, linear_addr);
}

extern "C" void user_abi_cpp_enter(x64_standard_context_v2 *frame)
{
    // int 227 直接系统调用入口（DPL=3）。asm 侧已完成 swapgs 与 15 GPR 保存，
    // 这里拿到的是标准帧；dispatcher 把 *frame 存进当前 task 的 uctx 后按
    // rax[63:0]=完整 nr 查 rodata 调用类型表得到 class，再分派，结果写回
    // frame->rax，asm iretq 回用户。
    //
    // M3.0：class 1 SHADOW 的 write 先过影子门（切 priv_stack，IF=1）；
    // 门返回 true 时已接管且永不返回。其余（class 0/2、class 1 非 write）
    // 继续走旧直通路径，由 dispatcher 在 TSS.rsp0 上同步执行。
    if (user_syscall_shadow_try(frame)) return;
    (void)user_syscall_dispatch(frame);
}

void machine_check_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::MACHINE_CHECK, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #MC：原实现静默回跳。硬件不可恢复错误，至少留证再终止。
        user_fault_kill("MC-user", x86_exceptions::MACHINE_CHECK,
                        frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #MC(Machine Check)");
    }
}

void simd_floating_point_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #XM：原实现静默回跳。v0.0.0 无「屏蔽异常位后重试」语义，
        // 按统一策略留证 + 终止。
        user_fault_kill("XM-user", x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION,
                             frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #XM(SIMD Floating Point)");
    }
}

// ── #NM(7)：Device Not Available ────────────────────────────────────────
// CR0.TS=1 时执行任何 x87/SSE/AVX 指令都会到这里。
//   · ring3：这是懒加载的常规入口 —— 必要时分配区 + 模板重灌 + XRSTOR + 清 TS，
//     返回后 iretq 重试被中断的原指令；
//   · ring0：内核代码碰了 FPU = I3 绊线命中（设计上内核一根 XMM 都不许碰），
//     panic 留证。
// 本 handler 全程 GPR 代码：不能自己触发第二次 #NM。
extern "C" void device_not_available_cpp_enter(x64_standard_context_v2 *frame)
{
    const bool from_user = (IDT_CS(frame) & 0x3) == 0x3;
    excstats::count(x86_exceptions::DEVICE_NOT_AVAILABLE, from_user);

    if (from_user) {
        // 与 #PF 同一条归属链自证：GS 槽 → task。不可信指针不托付。
        const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
        task* t = nullptr;
        if (t_raw != 0 && wraith::kernel_va_ok((const void*)t_raw))
            t = (task*)t_raw;
        if (t == nullptr)
            panic_v2(frame, "[fpu] #NM from ring3 without a valid running task");

        if (fpu::nm_restore(t)) return;   // TS=0 已就绪 → 硬件重试原指令

        // 分配失败（R6）：内存问题不该停整机 —— 按用户异常斩杀并留证。
        user_fault_kill("NM-user", x86_exceptions::DEVICE_NOT_AVAILABLE,
                        frame, 0, 0, false);
    }

    panic_v2(frame, "kernel_context cause #NM(Device Not Available)");
}

// ── #MF(16)：x87 FPU Error ──────────────────────────────────────────────
// x87 未屏蔽异常（IM/PM/UM/OM/ZM/DM 任一为 0 且对应标志置位）。0.1.0 无信号
// 投递，ring3 一律斩杀；ring0 是内核自己的数值错误 → panic。
extern "C" void x87_fpu_error_cpp_enter(x64_standard_context_v2 *frame)
{
    const bool from_user = (IDT_CS(frame) & 0x3) == 0x3;
    excstats::count(x86_exceptions::X87_FPU_ERROR, from_user);

    if (from_user) {
        user_fault_kill("MF-user", x86_exceptions::X87_FPU_ERROR,
                        frame, 0, 0, false);
    }
    panic_v2(frame, "kernel_context cause #MF(x87 FPU Error)");
}

void virtualization_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::VIRTUALIZATION_EXCEPTION, (IDT_CS(frame) & 0x3) == 0x3);
    // #VC：原实现全空 = 静默 eretu/iretq。
    // 用户态下 v0.0.0 没有 SEV-ES #VC 处理（也就不可能有合法可返回的 #VC），
    // 至少留证再终止；内核态路径保持原样（空）。
    if((IDT_CS(frame) & 0x3) == 0x3){
        user_fault_kill("VC-user", x86_exceptions::VIRTUALIZATION_EXCEPTION,
                             frame, 0, 0, false);
    }
}

void Control_Protection_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::CONTROL_PROTECTION_EXCEPTION, (IDT_CS(frame) & 0x3) == 0x3);
    // #CP（CET）：原实现全空 = 静默回跳。
    // 用户态下 v0.0.0 没有影子栈语义，留证 + 终止；内核态路径保持原样（空）。
    // 注意：IDT 侧未注册 21 号向量（asm/IDT 初始化不在本 WP 文件所有权内），
    // 本函数目前只在 FRED 路由里可达。
    if((IDT_CS(frame) & 0x3) == 0x3){
        user_fault_kill("CP-user", x86_exceptions::CONTROL_PROTECTION_EXCEPTION,
                             frame, 0, 0, false);
    }
}

void asm_panic_cpp_enter(x64_standard_context_v2 *frame)
{
    panic_v2(frame, "[ASM PANIC] rax=0x%llx", (unsigned long long)frame->rax);
}

void suprious_interrupt_cpp_enter(x64_standard_context_v2 *frame)
{
    pr_warn("[suprious_interrupt_cpp_enter] fake interrupt detected on processor %u\n", (uint32_t)fast_get_processor_id());
}

extern void fred_vec_demux_hw_dispatch(x64_standard_context_v2* frame, uint8_t vec);
extern void fred_vec_demux_soft_dispatch(x64_standard_context_v2* frame, uint8_t vec);

// ── FRED 异常路由器 ──
static void fred_exceptions_router(x64_standard_context_v2* context)
{
    uint8_t vec = context->core_ctx.fred.vec;
    uint64_t event_data = context->core_ctx.fred.event_data;

    switch (vec) {
    case x86_exceptions::DIVIDE_ERROR:
        div_by_zero_cpp_enter(context); return;
    case x86_exceptions::DEBUG:
        debug_cpp_enter(context); return;
    case x86_exceptions::BREAKPOINT:
        breakpoint_cpp_enter(context); return;
    case x86_exceptions::OVERFLOW:
        overflow_cpp_enter(context); return;
    case x86_exceptions::INVALID_OPCODE:
        invalid_opcode_cpp_enter(context); return;
    case x86_exceptions::DOUBLE_FAULT:
        double_fault_handler(context, context->core_ctx.fred.errcode); return;
    case x86_exceptions::INVALID_TSS:
        invalid_tss_handler(context, context->core_ctx.fred.errcode); return;
    case x86_exceptions::GENERAL_PROTECTION_FAULT:
        general_protection_handler(context, context->core_ctx.fred.errcode); return;
    case x86_exceptions::PAGE_FAULT:
        page_fault_handler(context, context->core_ctx.fred.errcode, (vaddr_t)event_data); return;
    case x86_exceptions::MACHINE_CHECK:
        machine_check_cpp_enter(context); return;
    case x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION:
        simd_floating_point_cpp_enter(context); return;
    // FRED 下 #NM/#MF 同样走异常（type=3），vec 是 7/16。没有这两条时
    // default 静默 return → eretu 回到同一指令 → #NM 死循环 / #MF 反复。
    // handler 的 CS 判定读 IDT_CS(frame)&3（与 #XM/#UD 同法：filt_frame 把
    // fred 上下文按 iret 兼容布局放进 core_ctx）；errcode 对两者无意义，
    // handler 不读它（传 0 语义）。
    case x86_exceptions::DEVICE_NOT_AVAILABLE:
        device_not_available_cpp_enter(context); return;
    case x86_exceptions::X87_FPU_ERROR:
        x87_fpu_error_cpp_enter(context); return;
    case x86_exceptions::VIRTUALIZATION_EXCEPTION:
        virtualization_cpp_enter(context); return;
    case x86_exceptions::CONTROL_PROTECTION_EXCEPTION:
        // #CP 在 IDT 侧未注册入口；FRED 下补齐路由，至少让用户态 #CP 留证，
        // 而不是落进 default 静默 eretu。
        Control_Protection_cpp_enter(context); return;
    default:
        break;
    }
}

void fred_common_enter(x64_standard_context_v2* context)
{
    // NMI 自锁存：已有一个停车者时，NMI 不再走门闩记账，直接快捷停车。
    // （FRED 的帧已经由硬件压好，这里省掉的是后续 handler 与门闩扫描。）
    if (context->core_ctx.fred.type == 2 && g_panic_park_latched)
        panic_nmi_park_fast();
    panic_gate();   // 公共门闩：已 panic 且本核不是赢家 → 原地停车
    switch (context->core_ctx.fred.type) {
    case 0:   // 外部中断
    {
        fred_vec_demux_hw_dispatch(context, context->core_ctx.fred.vec);
        return;
    }
    case 2:   // NMI
    {
        nmi_cpp_enter(context);
        return;
    }
    case 3:   // 异常
        fred_exceptions_router(context);
        return;
    case 4:   // 软中断
    {
        fred_vec_demux_soft_dispatch(context, context->core_ctx.fred.vec);
        return;
    }
    case 7:   // SYSCALL/SYSENTER
        // TODO: 用户态系统调用入口
        return;
    default:
        return;
    }
}

extern "C" void fred_user_cpp_enter(x64_standard_context_v2*context){
    fred_common_enter(context);
}
extern "C" void fred_supervisor_cpp_entry(x64_standard_context_v2*context){
    fred_common_enter(context);
}

// ── filt_frame: FRED → x64_standard_context_v2 ──
void filt_frame(x64_standard_context_v2* frame, x64_fred_context* raw)
{
    frame->rax = raw->rax;
    frame->rbx = raw->rbx;
    frame->rcx = raw->rcx;
    frame->rdx = raw->rdx;
    frame->rsi = raw->rsi;
    frame->rdi = raw->rdi;
    frame->r8 = raw->r8;
    frame->r9 = raw->r9;
    frame->r10 = raw->r10;
    frame->r11 = raw->r11;
    frame->r12 = raw->r12;
    frame->r13 = raw->r13;
    frame->r14 = raw->r14;
    frame->r15 = raw->r15;
    frame->rbp = raw->rbp;

    // FRED frame 的 RIP/CS/RFLAGS/RSP/SS 通过 fred_complex 复制到 core_ctx
    // 注意: fred_complex+8 与 iret_complex_context 布局兼容
    frame->core_ctx.fred = raw->fred;
}

// ── filt_frame: 带错误码 IDT → x64_standard_context_v2 ──
void filt_frame(x64_standard_context_v2* frame, x64_errcode_exception_frame* raw)
{
    frame->rax = raw->rax;
    frame->rbx = raw->rbx;
    frame->rcx = raw->rcx;
    frame->rdx = raw->rdx;
    frame->rsi = raw->rsi;
    frame->rdi = raw->rdi;
    frame->r8 = raw->r8;
    frame->r9 = raw->r9;
    frame->r10 = raw->r10;
    frame->r11 = raw->r11;
    frame->r12 = raw->r12;
    frame->r13 = raw->r13;
    frame->r14 = raw->r14;
    frame->r15 = raw->r15;
    frame->rbp = raw->rbp;

    // 将 raw 的 errcode + iret_context 映射到 core_ctx.idtctx
    frame->core_ctx.idtctx.num.errocode = raw->errcode;
    frame->core_ctx.idtctx.iret.rip    = raw->iret_context.rip;
    frame->core_ctx.idtctx.iret.cs     = raw->iret_context.cs;
    frame->core_ctx.idtctx.iret.rflags = raw->iret_context.rflags;
    frame->core_ctx.idtctx.iret.rsp    = raw->iret_context.rsp;
    frame->core_ctx.idtctx.iret.ss     = raw->iret_context.ss;
}


