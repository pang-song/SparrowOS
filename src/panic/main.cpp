#include "abi/panic_v2.h"
#include "arch/x86_64/core_hardwares/serial_port.h"   // 三端共用轮询串口

// ============================================================================
// panic.elf — MVP 主程序（COM1 打印遗言后停机）
// ============================================================================
// 纪律：
//   · 零 libc / 零全局动态构造；只用 POD 全局 + 循环；
//   · 第一条语句就装 IDT（切 CR3 时 IDTR 还指向 kernel 的 IDT，panic_table
//     高半为空 → 任何异常都会三级故障；先把自己 IDT 立起来）；
//   · 打印只走串口，且端口来自 bbs->COM1_port_addr（0 = 静默）——端口编程与
//     轮询发送全部走 serial_module（三端共用的同一份实现），本文件不碰 I/O 指令。
// ============================================================================

extern "C" {
extern uint64_t vec_stub_table[256];   // entry.asm 产出
}

namespace {

// ── 文本输出面：只负责本世界的排版策略（'\n' 补 '\r'），端口逻辑归 serial 模块 ──
void out_putc(char c)
{
    polling_putc(c);
}
void out_puts(const char* s)
{
    while (s != nullptr && *s != '\0') {
        if (*s == '\n') out_putc('\r');
        out_putc(*s++);
    }
}
void out_puthex(uint64_t v)
{
    static const char digits[] = "0123456789ABCDEF";
    out_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        out_putc(digits[(v >> shift) & 0xF]);
}
void out_putdec(uint32_t v)
{
    char buf[11];
    int i = 0;
    if (v == 0) { out_putc('0'); return; }
    while (v && i < 10) { buf[i++] = (char)('0' + v % 10); v /= 10; }
    while (i--) out_putc(buf[i]);
}

struct idt_gate_t {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t  ist;
    uint8_t  type;
    uint16_t off_mid;
    uint32_t off_hi;
    uint32_t zero;
} __attribute__((packed));
static_assert(sizeof(idt_gate_t) == 16, "IDT gate must be 16 bytes");

struct idtr_t {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

alignas(16) idt_gate_t g_idt[256];
idtr_t g_idtr;

void panic_idt_init()
{
    for (uint32_t i = 0; i < 256; i++) {
        const uint64_t off = vec_stub_table[i];
        g_idt[i].off_lo  = (uint16_t)(off & 0xFFFF);
        g_idt[i].sel     = 0x08;      // panic GDT 的 64-bit code
        g_idt[i].ist     = 0;
        g_idt[i].type    = 0x8E;      // present, DPL0, 64-bit interrupt gate
        g_idt[i].off_mid = (uint16_t)((off >> 16) & 0xFFFF);
        g_idt[i].off_hi  = (uint32_t)((off >> 32) & 0xFFFFFFFF);
        g_idt[i].zero    = 0;
    }
    g_idtr.limit = (uint16_t)(sizeof(g_idt) - 1);
    g_idtr.base  = (uint64_t)&g_idt[0];
    asm volatile("lidt %0" : : "m"(g_idtr));
}

[[noreturn]] void halt_forever()
{
    for (;;) asm volatile("cli; hlt");
}

uint64_t read_cr3()
{
    uint64_t v;
    asm volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

}  // namespace

extern "C" [[noreturn]] void panic_main(uint64_t bbs_pa, uint64_t vbase)
{
    panic_idt_init();                 // 第一优先：先有自己的 IDT

    auto* bbs = reinterpret_cast<panic_bbs_t*>(vbase + bbs_pa);
    if (bbs->magic != PANIC_BBS_MAGIC || bbs->version != PANIC_BBS_VERSION) {
        // bbs 不可信 → 基址保持 0（serial 模块全程 no-op），不碰任何端口
        halt_forever();
    }

    // 串口基址来自 bbs（loader 包字段的交接值），校验/编程/轮询都归 serial 模块：
    // 非 0 且 <= 0xFFFF 才认，否则按"无串口"静默。
    serial_set_base_port(bbs->COM1_port_addr);
    serial_port_init();

    out_puts("\n");
    out_puts("================ SPARROWOS PANIC.ELF (MVP) ================\n");
    out_puts("bbs_pa=");
    out_puthex(bbs_pa);
    out_puts("  vbase=");
    out_puthex(vbase);
    out_puts("\n");
    out_puts("panic_table_root=");
    out_puthex(bbs->panic_table_root);
    out_puts("  cr3=");
    out_puthex(read_cr3());
    out_puts("\n");
    out_puts("whistle_x2apic_id=");
    out_putdec(bbs->whistle_blowser_x2apic_id);
    out_puts("  logical_cpus=");
    out_putdec(bbs->logical_processor_count);
    out_puts("\n");
    out_puts("will: ");
    out_puts(bbs->will[0] ? bbs->will : "(empty)");
    out_puts("\n");
    out_puts("================ PANIC.ELF halted (MVP) =================\n");

    halt_forever();
}

// 256 个桩的公共出口：上下文已由 entry.asm 推好（GPR 快照 @rdi）。
// MVP：只留一行"二次故障"标记，然后停机——不展开、不再嵌套打印。
extern "C" [[noreturn]] void panic_vec_demux_cpp(void* /*ctx*/)
{
    out_puts("\n!!! PANIC-IN-PANIC: fault inside panic.elf — halted !!!\n");
    halt_forever();
}
