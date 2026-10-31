#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════════
// cmos_rtc — MC146818（CMOS 0x70/0x71）只读读取 + 日历换算（三世界共用）
//
// 为什么要单独一个 TU：
//   init.elf 的墙钟锚点（init_time）、panic.elf 的墙钟锚点（panic_time）
//   都要读同一套 CMOS 寄存器序（UIP 等待 / BCD / 12-24 小时制 / 世纪寄存器）。
//   抄两份 = 两种行为，而时间恰恰是两个世界要"对得上"的东西，所以只留一份。
//
// 只读纪律（panic 世界的硬要求，也适用于全部调用方）：
//   · 只写 **地址锁存端口 0x70**（选索引是读的前提，不是状态改写）；
//   · 从不写数据端口 0x71，从不碰 STATUSB.SET / 中断使能等控制位；
//   · 因此本文件可以安全地在"取证"语境下调用，不会把 RTC 从任何状态里
//     拽出来，也不会改变它正在走的日历。
//
// 备忘：kernel.elf 的 src/arch/x86_64/core_hardwares/x86_arch/rtc.cpp 仍是
// 旧的一份 macro_tm 方言（含 utc_offset 语义），尚未切到本 TU；切换需要
// 单独改 kernel 链接集与 ktime::GetTime_in_os 的行为验证，留给独立提交。
// ════════════════════════════════════════════════════════════════════

struct cmos_datetime {
    uint16_t year;    ///< 完整年份（四位数，世纪寄存器 0x32 可用时）
    uint8_t  month;   ///< 1..12
    uint8_t  day;     ///< 1..31
    uint8_t  hour;    ///< 0..23（12 小时制已折算成 24 小时制）
    uint8_t  minute;  ///< 0..59
    uint8_t  second;  ///< 0..59
};

// 读一次 CMOS 日历。失败（UIP 一直忙 / 字段非法）返回 false，*out 不动。
// 内部最多等 10 轮 UIP（与历史实现同策略）；不重试到永远。
bool cmos_read_datetime(cmos_datetime* out);

// 字段范围校验（month 1..12 / day 1..31 / hour<24 / minute<60 / second<60）。
bool cmos_datetime_valid(const cmos_datetime& t);

// 日历 → Unix 纪元秒（UTC，忽略时区：CMOS 的本地时间按 UTC 解读）。
uint64_t cmos_datetime_to_epoch_sec(const cmos_datetime& t);

bool    cmos_is_leap(uint16_t y);
uint8_t cmos_days_in_month(uint16_t year, uint8_t month);
