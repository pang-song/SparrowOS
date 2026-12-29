#pragma once
#include "abi/base_types.h"
#include "ktime.h"   // for macro_tm

/**
 * @brief 读取 CMOS RTC 时间
 *
 * 通过 CMOS 端口 (0x70/0x71) 读取 MC146818 RTC。
 * 自动处理 UIP、BCD→二进制、12/24 小时制。
 *
 * @param out 输出 macro_tm，失败时全部填 0
 */
void rtc_read_time(macro_tm* out);

/**
 * @brief macro_tm → Unix 纪元秒（自 1970-01-01 00:00:00 UTC）
 */
u64 macro_tm_to_epoch_sec(const macro_tm* t);

/**
 * @brief Unix 纪元秒 + 毫秒 → macro_tm
 */
void epoch_sec_to_macro_tm(u64 epoch_sec, u16 millisec, macro_tm* out);

// ── 日历辅助（inline，通用） ─────────────────────────────────────

static inline bool rtc_is_leap(u16 y) {
    return (y % 400 == 0) || (y % 4 == 0 && y % 100 != 0);
}

static inline u8 rtc_days_in_month(u16 year, u8 month) {
    static const u8 dpm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (month < 1 || month > 12) return 0;
    u8 d = dpm[month - 1];
    if (month == 2 && rtc_is_leap(year)) d = 29;
    return d;
}
