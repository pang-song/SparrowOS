// ════════════════════════════════════════════════════════════════
// init.elf — IDT 全向量公共解复用（C++ 侧）
//
// 入口由 Sysdef_exception_entries.asm 的 vec_demux_common 调用，rdi 指向
// pt_regs.h 的既有帧 ABI：
//   self_specify_magic = 向量号 | (有 CPU 错误码 ? 1<<32 : 0)
//   有错 → Interrupt_context::x64_context
//   无错 → Interrupt_context::x64_context_no_errcode
// 这里只做两件事：把完整上下文打出来 + 栈回溯，然后停机。
//
// 为什么不再按向量名拆 256 个 handler：init 阶段没有恢复语义 —— 任何异常
// 都是“初始化失败”，唯一结局是保留现场并停机。统一入口能保证 256 个向量
// 的取证格式一致，也让 printf 的格式串只有一份。
// ════════════════════════════════════════════════════════════════
#include "init/pt_regs.h"
#include "init/util/printk.h"
#include "init/util/stack_trace.h"
#include <cstddef>

namespace {

// 与 Sysdef_exception_entries.asm 的 CTX_CANARY_* 同值。
constexpr uint64_t kCanaryNoErrcode = 0x8000000000000000ull;
constexpr uint64_t kCanaryErrcode   = 0x8000000000000001ull;

// 二次异常闸门：取证过程中再触发异常（UART/格式化/栈损坏）时，立刻停机，
// 绝不递归打印 —— 递归只会把栈打穿成 #DF → 三重故障，现场全丢。
bool g_in_demux = false;

[[noreturn]] void halt_forever()
{
    asm volatile("cli");
    for (;;) asm volatile("hlt");
}

inline uint64_t rdmsr64(uint32_t msr)
{
    uint32_t lo = 0, hi = 0;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t(hi) << 32) | lo;
}

const char* vec_name(uint32_t v)
{
    static const char* const kNames[32] = {
        "#DE divide error",          "#DB debug",              "NMI",
        "#BP breakpoint",            "#OF overflow",           "#BR bound range",
        "#UD invalid opcode",        "#NM device not available", "#DF double fault",
        "coprocessor segment overrun (reserved)",                "#TS invalid TSS",
        "#NP segment not present",   "#SS stack fault",        "#GP general protection",
        "#PF page fault",            "reserved (15)",          "#MF x87 fp error",
        "#AC alignment check",       "#MC machine check",      "#XM SIMD fp error",
        "#VE virtualization",        "#CP control protection", "reserved (22)",
        "reserved (23)",             "reserved (24)",          "reserved (25)",
        "reserved (26)",             "reserved (27)",          "#HV hypervisor injection",
        "#VC VMM communication",     "#SX security exception", "reserved (31)",
    };
    if (v < 32) return kNames[v];
    return (v < 48) ? "external interrupt / software int" : "software int";
}

struct reg_snapshot {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags, rsp, ss;
    uint64_t errcode;
    bool     has_errcode;
};

void take_snapshot(const void* raw, bool has_errcode, reg_snapshot& s)
{
    if (has_errcode) {
        const auto* f = static_cast<const Interrupt_context::x64_context*>(raw);
        s.rax = f->rax; s.rbx = f->rbx; s.rcx = f->rcx; s.rdx = f->rdx;
        s.rsi = f->rsi; s.rdi = f->rdi; s.rbp = f->rbp;
        s.r8 = f->r8;  s.r9 = f->r9;   s.r10 = f->r10; s.r11 = f->r11;
        s.r12 = f->r12; s.r13 = f->r13; s.r14 = f->r14; s.r15 = f->r15;
        s.rip = f->rip; s.cs = f->cs; s.rflags = f->rflags; s.rsp = f->rsp; s.ss = f->ss;
        s.errcode = f->errcode;
    } else {
        const auto* f = static_cast<const Interrupt_context::x64_context_no_errcode*>(raw);
        s.rax = f->rax; s.rbx = f->rbx; s.rcx = f->rcx; s.rdx = f->rdx;
        s.rsi = f->rsi; s.rdi = f->rdi; s.rbp = f->rbp;
        s.r8 = f->r8;  s.r9 = f->r9;   s.r10 = f->r10; s.r11 = f->r11;
        s.r12 = f->r12; s.r13 = f->r13; s.r14 = f->r14; s.r15 = f->r15;
        s.rip = f->rip; s.cs = f->cs; s.rflags = f->rflags; s.rsp = f->rsp; s.ss = f->ss;
        s.errcode = 0;
    }
    s.has_errcode = has_errcode;
}

}  // namespace

extern "C" [[noreturn]] void vec_demux_cpp(void* raw)
{
    if (g_in_demux) halt_forever();
    g_in_demux = true;

    const uint64_t self = *static_cast<const uint64_t*>(raw);
    const uint32_t vec  = static_cast<uint32_t>(self & 0xFFFFFFFFull);
    const bool has_errcode = (self >> 32) != 0;

    reg_snapshot s{};
    take_snapshot(raw, has_errcode, s);

    init_printk("=================== INIT EXCEPTION ===================");
    init_printk("vector=%u  %s  errcode=%s", vec, vec_name(vec),
                has_errcode ? "yes" : "no");
    init_printk("GPR:");
    init_printk("  RAX=0x%lx  RBX=0x%lx  RCX=0x%lx  RDX=0x%lx",
                (unsigned long)s.rax, (unsigned long)s.rbx,
                (unsigned long)s.rcx, (unsigned long)s.rdx);
    init_printk("  RSI=0x%lx  RDI=0x%lx  RBP=0x%lx",
                (unsigned long)s.rsi, (unsigned long)s.rdi, (unsigned long)s.rbp);
    init_printk("  R8 =0x%lx  R9 =0x%lx  R10=0x%lx  R11=0x%lx",
                (unsigned long)s.r8, (unsigned long)s.r9,
                (unsigned long)s.r10, (unsigned long)s.r11);
    init_printk("  R12=0x%lx  R13=0x%lx  R14=0x%lx  R15=0x%lx",
                (unsigned long)s.r12, (unsigned long)s.r13,
                (unsigned long)s.r14, (unsigned long)s.r15);
    if (has_errcode)
        init_printk("  ERRCODE=0x%lx", (unsigned long)s.errcode);
    init_printk("IRET: RIP=0x%lx  CS=0x%lx  RFLAGS=0x%lx  RSP=0x%lx  SS=0x%lx",
                (unsigned long)s.rip, (unsigned long)s.cs, (unsigned long)s.rflags,
                (unsigned long)s.rsp, (unsigned long)s.ss);

    // 控制寄存器：CR2 对 #PF 最关键，EFER 用来确认长模式 / NXE
    const uint64_t cr0  = [] { uint64_t v; asm volatile("mov %%cr0, %0" : "=r"(v)); return v; }();
    const uint64_t cr2  = [] { uint64_t v; asm volatile("mov %%cr2, %0" : "=r"(v)); return v; }();
    const uint64_t cr3  = [] { uint64_t v; asm volatile("mov %%cr3, %0" : "=r"(v)); return v; }();
    const uint64_t cr4  = [] { uint64_t v; asm volatile("mov %%cr4, %0" : "=r"(v)); return v; }();
    init_printk("CR0=0x%lx  CR2=0x%lx  CR3=0x%lx  CR4=0x%lx  EFER=0x%lx",
                (unsigned long)cr0, (unsigned long)cr2, (unsigned long)cr3,
                (unsigned long)cr4, (unsigned long)rdmsr64(0xC0000080));

    panic_context::GDTR gdtr{};
    panic_context::IDTR idtr{};
    asm volatile("sgdt %0" : "=m"(gdtr));
    asm volatile("sidt %0" : "=m"(idtr));
    init_printk("GDTR: limit=0x%lx base=0x%lx  IDTR: limit=0x%lx base=0x%lx",
                (unsigned long)gdtr.limit, (unsigned long)gdtr.base,
                (unsigned long)idtr.limit, (unsigned long)idtr.base);

    uint16_t cs16 = 0, ss16 = 0, ds16 = 0, es16 = 0, fs16 = 0, gs16 = 0;
    asm volatile("movw %%cs, %0" : "=r"(cs16));
    asm volatile("movw %%ss, %0" : "=r"(ss16));
    asm volatile("movw %%ds, %0" : "=r"(ds16));
    asm volatile("movw %%es, %0" : "=r"(es16));
    asm volatile("movw %%fs, %0" : "=r"(fs16));
    asm volatile("movw %%gs, %0" : "=r"(gs16));
    init_printk("SEG: CS=0x%lx SS=0x%lx DS=0x%lx ES=0x%lx FS=0x%lx GS=0x%lx",
                (unsigned long)cs16, (unsigned long)ss16, (unsigned long)ds16,
                (unsigned long)es16, (unsigned long)fs16, (unsigned long)gs16);

    // 帧自检：canary 必须是 Asm 侧写入的值，否则说明 ABI 漂移
    const uint64_t canary = *reinterpret_cast<const uint64_t*>(
        static_cast<const uint8_t*>(raw)
        + offsetof(Interrupt_context::x64_context, interrupt_context_specify_magic));
    const uint64_t expect = has_errcode ? kCanaryErrcode : kCanaryNoErrcode;
    init_printk("frame: self=0x%lx canary=0x%lx expect=0x%lx %s",
                (unsigned long)self, (unsigned long)canary, (unsigned long)expect,
                (canary == expect) ? "OK" : "MISMATCH");

    init_trace::dump(s.rbp, s.rip);

    init_printk("==== INIT EXCEPTION: halted (cli; hlt) ====");
    halt_forever();
}
