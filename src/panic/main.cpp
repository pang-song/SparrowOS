#include "abi/panic_v2.h"

// ============================================================================
// panic.elf — MVP 主程序（COM1 打印遗言后停机）
// ============================================================================
// 纪律：
//   · 零 libc / 零全局动态构造；只用 POD 全局 + 循环；
//   · 第一条语句就装 IDT（切 CR3 时 IDTR 还指向 kernel 的 IDT，panic_table
//     高半为空 → 任何异常都会三级故障；先把自己 IDT 立起来）；
//   · 打印只走 COM1（端口来自 bbs->COM1_port_addr，0 = 静默），不碰 MMU 之外的设备。
// ============================================================================

extern "C" {
extern uint64_t vec_stub_table[256];   // entry.asm 产出
}

namespace {

uint16_t g_com1 = 0;                   // panic_vec_demux_cpp 也要用（0 = 静默）

inline void outb(uint16_t port, uint8_t val)
{
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
inline void serial_putc(char c)
{
    if (g_com1 == 0) return;
    for (int i = 0; i < 100000; i++) {
        if (inb((uint16_t)(g_com1 + 5)) & 0x20) break;   // THR empty
    }
    outb(g_com1, (uint8_t)c);
}
void serial_puts(const char* s)
{
    while (s && *s) {
        if (*s == '\n') serial_putc('\r');
        serial_putc(*s++);
    }
}
void serial_puthex(uint64_t v)
{
    static const char digits[] = "0123456789ABCDEF";
    serial_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        serial_putc(digits[(v >> shift) & 0xF]);
}
void serial_putdec(uint32_t v)
{
    char buf[11];
    int i = 0;
    if (v == 0) { serial_putc('0'); return; }
    while (v && i < 10) { buf[i++] = (char)('0' + v % 10); v /= 10; }
    while (i--) serial_putc(buf[i]);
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
        g_com1 = 0;                   // bbs 不可信 → 不碰任何端口
        halt_forever();
    }

    g_com1 = (uint16_t)bbs->COM1_port_addr;

    serial_puts("\n");
    serial_puts("================ SPARROWOS PANIC.ELF (MVP) ================\n");
    serial_puts("bbs_pa=");
    serial_puthex(bbs_pa);
    serial_puts("  vbase=");
    serial_puthex(vbase);
    serial_puts("\n");
    serial_puts("panic_table_root=");
    serial_puthex(bbs->panic_table_root);
    serial_puts("  cr3=");
    serial_puthex(read_cr3());
    serial_puts("\n");
    serial_puts("whistle_x2apic_id=");
    serial_putdec(bbs->whistle_blowser_x2apic_id);
    serial_puts("  logical_cpus=");
    serial_putdec(bbs->logical_processor_count);
    serial_puts("\n");
    serial_puts("will: ");
    serial_puts(bbs->will[0] ? bbs->will : "(empty)");
    serial_puts("\n");
    serial_puts("================ PANIC.ELF halted (MVP) =================\n");

    halt_forever();
}

// 256 个桩的公共出口：上下文已由 entry.asm 推好（GPR 快照 @rdi）。
// MVP：只留一行"二次故障"标记，然后停机——不展开、不再嵌套打印。
extern "C" [[noreturn]] void panic_vec_demux_cpp(void* /*ctx*/)
{
    if (g_com1 != 0) {
        serial_puts("\n!!! PANIC-IN-PANIC: fault inside panic.elf — halted !!!\n");
    }
    halt_forever();
}
