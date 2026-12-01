#pragma once
/**
 * r8169_tally.hpp — Realtek RTL8169/8168/8125 硬件 tally 计数器块（硬件契约）
 *
 * 定位
 * ----
 *   DTCCR(0x10) 的 dump 是一条**协议**：写高 32 位 → 读一个寄存器做 PCI
 *   commit → 写低 32 位并把命令位置起 → 轮询两位自清。它不是一次普通内存读。
 *   本文件冻结计数器的二进制布局与命令位；触发/轮询顺序写明在注释里，
 *   由各驱动实现（本层不提供函数）。叶子头只 include <stdint.h>/<stddef.h>。
 *
 * 来源
 * ----
 *   · Linux 7.3.5 `r8169_main.c` `struct rtl8169_counters`（L662）；
 *   · Realtek RTL8111B/RTL8168B Registers Datasheet Rev.1.0
 *     §2.2 DTCCR（OFFSET 0010h-0017h）：13 项 tally、64 B、64 B 对齐，
 *     偏移逐项给出（0 TxOk / 8 RxOk / 16 TxER / 24 RxEr / 28 MissPkt /
 *     30 FAE / 32 Tx1Col / 36 TxMCol / 40 RxOkPhy / 48 RxOkBrd /
 *     56 RxOkMul / 60 TxAbt / 62 TxUndrn）。
 *
 * 已确认的坑（真机 + Linux 注释）
 * ----------------------------
 *   · 部分芯片在 `CmdRxEnb=0` 时不肯 dump（Linux 注释原话），需要受控回退；
 *   · 采样窗口：确认 dump 完成后、读那块 DMA 前必须显式加内存屏障；
 *   · `TxUndrn` 是这套硬件里唯一明确署名 "underrun" 的观测面，原文标注
 *     "only possible on jumbo frames"；TX 描述符**没有**错误位，所以
 *     “哪一帧欠载”查不出来，只能按秒对账；
 *   · `CounterDump` 是非破坏性快照（可反复 dump）；`CounterReset` 会抹掉
 *     开机以来的累计，常规统计不要用 Reset。
 */
#include <stdint.h>
#include <stddef.h>

namespace r8169_abi {
namespace tally {

// ════════════════════════════════════════════════════════════════
// 计数器块布局（小端；DMA 目标必须 64 B 对齐）
// ════════════════════════════════════════════════════════════════

/// Linux `struct rtl8169_counters` 的前 64 B（8168 代），8125 追加字段在后。
struct counters {
    uint64_t tx_packets;        // 0x00 TxOk
    uint64_t rx_packets;        // 0x08 RxOk
    uint64_t tx_errors;         // 0x10 TxER（abort+carrier lost+underrun+collision）
    uint32_t rx_errors;         // 0x18 RxEr
    uint16_t rx_missed;         // 0x1c MissPkt
    uint16_t align_errors;      // 0x1e FAE
    uint32_t tx_one_collision;  // 0x20 Tx1Col
    uint32_t tx_multi_collision;// 0x24 TxMCol
    uint64_t rx_unicast;        // 0x28 RxOkPhy
    uint64_t rx_broadcast;      // 0x30 RxOkBrd
    uint32_t rx_multicast;      // 0x38 RxOkMul
    uint16_t tx_aborted;        // 0x3c TxAbt
    uint16_t tx_underrun;       // 0x3e TxUndrn（仅 jumbo 可能出现）

    // ── 8125 新增（8168 不写这段；块尺寸仍按 64 B 处理）──────────────
    uint64_t tx_octets;         // 0x40
    uint64_t rx_octets;         // 0x48
    uint64_t rx_multicast64;    // 0x50
    uint64_t tx_unicast64;      // 0x58
    uint64_t tx_broadcast64;    // 0x60
    uint64_t tx_multicast64;    // 0x68
    uint32_t tx_pause_on;       // 0x70
    uint32_t tx_pause_off;      // 0x74
    uint32_t tx_pause_all;      // 0x78
    uint32_t tx_deferred;       // 0x7c
    uint32_t tx_late_collision; // 0x80
    uint32_t tx_all_collision;  // 0x84
    uint32_t tx_aborted32;      // 0x88
    uint32_t align_errors32;    // 0x8c
    uint32_t rx_frame_too_long; // 0x90
    uint32_t rx_runt;           // 0x94
    uint32_t rx_pause_on;       // 0x98
    uint32_t rx_pause_off;      // 0x9c
    uint32_t rx_pause_all;      // 0xa0
    uint32_t rx_unknown_opcode; // 0xa4
    uint32_t rx_mac_error;      // 0xa8
    uint32_t tx_underrun32;     // 0xac
    uint32_t rx_mac_missed;     // 0xb0
    uint32_t rx_tcam_dropped;   // 0xb4
    uint32_t tdu;               // 0xb8
    uint32_t rdu;               // 0xbc
};

inline constexpr uint32_t kBytes8168 = 64;   // 8168 代 dump 块
inline constexpr uint32_t kBytesFull = 192;  // Linux 全结构（含 8125 扩展）
inline constexpr uint32_t kAlignment = 64;   // CntrAddr[5:0] 被硬件忽略

// 常用字段偏移（判据代码直接引用，避免手抄魔数）
inline constexpr uint32_t off_tx_packets  = 0x00;
inline constexpr uint32_t off_rx_packets  = 0x08;
inline constexpr uint32_t off_tx_errors   = 0x10;
inline constexpr uint32_t off_rx_errors   = 0x18;
inline constexpr uint32_t off_rx_missed   = 0x1c;
inline constexpr uint32_t off_align_errors = 0x1e;
inline constexpr uint32_t off_tx_aborted  = 0x3c;
inline constexpr uint32_t off_tx_underrun = 0x3e;

// ════════════════════════════════════════════════════════════════
// DTCCR 协议常量（配合 r8169_csr.hpp / r8169_csr_bits.hpp）
// ════════════════════════════════════════════════════════════════
// 完成判据：`(CounterAddrLow & DTCCR_CMD_MASK) == 0`。
inline constexpr uint32_t DTCCR_CMD_MASK = 0x09; // CounterReset | CounterDump

static_assert(sizeof(counters) == kBytesFull, "counters 总长 192 B");
static_assert(offsetof(counters, tx_packets)  == off_tx_packets,  "tx_packets");
static_assert(offsetof(counters, rx_packets)  == off_rx_packets,  "rx_packets");
static_assert(offsetof(counters, tx_errors)   == off_tx_errors,   "tx_errors");
static_assert(offsetof(counters, rx_errors)   == off_rx_errors,   "rx_errors");
static_assert(offsetof(counters, rx_missed)   == off_rx_missed,   "rx_missed");
static_assert(offsetof(counters, align_errors) == off_align_errors, "align_errors");
static_assert(offsetof(counters, tx_aborted)  == off_tx_aborted,  "tx_aborted");
static_assert(offsetof(counters, tx_underrun) == off_tx_underrun, "tx_underrun");
static_assert(kBytes8168 <= kBytesFull, "8168 块在全结构内");
static_assert((kAlignment & (kAlignment - 1u)) == 0u, "64 B 对齐幂次");
static_assert(DTCCR_CMD_MASK == 0x09u, "DTCCR 命令掩码");

} // namespace tally
} // namespace r8169_abi
