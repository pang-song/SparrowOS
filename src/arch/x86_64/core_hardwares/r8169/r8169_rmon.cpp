// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

/**
 * r8169_rmon.cpp — RMON 计数器 dump 协议（W-W1 的共享基建）
 *
 * 搬运说明（2026-11-04）：本文件的 `rmon_dump` / 日志行原样搬自
 * `r8169_tx_timeline.cpp`，只把"谁在用"变成参数（`who`），行为一字未改。
 * 抽出动机见头文件 —— W-W3 的三方对账必须与 W-W1 共用同一份 dump 逻辑。
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_rmon.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;

namespace {

// ── 计数器布局（linux-7.2.10 `struct rtl8169_counters`，单位：字节偏移）──
constexpr uint32_t kRmonTxPackets   = 0x00;   // u64
constexpr uint32_t kRmonRxPackets   = 0x08;   // u64
constexpr uint32_t kRmonTxErrors    = 0x10;   // u64
constexpr uint32_t kRmonRxErrors    = 0x18;   // u32
constexpr uint32_t kRmonRxMissed    = 0x1c;   // u16
constexpr uint32_t kRmonAlignErrors = 0x1e;   // u16
constexpr uint32_t kRmonTxAborted   = 0x3c;   // u16
constexpr uint32_t kRmonTxUnderrun  = 0x3e;   // u16

uint64_t rd64(const volatile uint8_t* p, uint32_t off)
{
    return *reinterpret_cast<const volatile uint64_t*>(p + off);
}
uint32_t rd32(const volatile uint8_t* p, uint32_t off)
{
    return *reinterpret_cast<const volatile uint32_t*>(p + off);
}
uint16_t rd16(const volatile uint8_t* p, uint32_t off)
{
    return *reinterpret_cast<const volatile uint16_t*>(p + off);
}

} // namespace

namespace r8169 {

rmon_snapshot rmon_read(const volatile uint8_t* base)
{
    rmon_snapshot s{};
    s.tx_packets   = rd64(base, kRmonTxPackets);
    s.rx_packets   = rd64(base, kRmonRxPackets);
    s.tx_errors    = rd64(base, kRmonTxErrors);
    s.rx_errors    = rd32(base, kRmonRxErrors);
    s.rx_missed    = rd16(base, kRmonRxMissed);
    s.align_errors = rd16(base, kRmonAlignErrors);
    s.tx_aborted   = rd16(base, kRmonTxAborted);
    s.tx_underrun  = rd16(base, kRmonTxUnderrun);
    return s;
}

bool rmon_dump(platform& host, controller& ctl, const dma_buffer& block,
               const char* who, const char* tag)
{
    const uint32_t lo = static_cast<uint32_t>(block.pa & 0xFFFFFFFFull);
    const uint32_t hi = static_cast<uint32_t>(block.pa >> 32);
    ctl.w32(R::CounterAddrHigh, hi);
    (void)ctl.r8(R::ChipCmd);                    // rtl_pci_commit
    ctl.w32(R::CounterAddrLow, lo);
    ctl.w32(R::CounterAddrLow, lo | 0x8u);       // CounterDump = 0x8
    (void)ctl.r8(R::ChipCmd);

    const uint64_t start = host.now_us();
    for (;;) {
        const uint32_t v = ctl.r32(R::CounterAddrLow);
        if ((v & 0x9u) == 0) {                   // CounterReset|CounterDump 都清
            host.log(log_level::debug, "%s.rmon: %s dump done", who, tag);
            return true;
        }
        if (host.now_us() - start >= 20000u) {   // 20 ms：Linux 用 10×1000µs
            host.log(log_level::warn,
                     "%s.rmon: %s dump NOT acknowledged "
                     "(CounterAddrLow=0x%x after 20ms; chipcmd=0x%02x)",
                     who, tag, static_cast<unsigned>(v),
                     static_cast<unsigned>(ctl.r8(R::ChipCmd)));
            return false;
        }
    }
}

void rmon_log(platform& host, const char* who, const char* tag,
              const rmon_snapshot& s)
{
    host.log(log_level::info,
             "%s.rmon: %s tx_packets=%lu tx_errors=%lu "
             "tx_aborted=%u tx_underrun=%u | rx_packets=%lu rx_errors=%u "
             "rx_missed=%u align_errors=%u",
             who, tag,
             static_cast<unsigned long>(s.tx_packets),
             static_cast<unsigned long>(s.tx_errors),
             static_cast<unsigned>(s.tx_aborted),
             static_cast<unsigned>(s.tx_underrun),
             static_cast<unsigned long>(s.rx_packets),
             static_cast<unsigned>(s.rx_errors),
             static_cast<unsigned>(s.rx_missed),
             static_cast<unsigned>(s.align_errors));
}

} // namespace r8169
