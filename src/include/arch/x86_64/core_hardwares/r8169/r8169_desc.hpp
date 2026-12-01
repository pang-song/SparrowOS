#pragma once
/**
 * r8169_desc.hpp — Realtek RTL8169/8168 DMA 描述符二进制布局（硬件契约）
 *
 * 定位
 * ----
 *   描述符是「CPU 与 MAC 共享的 DMA 内存布局」，不是驱动私有结构。任何一份
 *   实现只要字段宽度或顺序错一个，表现是数据面静默错包，而不是编译错误。
 *   所以布局在这里唯一冻结，叶子头只 include <stdint.h>/<stddef.h>。
 *
 * 来源（逐条可 grep 对拍）
 * ----------------------
 *   · Linux 7.3.5 `r8169_main.c`：
 *       `struct TxDesc`（L652）/ `struct RxDesc`（L658）；
 *       `enum rtl_desc_bit`（L581，第一 dword 的 OWN/EOR/FS/LS）；
 *       `enum rtl_tx_desc_bit`（L589，VLAN 位）；
 *       `enum rtl_tx_desc_bit_0`（L600，8169/8168b/810x）；
 *       `enum rtl_tx_desc_bit_1`（L609，8102e/8168c 及以后，Giant Send）；
 *       `enum rtl_rx_desc_bit`（L630，checksum / VLAN 状态）；
 *   · Realtek RTL8111B/RTL8168B Registers Datasheet Rev.1.0 §6.1.1
 *     （Tx 描述符 4 dword：opts1/opts2/addr；FS/LS/EOR、VLAN、checksum）；
 *   · Realtek RTL8100 Programming Guide Rev.1.0 §1.2/1.3（OWN 位与门铃流程）。
 *
 * 布局纪律
 * --------
 *   · 字段顺序、宽度与 Linux 完全一致；`__le*` → `uint*_t`（本内核只跑
 *     x86_64 小端，头文件不引入端序转换）；
 *   · **不加 `volatile`**：描述符是普通内存，访问顺序由 DMA/编译屏障负责，
 *     而不是靠 volatile（Linux 同样不加）；需要 volatile 的是 MMIO，不是这里；
 *   · 每个 struct 用 static_assert 钉死 sizeof 与关键偏移；
 *   · opts1 是「低位长度 + 高位标志」的混合字段，位定义见本文件；
 *   · 环深度 / 缓冲大小 / 队列划分属于驱动策略，不在契约里。
 *
 * 方向提醒（写进注释，防止记反）
 * ----------------------------
 *   · TX：软件写 `opts1 = OWN | len` ⇒ “这块给 MAC”；MAC 完成后清 OWN。
 *   · RX：软件写 `opts1 = OWN | 缓冲大小` ⇒ “这块给你收”；MAC 收完清 OWN，
 *     并把帧长（**含 4 B FCS**）填进低 14 位。软件归还时按
 *     `opts2 → 屏障 → opts1` 的顺序恢复。
 */
#include <stdint.h>
#include <stddef.h>

namespace r8169_abi {
namespace desc {

// ════════════════════════════════════════════════════════════════
// 描述符布局（16 B）
// ════════════════════════════════════════════════════════════════

/// TX 描述符。`opts1` 低位是片段长度，高位是 OWN/EOR/FS/LS 与 offload 位。
struct tx_desc {
    uint32_t opts1;  ///< bit31 OWN | bit30 EOR | bit29 FS | bit28 LS | 低 16 位长度
    uint32_t opts2;  ///< VLAN / checksum offload / MSS
    uint64_t addr;   ///< 数据缓冲物理地址
};

/// RX 描述符。`opts1` 低位是缓冲大小（软件写）/ 帧长（MAC 写）。
struct rx_desc {
    uint32_t opts1;  ///< bit31 OWN | 低 14 位 = 缓冲大小 / 帧长（含 FCS）
    uint32_t opts2;  ///< 802.1Q 标签 / checksum 结果
    uint64_t addr;   ///< 接收缓冲物理地址
};

static_assert(sizeof(tx_desc) == 16, "r8169 TX 描述符必须是 16 字节");
static_assert(sizeof(rx_desc) == 16, "r8169 RX 描述符必须是 16 字节");
static_assert(offsetof(tx_desc, opts1) == 0, "tx_desc.opts1");
static_assert(offsetof(tx_desc, opts2) == 4, "tx_desc.opts2");
static_assert(offsetof(tx_desc, addr) == 8, "tx_desc.addr");
static_assert(offsetof(rx_desc, opts1) == 0, "rx_desc.opts1");
static_assert(offsetof(rx_desc, opts2) == 4, "rx_desc.opts2");
static_assert(offsetof(rx_desc, addr) == 8, "rx_desc.addr");

// ════════════════════════════════════════════════════════════════
// opts1 第一 dword 通用位（enum rtl_desc_bit）
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t DescOwn   = (1u << 31); // 描述符归 NIC 所有
inline constexpr uint32_t RingEnd   = (1u << 30); // 环的最后一个（EOR）
inline constexpr uint32_t FirstFrag = (1u << 29); // 帧的第一个片段（FS）
inline constexpr uint32_t LastFrag  = (1u << 28); // 帧的最后一个片段（LS）

/// opts1 低 14 位在 RX 完成时是帧长（含 4 B FCS）；TX 完成时是发送长度。
inline constexpr uint32_t DESC_LEN_MASK = 0x3fffu;

// ════════════════════════════════════════════════════════════════
// TX opts2 / opts1 的 offload 位（代际两套）
// ════════════════════════════════════════════════════════════════

// 通用（enum rtl_tx_desc_bit）：opts2 的 bit17 = 插 VLAN 标签
inline constexpr uint32_t TxVlanTag = (1u << 17);
// 通用：opts1 的 bit27 = Large Send Offload，MSS 在低 11 位
inline constexpr uint32_t TD_LSO     = (1u << 27);
inline constexpr uint32_t TD_MSS_MAX = 0x07ffu;

// 第一代（enum rtl_tx_desc_bit_0）：8169 / 8168b / 810x（8102e 除外）
inline constexpr uint32_t TD0_MSS_SHIFT = 16;        // MSS 位置（11 位）
inline constexpr uint32_t TD0_TCP_CS    = (1u << 16);
inline constexpr uint32_t TD0_UDP_CS    = (1u << 17);
inline constexpr uint32_t TD0_IP_CS     = (1u << 18);

// 第二代（enum rtl_tx_desc_bit_1）：8102e / 8168c 及以后
inline constexpr uint32_t TD1_GTSENV4   = (1u << 26); // IPv4 Giant Send
inline constexpr uint32_t TD1_GTSENV6   = (1u << 25); // IPv6 Giant Send
inline constexpr uint32_t GTTCPHO_SHIFT = 18;
inline constexpr uint32_t GTTCPHO_MAX   = 0x7f;
inline constexpr uint32_t TCPHO_SHIFT   = 18;
inline constexpr uint32_t TCPHO_MAX     = 0x3ff;
inline constexpr uint32_t TD1_MSS_SHIFT = 18;         // MSS 位置（11 位）
inline constexpr uint32_t TD1_IPv6_CS   = (1u << 28);
inline constexpr uint32_t TD1_IPv4_CS   = (1u << 29);
inline constexpr uint32_t TD1_TCP_CS    = (1u << 30);
inline constexpr uint32_t TD1_UDP_CS    = (1u << 31);

// ════════════════════════════════════════════════════════════════
// RX 完成状态：dword0（opts1）的高位
// datasheet Table 58 / enum rtl_rx_desc_bit / RxStatusDesc
//   注意：PID/IPF/UDPF/TCPF 在 **dword0**，不在 dword1；dword1 只有
//   TAVA（bit16，VLAN 标签可用）与 VLAN tag id（低 12 位）。
// ════════════════════════════════════════════════════════════════
inline constexpr uint32_t RxMAR  = (1u << 27); // 组播地址包
inline constexpr uint32_t RxPAM  = (1u << 26); // 物理地址匹配
inline constexpr uint32_t RxBAR  = (1u << 25); // 广播地址包
inline constexpr uint32_t RxRWT  = (1u << 22); // Receive Watchdog Timeout（>8192 B）
inline constexpr uint32_t RxRES  = (1u << 21); // Receive Error Summary（CRC/RUNT/RWT/FAE）
inline constexpr uint32_t RxRUNT = (1u << 20); // Runt packet（<64 B）
inline constexpr uint32_t RxCRC  = (1u << 19); // CRC error
inline constexpr uint32_t PID1   = (1u << 18); // 协议 ID bit1
inline constexpr uint32_t PID0   = (1u << 17); // 协议 ID bit0
inline constexpr uint32_t IPFail = (1u << 16); // IP checksum 失败
inline constexpr uint32_t UDPFail = (1u << 15); // UDP checksum 失败
inline constexpr uint32_t TCPFail = (1u << 14); // TCP checksum 失败
inline constexpr uint32_t RxProtoUDP  = (PID1);
inline constexpr uint32_t RxProtoTCP  = (PID0);
inline constexpr uint32_t RxProtoIP   = (PID1 | PID0);
inline constexpr uint32_t RxProtoMask = RxProtoIP;
inline constexpr uint32_t RxCSFailMask = (IPFail | UDPFail | TCPFail);

// dword1（opts2）：bit16 = TAVA，低 12 位 = VLAN tag id
inline constexpr uint32_t RxVlanTag    = (1u << 16); // Tag Available
inline constexpr uint32_t RxVlanIdMask = 0x0fffu;

static_assert(DescOwn == 0x80000000u, "desc.OWN");
static_assert(RingEnd == 0x40000000u, "desc.EOR");
static_assert(FirstFrag == 0x20000000u, "desc.FS");
static_assert(LastFrag == 0x10000000u, "desc.LS");
static_assert(DESC_LEN_MASK == 0x3fffu, "desc len mask");
static_assert(RxRWT == 0x00400000u, "RxRWT");
static_assert(RxVlanTag == 0x00010000u, "RxVlanTag (dword1)");

} // namespace desc
} // namespace r8169_abi
