#include "abi/panic_v2.h"
#include "panic/panic_backends.h"                     // 内置后端（串口）
#include "panic/panic_printk.h"                       // panic_log::printk（vprintkv2 驱动）
#include "arch/x86_64/core_hardwares/serial_port.h"   // 三端共用轮询串口（后端的介质）

// ============================================================================
// panic.elf — MVP 主程序（COM1 打印遗言后停机）
// ============================================================================
// 纪律：
//   · 零 libc / 零全局动态构造；只用 POD 全局 + 循环；
//   · 第一条语句就装 IDT（切 CR3 时 IDTR 还指向 kernel 的 IDT，panic_table
//     高半为空 → 任何异常都会三级故障；先把自己 IDT 立起来）；
//   · 打印一律走 panic_log::printk（内部 = klog::vprintkv2 + 后端分发）；
//     本文件不再自己拼十六进制/十进制，也不碰 I/O 指令；
//   · 串口端口来自 bbs->COM1_port_addr（0 = 静默），端口编程与轮询发送归
//     serial_module，介质适配（'\n'→"\r\n"）归串口后端。
// ============================================================================

extern "C" {
extern uint64_t vec_stub_table[256];   // entry.asm 产出
}

namespace {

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

    // 后端挂载：此后打印只认 panic_log::printk（格式化 = klog::vprintkv2）。
    // 将来新增 GOP / pstore 后端时，在这里多挂一行即可，下面的调用点不动。
    panic_serial_backend_attach();

    panic_log::printk("\n");
    panic_log::printk("================ SPARROWOS PANIC.ELF (MVP) ================\n");
    // 十六进制统一 "0x" + 16 位零填充（%016lX），与上一版人工拼的宽度/大小写一致。
    panic_log::printk("bbs_pa=0x%016lX  vbase=0x%016lX\n",
                     (unsigned long)bbs_pa, (unsigned long)vbase);
    panic_log::printk("panic_table_root=0x%016lX  cr3=0x%016lX\n",
                     (unsigned long)bbs->panic_table_root, (unsigned long)read_cr3());
    panic_log::printk("whistle_x2apic_id=%u  logical_cpus=%u\n",
                     (unsigned)bbs->whistle_blowser_x2apic_id,
                     (unsigned)bbs->logical_processor_count);
    panic_log::printk("will: %s\n", bbs->will[0] ? bbs->will : "(empty)");
    panic_log::printk("================ PANIC.ELF halted (MVP) =================\n");

    halt_forever();
}

// 256 个桩的公共出口：上下文已由 entry.asm 推好（GPR 快照 @rdi）。
// MVP：只留一行"二次故障"标记，然后停机——不展开、不再嵌套打印。
extern "C" [[noreturn]] void panic_vec_demux_cpp(void* /*ctx*/)
{
    panic_log::printk("\n!!! PANIC-IN-PANIC: fault inside panic.elf — halted !!!\n");
    halt_forever();
}
