#include "abi/base_types.h"
#include "init/init_fatal.h"
#include "arch/x86_64/core_hardwares/serial_port.h"  // 三端共用轮询串口（polling_*）
// ════════════════════════════════════════════════════════════════
// init_fatal.cpp — 收尸者实现
//
// 自包含原则：不依赖 kout / 日志环 / 堆。首错可能发生在任何子系统初始化之前，
// 因此唯一可靠的输出通道是 UART 裸写——那份裸写就是三端共用的 serial_port
// 模块（无 libc、无调度、只认 g_uart_base_port；0 = 无串口 → 全程 no-op）。
//
// g_uart_base_port 的定义已随串口模块收口到 serial_port.cpp；本 TU 只读它：
//   · init.elf ：init_main 入口把 BootInfoHeader_v2::uart_base_port 定格进来；
//   · kernel.elf：exec_env_prepare 认领 "uart_base scalar" 资产后写进来。
// ════════════════════════════════════════════════════════════════

namespace {

// 打印一个 u64 的 16 位十六进制（不依赖 kout / format_num_to_buffer）
void uart_puthex(u64 v)
{
    static const char hex_digits[] = "0123456789ABCDEF";
    for (int shift = 60; shift >= 0; shift -= 4) {
        polling_putc(hex_digits[(v >> shift) & 0xF]);
    }
}

// 定长字符串直写：串口模块的 polling_puts 要显式长度；收尸路径不引 strlen，
// 就地数一遍（几十字节，代价可忽略）。
void uart_puts(const char* s)
{
    u64 n = 0;
    while (s[n] != '\0') ++n;
    polling_puts(s, n);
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
