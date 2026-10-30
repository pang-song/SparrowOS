#include "arch/x86_64/core_hardwares/serial_port.h"

// ============================================================================
// serial_port.cpp — 三端共用轮询串口（16550 兼容）实现
//
// 权威实现来源：kernel.elf 的 x86_arch/PortDriver.cpp（2026-10 之前的两份
// init/kernel 私有实现合并到这里）。init.elf / panic.elf 不再有自己的版本。
//
// 为什么用内联汇编而不是 <sys/io.h>：
//   <sys/io.h> 是 glibc 头，本模块要链进 panic.elf（无运行时、无 libc），
//   宪法 §3.1 也要求零标准库。inb/outb 各自两行 asm，自带即可。
//
// 时序纪律（照抄已验收的 kernel 实现，勿"顺手优化"）：
//   · 先 IER=0 关中断，再动 DLAB/DLL/DLM；
//   · DLAB 只在配置除数期间为 1，LCR 最终写回 0x03（8N1、DLAB=0）；
//   · FCR=0x07：FIFO 开 + 收发 FIFO 复位 + 1 字节触发；
//   · 最后读 LSR/RBR 清残留（上一次运行留下的错误位/字节）。
// ============================================================================

// 定义（声明在头文件里带 C 链接；全局标量本来就不改名，异常入口汇编直接读
// 裸符号 g_uart_base_port 的低 16 位当 I/O 端口）。
uint32_t g_uart_base_port = 0;

namespace {

// 16550 寄存器偏移（DLAB=1 时 +0/+1 变 DLL/DLM，此处按编程期标注）
constexpr uint16_t UART_THR_RBR = 0;   // 写：THR；读：RBR
constexpr uint16_t UART_DLL     = 0;   // DLAB=1 时
constexpr uint16_t UART_IER_DLM = 1;   // IER；DLAB=1 时是 DLM
constexpr uint16_t UART_FCR     = 2;   // 只写
constexpr uint16_t UART_LCR     = 3;
constexpr uint16_t UART_MCR     = 4;
constexpr uint16_t UART_LSR     = 5;

constexpr uint8_t LSR_THRE = 0x20;     // 发送保持寄存器空

inline void port_outb(uint8_t val, uint16_t port)
{
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

inline uint8_t port_inb(uint16_t port)
{
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

// 每次现取，不缓存：基址可能在第一条日志之前才落账（init 早期）。
inline uint16_t base_port() { return (uint16_t)g_uart_base_port; }

}  // namespace

extern "C" void serial_set_base_port(uint32_t port)
{
    // 裁决 C（loader 包字段是唯一权威）：0 或 1..0xFFFF 合法；其余 = 无串口。
    // PC 上不存在合法 UART@0，宁可不写也绝不去轮询不存在端口的 LSR 位。
    g_uart_base_port = (port != 0 && port <= 0xFFFFu) ? port : 0;
}

extern "C" void serial_port_init()
{
    const uint16_t base = base_port();
    if (base == 0) return;   // 无串口：不碰任何端口

    // [1] 关掉所有 UART 中断（IER）
    port_outb(0x00, (uint16_t)(base + UART_IER_DLM));

    // [2] 除数 = 1 → 115200（DLAB=1 期间写 DLL/DLM）
    port_outb(0x80, (uint16_t)(base + UART_LCR));   // LCR.DLAB = 1
    port_outb(0x01, (uint16_t)(base + UART_DLL));
    port_outb(0x00, (uint16_t)(base + UART_IER_DLM));

    // [3] 8 位数据 / 无校验 / 1 停止位，DLAB=0
    port_outb(0x03, (uint16_t)(base + UART_LCR));

    // [4] FIFO：使能 + 清收发 + 1 字节触发
    port_outb(0x07, (uint16_t)(base + UART_FCR));

    // [5] Modem：DTR|RTS，OUT2=0（轮询模式，无中断）
    port_outb(0x03, (uint16_t)(base + UART_MCR));

    // [6] 清残留：LSR 错误位 + 一个残留接收字节
    (void)port_inb((uint16_t)(base + UART_LSR));
    (void)port_inb((uint16_t)(base + UART_THR_RBR));
}

extern "C" void polling_putc(char c)
{
    const uint16_t base = base_port();
    if (base == 0) return;                        // 无串口：no-op
    while ((port_inb((uint16_t)(base + UART_LSR)) & LSR_THRE) == 0) {
        // 等 THRE。端口合法性由 loader 保证（LSR 非浮空且 THRE=1 才交接），
        // 故此处不设超时——超时会让"日志慢"和"串口死"变成同一种静默。
    }
    port_outb((uint8_t)c, (uint16_t)(base + UART_THR_RBR));
}

extern "C" void polling_puts(const char* str, uint64_t len)
{
    if (str == nullptr || len == 0) return;
    if (base_port() == 0) return;                 // 无串口：整段跳过
    for (uint64_t i = 0; i < len; ++i) {
        if (str[i]) polling_putc(str[i]);
    }
}
