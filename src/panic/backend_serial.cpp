#include "abi/base_types.h"
#include "panic/panic_backends.h"
#include "panic/panic_printk.h"
#include "arch/x86_64/core_hardwares/serial_port.h"

// ============================================================================
// backend_serial.cpp — panic 世界的串口后端（16550 轮询，三端共用 serial_module）
//
// 只做介质适配，不做格式化：
//   · 串口终端是 CRLF 语义，'\n' 在这里扩成 "\r\n"；
//     这个改写属于【后端】，不进 panic_log 核心——GOP / pstore 后端不需要它。
//   · 基址 0（bbs 没给端口）时 polling_putc 自己 no-op，本层不再判定一次。
// ============================================================================

namespace {

void serial_sink(const char* buf, u64 len)
{
    if (buf == nullptr) return;
    for (u64 i = 0; i < len; ++i) {
        if (buf[i] == '\n') polling_putc('\r');
        polling_putc(buf[i]);
    }
}

}  // namespace

void panic_serial_backend_attach()
{
    panic_log::attach(serial_sink);
}
