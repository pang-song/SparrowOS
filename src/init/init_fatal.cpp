#include "init/init_fatal.h"
#include "init/core_hardwares/PortDriver.h"  // g_uart_base_port（只用变量，不调 PortDriver 函数）
// ════════════════════════════════════════════════════════════════
// init_fatal.cpp — 收尸者实现
//
// 自包含原则：不依赖 kout / PortDriver 的初始化 / 堆。首错可能发生在
// kout.Init() 之前，因此唯一可靠的输出通道是 UART 裸写。
// ════════════════════════════════════════════════════════════════

// g_uart_base_port 的定义（权威声明见 PortDriver.h；裁决 C）。
// 放在本 TU 而不是 PortDriver.cpp：本 TU 同时链进 kernel.elf。
//   · init.elf ：init_main 入口把 BootInfoHeader_v2::uart_base_port 定格进来；
//   · kernel.elf：exec_env_prepare 在资产表 pour 之后认领 "uart_base scalar"
//                 资产并写进来（init 交接值，不再写死 COM1 0x3F8）。
// 默认 0 = "无串口"（fail-safe：绝不在未知端口轮询 LSR）。任一侧落账之前
// 走到本 TU 的 halt 路径都只会静默停机，不会打坏别的设备。
// 常量初始化，不属"全局 C++ 构造"。
uint32_t g_uart_base_port = 0;

namespace {

// 内联 asm outb（不依赖 <sys/io.h>，freestanding 自包含）
inline void uart_outb(uint8_t val, uint16_t port)
{
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

// 忙等发送保持寄存器为空
inline void uart_wait_thr()
{
    const uint16_t base = (uint16_t)g_uart_base_port;
    for (int i = 0; i < 100000; i++) {
        uint8_t lsr = 0;
        asm volatile("inb %1, %0" : "=a"(lsr) : "Nd"(uint16_t(base + 5)));
        if (lsr & 0x20) return;  // THR 空，可写
    }
}

inline void uart_putc(char c)
{
    if (g_uart_base_port == 0) return;   // 无串口：no-op，绝不轮询不存在端口的 LSR
    uart_wait_thr();
    uart_outb((uint8_t)c, (uint16_t)g_uart_base_port);
}

inline void uart_puts(const char* s)
{
    if (g_uart_base_port == 0) return;   // 无串口：整段跳过
    while (*s) uart_putc(*s++);
}

// 打印一个 u64 的 16 位十六进制（不依赖 kout / format_num_to_buffer）
void uart_puthex(uint64_t v)
{
    static const char hex_digits[] = "0123456789ABCDEF";
    for (int shift = 60; shift >= 0; shift -= 4) {
        uart_putc(hex_digits[(v >> shift) & 0xF]);
    }
}

} // namespace

namespace init_fatal {

void halt(loc_code_t loc)
{
    uart_puts("\r\n[INIT FATAL] LOC=0x");
    uart_puthex(loc);
    uart_puts("\r\n");
    halt_raw();
}

}
