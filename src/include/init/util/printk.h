#pragma once
#include "abi/base_types.h"
/**
 * printk（init.elf 专用）—— 与 kernel.elf 的 log/printk.h【完全独立】，只共享格式化核心。
 *
 * init.elf 场景：单线程顺序执行、完成单一工作，无调度 / IRQ / 并发。因此本面层：
 *   · 无 level  —— init 全是顺序过程记录，不进严重度过滤体系；
 *   · 无 ts     —— 早期无时基；日志时间戳省略；
 *   · 无锁自持 —— 单线程顺序执行；写环仍走环自身的 write_record（irq-save），
 *     与 kernel 侧同一入口，不在本面层另造锁。
 *
 * 固定文本前缀 "[INIT] "（标识「初始化阶段文本」），并硬编码【广播】三条腿：
 *   ① 内存环（DmesgRingBuffer_v2 结构化记录；待 soul / 环头下沉 abi/ 后接入）
 *   ② GOP 文本控制台
 *   ③ UART（基址来自 loader 包字段 / kernel 侧资产，不写死 COM1；
 *      受 /boot.cfg 的 init.uart 运行期闸门约束 —— 实体机往往没有外显 UART）
 *
 * 唯一 formatter 仍是 klog::vprintkv2（log/vprintkv2.h，freestanding，双向共用）。
 */
#include "log/vprintkv2.h"

namespace klog { }
using klog::LOG_LINE_MAX;

#if defined(__GNUC__)
#  define INIT_PRINTK_ATTR(fmt_idx, arg_idx) \
        __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#  define INIT_PRINTK_ATTR(fmt_idx, arg_idx)
#endif

// init.elf 的唯一日志出口：固定 "[INIT] " 前缀 + 落环（本轮），无 level / 无 ts / 无锁。
// 全局函数（对齐 bsp_kout 的调用手感）：调用点直接 init_printk(...)，【不写】[INIT]。
void init_printk(const char* fmt, ...) INIT_PRINTK_ATTR(1, 2);

// GOP 文本后端运行期开关（/boot.cfg 的 init.log.gop）。
// 初值 = 编译期 INIT_LOG_GOP；init_boot_cfg_load 解析后按配置覆盖。
void init_printk_set_gop(bool enabled);

// 读回当前状态。存在的唯一理由：需要"临时关屏再恢复"的代码（如行锤实验窗口）
// 必须能保存现场 —— 直接把 true 写回去会盖掉 /boot.cfg 的 init.log.gop=0。
bool init_printk_gop_enabled();

// UART 文本后端运行期开关（/boot.cfg 的 init.uart）。
// 初值 = 编译期 INIT_LOG_UART；init_boot_cfg_load 解析后按配置覆盖。
//
// 为什么需要这个闸门：实体机（LpVice / PSLaptop）是没有外显 UART 的现代 PC，
// 串口顶多是固件遗留的一个"看起来存在"的端口 0x3F8。轮询发送在那种端口上
// 除了白等 LSR.THRE 没有任何产出，而 init 期一行日几百微秒的量级会累积。
// 关掉它只影响「上不上串口」：ring_log 照常记录（leave_with_log 落盘仍有效），
// GOP 后端按 init.log.gop 独立放行。
// 注意边界：init_fatal 的收尸路径【不】受本开关约束 —— 死给你看的时候必须有话说。
void init_printk_set_uart(bool enabled);

// 读回当前状态。同 GOP：需要"临时关掉再恢复"的代码必须保存现场，
// 别把 true 写回去盖掉 /boot.cfg 的 init.uart=0。
bool init_printk_uart_enabled();

// 便利：printf → 调用方缓冲区（用于循环拼一行等多段组装），返回写入字节数。
// 与 init_printk 共用同一 formatter；不落环、不广播。
inline u32 init_format(char* out, u32 cap, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    u64 r = klog::vprintkv2(fmt, ap, out, cap);
    va_end(ap);
    return (u32)(r & 0xFFFFFFFFu);
}
