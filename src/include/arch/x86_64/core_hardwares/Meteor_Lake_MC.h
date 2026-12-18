#pragma once
#include <stdint.h>
#include <stddef.h>

/*
 * Meter_Lake_MC.h —— Meteor Lake（Core Ultra H/U）Host Bridge + 内存控制器
 *                    寄存器布局（二进制契约）
 *
 * 依据
 * ----
 *   Intel-Core-Ultra-H-U-CFG-and-MEM-Registers（a4），章
 *     "D0:F0 Host Bridge and DRAM Controller - Host Bridge/DRAM (part 1/2)"
 *     "D0:F0 Host Bridge and DRAM Controller - MCHBAR Memory Controller (part 1..4)"
 *   §3.8 / §10 / §11 / §12 的寄存器位表。
 *
 * 为什么这两块要放在同一份头文件里
 * --------------------------------
 *   D0:F0 就是 "Host Bridge **and** DRAM Controller" 同一个设备：
 *     - PCI 配置空间（0x00-0xFF）回答"哪些 PA 会被解码成 DRAM"（TOM/TOLUD/
 *       TOUUD/TSEGMB/BGSM/BDSM/DPR + MCHBAR 基址）；
 *     - MCHBAR（128 KB MMIO）回答"落到 DRAM 之后被拆成哪个 MC / 通道 / bank / row"。
 *   L2（PA → {MC, channel, bank, row}）两步都要，拆成两个文件反而要互相对照。
 *
 * 本机实测值（2026-10-31，dev_tools/dram-probe/mchbar_dump）
 * ----------------------------------------------------
 *   PCI 0:0.0 +0x48 = 0x00000000fedc0001   → MCHBAREN=1, base=0x0000_fedc_0000
 *   MC0/MC1 MAD_INTER_CHANNEL = 0x08010001 → DDR5, x32, CH_S_SIZE=16（8.0 GB）
 *   MC0/MC1 MAD_INTRA_CH0/1   = 0x01018100 → eim=1, decoder_ebh=1, bg0hash=A[8]
 *   MC0/MC1 MAD_DIMM_CH0/1    = 0x00000010 → x8, 1 rank, 8.0 GB
 *
 * 布局纪律（与 NVMe/base.h、HPET.h 同规）
 * --------------------------------------
 *   - packed：寄存器之间不允许编译器插入对齐空洞；
 *   - 禁止增删字段、禁止重排；保留区必须原样保留，命名 `reserved_<偏移>`；
 *   - 每个 union 用 static_assert 校验宽度，关键字段用 offsetof 校验偏移，
 *     一旦和手册错位立刻编译期爆错，不允许"运行期才发现写错位"。
 *
 * 本文件只描述布局，不碰 MMIO 访问策略（映射、volatile、跨核可见性）。
 */

namespace MTL {

/* ═══════════════════════════════════════════════════════════════════════════
 * 一、D0:F0 Host Bridge and DRAM Controller —— PCI 配置空间（0x00-0xFF）
 *
 * 只收"地址解码"这条链上用得到的寄存器。0x34 之后的 capability 链表、
 * 0x100 之后的 extended cap 不在本表覆盖范围（本表到 0xFF 为止）。
 * ═══════════════════════════════════════════════════════════════════════════ */
namespace host_bridge {

constexpr uint8_t  BUS_HOST_BRIDGE = 0x00;
constexpr uint8_t  DEV_HOST_BRIDGE = 0x00;
constexpr uint8_t  FUN_HOST_BRIDGE = 0x00;
constexpr uint16_t VENDOR_ID_INTEL = 0x8086;

// ── 0x00 Vendor ID / Device ID ─────────────────────────────────────────
union vid_did_t {
    uint32_t raw;
    struct {
        uint32_t vendor_id : 16;  // [15:0]   Intel = 0x8086
        uint32_t device_id : 16;  // [31:16]  每代 SKU 不同，不作为识别依据
    };
};
static_assert(sizeof(vid_did_t) == 4, "vid_did_t size");

// ── 0x04 PCI Command ───────────────────────────────────────────────────
union pcicmd_t {
    uint16_t raw;
    struct {
        uint16_t io_space          : 1;  // [0]
        uint16_t memory_space      : 1;  // [1]     不开这一位，MCHBAR 窗口不响应
        uint16_t bus_master        : 1;  // [2]
        uint16_t special_cycles    : 1;  // [3]
        uint16_t mem_write_inv     : 1;  // [4]
        uint16_t vga_palette_snoop : 1;  // [5]
        uint16_t parity_err_resp   : 1;  // [6]
        uint16_t reserved0         : 1;  // [7]
        uint16_t serr_enable       : 1;  // [8]
        uint16_t fast_back2back    : 1;  // [9]
        uint16_t interrupt_disable : 1;  // [10]
        uint16_t reserved1         : 5;  // [15:11]
    };
};
static_assert(sizeof(pcicmd_t) == 2, "pcicmd_t size");

// ── 0x06 PCI Status ────────────────────────────────────────────────────
union pcists_t {
    uint16_t raw;
    struct {
        uint16_t reserved0             : 3;  // [2:0]
        uint16_t interrupt_status      : 1;  // [3]
        uint16_t capabilities_list     : 1;  // [4]
        uint16_t mhz66_capable         : 1;  // [5]
        uint16_t reserved1             : 1;  // [6]
        uint16_t fast_back2back_cap    : 1;  // [7]
        uint16_t master_data_parity    : 1;  // [8]
        uint16_t devsel_timing         : 2;  // [10:9]
        uint16_t signaled_target_abort : 1;  // [11]
        uint16_t received_target_abort : 1;  // [12]
        uint16_t received_master_abort : 1;  // [13]
        uint16_t signaled_system_error : 1;  // [14]
        uint16_t detected_parity_error : 1;  // [15]
    };
};
static_assert(sizeof(pcists_t) == 2, "pcists_t size");

// ── 0x08 Revision ID / Class Code ──────────────────────────────────────
union rid_cc_t {
    uint32_t raw;
    struct {
        uint32_t revision_id : 8;  // [7:0]
        uint32_t prog_if     : 8;  // [15:8]
        uint32_t subclass    : 8;  // [23:16]
        uint32_t class_code  : 8;  // [31:24]  Host bridge = 0x06
    };
};
static_assert(sizeof(rid_cc_t) == 4, "rid_cc_t size");

// ── 0x48 MCHBAR Base Address（128 KB，bit0 = 使能）────────────────────
union mchbar_t {
    uint64_t raw;
    struct {
        uint64_t enable    : 1;   // [0]      MCHBAREN
        uint64_t reserved0 : 16;  // [16:1]
        uint64_t base      : 25;  // [41:17]  128 KB 对齐基址
        uint64_t reserved1 : 22;  // [63:42]
    };
};
static_assert(sizeof(mchbar_t) == 8, "mchbar_t size");

constexpr uint64_t MCHBAR_BASE_MASK = 0x0000'003F'FFFE'0000ULL;  // [41:17]
constexpr uint32_t MCHBAR_WINDOW_BYTES = 128u * 1024u;           // 0x20000

// ── 0x50 Graphics Control（stolen 显存，DRAM 里的洞）──────────────────
union ggc_t {
    uint32_t raw;
    struct {
        uint32_t ggclck     : 1;   // [0]      锁存本寄存器
        uint32_t ivd        : 1;   // [1]      0=Device2 认领 VGA
        uint32_t vamen      : 1;   // [2]
        uint32_t reserved0  : 3;   // [5:3]
        uint32_t ggms       : 2;   // [7:6]   GTT stolen，11b = 8 MB
        uint32_t gms        : 8;   // [15:8]  data stolen，单位见手册编码
        uint32_t reserved1  : 16;  // [31:16]
    };
};
static_assert(sizeof(ggc_t) == 4, "ggc_t size");

// ── 0x54 Device Enable ─────────────────────────────────────────────────
union deven_t {
    uint32_t raw;
    struct {
        uint32_t d0en       : 1;   // [0]      硬连 1
        uint32_t reserved0  : 2;   // [2:1]
        uint32_t d1f0en     : 1;   // [3]      deprecated → SOUTH_IOE_DECODE
        uint32_t d2en       : 1;   // [4]      iGPU
        uint32_t reserved1  : 2;   // [6:5]
        uint32_t d4en       : 1;   // [7]      热敏
        uint32_t reserved2  : 2;   // [9:8]
        uint32_t d5en       : 1;   // [10]
        uint32_t reserved3  : 1;   // [11]
        uint32_t d9en       : 1;   // [12]
        uint32_t d6f0en     : 1;   // [13]     deprecated
        uint32_t d14f0en    : 1;   // [14]     VMD
        uint32_t d8en       : 1;   // [15]
        uint32_t d6f2en     : 1;   // [16]
        uint32_t d10en      : 1;   // [17]
        uint32_t d6f1en     : 1;   // [18]     deprecated
        uint32_t reserved4  : 13;  // [31:19]
    };
};
static_assert(sizeof(deven_t) == 4, "deven_t size");

// ── 0x5C DMA Protected Range ───────────────────────────────────────────
// TopOfDPR 同时也是 TSEG 的基址（手册原文）。DPRSIZE 单位 MB，0 = 不保护。
union dpr_t {
    uint32_t raw;
    struct {
        uint32_t lock       : 1;   // [0]
        uint32_t prs        : 1;   // [1]     DPR 保护状态（SW 只读）
        uint32_t epm        : 1;   // [2]     0=DPR 关闭
        uint32_t reserved0  : 1;   // [3]
        uint32_t dprsize    : 8;   // [11:4]  单位 MB，最大 255
        uint32_t reserved1  : 8;   // [19:12]
        uint32_t top_of_dpr : 12;  // [31:20] 单位 1 MB
    };
};
static_assert(sizeof(dpr_t) == 4, "dpr_t size");

// ── 0x60 PCIEXBAR（ECAM 基址，L2 的 ECAM 访问入口）──────────────────
union pciexbar_t {
    uint64_t raw;
    struct {
        uint64_t enable     : 1;   // [0]      PCIEXBAREN
        uint64_t length     : 3;   // [3:1]    000=256MB(255 bus) … 110=4096MB
        uint64_t reserved0  : 22;  // [25:4]
        uint64_t addr       : 16;  // [41:26]  基址（bits 41:32 + ADMSK1024..64）
        uint64_t reserved1  : 22;  // [63:42]
    };
};
static_assert(sizeof(pciexbar_t) == 8, "pciexbar_t size");

// ── 0x68 DMIBAR（Root Complex 寄存器窗口，4 KB）──────────────────────
union dmibar_t {
    uint64_t raw;
    struct {
        uint64_t enable     : 1;   // [0]      DMIBAREN
        uint64_t reserved0  : 11;  // [11:1]
        uint64_t addr       : 30;  // [41:12]  4 KB 对齐
        uint64_t reserved1  : 22;  // [63:42]
    };
};
static_assert(sizeof(dmibar_t) == 8, "dmibar_t size");

// ── 0xA0 TOM / 0xA8 TOUUD（DRAM 窗口上限，1 MB 粒度）─────────────────
//   TOM  : 物理内存总量（不一定等于最高可用地址，中间有洞）
//   TOUUD: 4 GB 以上的可用 DRAM 顶端
//   判据（手册原文）：PA < TOM 且 PA ≥ 4GB 走 TOUUD，PA < TOLUD 走低端窗口。
union mem_top_t {
    uint64_t raw;
    struct {
        uint64_t lock       : 1;   // [0]
        uint64_t reserved0  : 19;  // [19:1]
        uint64_t limit      : 22;  // [41:20]  单位 1 MB
        uint64_t reserved1  : 22;  // [63:42]
    };
};
static_assert(sizeof(mem_top_t) == 8, "mem_top_t size");

// ── 0xB0 BDSM / 0xB4 BGSM / 0xB8 TSEGMB / 0xBC TOLUD ─────────────────
// 这四个都是"32 位、1 MB 对齐的基址 + LOCK"，共用一套布局：
//   BDSM  = 显存 data stolen 基址
//   BGSM  = GTT stolen 基址
//   TSEGMB= SMM TSEG 基址（TSEG 关闭时必须等于 BGSM）
//   TOLUD = 4 GB 以下可用 DRAM 顶端（上面依次是 stolen / GTT / TSEG）
// 行锤实验要打的地址必须落在 TOLUD 之下且不被这四个洞吃掉。
union dram_base_t {
    uint32_t raw;
    struct {
        uint32_t lock       : 1;   // [0]
        uint32_t reserved0  : 19;  // [19:1]
        uint32_t base       : 12;  // [31:20]  单位 1 MB
    };
};
static_assert(sizeof(dram_base_t) == 4, "dram_base_t size");

/*
 * 0x00-0xFF 的完整视图。尾部 0x100 之后是 capability 链表，本表不覆盖。
 * 未列出的偏移一律保留，不做解读。
 */
struct d0f0_cfg_regs_t {
    vid_did_t  vid_did;             // 0x00
    pcicmd_t   pci_command;         // 0x04
    pcists_t   pci_status;          // 0x06
    rid_cc_t   rid_cc;              // 0x08
    uint8_t    reserved_00c[0x48 - 0x0c];

    mchbar_t   mchbar;              // 0x48
    ggc_t      ggc;                 // 0x50
    deven_t    deven;               // 0x54
    uint8_t    reserved_058[0x5c - 0x58];
    dpr_t      dpr;                 // 0x5C
    pciexbar_t pciexbar;            // 0x60
    dmibar_t   dmibar;              // 0x68
    uint8_t    reserved_070[0xa0 - 0x70];

    mem_top_t  tom;                 // 0xA0
    mem_top_t  touud;               // 0xA8
    dram_base_t bdsm;               // 0xB0
    dram_base_t bgsm;               // 0xB4
    dram_base_t tsegmb;             // 0xB8
    dram_base_t tolud;              // 0xBC
    uint8_t    reserved_0c0[0x100 - 0xc0];
} __attribute__((packed));

static_assert(sizeof(d0f0_cfg_regs_t) == 0x100, "D0:F0 cfg 必须覆盖 0x00-0xFF");
static_assert(offsetof(d0f0_cfg_regs_t, mchbar)   == 0x48, "MCHBAR offset");
static_assert(offsetof(d0f0_cfg_regs_t, ggc)      == 0x50, "GGC offset");
static_assert(offsetof(d0f0_cfg_regs_t, deven)    == 0x54, "DEVEN offset");
static_assert(offsetof(d0f0_cfg_regs_t, dpr)      == 0x5C, "DPR offset");
static_assert(offsetof(d0f0_cfg_regs_t, pciexbar) == 0x60, "PCIEXBAR offset");
static_assert(offsetof(d0f0_cfg_regs_t, dmibar)   == 0x68, "DMIBAR offset");
static_assert(offsetof(d0f0_cfg_regs_t, tom)      == 0xA0, "TOM offset");
static_assert(offsetof(d0f0_cfg_regs_t, touud)    == 0xA8, "TOUUD offset");
static_assert(offsetof(d0f0_cfg_regs_t, bdsm)     == 0xB0, "BDSM offset");
static_assert(offsetof(d0f0_cfg_regs_t, bgsm)     == 0xB4, "BGSM offset");
static_assert(offsetof(d0f0_cfg_regs_t, tsegmb)   == 0xB8, "TSEGMB offset");
static_assert(offsetof(d0f0_cfg_regs_t, tolud)    == 0xBC, "TOLUD offset");

} // namespace host_bridge

/* ═══════════════════════════════════════════════════════════════════════════
 * 二、MCHBAR —— Memory Controller 寄存器
 *
 * 窗口划分（手册 §10 开头原文）：
 *   MC0  shared     D800h-DFFFh      channel 0  E000h-E7FFh
 *        channel 1  E800h-EFFFh     broadcast  F000h-F7FFh
 *   MC1  整体 +10000h（shared 1D800h，ch0 1E000h，ch1 1E800h，bcast 1F000h）
 *
 * ⚠ 踩坑记录（2026-10-31）
 *   dev_tools/dram-probe/mchbar_dump 把 E048/E050/E138/E40C/E438 一起印在
 *   "MC0 共享区"标题下 —— 那是**通道 0 窗口**里的寄存器，不是共享区。
 *   当时只读 MC0 的 E0xx，等于只看到一个通道；ACT 计数少一半的同类错误
 *   已经踩过一次（0xD8C0 只读 MC0），端口到 init.elf 时别再照抄标签。
 *
 * ⚠ 另一个坑：PWM_ACT_COUNT 默认不统计真实 ACT。
 *   OS_TELEMETRY_CONTROL(shared+0x210).bit0 必须置 1，且**每个 MC 一份**
 *   （MC0 DA10h / MC1 1DA10h）；ACT 总数 = MC0 计数 + MC1 计数。
 * ═══════════════════════════════════════════════════════════════════════════ */
namespace mc {

constexpr uint32_t MCHBAR_MC0_SHARED_OFFSET = 0xD800;  // 相对 MCHBAR 基址
constexpr uint32_t MC_BLOCK_STRIDE          = 0x10000; // MC1 = MC0 + 64 KB
constexpr uint32_t MC_BLOCK_BYTES           = 0x2000;  // shared/ch0/ch1/bcast 各 2 KB
constexpr uint32_t MC_WINDOW_BYTES          = 0x0800;  // 单个 shared / channel 窗口
constexpr uint32_t MC_COUNT                 = 2;
constexpr uint32_t CHANNELS_PER_MC          = 2;

// ── 地址解码枚举（MAD_* 字段取值）──────────────────────────────────────
enum ddr_type_t : uint8_t {
    DDR_TYPE_RSVD    = 0,
    DDR_TYPE_DDR5    = 1,
    DDR_TYPE_LPDDR5  = 2,
    DDR_TYPE_LPDDR4  = 3,
};

enum ch_width_t : uint8_t {
    CH_WIDTH_x16 = 0,
    CH_WIDTH_x32 = 1,
    CH_WIDTH_x64 = 2,
};

/*
 * bg0hash/bg1hash/bg2hash 的取值：选哪个 DRAM 地址位 XOR 进 BG[n]。
 * 注意这是**DRAM 侧列地址位 A[6..11]**，不是系统物理地址位；
 * 想把它换成 PA 位，要先完成 column 解码，不能直接把 PA[8] 当成 hash 源。
 * 本机实测 bg0hash = 3（A[8]），bg1/bg2 = 0（关闭）。
 */
enum hash_bit_t : uint8_t {
    HASH_DISABLE = 0,
    HASH_A6      = 1,
    HASH_A7      = 2,
    HASH_A8      = 3,
    HASH_A9      = 4,
    HASH_A10     = 5,
    HASH_A11     = 6,  // DDR5 only
};

// ═══ shared 窗口（MC0: D800h-DFFFh）═══════════════════════════════════════

// ── +0x000 MAD_INTER_CHANNEL：通道间交织 ───────────────────────────────
union mad_inter_channel_t {
    uint32_t raw;
    struct {
        uint32_t ddr_type   : 3;  // [2:0]   ddr_type_t
        uint32_t reserved0  : 1;  // [3]
        uint32_t ch_l_map   : 1;  // [4]     虚拟通道 L → 物理通道
        uint32_t reserved1  : 7;  // [11:5]
        uint32_t ch_s_size  : 8;  // [19:12] 通道 S 大小，单位 0.5 GB
        uint32_t reserved2  : 7;  // [26:20]
        uint32_t ch_width   : 2;  // [28:27] ch_width_t
        uint32_t reserved3  : 3;  // [31:29]
    };
};
static_assert(sizeof(mad_inter_channel_t) == 4, "mad_inter_channel_t size");

// ── +0x004 / +0x008 MAD_INTRA_CH0 / CH1：通道内 bank 哈希 ──────────────
union mad_intra_ch_t {
    uint32_t raw;
    struct {
        uint32_t dimm_l_map   : 1;  // [0]     虚拟 DIMM L → 物理 DIMM
        uint32_t reserved0    : 7;  // [7:1]
        uint32_t eim          : 1;  // [8]     Enhanced Interleaving Mode
        uint32_t reserved1    : 3;  // [11:9]
        uint32_t ecc          : 2;  // [13:12] 0=无 ECC；3=IO+逻辑都开
        uint32_t reserved2    : 1;  // [14]
        uint32_t bg0hash      : 3;  // [17:15] hash_bit_t，XOR 进 BG[0]
        uint32_t bg1hash      : 3;  // [20:18] hash_bit_t，XOR 进 BG[1]
        uint32_t bg2hash      : 3;  // [23:21] hash_bit_t，XOR 进 BG[2]
        uint32_t decoder_ebh  : 1;  // [24]    扩展 bank 哈希（bit0=XaB, bit1=XbB）
        uint32_t reserved3    : 7;  // [31:25]
    };
};
static_assert(sizeof(mad_intra_ch_t) == 4, "mad_intra_ch_t size");

// ── +0x00C / +0x010 MAD_DIMM_CH0 / CH1：通道上的 DIMM 形态 ─────────────
// 所有 size 字段单位 0.5 GB。本机：size=16 → 8.0 GB，x8，1 rank。
union mad_dimm_ch_t {
    uint32_t raw;
    struct {
        uint32_t dimm_l_size : 7;  // [6:0]   单位 0.5 GB
        uint32_t dlw         : 1;  // [7]     0=x8, 1=x16
        uint32_t reserved0   : 1;  // [8]
        uint32_t dlnor       : 1;  // [9]     0=1 rank, 1=2 ranks
        uint32_t reserved1   : 6;  // [15:10]
        uint32_t dimm_s_size : 7;  // [22:16] 单位 0.5 GB
        uint32_t reserved2   : 1;  // [23]
        uint32_t dsw         : 1;  // [24]    0=x8, 1=x16
        uint32_t reserved3   : 1;  // [25]
        uint32_t dsnor       : 1;  // [26]    0=1 rank, 1=2 ranks
        uint32_t reserved4   : 5;  // [31:27]
    };
};
static_assert(sizeof(mad_dimm_ch_t) == 4, "mad_dimm_ch_t size");

// ── +0x038 PM_OPP_SREF_IDLE_TIMER ─────────────────────────────────────
// 空闲多少个 DCLK 就进 self refresh。本机 0x320 = 800 DCLK ≈ 571 ns。
// 这个值是"读一行 → 行不会再保持打开"的直接解释（draft §3 已排除时延法）。
union pm_opp_sref_idle_timer_t {
    uint32_t raw;
    struct {
        uint32_t idle_timer : 16;  // [15:0]  DCLK 周期数，支持范围 512 ~ 64K-1
        uint32_t reserved   : 16;  // [31:16]
    };
};
static_assert(sizeof(pm_opp_sref_idle_timer_t) == 4, "pm_opp_sref_idle_timer_t size");

// ── +0x090 REMAPBASE / +0x098 REMAPLIMIT：高位重映射窗口 ───────────────
// base > limit 时窗口关闭。1 MB 对齐，落在 38:20。
union remap_base_t {
    uint64_t raw;
    struct {
        uint64_t reserved0  : 20;  // [19:0]
        uint64_t base       : 19;  // [38:20]  单位 1 MB
        uint64_t reserved1  : 25;  // [63:39]
    };
};
static_assert(sizeof(remap_base_t) == 8, "remap_base_t size");

union remap_limit_t {
    uint64_t raw;
    struct {
        uint64_t reserved0  : 20;  // [19:0]
        uint64_t limit      : 19;  // [38:20]  单位 1 MB
        uint64_t reserved1  : 25;  // [63:39]
    };
};
static_assert(sizeof(remap_limit_t) == 8, "remap_limit_t size");

// ── +0x210 OS_TELEMETRY_CONTROL ───────────────────────────────────────
// bit0 = 1 才让 PWM_ACT_COUNT / PWM_NON_SR_COUNT / READ_OCCUPANCY_COUNT
// 统计真实流量。每个 MC 一份（MC0 DA10h / MC1 1DA10h），两边都要开。
union os_telemetry_control_t {
    uint32_t raw;
    struct {
        uint32_t enable_os_telemetry : 1;   // [0]
        uint32_t reserved            : 31;  // [31:1]
    };
};
static_assert(sizeof(os_telemetry_control_t) == 4, "os_telemetry_control_t size");

/*
 * shared 窗口（2 KB）。64 位计数器全部落在 8 字节对齐上，
 * 但结构体仍是 packed —— 布局以手册偏移为准，不靠编译器对齐规则碰运气。
 */
struct mc_shared_regs_t {
    mad_inter_channel_t   mad_inter_channel;   // 0x000
    mad_intra_ch_t        mad_intra_ch0;       // 0x004
    mad_intra_ch_t        mad_intra_ch1;       // 0x008
    mad_dimm_ch_t         mad_dimm_ch0;        // 0x00C
    mad_dimm_ch_t         mad_dimm_ch1;        // 0x010
    uint8_t               reserved_014[0x38 - 0x14];

    pm_opp_sref_idle_timer_t pm_opp_sref_idle_timer;  // 0x038
    uint8_t               reserved_03c[0x40 - 0x3c];

    uint64_t              pwm_total_reqcount;  // 0x040  进入 MC 的 32B/64B 请求数
    uint8_t               reserved_048[0x58 - 0x48];
    uint64_t              pwm_rdcas_count;     // 0x058  RdCAS 条数
    uint8_t               reserved_060[0x68 - 0x60];
    uint64_t              read_occupancy_count; // 0x068
    uint8_t               reserved_070[0x88 - 0x70];
    uint64_t              ecc_inj_addr_compare; // 0x088 （注入用，未解读）
    remap_base_t          remapbase;           // 0x090
    remap_limit_t         remaplimit;          // 0x098
    uint64_t              pwm_wrcas_count;     // 0x0A0  WrCAS 条数
    uint8_t               reserved_0a8[0xb0 - 0xa8];
    uint64_t              pwm_non_sr_count;    // 0x0B0  非 self refresh 的 DCLK 数
    uint8_t               reserved_0b8[0xc0 - 0xb8];  // D8B8h-D8BFh 手册未列
    uint64_t              pwm_act_count;       // 0x0C0  硬件 ACT 计数器（行锤的仪表）
    uint8_t               reserved_0c8[0x158 - 0xc8];
    uint64_t              ecc_inj_addr_mask;   // 0x158 （注入用，未解读）
    uint8_t               reserved_160[0x1c0 - 0x160];

    // PMON（可编程计数器），本阶段不用；只钉住窗口位置，字段不解读
    uint32_t              pmon_global_control; // 0x1C0
    uint32_t              pmon_unit_control;   // 0x1C4
    uint32_t              pmon_global_status;  // 0x1C8
    uint32_t              pmon_unit_status;    // 0x1CC
    uint8_t               reserved_1d0[0x210 - 0x1d0];

    os_telemetry_control_t os_telemetry_control; // 0x210
    uint8_t               reserved_214[MC_WINDOW_BYTES - 0x214];
} __attribute__((packed));

static_assert(sizeof(mc_shared_regs_t) == MC_WINDOW_BYTES, "shared 窗口必须 2 KB");
static_assert(offsetof(mc_shared_regs_t, mad_inter_channel)   == 0x000, "MAD_INTER offset");
static_assert(offsetof(mc_shared_regs_t, mad_intra_ch0)       == 0x004, "MAD_INTRA_CH0 offset");
static_assert(offsetof(mc_shared_regs_t, mad_dimm_ch1)        == 0x010, "MAD_DIMM_CH1 offset");
static_assert(offsetof(mc_shared_regs_t, pm_opp_sref_idle_timer) == 0x038, "SREF idle timer offset");
static_assert(offsetof(mc_shared_regs_t, pwm_total_reqcount)  == 0x040, "PWM_TOTAL_REQCOUNT offset");
static_assert(offsetof(mc_shared_regs_t, pwm_rdcas_count)     == 0x058, "PWM_RDCAS_COUNT offset");
static_assert(offsetof(mc_shared_regs_t, pwm_wrcas_count)     == 0x0A0, "PWM_WRCAS_COUNT offset");
static_assert(offsetof(mc_shared_regs_t, pwm_non_sr_count)    == 0x0B0, "PWM_NON_SR_COUNT offset");
static_assert(offsetof(mc_shared_regs_t, pwm_act_count)       == 0x0C0, "PWM_ACT_COUNT offset");
static_assert(offsetof(mc_shared_regs_t, os_telemetry_control) == 0x210, "OS_TELEMETRY_CONTROL offset");

// ═══ channel 窗口（MC0 ch0: E000h-E7FFh；ch1 = +0x800；bcast = +0x1000）══

// ── +0x000 TC_PRE：PRE 相关时序 ───────────────────────────────────────
union tc_pre_t {
    uint64_t raw;
    struct {
        uint64_t t_rppb       : 8;   // [7:0]    PRE 到 ACT（同 bank）
        uint64_t reserved0    : 2;   // [9:8]
        uint64_t t_rpab       : 8;   // [17:10]  PREALL 到 ACT
        uint64_t reserved1    : 2;   // [19:18]
        uint64_t t_rdpre      : 7;   // [26:20]
        uint64_t reserved2    : 1;   // [27]
        uint64_t t_ppd        : 4;   // [31:28]  DDR5 不使用
        uint64_t reserved3    : 1;   // [32]
        uint64_t t_wrpre      : 10;  // [42:33]
        uint64_t reserved4    : 2;   // [44:43]
        uint64_t t_ras        : 9;   // [53:45]  ACT 到 PRE（同 bank）
        uint64_t reserved5    : 5;   // [58:54]
        uint64_t derating_ext : 4;   // [62:59] LPDDR 高温降额，DDR 填 0
        uint64_t reserved6    : 1;   // [63]
    };
};
static_assert(sizeof(tc_pre_t) == 8, "tc_pre_t size");

// ── +0x00C TC_RDRD / +0x010 TC_RDWR / +0x014 TC_WRRD / +0x018 TC_WRWR ──
// 四个 turn-around 寄存器各 4 组：同 bank group / 异 bank group /
// 异 rank / 异 DIMM。R4（同 bank 不同 row 判定）会用到 _sg 与 _dg 的差值。
union tc_rdrd_t {
    uint32_t raw;
    struct {
        uint32_t t_rdrd_sg : 7;   // [6:0]   同 bank group
        uint32_t reserved0 : 1;   // [7]
        uint32_t t_rdrd_dg : 7;   // [14:8]  异 bank group
        uint32_t reserved1 : 1;   // [15]
        uint32_t t_rdrd_dr : 8;   // [23:16] 异 rank
        uint32_t t_rdrd_dd : 8;   // [31:24] 异 DIMM
    };
};
static_assert(sizeof(tc_rdrd_t) == 4, "tc_rdrd_t size");

union tc_rdwr_t {
    uint32_t raw;
    struct {
        uint32_t t_rdwr_sg : 8;   // [7:0]
        uint32_t t_rdwr_dg : 8;   // [15:8]
        uint32_t t_rdwr_dr : 8;   // [23:16]
        uint32_t t_rdwr_dd : 8;   // [31:24]
    };
};
static_assert(sizeof(tc_rdwr_t) == 4, "tc_rdwr_t size");

union tc_wrrd_t {
    uint32_t raw;
    struct {
        uint32_t t_wrrd_sg : 9;   // [8:0]
        uint32_t t_wrrd_dg : 9;   // [17:9]
        uint32_t t_wrrd_dr : 7;   // [24:18]
        uint32_t t_wrrd_dd : 7;   // [31:25]
    };
};
static_assert(sizeof(tc_wrrd_t) == 4, "tc_wrrd_t size");

union tc_wrwr_t {
    uint32_t raw;
    struct {
        uint32_t t_wrwr_sg : 7;   // [6:0]
        uint32_t reserved0 : 1;   // [7]
        uint32_t t_wrwr_dg : 7;   // [14:8]
        uint32_t reserved1 : 1;   // [15]
        uint32_t t_wrwr_dr : 7;   // [22:16]
        uint32_t reserved2 : 1;   // [23]
        uint32_t t_wrwr_dd : 8;   // [31:24]
    };
};
static_assert(sizeof(tc_wrwr_t) == 4, "tc_wrwr_t size");

// ── +0x020 SC_Roundtrip_latency：每个 rank 的读往返延迟（QCLK）────────
union sc_roundtrip_latency_t {
    uint64_t raw;
    struct {
        uint64_t rank0_latency : 8;   // [7:0]
        uint64_t rank1_latency : 8;   // [15:8]
        uint64_t rank2_latency : 8;   // [23:16]
        uint64_t rank3_latency : 8;   // [31:24]
        uint64_t reserved0     : 32;  // [63:32]
    };
};
static_assert(sizeof(sc_roundtrip_latency_t) == 8, "sc_roundtrip_latency_t size");

// ── +0x048 ECCERRLOG0 ─────────────────────────────────────────────────
// 注意：没有 sideband ECC 时 on-die ECC 只纠不报，这里是全 0（本机实测）。
union eccerrlog0_t {
    uint32_t raw;
    struct {
        uint32_t cerrsts       : 1;   // [0]      可纠正错已记录
        uint32_t cerr_overflow : 1;   // [1]
        uint32_t merrsts       : 1;   // [2]      不可纠正错已记录
        uint32_t merr_overflow : 1;   // [3]
        uint32_t reserved0     : 12;  // [15:4]
        uint32_t errsynd       : 8;   // [23:16]  0xFF = poison
        uint32_t errchunk      : 3;   // [26:24]
        uint32_t errrank       : 2;   // [28:27]
        uint32_t errbank       : 3;   // [31:29]
    };
};
static_assert(sizeof(eccerrlog0_t) == 4, "eccerrlog0_t size");

// ── +0x04C ECCERRLOG1：出错访问的 DRAM 坐标（R6 的 oracle）────────────
union eccerrlog1_t {
    uint32_t raw;
    struct {
        uint32_t errrow       : 18;  // [17:0]
        uint32_t errcol       : 8;   // [25:18]
        uint32_t errbankgroup : 3;   // [28:26]
        uint32_t reserved0    : 3;   // [31:29]
    };
};
static_assert(sizeof(eccerrlog1_t) == 4, "eccerrlog1_t size");

// ── +0x050 TC_PWRDN：掉电/自刷新时序（tXP / tCKE 等）──────────────────
union tc_pwrdn_t {
    uint64_t raw;
    struct {
        uint64_t tcke    : 7;   // [6:0]    CKE 最小脉宽
        uint64_t txp     : 7;   // [13:7]   掉电退出到任意命令
        uint64_t tcpded  : 5;   // [18:14]
        uint64_t trdpden : 8;   // [26:19]
        uint64_t twrpden : 10;  // [36:27]
        uint64_t tckckeh : 5;   // [41:37]
        uint64_t tcsh    : 6;   // [47:42]
        uint64_t tcsl    : 6;   // [53:48]
        uint64_t tcacsh  : 5;   // [58:54]
        uint64_t tprpden : 5;   // [63:59]
    };
};
static_assert(sizeof(tc_pwrdn_t) == 8, "tc_pwrdn_t size");

// ── +0x070 TC_CAS ─────────────────────────────────────────────────────
union tc_cas_t {
    uint32_t raw;
    struct {
        uint32_t tccd_32_byte_cas_delta : 6;   // [5:0]
        uint32_t reserved0              : 10;  // [15:6]
        uint32_t tcl                    : 7;   // [22:16]
        uint32_t reserved1              : 1;   // [23]
        uint32_t tcwl                   : 8;   // [31:24]
    };
};
static_assert(sizeof(tc_cas_t) == 4, "tc_cas_t size");

// ── +0x088 SC_GS_CFG：调度器配置（gear mode / address mirror）────────
union sc_gs_cfg_t {
    uint64_t raw;
    struct {
        uint64_t reserved0                    : 3;   // [2:0]
        uint64_t cmd_stretch                  : 1;   // [3]      0=1N, 1=2N
        uint64_t reserved1                    : 4;   // [7:4]
        uint64_t address_mirror               : 4;   // [11:8]
        uint64_t reserved2                    : 4;   // [15:12]
        uint64_t no_gear4_param_divide        : 1;   // [16]
        uint64_t reserved3                    : 13;  // [29:17]
        uint64_t no_gear2_param_divide        : 1;   // [30]
        uint64_t gear_mode                    : 1;   // [31]     0=Gear2, 1=Gear4
        uint64_t ddr_1dpc_split_ranks_on_subch: 2;   // [33:32]  DDR5 合法值只有 1/2
        uint64_t reserved4                    : 15;  // [48:34]
        uint64_t write0_enable                : 1;   // [49]
        uint64_t reserved5                    : 4;   // [53:50]
        uint64_t wckdifflowinidle             : 1;   // [54]
        uint64_t reserved6                    : 9;   // [63:55]
    };
};
static_assert(sizeof(sc_gs_cfg_t) == 8, "sc_gs_cfg_t size");

// ── +0x130 TC_WCK：WCK 相关时序（LPDDR5 用，DDR5 只占位）──────────────
union tc_wck_t {
    uint64_t raw;
    struct {
        uint64_t rd_wck_async_gap : 10;  // [9:0]
        uint64_t wr_wck_async_gap : 10;  // [19:10]
        uint64_t reserved0        : 27;  // [46:20]
        uint64_t t_wckstop        : 5;   // [51:47]
        uint64_t t_cslck          : 5;   // [56:52]
        uint64_t reserved1        : 7;   // [63:57]
    };
};
static_assert(sizeof(tc_wck_t) == 8, "tc_wck_t size");

// ── +0x138 TC_ACT：ACT 相关时序（本机 0x1a06841020）──────────────────
union tc_act_t {
    uint64_t raw;
    struct {
        uint64_t tfaw      : 9;   // [8:0]    tFAW，四激活窗口
        uint64_t trrd_sg   : 6;   // [14:9]   tRRD_L（同 bank group）
        uint64_t trrd_dg   : 7;   // [21:15]  tRRD（异 bank group）
        uint64_t trcd      : 8;   // [29:22]  ACT 到 RD（同 bank）
        uint64_t reserved0 : 2;   // [31:30]
        uint64_t trcdw     : 8;   // [39:32]  ACT 到 WR（LPDDR5x）
        uint64_t reserved1 : 24;  // [63:40]
    };
};
static_assert(sizeof(tc_act_t) == 8, "tc_act_t size");

// ── +0x40C TC_REFm：RFM 命令时长（本机 0xD0 = 208 tCK ≈ 148.6 ns）─────
union tc_refm_t {
    uint32_t raw;
    struct {
        uint32_t trfm      : 11;  // [10:0]  RFMpb to Any Command Delay
        uint32_t reserved0 : 21;  // [31:11]
    };
};
static_assert(sizeof(tc_refm_t) == 4, "tc_refm_t size");

// ── +0x424 RANK_TEMPERATURE：本阶段不解读（每 rank 一字节）────────────
// ── +0x448 TC_ZQCAL ──────────────────────────────────────────────────
union tc_zqcal_t {
    uint32_t raw;
    struct {
        uint32_t t_zqlat    : 11;  // [10:0]
        uint32_t reserved0  : 5;   // [15:11]
        uint32_t t_zqcal    : 13;  // [28:16]  单位 4×tCK
        uint32_t reserved1  : 3;   // [31:29]
    };
};
static_assert(sizeof(tc_zqcal_t) == 4, "tc_zqcal_t size");

// ── +0x438 RFP：刷新参数（本机 0x00588640）────────────────────────────
union rfp_t {
    uint32_t raw;
    struct {
        uint32_t oref_ri          : 8;   // [7:0]   rank idle 刷新机会，DCLK
        uint32_t refresh_hp_wm    : 4;   // [11:8]  高优先级水位
        uint32_t refresh_panic_wm : 4;   // [15:12] panic 水位
        uint32_t reserved0        : 16;  // [31:16]
    };
};
static_assert(sizeof(rfp_t) == 4, "rfp_t size");

// ── +0x490 TC_MR：MRS/MRR 相关时序 ────────────────────────────────────
union tc_mr_t {
    uint64_t raw;
    struct {
        uint64_t reserved0 : 8;   // [7:0]
        uint64_t premrr    : 8;   // [15:8]
        uint64_t reserved1 : 7;   // [22:16]
        uint64_t t_mrr     : 8;   // [30:23]
        uint64_t reserved2 : 1;   // [31]
        uint64_t t_mrd     : 7;   // [38:32]
        uint64_t reserved3 : 25;  // [63:39]
    };
};
static_assert(sizeof(tc_mr_t) == 8, "tc_mr_t size");

// ── +0x4A0 TC_RFTP：tREFI / tRFC —— R5 算 RFM 触发点的输入 ────────────
union tc_rftp_t {
    uint64_t raw;
    struct {
        uint64_t t_refi      : 18;  // [17:0]  平均刷新间隔（tCK）
        uint64_t t_rfc       : 13;  // [30:18] 刷新占用时间
        uint64_t reserved0   : 1;   // [31]
        uint64_t t_refi_x9   : 8;   // [39:32] 单位 1024 DCLK
        uint64_t t_rfcpb     : 11;  // [50:40] per-bank 刷新
        uint64_t t_refsbrd   : 8;   // [58:51] REFsb 到 ACT
        uint64_t reserved1   : 5;   // [63:59]
    };
};
static_assert(sizeof(tc_rftp_t) == 8, "tc_rftp_t size");

// ── +0x4C0 TC_SREXITTP：自刷新退出时序 ────────────────────────────────
union tc_srexittp_t {
    uint64_t raw;
    struct {
        uint64_t t_xsr      : 13;  // [12:0]
        uint64_t reserved0  : 32;  // [44:13]
        uint64_t t_sr       : 6;   // [50:45]  最小自刷新驻留
        uint64_t t_xsdll    : 13;  // [63:51]
    };
};
static_assert(sizeof(tc_srexittp_t) == 8, "tc_srexittp_t size");

// ── +0x4D0 TC_RETRAINING_OSCL：DQS 振荡器重训练 ───────────────────────
union tc_retraining_oscl_t {
    uint32_t raw;
    struct {
        uint32_t t_osco           : 8;   // [7:0]
        uint32_t wr_oscl_runtime  : 12;  // [19:8]
        uint32_t rd_oscl_runtime  : 12;  // [31:20]
    };
};
static_assert(sizeof(tc_retraining_oscl_t) == 4, "tc_retraining_oscl_t size");

/*
 * channel 窗口（2 KB）。手册只详列通道 0：通道 1 = +0x800，broadcast = +0x1000。
 * broadcast 的语义是"写打两个通道，读回通道 0"——只读时它就是 ch0 的镜像，
 * 别拿它当"两个通道之和"。
 */
struct mc_channel_regs_t {
    tc_pre_t      tc_pre;                  // 0x000
    uint8_t       reserved_008[0x00c - 0x08];
    tc_rdrd_t     tc_rdrd;                 // 0x00C
    tc_rdwr_t     tc_rdwr;                 // 0x010
    tc_wrrd_t     tc_wrrd;                 // 0x014
    tc_wrwr_t     tc_wrwr;                 // 0x018
    uint8_t       reserved_01c[0x020 - 0x1c];
    sc_roundtrip_latency_t sc_roundtrip_latency;  // 0x020
    uint8_t       reserved_028[0x048 - 0x28];
    eccerrlog0_t  eccerrlog0;              // 0x048
    eccerrlog1_t  eccerrlog1;              // 0x04C
    tc_pwrdn_t    tc_pwrdn;                // 0x050
    uint8_t       reserved_058[0x070 - 0x58];
    tc_cas_t      tc_cas;                  // 0x070
    uint8_t       reserved_074[0x080 - 0x74];
    uint32_t      sc_odt_matrix;           // 0x080 （ODT，未解读）
    uint8_t       reserved_084[0x088 - 0x84];
    sc_gs_cfg_t   sc_gs_cfg;               // 0x088
    uint8_t       reserved_090[0x130 - 0x90];
    tc_wck_t      tc_wck;                  // 0x130
    tc_act_t      tc_act;                  // 0x138
    uint8_t       reserved_140[0x40c - 0x140];
    tc_refm_t     tc_refm;                 // 0x40C
    uint8_t       reserved_410[0x424 - 0x410];
    uint32_t      rank_temperature;        // 0x424 （未解读）
    uint8_t       reserved_428[0x438 - 0x428];
    rfp_t         rfp;                     // 0x438
    uint8_t       reserved_43c[0x448 - 0x43c];
    tc_zqcal_t    tc_zqcal;                // 0x448
    uint8_t       reserved_44c[0x490 - 0x44c];
    tc_mr_t       tc_mr;                   // 0x490
    uint8_t       reserved_498[0x4a0 - 0x498];  // E498h-E49Fh 手册未列
    tc_rftp_t     tc_rftp;                 // 0x4A0
    uint8_t       reserved_4a8[0x4c0 - 0x4a8];
    tc_srexittp_t tc_srexittp;             // 0x4C0
    uint8_t       reserved_4c8[0x4d0 - 0x4c8];
    tc_retraining_oscl_t tc_retraining_oscl;  // 0x4D0
    uint8_t       reserved_4d4[0x4fc - 0x4d4];
    uint32_t      ecc_inject_count;        // 0x4FC （注入用，未解读）
    uint8_t       reserved_500[MC_WINDOW_BYTES - 0x500];
} __attribute__((packed));

static_assert(sizeof(mc_channel_regs_t) == MC_WINDOW_BYTES, "channel 窗口必须 2 KB");
static_assert(offsetof(mc_channel_regs_t, tc_pre)      == 0x000, "TC_PRE offset");
static_assert(offsetof(mc_channel_regs_t, tc_rdrd)     == 0x00C, "TC_RDRD offset");
static_assert(offsetof(mc_channel_regs_t, tc_wrwr)     == 0x018, "TC_WRWR offset");
static_assert(offsetof(mc_channel_regs_t, eccerrlog0)  == 0x048, "ECCERRLOG0 offset");
static_assert(offsetof(mc_channel_regs_t, eccerrlog1)  == 0x04C, "ECCERRLOG1 offset");
static_assert(offsetof(mc_channel_regs_t, tc_pwrdn)    == 0x050, "TC_PWRDN offset");
static_assert(offsetof(mc_channel_regs_t, tc_cas)      == 0x070, "TC_CAS offset");
static_assert(offsetof(mc_channel_regs_t, sc_gs_cfg)   == 0x088, "SC_GS_CFG offset");
static_assert(offsetof(mc_channel_regs_t, tc_wck)      == 0x130, "TC_WCK offset");
static_assert(offsetof(mc_channel_regs_t, tc_act)      == 0x138, "TC_ACT offset");
static_assert(offsetof(mc_channel_regs_t, tc_refm)     == 0x40C, "TC_REFm offset");
static_assert(offsetof(mc_channel_regs_t, rfp)         == 0x438, "RFP offset");
static_assert(offsetof(mc_channel_regs_t, tc_mr)       == 0x490, "TC_MR offset");
static_assert(offsetof(mc_channel_regs_t, tc_rftp)     == 0x4A0, "TC_RFTP offset");
static_assert(offsetof(mc_channel_regs_t, tc_srexittp) == 0x4C0, "TC_SREXITTP offset");
static_assert(offsetof(mc_channel_regs_t, tc_retraining_oscl) == 0x4D0, "TC_RETRAINING_OSCL offset");
static_assert(offsetof(mc_channel_regs_t, ecc_inject_count)   == 0x4FC, "ECC_Inject_count offset");

/*
 * 一个 MC 的完整视图：{shared, ch0, ch1, broadcast}，8 KB。
 * MC0 落在 MCHBAR + 0xD800，MC1 落在 MCHBAR + 0x1D800。
 */
struct mc_block_t {
    mc_shared_regs_t  shared;          // +0x0000
    mc_channel_regs_t channel[CHANNELS_PER_MC];  // +0x0800 / +0x1000
    mc_channel_regs_t broadcast;       // +0x1800
} __attribute__((packed));

static_assert(sizeof(mc_channel_regs_t[CHANNELS_PER_MC]) == 0x1000, "两个 channel 窗口 = 4 KB");
static_assert(sizeof(mc_block_t) == MC_BLOCK_BYTES, "MC 块必须 8 KB");
static_assert(offsetof(mc_block_t, shared)        == 0x0000, "shared offset");
static_assert(offsetof(mc_block_t, channel)       == 0x0800, "channel[0] offset");
static_assert(offsetof(mc_block_t, broadcast)     == 0x1800, "broadcast offset");

/* 取某个 MC 的块视图。mchbar 是 host_bridge::mchbar_t.base << 17 得到的物理基址
 * （映射成什么 VA 由调用方决定；本头文件不掺映射策略）。*/
inline volatile mc_block_t* mc_block_of(volatile uint8_t* mchbar, uint32_t mc_index)
{
    return reinterpret_cast<volatile mc_block_t*>(
        mchbar + MCHBAR_MC0_SHARED_OFFSET + mc_index * MC_BLOCK_STRIDE);
}

} // namespace mc

} // namespace MTL
