// ════════════════════════════════════════════════════════════════
// cmos_rtc.cpp — MC146818 只读读取（init / panic 共用）
//
// 寄存器口径与 kernel rtc.cpp 一致（0x00 秒 … 0x09 年，0x32 世纪）：
//   · 0x0A STATUSA.UIP[7]：更新中，置位期间不要读；
//   · 0x0B STATUSB：bit2 = 二进制模式，bit1 = 24 小时制；
//   · 12 小时制下 hour 的 bit7 = PM，12 点折算为 0 点。
//
// 端口访问用裸 asm（不依赖 <sys/io.h>）：本 TU 要同时进 init.elf /
// panic.elf，二者都没有宿主头文件。
// ════════════════════════════════════════════════════════════════
#include "util/cmos_rtc.h"

namespace {

constexpr uint16_t RTC_ADDR   = 0x70;
constexpr uint16_t RTC_DATA   = 0x71;
constexpr uint8_t  REG_SEC    = 0x00;
constexpr uint8_t  REG_MIN    = 0x02;
constexpr uint8_t  REG_HOUR   = 0x04;
constexpr uint8_t  REG_DAY    = 0x07;
constexpr uint8_t  REG_MONTH  = 0x08;
constexpr uint8_t  REG_YEAR   = 0x09;
constexpr uint8_t  REG_CENT   = 0x32;
constexpr uint8_t  REG_STATUSA = 0x0A;
constexpr uint8_t  REG_STATUSB = 0x0B;
constexpr uint8_t  UIP_BIT     = 0x80;

inline uint8_t port_inb(uint16_t port)
{
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

inline void port_outb(uint16_t port, uint8_t v)
{
    asm volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

// 只写索引端口（地址锁存），数据端口只读 —— 见头文件的只读纪律。
inline uint8_t cmos_in(uint8_t reg)
{
    port_outb(RTC_ADDR, reg);
    return port_inb(RTC_DATA);
}

inline bool uip_busy()
{
    return (cmos_in(REG_STATUSA) & UIP_BIT) != 0;
}

inline uint8_t bcd2bin(uint8_t bcd)
{
    return (uint8_t)((bcd & 0x0F) + ((bcd >> 4) * 10));
}

}  // namespace

bool cmos_is_leap(uint16_t y)
{
    return (y % 400 == 0) || (y % 4 == 0 && y % 100 != 0);
}

uint8_t cmos_days_in_month(uint16_t year, uint8_t month)
{
    static const uint8_t dpm[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    uint8_t d = dpm[month - 1];
    if (month == 2 && cmos_is_leap(year)) d = 29;
    return d;
}

bool cmos_datetime_valid(const cmos_datetime& t)
{
    if (t.month < 1 || t.month > 12) return false;
    if (t.day < 1 || t.day > cmos_days_in_month(t.year, t.month)) return false;
    if (t.hour > 23 || t.minute > 59 || t.second > 59) return false;
    return true;
}

bool cmos_read_datetime(cmos_datetime* out)
{
    if (out == nullptr) return false;

    // UIP 落下再读（最多 10 轮；与历史实现同策略，绝不无限等）。
    for (int i = 0; i < 10 && uip_busy(); ++i)
        for (int j = 0; j < 100; ++j) asm volatile("pause");

    const uint8_t sb  = cmos_in(REG_STATUSB);
    const bool    bin = (sb & 0x04) != 0;
    const bool    h24 = (sb & 0x02) != 0;

    uint8_t sec = cmos_in(REG_SEC);
    uint8_t min = cmos_in(REG_MIN);
    uint8_t hr  = cmos_in(REG_HOUR);
    uint8_t day = cmos_in(REG_DAY);
    uint8_t mon = cmos_in(REG_MONTH);
    uint8_t yr  = cmos_in(REG_YEAR);
    uint8_t cen = cmos_in(REG_CENT);

    if (!bin) {
        sec = bcd2bin(sec);
        min = bcd2bin(min);
        day = bcd2bin(day);
        mon = bcd2bin(mon);
        yr  = bcd2bin(yr);
        cen = bcd2bin(cen);
        if (!h24) {
            const bool pm = (hr & 0x80) != 0;
            hr = bcd2bin((uint8_t)(hr & 0x7F));
            if (hr == 12) hr = 0;
            if (pm) hr = (uint8_t)(hr + 12);
        } else {
            hr = bcd2bin(hr);
        }
    } else if (!h24) {
        const bool pm = (hr & 0x80) != 0;
        hr &= 0x7F;
        if (hr == 12) hr = 0;
        if (pm) hr = (uint8_t)(hr + 12);
    }

    // 世纪寄存器缺失的机器上 cen 会是垃圾（常见 0xFF/0x00）。只有
    // "cen 是合法两位十进制且拼出的年份 ≥ 1970" 才采用；否则退回两位年
    // 的常规折中（00..69 → 20xx，70..99 → 19xx），绝不把 0x?? 拼成
    // 3000 年这种离谱值。
    uint16_t year = 0;
    if (cen <= 99 && (uint16_t)(cen * 100 + yr) >= 1970) {
        year = (uint16_t)(cen * 100 + yr);
    } else if (yr <= 69) {
        year = (uint16_t)(2000 + yr);
    } else {
        year = (uint16_t)(1900 + yr);
    }

    cmos_datetime t = { .year = year, .month = mon, .day = day,
                        .hour = hr, .minute = min, .second = sec };
    if (!cmos_datetime_valid(t)) return false;

    *out = t;
    return true;
}

uint64_t cmos_datetime_to_epoch_sec(const cmos_datetime& t)
{
    uint64_t days = 0;
    for (uint16_t y = 1970; y < t.year; ++y)
        days += cmos_is_leap(y) ? 366 : 365;
    for (uint8_t m = 1; m < t.month; ++m)
        days += cmos_days_in_month(t.year, m);
    days += (uint64_t)(t.day - 1);
    return days * 86400ULL + (uint64_t)t.hour * 3600ULL +
           (uint64_t)t.minute * 60ULL + (uint64_t)t.second;
}
