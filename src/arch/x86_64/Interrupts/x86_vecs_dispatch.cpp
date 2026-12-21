#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "debug/kptrace.h"
#include "log/printk.h"
#include "arch/x86_64/abi/kthread_abi_x64.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "util/lock.h"
#include "debug/wraith_probe.h"
#include "arch/x86_64/intel_processor_trace.h"

#include <cerrno>
extern soft_interrupt_func_t soft_interrupt_functions[256];
extern "C" bool cmpxchg16b(void* ptr, void* expected, const void* desired);

/* ===================================================================
 * idt_vec_demux_entry — trampoline 公共入口 (IDT 路径)
 * ===================================================================
 * asm vec_demux_common 保存 GPR 后在此进入。
 * raw_frame 包含 GPR + vec + iretq，vec 在 GPR 与 iret 之间。
 * 调用 handler 前需转换为 x64_standard_context（修正 vec 导致的偏移）。
 */
extern "C" void idt_vec_demux_entry(x64_standard_context_v2* raw_frame)
{
    panic_gate();   // 公共门闩：已 panic 且本核不是赢家 → 原地停车
    uint8_t vec = raw_frame->core_ctx.idtctx.num.vec;

    if (vec < 32) {
        panic_v2(raw_frame, "idt_vec_demux_entry: vec < 32 on vec_delivery path");
    }

    uint32_t pid = fast_get_processor_id();
    gs_complex_t* self = (gs_complex_t*)rdmsr(msr::syscall::IA32_GS_BASE);

    /* ── 1. 软中断表 (全局, 同步, int N) ── */
    if (soft_interrupt_functions[vec]) {
        /* 软中断函数表全局唯一，递送计数按核独立；入口 IF=0、本核私有，无锁自增。 */
        ++self->soft_interrupt_count[vec];
        soft_interrupt_functions[vec](raw_frame);
        //asm volatile("ud2");   // 软中断必须不返回
        //事实上软中断必须允许返回，不然到时候哪些int 227的直接返回用户空间的系统调用，以及226的block_if_equal直接返回分支
        return;
    }
    /* 硬件中断递送计数：软中断（int N）已在上面 return，到这里才是真·外部
     * 中断/IPI/spurious。入口 IF=0、本核私有，无锁自增。 */
    ++self->out_interrupt_count[vec];
    __uint128_t*local_ipi_complex = (__uint128_t*)&self->local_ipi_complex;
    struct local_ipi_complex_fnbox_t{
        void*(*func)(void*);
        void* arg;
    };
    
    __uint128_t fnbox_copy=*local_ipi_complex;
    /* ── 2. 系统 IPI 表 (全局, LAPIC ICR) ── */
    switch(vec){
        case SUPRIOUS_INTERRUPT:{
            pr_warn("[vec_demux] SUPRIOUS on CPU %u\n", (uint32_t)pid);
            return;
        }
        case ipi_vecs::IPI_HALT:{
            if (global_pt_blackboxes)
                disable_blackbox(&global_pt_blackboxes[pid]);
            // 走统一停车原语：记录 HALTED|GATED 再停，而不是无声 cli;hlt。
            // 这条 case 仍可达 —— 老 panic 路径的 broadcast_halt() 不置
            // g_panic_owner，那种停机不经过 panic_gate()。
            panic_stop_self();
        }
        case ipi_vecs::IPI_RETURNABLE:{
            local_ipi_complex_fnbox_t* fnbox=(local_ipi_complex_fnbox_t*)local_ipi_complex;
            if (!fnbox->func) {
                /* 空槽防御：发送端 100ms 超时会先 cmpxchg16b 释放槽（清零），而 IPI
                   可能仍在途 → 这里读到 func=NULL。若直接 fnbox->func(...) 就是
                   call 0 → RIP=0 取指 #PF 风暴，现场尽失。改为显式记录 + EOI 返回。 */
                pr_warn("[vec_demux] IPI_RETURNABLE with NULL func! cpu=%u slot=0x%llx (sender likely released the slot / timeout)\n",
                        (uint32_t)pid, (unsigned long long)(uint64_t)*local_ipi_complex);
                x2apic::x2apic_driver::write_eoi();
                return;
            }
            uint64_t result=(uint64_t)fnbox->func(fnbox->arg);
            __uint128_t result_box=(__uint128_t)result << 64 | 1;   // hi64=返回值, lo64=1
            cmpxchg16b(local_ipi_complex,&fnbox_copy,&result_box);
            x2apic::x2apic_driver::write_eoi();
            return;
        }
        case ipi_vecs::IPI_RUNAWAY:{
            local_ipi_complex_fnbox_t fnbox=*(local_ipi_complex_fnbox_t*)local_ipi_complex;
            if (!fnbox.func) {
                /* 同 RETURNABLE：空槽直接 fnbox.func(...) = call 0 → RIP=0 取指 #PF 风暴。
                   显式记录现场后 EOI 返回。 */
                pr_warn("[vec_demux] IPI_RUNAWAY with NULL func! cpu=%u slot=0x%llx (sender likely released the slot / timeout)\n",
                        (uint32_t)pid, (unsigned long long)(uint64_t)*local_ipi_complex);
                x2apic::x2apic_driver::write_eoi();
                return;
            }
            __uint128_t get_func_mail = 1;
            // 旧 kout<<"interrupt_sended"<<kendl; — 真机串口慢，去掉节省 ~1.5ms
            cmpxchg16b(local_ipi_complex,&fnbox_copy,&get_func_mail);
            x2apic::x2apic_driver::write_eoi();
            fnbox.func(fnbox.arg);
            asm volatile("ud2");
        }
        case ipi_vecs::IPI_RESCHED:{ 
            x2apic::x2apic_driver::write_eoi();
            resched(raw_frame);
            return;   // [FIX-F3] resched 可能因本核“正在调度”门而返回；不得落入 device token 分支
        }
        default:{
            interrupt_token_t local_tok;
            {
                spinlock_interrupt_about_guard l(self->tokens_lock);
                local_tok = self->tokens[vec];
            }
            if (local_tok.func) {
                uint64_t res = local_tok.func(&local_tok);
                x2apic::x2apic_driver::write_eoi();
                if (res & TOKEN_FLAG_MASK_TOKEN_SCHEDULE) {
                    // WRAITH 首爆取证：设备向量（如 NVMe CQ）中断内强制 resched。
                    // 报告 w22：此路 = 中断上下文里跑整段 resched→next_task→sched。
                    WRAITH_TRACE("D0 demux-irq pid=%u vec=%u cs=%llx rip=%llx rsp=%llx gs=%llx\n",
                        (unsigned)pid, (unsigned)vec,
                        (unsigned long long)raw_frame->core_ctx.idtctx.iret.cs,
                        (unsigned long long)raw_frame->core_ctx.idtctx.iret.rip,
                        (unsigned long long)wraith::rsp_now(),
                        (unsigned long long)wraith::gs_now());
                    resched(raw_frame);
                }
            }
            return;
        }
    }
    
    

    /* ── 4. 未匹配 → 虚假中断 ── */
    pr_warn("[vec_demux] WARNING: no handler for vec %u on processor %u\n",
            (uint32_t)vec, (uint32_t)pid);
}

/* ===================================================================
 * vec_demux_hw_dispatch — FRED type 0 (外部中断) 分发器
 * ===================================================================
 * FRED 下硬件中断可能携带 IPI，统一走 v3 消息槽 + tokens 表。
 * 注意：FRED 自动管理 EOIf，此处不应再调用 write_eoi()。
 */
void fred_vec_demux_hw_dispatch(x64_standard_context_v2* frame, uint8_t vec)
{
    gs_complex_t* self = (gs_complex_t*)rdmsr(msr::syscall::IA32_GS_BASE);
    /* 本函数只收 FRED type 0（外部中断），入口直接计数。 */
    ++self->out_interrupt_count[vec];
    __uint128_t* slot = &self->local_ipi_complex;
    __uint128_t msg = *slot;
    uint32_t pid = fast_get_processor_id();
    switch (vec) {
        case SUPRIOUS_INTERRUPT:{
            pr_warn("[vec_demux] SUPRIOUS on CPU %u\n", (uint32_t)pid);
            return;
        }
    case ipi_vecs::IPI_HALT: {
        if (global_pt_blackboxes)
            disable_blackbox(&global_pt_blackboxes[pid]);
        // 走统一停车原语：记录 HALTED|GATED 再停，而不是无声 cli;hlt。
        // 这条 case 仍可达 —— 老 panic 路径的 broadcast_halt() 不置
        // g_panic_owner，那种停机不经过 panic_gate()。
        panic_stop_self();
    }
    case ipi_vecs::IPI_RETURNABLE: {
        auto fn  = (uint64_t (*)(uint64_t))(uint64_t)msg;
        uint64_t ret = fn((uint64_t)(msg >> 64));
        __uint128_t result_box = (__uint128_t)ret << 64|1;
        __uint128_t expected = msg;
        cmpxchg16b(slot, &expected, &result_box);
        return;  // FRED 自动 EOI
    }
    case ipi_vecs::IPI_RUNAWAY: {
        __uint128_t get_func_mail = 1;
        __uint128_t expected = msg;
        cmpxchg16b(slot, &expected, &get_func_mail);
        auto fn = (void (*)(void*))(uint64_t)msg;
        fn((void*)(uint64_t)(msg >> 64));
        __builtin_unreachable();
    }
    case ipi_vecs::IPI_RESCHED:{ 
            resched(frame);
            return;   // [FIX-F3] resched 可能因本核“正在调度”门而返回；不得落入 device token 分支
        }
    default: {
        interrupt_token_t local_tok;
        {
            spinlock_interrupt_about_guard l(self->tokens_lock);
            local_tok = self->tokens[vec];
        }
        if (local_tok.func) {
            uint64_t res = local_tok.func(&local_tok);
            if (res & TOKEN_FLAG_MASK_TOKEN_SCHEDULE)
                resched(frame);
            return;
        }
        pr_warn("[vec_demux:FRED/HW] no handler for vec %u\n", (uint32_t)vec);
        return;
    }
    }
}

/* ===================================================================
 * vec_demux_soft_dispatch — FRED type 4 (软中断) 分发器
 * =================================================================== */
void fred_vec_demux_soft_dispatch(x64_standard_context_v2* frame, uint8_t vec)
{
    /* FRED 下软中断不经过 IDT，直接查 soft_interrupt_functions */
    if (soft_interrupt_functions[vec]) {
        gs_complex_t* self = (gs_complex_t*)rdmsr(msr::syscall::IA32_GS_BASE);
        ++self->soft_interrupt_count[vec];
        soft_interrupt_functions[vec](frame);
        asm volatile("ud2");
    }

    pr_warn("[vec_demux:FRED/SOFT] no soft handler for vec %u\n", (uint32_t)vec);
}
