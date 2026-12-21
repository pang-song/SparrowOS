#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "arch/x86_64/intel_processor_trace.h"

bool fred_support_catch_bit;//在vec_demux_init (kernel早期 初始向量解复器 置函数)中bsp测量是否支持fred,若支持则此bit置1,并且ap直接根据这个bit决定是否初始化fred。
logical_idt template_idt[256];
IDTEntry global_idt[256];
soft_interrupt_func_t soft_interrupt_functions[256];
extern "C" void user_abi_cpp_enter_v2(x64_standard_context_v2 *frame);
extern void template_idt_apply_region(uint8_t from_vec, uint8_t to_vec);
extern uint32_t logical_processor_count;
extern vm_interval conjucnt_GSs;

// ── cmpxchg16b 原子 16B CAS（实现在 Processor/cmpxchg16b.asm） ─────
extern "C" bool cmpxchg16b(void* ptr, void* expected, const void* desired);

void cpu_froze(x64_standard_context_v2* ctx){
    ctx=nullptr;
    asm volatile("cli");
    asm volatile("hlt");
}
/* ===================================================================
 * FRED STKLVLS 配置 (Linux 7.0.6 复刻)
 * ===================================================================
 * 栈等级: #DB=1, NMI=2, #MC=2, #DF=3, 其余=0
 * 保证异常嵌套时独立栈域，避免覆写
 * =================================================================== */

/* ── 异常栈等级 ── */
static constexpr uint8_t FRED_DB_STACK_LEVEL  = 1;   // #DB  专用栈 (原 IST1)
static constexpr uint8_t FRED_NMI_STACK_LEVEL = 2;   // NMI  专用栈 (原 IST2)
static constexpr uint8_t FRED_MC_STACK_LEVEL  = 2;   // #MC  共享 NMI 栈
static constexpr uint8_t FRED_DF_STACK_LEVEL  = 3;   // #DF  最高级 (原 IST1)

/* ── FRED_STKLVL: 编码单向量栈级到 MSR 位域 ── */
static constexpr uint64_t FRED_STKLVL(uint8_t vector, uint8_t lvl)
{
    return static_cast<uint64_t>(lvl) << (2 * vector);
}

/* ── 写入 IA32_FRED_STKLVLS MSR (BSP/AP 共用) ── */
static void fred_init_stklvls()
{
    uint64_t val =
        FRED_STKLVL(x86_exceptions::DEBUG,              FRED_DB_STACK_LEVEL)  |
        FRED_STKLVL(x86_exceptions::NMI,                FRED_NMI_STACK_LEVEL) |
        FRED_STKLVL(x86_exceptions::MACHINE_CHECK,       FRED_MC_STACK_LEVEL)  |
        /* #PF 不再借用 #MC 栈级：走 SL0（IA32_FRED_RSP0 = TSS.rsp0）。
         * 理由见 2026-12-08 决策：用户态 #PF 的 raw body 在 RSP0 上保存现场后
         * 立即切 priv_stack，不需要独立 IST；让 #PF 与普通内核入口共用一条
         * 入口栈，也避免 #PF/#MC 在 IST2 上互相覆盖。 */
        FRED_STKLVL(x86_exceptions::GENERAL_PROTECTION_FAULT, FRED_NMI_STACK_LEVEL) |  /* ⚠️WRAITH 权宜: 同 IDT 借 #NMI 栈级 */
        FRED_STKLVL(x86_exceptions::DOUBLE_FAULT,       FRED_DF_STACK_LEVEL);

    wrmsr_func(msr::fred::IA32_FRED_STKLVLS, val);
}

/* ===================================================================
 * early_init — 填 IDT 0–255 (boot 阶段，无 heap)
 * ===================================================================
 * 被 _kernel_Init (asm) 调用。填充所有 256 个 IDT 条目后统一写入 global_idt。
 */
void vec_demux::early_init()
{
    // ── 异常入口 0–31（原 exceptions_idt_init） ──
    extern char div_by_zero_bare_enter, nmi_bare_enter, breakpoint_bare_enter;
    extern char overflow_bare_enter, invalid_opcode_bare_enter;
    extern char double_fault_bare_enter, invalid_tss_bare_enter;
    extern char general_protection_bare_enter, page_fault_bare_enter;
    extern char machine_check_bare_enter, simd_floating_point_bare_enter;
    extern char virtualization_bare_enter;
    extern char device_not_available_bare_enter, x87_fpu_error_bare_enter;

    template_idt[x86_exceptions::DIVIDE_ERROR].handler   = &div_by_zero_bare_enter;

    template_idt[x86_exceptions::NMI].handler            = &nmi_bare_enter;
    template_idt[x86_exceptions::NMI].ist_index          = 3;

    template_idt[x86_exceptions::BREAKPOINT].handler     = &breakpoint_bare_enter;
    template_idt[x86_exceptions::BREAKPOINT].ist_index   = 0;
    template_idt[x86_exceptions::BREAKPOINT].dpl         = 3;

    template_idt[x86_exceptions::OVERFLOW].handler       = &overflow_bare_enter;
    template_idt[x86_exceptions::OVERFLOW].dpl           = 3;

    template_idt[x86_exceptions::INVALID_OPCODE].handler = &invalid_opcode_bare_enter;

    /* #NM(7) / #MF(16)：DPL0、不借 IST（与 #UD/#XM 同档）。
     * #NM 是用户态懒加载的常规入口（每条首次 FPU 指令一次），#MF 是 x87
     * 未屏蔽异常；ring3 斩杀、ring0 panic 由 C handler 判定。
     * dpl 必须为 0：用户态用 FPU 指令触发的是异常，不是 int 7/int 16。 */
    template_idt[x86_exceptions::DEVICE_NOT_AVAILABLE].handler = &device_not_available_bare_enter;
    template_idt[x86_exceptions::DEVICE_NOT_AVAILABLE].dpl       = 0;
    template_idt[x86_exceptions::DEVICE_NOT_AVAILABLE].ist_index = 0;

    template_idt[x86_exceptions::X87_FPU_ERROR].handler = &x87_fpu_error_bare_enter;
    template_idt[x86_exceptions::X87_FPU_ERROR].dpl       = 0;
    template_idt[x86_exceptions::X87_FPU_ERROR].ist_index = 0;

    template_idt[x86_exceptions::DOUBLE_FAULT].handler    = &double_fault_bare_enter;
    template_idt[x86_exceptions::DOUBLE_FAULT].ist_index  = 1;

    template_idt[x86_exceptions::INVALID_TSS].handler    = &invalid_tss_bare_enter;

    template_idt[x86_exceptions::GENERAL_PROTECTION_FAULT].handler = &general_protection_bare_enter;
    template_idt[x86_exceptions::PAGE_FAULT].handler      = &page_fault_bare_enter;
    /* 2026-12-08：ist_index=0——#PF 不再借 IST2，CPL3→0 时用 TSS.rsp0，
     * CPL0 时直接叠在当前内核栈。raw body 保存完用户现场就切 priv_stack，
     * 不依赖独立栈；代价是栈溢出触发的 #PF 无法再用独立栈取证（会走 #DF）。 */
    template_idt[x86_exceptions::PAGE_FAULT].ist_index    = 0;
    template_idt[x86_exceptions::MACHINE_CHECK].handler   = &machine_check_bare_enter;
    template_idt[x86_exceptions::MACHINE_CHECK].ist_index = 2;

    template_idt[x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION].handler = &simd_floating_point_bare_enter;

    template_idt[x86_exceptions::VIRTUALIZATION_EXCEPTION].handler = &virtualization_bare_enter;

    // ── 向量递送入口 32–255（算术寻址，无符号表） ──
    extern char vec_demux_table;
    uintptr_t table_base = (uintptr_t)&vec_demux_table;
    static constexpr uint32_t ENTRY_STRIDE = 16;

    for (uint16_t v = 32; v <= 255; v++) {
        template_idt[v].handler   = (void*)(table_base + (v - 32) * ENTRY_STRIDE);
        template_idt[v].type      = 0xE;
        template_idt[v].ist_index = 0;
        template_idt[v].dpl       = 0;
    }
    template_idt[x86_softinterrupt_abi::USER_ABI_ENTER].dpl = 3;

    // ── 一次写入 global_idt ──
    template_idt_apply_region(0, 255);
}

// asm boot entry calls this before lidt
extern "C" void vec_demux_init()
{
    vec_demux::real_init();
}
extern "C" char fred_base;
extern "C" void fred_enable(gs_complex_t*gs_complex){

        uint64_t fred_config=(uint64_t)&fred_base;
        uint64_t sl0_rsp=gs_complex->tss.rsp0;
        uint64_t sl1_rsp=gs_complex->tss.ist[1];
        uint64_t sl2_rsp=gs_complex->tss.ist[2];
        uint64_t sl3_rsp=gs_complex->tss.ist[3];

        /* ── IA32_STAR: SYSCALL/SYSRET base selectors ──
         * bits[47:32] = K_cs_idx*8   = 0x0008 → SYSCALL CS=0x08, SS=0x10
         * bits[63:48] = U_ds_idx*8|3 = 0x0023 → SYSRET 64-bit CS=0x33, SS=0x2B
         * bits[49:48]=11 符合 SDM 期望 */
        wrmsr_func(msr::syscall::IA32_STAR,
            ((uint64_t)(U_ds_ss_idx * 8 + 3) << 48) |
            ((uint64_t)(K_cs_idx * 8) << 32));

        /* ── IA32_FRED_CONFIG: 入口 + 初始零配置位 ──
         * fred_base 页对齐 → bits[11:0]=0 即所有配置位初始清零
         * CPL=3→fred_base, CPL=0→fred_base+256 (见 asm) */
        wrmsr_func(msr::fred::IA32_FRED_CONFIG, fred_config);

        /* ── IA32_FRED_STKLVLS: per-vector 栈等级 ── */
        fred_init_stklvls();

        /* ── IA32_FRED_RSP0–3: 复用 TSS 硬件栈指针 ──
         *   SL0: TSS.RSP0   — 内核入口栈
         *   SL1: TSS.IST[1] — #DB 独立栈
         *   SL2: TSS.IST[2] — NMI/#MC 共享栈
         *   SL3: TSS.IST[3] — #DF 最高级栈 */
        wrmsr_func(msr::fred::IA32_FRED_RSP0, sl0_rsp);
        wrmsr_func(msr::fred::IA32_FRED_RSP1, sl1_rsp);
        wrmsr_func(msr::fred::IA32_FRED_RSP2, sl2_rsp);
        wrmsr_func(msr::fred::IA32_FRED_RSP3, sl3_rsp);

        /* ── CR4.FRED = 1: 启用 FRED 事件投递 ── */
        uint64_t cr4_val;
        asm volatile("mov %%cr4, %0" : "=r"(cr4_val));
        cr4_val |= (1ULL << 32);   /* CR4.FRED bit 32 */
        asm volatile("mov %0, %%cr4" : : "r"(cr4_val));
    
}
void vec_demux::real_init()
{
    /* ── 检测 BSP 是否支持 FRED (CPUID leaf 0x07, subleaf 1, EAX bit 17) ── */
    {
        cpuid_tmp cpuid7_1(0x07, 0x01);
        fred_support_catch_bit = (cpuid7_1.eax >> 17) & 1;
    }

    /* ── 阶段 1: 填 IDT 模板 ── */
    early_init();

    /* ── 清零软中断函数表 ── */
    __builtin_memset(soft_interrupt_functions, 0, sizeof(soft_interrupt_functions));
    extern void kthread_call_cpp_enter(x64_standard_context_v2 *frame);
    extern void asm_panic_cpp_enter(x64_standard_context_v2 *frame);
    extern void suprious_interrupt_cpp_enter(x64_standard_context_v2 *frame);
    soft_interrupt_functions[x86_softinterrupt_abi::ASM_PANIC]    = &asm_panic_cpp_enter;
    soft_interrupt_functions[x86_softinterrupt_abi::KTHREAD_CALL] = &kthread_call_cpp_enter;
    soft_interrupt_functions[x86_softinterrupt_abi::USER_ABI_ENTER] = &user_abi_cpp_enter_v2;

    //pr_info("[vec_demux] real_init: vectors 32~255 ready\n");
}
