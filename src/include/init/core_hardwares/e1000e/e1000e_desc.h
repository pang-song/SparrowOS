#pragma once
/**
 * e1000e_desc.h — Intel e1000e TX/RX 描述符（硬件契约）
 *
 * 来源：Linux 7.2.10 `drivers/net/ethernet/intel/e1000e/hw.h`。
 *   · 只做语法移植：`__le64/__le32/__le16/u8` → `uint64_t/uint32_t/uint16_t/uint8_t`；
 *   · 字段名、嵌套层级、注释语义保持不变（`read` / `wb` / `lower` / `upper` /
 *     `flags` / `fields` 都是 Linux 代码直接点出来的名字，改了就失去可对拍性）；
 *   · 本文件不定义命令位（`E1000_TXD_CMD_*` / `E1000_RXD_STAT_*`）——那些在
 *     e1000e_defs.h，避免“结构 + 位”混成一份无法审计的巨物。
 *
 * 端序：x86_64 小端；下面用 `__BYTE_ORDER__` 在编译期钉死，宿主单测误跑大端就报错。
 *
 * 对齐契约（以 Linux e1000e 源码/驱动行为为准，不以 I210/igb 数据手册为准）：
 *   1. descriptor 条目本身：16B（legacy TX/extended RX/context）或 32B
 *      （packet split），static_assert 把尺寸锁死；
 *   2. descriptor ring 的**内存分配**：e1000e 驱动在
 *      `e1000e_setup_tx_resources()` / `e1000e_setup_rx_resources()` 里做
 *          ring->size = ALIGN(count * desc_size, 4096);
 *          ring->desc = dma_alloc_coherent(...);
 *      也就是 ring 基址按 4KB 对齐、分配长度向上取整到 4KB。我们镜像这个
 *      行为；不要拿 I210 数据手册的 128B / 0xC000 口径来套 e1000e；
 *   3. 数据包缓冲区地址：`descriptor.buffer_addr` 没有显式对齐要求。
 *      e1000e 驱动 RX 用 `__netdev_alloc_skb_ip_align()`（预留
 *      `NET_IP_ALIGN=2`）再 `dma_map_single(skb->data)`；TX 也是
 *      `dma_map_single(skb->data + offset)`。源码里没有 16B/128B 的
 *      包缓冲区对齐检查。
 *
 * ⚠ I210/I211 属于 igb 家族，不是 e1000e。两者思想相近，但寄存器偏移和
 *   实现细节不同：例如 RDBAL(0) 在 e1000e `regs.h` 是 0x02800，在 I210
 *   数据手册是 0xC000 + 0x40*n。I210 只能当“邻居参考”，不能当契约。
 *
 * 使用纪律：
 *   · 这些结构是 **DMA 共享内存**，不是普通对象。读写必须走 volatile 指针或
 *     memcpy；不要依赖编译器对普通非 volatile 对象的缓存/重排；
 *   · e1000e 的 RX 只使用 extended（非 packet split 时）或 packet split；
 *     legacy RX descriptor（老 e1000 驱动里的 `struct e1000_rx_desc`）不在此列——
 *     那是另一颗驱动的 ABI，混用会把 length/status 解释错位；
 *   · 本文件不假设 `packed` 之外的对齐，静态断言失败时先查字段类型而不是加 padding。
 */
#include <stdint.h>

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#  error "e1000e descriptors are little-endian; this target is big-endian"
#endif

namespace e1000e {
namespace desc {

// ── Packet Split 缓冲数量 ──────────────────────────────────────
// 一个包头缓冲 + 三个数据缓冲；e1000e 的 PS_PAGE_BUFFERS 是数据缓冲数。
inline constexpr uint32_t MAX_PS_BUFFERS = 4;
inline constexpr uint32_t PS_PAGE_BUFFERS = MAX_PS_BUFFERS - 1;

// ════════════════════════════════════════════════════════════════
// Receive Descriptor — Extended（16B）
//
// read 视图：驱动填 buffer_addr；reserved 必须为 0。
// wb   视图：硬件回写。mrq/rss 是 multi-queue 信息；status_error 是扩展状态；
//            length 是整包长度（SECRC=1 时不含 FCS）；vlan 是 VLAN tag。
// ════════════════════════════════════════════════════════════════
union rx_desc_extended {
    struct {
        uint64_t buffer_addr;
        uint64_t reserved;
    } read;

    struct {
        struct {
            uint32_t mrq;              // Multiple Rx Queues
            union {
                uint32_t rss;          // RSS Hash
                struct {
                    uint16_t ip_id;    // IP id
                    uint16_t csum;     // Packet Checksum
                } csum_ip;
            } hi_dword;
        } lower;
        struct {
            uint32_t status_error;     // ext status/error
            uint16_t length;
            uint16_t vlan;             // VLAN tag
        } upper;
    } wb;
} __attribute__((packed));

// ════════════════════════════════════════════════════════════════
// Receive Descriptor — Packet Split（32B）
//
// read 视图：四个 buffer_addr，buf0 收协议头，buf1..3 收数据。
// wb   视图：length0 是头缓冲长度；upper.length[] 是数据缓冲长度。
// ════════════════════════════════════════════════════════════════
union rx_desc_packet_split {
    struct {
        uint64_t buffer_addr[MAX_PS_BUFFERS];
    } read;

    struct {
        struct {
            uint32_t mrq;              // Multiple Rx Queues
            union {
                uint32_t rss;          // RSS Hash
                struct {
                    uint16_t ip_id;    // IP id
                    uint16_t csum;     // Packet Checksum
                } csum_ip;
            } hi_dword;
        } lower;
        struct {
            uint32_t status_error;     // ext status/error
            uint16_t length0;          // length of buffer 0
            uint16_t vlan;             // VLAN tag
        } middle;
        struct {
            uint16_t header_status;
            uint16_t length[PS_PAGE_BUFFERS];  // length of buffers 1-3
        } upper;
        uint64_t reserved;
    } wb;
} __attribute__((packed));

// ════════════════════════════════════════════════════════════════
// Transmit Descriptor — Legacy（16B）
//
// lower.flags.length = 数据长度；cso/cmd 是 legacy 控制字段。
// upper.fields.status 由硬件回写（DD 等）；css/special 在 legacy 模式不使用。
//
// 注意：e1000e 的普通发包路径仍是 legacy（DEXT=0）。MVP 只需
//   cmd = EOP | IFCS | RS，cso/css/special = 0；
// 只有 TSO/校验和卸载才切到 data_desc（DEXT=1）。
// ════════════════════════════════════════════════════════════════
struct tx_desc {
    uint64_t buffer_addr;   // Address of the descriptor's data buffer

    union {
        uint32_t data;
        struct {
            uint16_t length;    // Data buffer length
            uint8_t  cso;       // Checksum offset
            uint8_t  cmd;       // Descriptor control
        } flags;
    } lower;

    union {
        uint32_t data;
        struct {
            uint8_t  status;    // Descriptor status
            uint8_t  css;       // Checksum start
            uint16_t special;
        } fields;
    } upper;
} __attribute__((packed));

// ════════════════════════════════════════════════════════════════
// Offload Context Descriptor（16B）
// 只有需要 TSO / 校验和卸载时才使用；MVP 不碰。
// ════════════════════════════════════════════════════════════════
struct context_desc {
    union {
        uint32_t ip_config;
        struct {
            uint8_t  ipcss;     // IP checksum start
            uint8_t  ipcso;     // IP checksum offset
            uint16_t ipcse;     // IP checksum end
        } ip_fields;
    } lower_setup;

    union {
        uint32_t tcp_config;
        struct {
            uint8_t  tucss;     // TCP checksum start
            uint8_t  tucso;     // TCP checksum offset
            uint16_t tucse;     // TCP checksum end
        } tcp_fields;
    } upper_setup;

    uint32_t cmd_and_length;

    union {
        uint32_t data;
        struct {
            uint8_t  status;    // Descriptor status
            uint8_t  hdr_len;   // Header length
            uint16_t mss;       // Maximum segment size
        } fields;
    } tcp_seg_setup;
} __attribute__((packed));

// ════════════════════════════════════════════════════════════════
// Offload Data Descriptor（16B）
// DEXT=1 时的数据描述符；普通 legacy 发包不用。
// ════════════════════════════════════════════════════════════════
struct data_desc {
    uint64_t buffer_addr;
    union {
        uint32_t data;
        struct {
            uint16_t length;
            uint8_t  typ_len_ext;
            uint8_t  cmd;
        } flags;
    } lower;
    union {
        uint32_t data;
        struct {
            uint8_t  status;
            uint8_t  popts;     // Packet Options
            uint16_t special;
        } fields;
    } upper;
} __attribute__((packed));

// ── 尺寸/偏移自检：与 Linux 的 `sizeof`/字段布局逐条对齐 ──
static_assert(sizeof(rx_desc_extended) == 16, "extended RX descriptor must be 16B");
static_assert(sizeof(rx_desc_packet_split) == 32, "packet split RX descriptor must be 32B");
static_assert(sizeof(tx_desc) == 16, "legacy TX descriptor must be 16B");
static_assert(sizeof(context_desc) == 16, "context descriptor must be 16B");
static_assert(sizeof(data_desc) == 16, "data descriptor must be 16B");

static_assert(__builtin_offsetof(rx_desc_extended, wb.lower) == 0, "RX wb.lower");
static_assert(__builtin_offsetof(rx_desc_extended, wb.upper) == 8, "RX wb.upper");
static_assert(__builtin_offsetof(rx_desc_packet_split, wb.middle) == 8, "PS wb.middle");
static_assert(__builtin_offsetof(rx_desc_packet_split, wb.upper) == 16, "PS wb.upper");
static_assert(__builtin_offsetof(rx_desc_packet_split, wb.reserved) == 24, "PS wb.reserved");

static_assert(__builtin_offsetof(tx_desc, lower) == 8, "TX lower");
static_assert(__builtin_offsetof(tx_desc, upper) == 12, "TX upper");
static_assert(__builtin_offsetof(tx_desc, lower.flags.length) == 8, "TX length");
static_assert(__builtin_offsetof(tx_desc, lower.flags.cmd) == 11, "TX cmd");
static_assert(__builtin_offsetof(tx_desc, upper.fields.status) == 12, "TX status");

// ── 对齐常量（以 Linux e1000e 驱动行为为准）──────────────────
// DESC_ALIGN / PS_DESC_ALIGN 是**单个描述符的步进**，不是 ring 基址。
// RING_ALLOC_ALIGN 镜像 e1000e 的 ALIGN(ring->size, 4096) +
// dma_alloc_coherent 的页对齐；RING_LEN_ALIGN 是 128B 粒度，
// 只要 count 取 8 的倍数（16B 描述符）就自动满足。
// 数据包缓冲区（descriptor.buffer_addr）不受这些常量约束。
inline constexpr uint32_t DESC_ALIGN       = 16;
inline constexpr uint32_t PS_DESC_ALIGN    = 32;
inline constexpr uint32_t RING_ALLOC_ALIGN = 4096;
inline constexpr uint32_t RING_LEN_ALIGN   = 128;

} // namespace desc
} // namespace e1000e
