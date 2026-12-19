// ════════════════════════════════════════════════════════════════
// printk.cpp（init.elf 专用面层）
//
// 流程：固定 "[INIT] " 前缀（调用点不写，全由函数加）→ vprintkv2 写 body
// → 整条落 ring_log（write_record，ts 调用点采样 now_ts_us() → 头）
// → 文本后端：UART / GOP 两个【运行期】开关，各自独立
//   （/boot.cfg 的 init.uart / init.log.gop），初值 = 编译期 INIT_LOG_UART / INIT_LOG_GOP。
//
// 无 level（固定 INFO）/ 无锁（单线程）/ ts 来自环境提供的 now_ts_us()。
// ════════════════════════════════════════════════════════════════
#include "init/util/printk.h"
#include "init/util/ring_log.h"

// 时基：init.elf 侧由 util/hpet_early.cpp 提供（无 HPET 恒 0）。
// 环（DmesgRingBuffer_v2）不再内部采样，ts 一律调用点传入（2026-12-02）。
extern "C" uint64_t now_ts_us();

// —— 文本后端编译期开关（至少一套宏控制）——
#ifndef INIT_LOG_UART
#  define INIT_LOG_UART 1
#endif
#ifndef INIT_LOG_GOP
#  define INIT_LOG_GOP 0
#endif

#if INIT_LOG_UART
#  include "arch/x86_64/core_hardwares/serial_port.h"   // 三端共用轮询串口：polling_puts()
#endif
#include "init/util/textConsole.h"              // init_textconsole::PutString / PutChar

static const char INIT_PREFIX[] = "[INIT] ";    // 初始化阶段固定标记，函数内部统一加
// init 侧日志无 level API，固定 INFO（与 kernel 侧 klog::level::INFO 同值）。
static constexpr uint8_t kInfoLevel = 1;
// GOP 运行期开关：常量初始化，无全局构造；init_boot_cfg_load 解析配置后覆盖。
static bool s_log_gop = (INIT_LOG_GOP != 0);

// UART 运行期开关：编译期宏 INIT_LOG_UART 只决定"这份映像有没有串口后端"
// （是否 include / 链接 serial_module），跑起来打不打由本 bool 决定。
static bool s_log_uart = (INIT_LOG_UART != 0);

void init_printk_set_gop(bool enabled)
{
    s_log_gop = enabled;
}

bool init_printk_gop_enabled()
{
    return s_log_gop;
}

void init_printk_set_uart(bool enabled)
{
    s_log_uart = enabled;
}

bool init_printk_uart_enabled()
{
    return s_log_uart;
}

// 文本后端前缀 "[<ts_us>] [<seq>] "（body 自带 [INIT]）—— 手写 u64 十进制，免依赖
static uint32_t build_text_prefix(char* out, uint32_t cap, uint64_t ts_us, uint64_t seq)
{
    uint32_t n = 0;
    auto put   = [&](char c) { if (n < cap) out[n] = c; ++n; };
    auto putu  = [&](uint64_t v) {
        char t[24]; int k = 0;
        if (v == 0) t[k++] = '0';
        while (v) { t[k++] = char('0' + (int)(v % 10)); v /= 10; }
        for (int i = k - 1; i >= 0; --i) put(t[i]);
    };
    put('['); putu(ts_us); put(']'); put(' ');
    put('['); putu(seq);   put(']'); put(' ');
    return (n < cap) ? n : cap;
}

void init_printk(const char* fmt, ...)
{
    char buf[klog::LOG_LINE_MAX];

    // 1) 固定前缀（无 level、无 ts）
    uint64_t p = 0;
    while (INIT_PREFIX[p]) { buf[p] = INIT_PREFIX[p]; ++p; }

    // 2) body：唯一 formatter（freestanding 核心）
    va_list ap;
    va_start(ap, fmt);
    uint32_t room = (uint32_t)sizeof(buf) - (uint32_t)p;
    uint64_t res  = klog::vprintkv2(fmt, ap, buf + p, room);
    va_end(ap);

    uint16_t n     = (uint16_t)(res & 0xFFFFFFFFu);   // 实际写入字节数
    uint16_t total = (uint16_t)(p + n);               // [INIT] 前缀计入记录长度

    // 3) 落环：统一走 write_record（环自身 lock，irq-save 原子写）。
    //    init.elf 在 handoff 前是事实上的单写者（IF=0、单 BSP），走同一入口是为了
    //    「一条纪律一套代码」：共享环的写路径只有 write_record 一个。
    log_record_head_compressed hdr =
        ring_log.write_record(buf, total, kInfoLevel,
                              now_ts_us());

    // 4) 文本后端：前缀复用环回传的同一 ts/seq，body 为 buf（含 [INIT]）
    char     pfx[64];
    uint32_t pl = build_text_prefix(pfx, sizeof(pfx), hdr.ts_us, hdr.record_seq);
#if INIT_LOG_UART
    if (s_log_uart) {
        polling_puts(pfx, (uint64_t)pl);
        polling_puts(buf, (uint64_t)total);
        polling_puts("\r\n", 2);
    }
#endif
    if (s_log_gop) {
        init_textconsole::PutString(pfx, pl);
        init_textconsole::PutString(buf, total);
        init_textconsole::PutChar('\n');
    }
}
