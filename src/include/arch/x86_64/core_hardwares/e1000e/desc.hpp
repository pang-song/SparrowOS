#pragma once
/**
 * desc.hpp — Intel e1000e DMA 描述符二进制布局（硬件契约）
 *
 * 来源：Linux 7.3.5
 *   · `hw.h`  `union e1000_rx_desc_extended`（L246）/ `e1000_rx_desc_packet_split`
 *     （L276）/ `struct e1000_tx_desc`（L307）/ `e1000_context_desc`（L328）/
 *     `e1000_data_desc`（L357）；
 *   · `defines.h` 的 TXD_* / RXD_* / RXDEXT_* / RXDPS_* 位定义；
 *   · `defines.h` 的 REQ_TX/RX_DESCRIPTOR_MULTIPLE、MAX_PS_BUFFERS。
 *
 * 为什么要这层：
 *   描述符是「CPU 与 MAC 共享的 DMA 内存布局」，不是驱动私有结构。任何一份
 *   实现（init / kernel / panic、或将来多队列）只要有一个字段宽度或顺序错了，
 *   表现是数据面静默错包，而不是编译错误。故布局在这里唯一冻结。
 *
 * 布局纪律：
 *   · 字段顺序、宽度、嵌套与 Linux 完全一致；`__le*` → `uint*_t`
 *     （本内核只跑 x86_64 小端，头文件不引入端序转换）；
 *   · 不加 `volatile`：描述符是普通内存，访问顺序由 DMA/编译屏障负责，
 *     而不是靠 volatile（Linux 同样不加）；
 *   · 每个 struct 用 static_assert 钉死 sizeof 与关键偏移；改动即编译期爆错；
 *   · 位域常量按「字段字节」给出数值，行尾注明 Linux 的 dword 原值。
 *     例：`cmd::EOP = 0x01`（Linux `E1000_TXD_CMD_EOP = 0x01000000`，
 *     cmd 字节位于 lower.data bits 24..31）。
 *   · context 描述符的 cmd_and_length 也是「低 16 位长度 + 24..31 命令字节」，
 *     所以 `txd_cmd` 的字节值对 data 与 context 两种描述符通用。
 *
 * 不在本文件：
 *   · 环的深度 / 缓冲大小（Linux `E1000_DEFAULT_TXD` 等）——驱动策略；
 *   · `E1000_RX_DESC_EXT(R, i)` 这类容器宏——我们用类型化环。
 */
#include "abi/base_types.h"
#include <stddef.h>

namespace e1000e_abi {
namespace desc {

// ════════════════════════════════════════════════════════════════
// 环/描述符的硬件约束
// ════════════════════════════════════════════════════════════════
// TX/RX 描述符数量必须是 8 的倍数（defines.h:8）。
inline constexpr u32 REQ_TX_DESCRIPTOR_MULTIPLE = 8; // REQ_TX_DESCRIPTOR_MULTIPLE
inline constexpr u32 REQ_RX_DESCRIPTOR_MULTIPLE = 8; // REQ_RX_DESCRIPTOR_MULTIPLE

// 包拆分描述符：1 个 header + 3 个 data 缓冲。
inline constexpr u32 MAX_PS_BUFFERS  = 4;
inline constexpr u32 PS_PAGE_BUFFERS = MAX_PS_BUFFERS - 1;

// TX 尾指针写回时的 gap（e1000e 写 TDT 前保留的空位，Linux
// `E1000_TX_PTR_GAP`；ich8lan.c:2793 取 `(E1000_TX_PTR_GAP << 2)`）。
inline constexpr u32 TX_PTR_GAP = 0x1F; // E1000_TX_PTR_GAP

// ════════════════════════════════════════════════════════════════
// 描述符布局
// ════════════════════════════════════════════════════════════════

// ── TX 描述符（16 B）────────────────────────────────────────────
// lower.flags.cmd 见 bits::txd_cmd；upper.fields.status 见 bits::txd_stat。
struct tx {
    u64 buffer_addr; ///< 数据缓冲物理地址
    union {
        u32 data;
        struct {
            u16 length; ///< 数据长度
            u8  cso;    ///< Checksum offset（data 描述符里是 DTYP 位）
            u8  cmd;    ///< 描述符控制
        } flags;
    } lower;
    union {
        u32 data;
        struct {
            u8  status;  ///< 描述符状态
            u8  css;     ///< Checksum start
            u16 special;
        } fields;
    } upper;
};

// ── RX 描述符：extended（16 B）──────────────────────────────────
// 读方向：read.buffer_addr；写回：wb.lower / wb.upper。
union rx_extended {
    struct {
        u64 buffer_addr;
        u64 reserved;
    } read;
    struct {
        struct {
            u32 mrq; ///< Multiple Rx Queues
            union {
                u32 rss; ///< RSS Hash
                struct {
                    u16 ip_id; ///< IP id
                    u16 csum;  ///< Packet Checksum
                } csum_ip;
            } hi_dword;
        } lower;
        struct {
            u32 status_error; ///< 扩展 status/error
            u16 length;
            u16 vlan;         ///< VLAN tag（低 12 位见 bits::rxd::SPC_VLAN_MASK）
        } upper;
    } wb;
};

// ── RX 描述符：packet split（32 B）───────────────────────────────
// read 是 4 个缓冲地址（header + 3 data）；写回见 wb。
union rx_packet_split {
    struct {
        u64 buffer_addr[MAX_PS_BUFFERS];
    } read;
    struct {
        struct {
            u32 mrq;
            union {
                u32 rss;
                struct {
                    u16 ip_id;
                    u16 csum;
                } csum_ip;
            } hi_dword;
        } lower;
        struct {
            u32 status_error;
            u16 length0; ///< buffer 0 长度
            u16 vlan;
        } middle;
        struct {
            u16 header_status; ///< 见 bits::rxd_ps::HDRSP
            u16 length[PS_PAGE_BUFFERS]; ///< buffer 1..3 长度
        } upper;
        u64 reserved;
    } wb;
};

// ── Context 描述符（16 B）────────────────────────────────────────
// 卸载上下文（IP/TCP 校验和起止、MSS）。cmd_and_length 的命令位
// 与 data 描述符共用 bits::txd_cmd（位 24..31）。
struct context {
    union {
        u32 ip_config;
        struct {
            u8  ipcss; ///< IP checksum start
            u8  ipcso; ///< IP checksum offset
            u16 ipcse; ///< IP checksum end
        } ip_fields;
    } lower_setup;
    union {
        u32 tcp_config;
        struct {
            u8  tucss; ///< TCP checksum start
            u8  tucso; ///< TCP checksum offset
            u16 tucse; ///< TCP checksum end
        } tcp_fields;
    } upper_setup;
    u32 cmd_and_length; ///< 低 16 位长度 + bits 24..31 命令
    union {
        u32 data;
        struct {
            u8  status;  ///< 描述符状态
            u8  hdr_len; ///< Header length
            u16 mss;     ///< Maximum segment size
        } fields;
    } tcp_seg_setup;
};

// ── Offload data 描述符（16 B）───────────────────────────────────
// 与 tx 同形，仅 lower 的第三字节叫 typ_len_ext。
struct data {
    u64 buffer_addr;
    union {
        u32 data;
        struct {
            u16 length;
            u8  typ_len_ext;
            u8  cmd;
        } flags;
    } lower;
    union {
        u32 data;
        struct {
            u8  status;
            u8  popts;  ///< Packet Options，见 bits::txd_popts
            u16 special;
        } fields;
    } upper;
};

// ════════════════════════════════════════════════════════════════
// 描述符位语义（defines.h）
// ════════════════════════════════════════════════════════════════
namespace bits {

// ── TX 命令字节（lower.flags.cmd，data 描述符）────────────────────
// 同为 context 描述符 cmd_and_length 的 bits 24..31。
namespace txd_cmd {
inline constexpr u8 EOP  = 0x01; // E1000_TXD_CMD_EOP  = 0x01000000
inline constexpr u8 IFCS = 0x02; // E1000_TXD_CMD_IFCS = 0x02000000
inline constexpr u8 IC   = 0x04; // E1000_TXD_CMD_IC   = 0x04000000
inline constexpr u8 RS   = 0x08; // E1000_TXD_CMD_RS   = 0x08000000
inline constexpr u8 RPS  = 0x10; // E1000_TXD_CMD_RPS  = 0x10000000
inline constexpr u8 DEXT = 0x20; // E1000_TXD_CMD_DEXT = 0x20000000
inline constexpr u8 VLE  = 0x40; // E1000_TXD_CMD_VLE  = 0x40000000
inline constexpr u8 IDE  = 0x80; // E1000_TXD_CMD_IDE  = 0x80000000

// TSO context 描述符使用的别名（与上表位置重合，来源于不同手册章节）。
inline constexpr u8 TCP = 0x01; // E1000_TXD_CMD_TCP = 0x01000000（TCP packet）
inline constexpr u8 IP  = 0x02; // E1000_TXD_CMD_IP  = 0x02000000（IP packet）
inline constexpr u8 TSE = 0x04; // E1000_TXD_CMD_TSE = 0x04000000（TCP seg enable）
} // namespace txd_cmd

// DTYP 位落在 cso 字节（lower.data bit 20）。
namespace txd_cso {
inline constexpr u8 DTYP_D = 0x10; // E1000_TXD_DTYP_D = 0x00100000
} // namespace txd_cso

// ── TX 包选项字节（upper.fields.popts）────────────────────────────
namespace txd_popts {
inline constexpr u8 IXSM = 0x01; // E1000_TXD_POPTS_IXSM = 0x01
inline constexpr u8 TXSM = 0x02; // E1000_TXD_POPTS_TXSM = 0x02
} // namespace txd_popts

// ── TX 状态字节（upper.fields.status）─────────────────────────────
namespace txd_stat {
inline constexpr u8 DD = 0x01; // E1000_TXD_STAT_DD = 0x00000001
inline constexpr u8 EC = 0x02; // E1000_TXD_STAT_EC = 0x00000002（Excess Collisions）
inline constexpr u8 LC = 0x04; // E1000_TXD_STAT_LC = 0x00000004（Late Collisions）
inline constexpr u8 TU = 0x08; // E1000_TXD_STAT_TU = 0x00000008（Transmit underrun）
inline constexpr u8 TC = 0x04; // E1000_TXD_STAT_TC = 0x00000004（Tx Underrun，LC 别名）
} // namespace txd_stat

// upper dword 的扩展命令位（timestamps，写入 upper.data）。
namespace txd_upper {
inline constexpr u32 EXTCMD_TSTAMP = 0x00000010; // E1000_TXD_EXTCMD_TSTAMP
} // namespace txd_upper

// ── RX status 字节（wb.upper.status_error 低 8 位）────────────────
namespace rxd_stat {
inline constexpr u8 DD    = 0x01; // E1000_RXD_STAT_DD
inline constexpr u8 EOP   = 0x02; // E1000_RXD_STAT_EOP
inline constexpr u8 IXSM  = 0x04; // E1000_RXD_STAT_IXSM（Ignore checksum）
inline constexpr u8 VP    = 0x08; // E1000_RXD_STAT_VP（IEEE VLAN Packet）
inline constexpr u8 UDPCS = 0x10; // E1000_RXD_STAT_UDPCS
inline constexpr u8 TCPCS = 0x20; // E1000_RXD_STAT_TCPCS
} // namespace rxd_stat

// ── RX error 字节（wb.upper.status_error bits 8..15）──────────────
namespace rxd_err {
inline constexpr u8 CE  = 0x01; // E1000_RXD_ERR_CE（CRC Error）
inline constexpr u8 SE  = 0x02; // E1000_RXD_ERR_SE（Symbol Error）
inline constexpr u8 SEQ = 0x04; // E1000_RXD_ERR_SEQ（Sequence Error）
inline constexpr u8 CXE = 0x10; // E1000_RXD_ERR_CXE（Carrier Extension Error）
inline constexpr u8 TCPE = 0x20; // E1000_RXD_ERR_TCPE（TCP/UDP Checksum Error）
inline constexpr u8 IPE = 0x40; // E1000_RXD_ERR_IPE（IP Checksum Error）
inline constexpr u8 RXE = 0x80; // E1000_RXD_ERR_RXE（Rx Data Error）
} // namespace rxd_err

// 因帧错误应丢包的掩码（legacy 描述符，error 字节）。
inline constexpr u8 RXD_ERR_FRAME_ERR_MASK =  // E1000_RXD_ERR_FRAME_ERR_MASK
    rxd_err::CE | rxd_err::SE | rxd_err::SEQ | rxd_err::CXE | rxd_err::RXE;

// ── extended 描述符 status_error 的扩展位（dword 原值）───────────
namespace rx_ext_staterr {
inline constexpr u32 TST = 0x00000100; // E1000_RXDEXT_STATERR_TST（Time Stamp taken）
inline constexpr u32 CE  = 0x01000000; // E1000_RXDEXT_STATERR_CE
inline constexpr u32 SE  = 0x02000000; // E1000_RXDEXT_STATERR_SE
inline constexpr u32 SEQ = 0x04000000; // E1000_RXDEXT_STATERR_SEQ
inline constexpr u32 CXE = 0x10000000; // E1000_RXDEXT_STATERR_CXE
inline constexpr u32 RXE = 0x80000000; // E1000_RXDEXT_STATERR_RXE
} // namespace rx_ext_staterr

inline constexpr u32 RXDEXT_ERR_FRAME_ERR_MASK =  // E1000_RXDEXT_ERR_FRAME_ERR_MASK
    rx_ext_staterr::CE | rx_ext_staterr::SE | rx_ext_staterr::SEQ |
    rx_ext_staterr::CXE | rx_ext_staterr::RXE;

// VLAN tag 的 VID 在 wb.upper.vlan 低 12 位（E1000_RXD_SPC_VLAN_MASK）。
inline constexpr u16 RXD_SPC_VLAN_MASK = 0x0FFF;

// ── packet split 描述符 header_status ────────────────────────────
namespace rxd_ps {
inline constexpr u16 HDRSP = 0x00008000; // E1000_RXDPS_HDRSTAT_HDRSP
} // namespace rxd_ps

} // namespace bits

// ════════════════════════════════════════════════════════════════
// 编译期钉死（Linux 同值）
// ════════════════════════════════════════════════════════════════
static_assert(sizeof(tx) == 16);
static_assert(offsetof(tx, buffer_addr) == 0);
static_assert(offsetof(tx, lower) == 8);
static_assert(offsetof(tx, upper) == 12);

static_assert(sizeof(rx_extended) == 16);
static_assert(offsetof(rx_extended, read.buffer_addr) == 0);
static_assert(offsetof(rx_extended, wb.upper.status_error) == 8);
static_assert(offsetof(rx_extended, wb.upper.length) == 12);
static_assert(offsetof(rx_extended, wb.upper.vlan) == 14);

static_assert(sizeof(rx_packet_split) == 32);
static_assert(offsetof(rx_packet_split, read.buffer_addr) == 0);
static_assert(offsetof(rx_packet_split, wb.upper.header_status) == 16);
static_assert(offsetof(rx_packet_split, wb.reserved) == 24);

static_assert(sizeof(context) == 16);
static_assert(offsetof(context, cmd_and_length) == 8);
static_assert(offsetof(context, tcp_seg_setup) == 12);

static_assert(sizeof(data) == 16);
static_assert(offsetof(data, lower) == 8);
static_assert(offsetof(data, upper) == 12);

} // namespace desc
} // namespace e1000e_abi
