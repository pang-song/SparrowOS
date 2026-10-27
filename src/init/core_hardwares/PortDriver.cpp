#include "init/core_hardwares/PortDriver.h"
#include <sys/io.h>

// g_uart_base_port（裁决 C：包字段 uart_base_port 是权威值，不再写死 COM1）
// 的权威声明在 PortDriver.h，定义在 init_fatal.cpp——那个 TU 同时链进
// kernel.elf（kernel 拿不到包字段，默认 0x3F8 = 现状不变）；init.elf 由
// init_main 在第一次串口输出前覆写为包字段值。

static int uart_is_stuck = 0;  // 串口不通就不重试了

void uart_write(const char* buf, uint64_t len)
{
    if (!buf || len == 0) return;
    if (g_uart_base_port == 0) return;   // 无串口：no-op，绝不轮询不存在端口的 LSR
    if (uart_is_stuck) return;
    const uint16_t base = (uint16_t)g_uart_base_port;
    for (uint64_t i = 0; i < len; ++i) {
        int timeout = 100000;
        while ((inb(base + 5) & 0x20) == 0) {
            if (--timeout == 0) {
                uart_is_stuck = 1;
                return;
            }
        }
        outb(buf[i], base);
    }
}
// 初始化串口（无串口时直接跳过——裁决 C：不许对不存在的端口做任何 IO）
void serial_init_stage1() {
    if (g_uart_base_port == 0) return;
    const uint16_t base = (uint16_t)g_uart_base_port;
    // 禁用中断
    outb(0x00, base + 1);
    
    // 设置波特率(115200)
    outb(0x80, base + 3);    // 启用DLAB(除数锁存访问位)
    outb(0x01, base + 0);     // 设置除数为1 (低位)
    outb(0x00, base + 1);     // 设置除数为1 (高位)
    
    // 8位数据，无奇偶校验，1位停止位
    outb(0x03, base + 3);
    
    // 启用FIFO，清除接收/发送FIFO缓冲区
    outb(0xC7, base + 2);
    // 启用中断(可选)
   //outb(0x0F, base + 1);
}
