#pragma once
#include "abi/base_types.h"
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
 * 本机实测值（2026-10-31，MCHBAR 转储探针；该一次性探针已随卫生整改删除）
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

constexpr u8  BUS_HOST_BRIDGE = 0x00;
constexpr u8  DEV_HOST_BRIDGE = 0x00;
constexpr u8  FUN_HOST_BRIDGE = 0x00;
constexpr u16 VENDOR_ID_INTEL = 0x8086;

// ── 0x00 Vendor ID / Device ID ─────────────────────────────────────────
union vid_did_t {
    u32 raw;
    struct {
        u32 vendor_id : 16;  // [15:0]   Intel = 0x8086
        u32 device_id : 16;  // [31:16]  每代 SKU 不同，不作为识别依据
    };
};
static_assert(sizeof(vid_did_t) == 4, "vid_did_t size");

// ── 0x04 PCI Command ───────────────────────────────────────────────────
union pcicmd_t {
    u16 raw;
    struct {
        u16 io_space          : 1;  // [0]
        u16 memory_space      : 1;  // [1]     不开这一位，MCHBAR 窗口不响应
        u16 bus_master        : 1;  // [2]
        u16 special_cycles    : 1;  // [3]
        u16 mem_write_inv     : 1;  // [4]
        u16 vga_palette_snoop : 1;  // [5]
        u16 parity_err_resp   : 1;  // [6]
        u16 reserved0         : 1;  // [7]
        u16 serr_enable       : 1;  // [8]
        u16 fast_back2back    : 1;  // [9]
        u16 interrupt_disable : 1;  // [10]
        u16 reserved1         : 5;  // [15:11]
    };
};
static_assert(sizeof(pcicmd_t) == 2, "pcicmd_t size");

// ── 0x06 PCI Status ────────────────────────────────────────────────────
union pcists_t {
    u16 raw;
    struct {
        u16 reserved0             : 3;  // [2:0]
        u16 interrupt_status      : 1;  // [3]
        u16 capabilities_list     : 1;  // [4]
        u16 mhz66_capable         : 1;  // [5]
        u16 reserved1             : 1;  // [6]
        u16 fast_back2back_cap    : 1;  // [7]
        u16 master_data_parity    : 1;  // [8]
        u16 devsel_timing         : 2;  // [10:9]
        u16 signaled_target_abort : 1;  // [11]
        u16 received_target_abort : 1;  // [12]
        u16 received_master_abort : 1;  // [13]
        u16 signaled_system_error : 1;  // [14]
        u16 detected_parity_error : 1;  // [15]
    };
};
static_assert(sizeof(pcists_t) == 2, "pcists_t size");

// ── 0x08 Revision ID / Class Code ──────────────────────────────────────
union rid_cc_t {
    u32 raw;
    struct {
        u32 revision_id : 8;  // [7:0]
        u32 prog_if     : 8;  // [15:8]
        u32 subclass    : 8;  // [23:16]
        u32 class_code  : 8;  // [31:24]  Host bridge = 0x06
    };
};
static_assert(sizeof(rid_cc_t) == 4, "rid_cc_t size");

// ── 0x48 MCHBAR Base Address（128 KB，bit0 = 使能）────────────────────
union mchbar_t {
    u64 raw;
    struct {
        u64 enable    : 1;   // [0]      MCHBAREN
        u64 reserved0 : 16;  // [16:1]
        u64 base      : 25;  // [41:17]  128 KB 对齐基址
        u64 reserved1 : 22;  // [63:42]
    };
};
static_assert(sizeof(mchbar_t) == 8, "mchbar_t size");

constexpr u64 MCHBAR_BASE_MASK = 0x0000'003F'FFFE'0000ULL;  // [41:17]
constexpr u32 MCHBAR_WINDOW_BYTES = 128u * 1024u;           // 0x20000

// ── 0x50 Graphics Control（stolen 显存，DRAM 里的洞）──────────────────
union ggc_t {
    u32 raw;
    struct {
        u32 ggclck     : 1;   // [0]      锁存本寄存器
        u32 ivd        : 1;   // [1]      0=Device2 认领 VGA
        u32 vamen      : 1;   // [2]
        u32 reserved0  : 3;   // [5:3]
        u32 ggms       : 2;   // [7:6]   GTT stolen，11b = 8 MB
        u32 gms        : 8;   // [15:8]  data stolen，单位见手册编码
        u32 reserved1  : 16;  // [31:16]
    };
};
static_assert(sizeof(ggc_t) == 4, "ggc_t size");

// ── 0x54 Device Enable ─────────────────────────────────────────────────
union deven_t {
    u32 raw;
    struct {
        u32 d0en       : 1;   // [0]      硬连 1
        u32 reserved0  : 2;   // [2:1]
        u32 d1f0en     : 1;   // [3]      deprecated → SOUTH_IOE_DECODE
        u32 d2en       : 1;   // [4]      iGPU
        u32 reserved1  : 2;   // [6:5]
        u32 d4en       : 1;   // [7]      热敏
        u32 reserved2  : 2;   // [9:8]
        u32 d5en       : 1;   // [10]
        u32 reserved3  : 1;   // [11]
        u32 d9en       : 1;   // [12]
        u32 d6f0en     : 1;   // [13]     deprecated
        u32 d14f0en    : 1;   // [14]     VMD
        u32 d8en       : 1;   // [15]
        u32 d6f2en     : 1;   // [16]
        u32 d10en      : 1;   // [17]
        u32 d6f1en     : 1;   // [18]     deprecated
        u32 reserved4  : 13;  // [31:19]
    };
};
static_assert(sizeof(deven_t) == 4, "deven_t size");

// ── 0x5C DMA Protected Range ───────────────────────────────────────────
// TopOfDPR 同时也是 TSEG 的基址（手册原文）。DPRSIZE 单位 MB，0 = 不保护。
union dpr_t {
    u32 raw;
    struct {
        u32 lock       : 1;   // [0]
        u32 prs        : 1;   // [1]     DPR 保护状态（SW 只读）
        u32 epm        : 1;   // [2]     0=DPR 关闭
        u32 reserved0  : 1;   // [3]
        u32 dprsize    : 8;   // [11:4]  单位 MB，最大 255
        u32 reserved1  : 8;   // [19:12]
        u32 top_of_dpr : 12;  // [31:20] 单位 1 MB
    };
};
static_assert(sizeof(dpr_t) == 4, "dpr_t size");

// ── 0x60 PCIEXBAR（ECAM 基址，L2 的 ECAM 访问入口）──────────────────
union pciexbar_t {
    u64 raw;
    struct {
        u64 enable     : 1;   // [0]      PCIEXBAREN
        u64 length     : 3;   // [3:1]    000=256MB(255 bus) … 110=4096MB
        u64 reserved0  : 22;  // [25:4]
        u64 addr       : 16;  // [41:26]  基址（bits 41:32 + ADMSK1024..64）
        u64 reserved1  : 22;  // [63:42]
    };
};
static_assert(sizeof(pciexbar_t) == 8, "pciexbar_t size");

// ── 0x68 DMIBAR（Root Complex 寄存器窗口，4 KB）──────────────────────
union dmibar_t {
    u64 raw;
    struct {
        u64 enable     : 1;   // [0]      DMIBAREN
        u64 reserved0  : 11;  // [11:1]
        u64 addr       : 30;  // [41:12]  4 KB 对齐
        u64 reserved1  : 22;  // [63:42]
    };
};
static_assert(sizeof(dmibar_t) == 8, "dmibar_t size");

// ── 0xA0 TOM / 0xA8 TOUUD（DRAM 窗口上限，1 MB 粒度）─────────────────
//   TOM  : 物理内存总量（不一定等于最高可用地址，中间有洞）
//   TOUUD: 4 GB 以上的可用 DRAM 顶端
//   判据（手册原文）：PA < TOM 且 PA ≥ 4GB 走 TOUUD，PA < TOLUD 走低端窗口。
union mem_top_t {
    u64 raw;
    struct {
        u64 lock       : 1;   // [0]
        u64 reserved0  : 19;  // [19:1]
        u64 limit      : 22;  // [41:20]  单位 1 MB
        u64 reserved1  : 22;  // [63:42]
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
    u32 raw;
    struct {
        u32 lock       : 1;   // [0]
        u32 reserved0  : 19;  // [19:1]
        u32 base       : 12;  // [31:20]  单位 1 MB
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
    u8    reserved_00c[0x48 - 0x0c];

    mchbar_t   mchbar;              // 0x48
    ggc_t      ggc;                 // 0x50
    deven_t    deven;               // 0x54
    u8    reserved_058[0x5c - 0x58];
    dpr_t      dpr;                 // 0x5C
    pciexbar_t pciexbar;            // 0x60
    dmibar_t   dmibar;              // 0x68
    u8    reserved_070[0xa0 - 0x70];

    mem_top_t  tom;                 // 0xA0
    mem_top_t  touud;               // 0xA8
    dram_base_t bdsm;               // 0xB0
    dram_base_t bgsm;               // 0xB4
    dram_base_t tsegmb;             // 0xB8
    dram_base_t tolud;              // 0xBC
    u8    reserved_0c0[0x100 - 0xc0];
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
 *   当时的 MCHBAR 转储把 E048/E050/E138/E40C/E438 一起印在
 *   "MC0 共享区"标题下 —— 那是**通道 0 窗口**里的寄存器，不是共享区。
 *   当时只读 MC0 的 E0xx，等于只看到一个通道；ACT 计数少一半的同类错误
 *   已经踩过一次（0xD8C0 只读 MC0），端口到 init.elf 时别再照抄标签。
 *
 * ⚠ 另一个坑：PWM_ACT_COUNT 默认不统计真实 ACT。
 *   OS_TELEMETRY_CONTROL(shared+0x210).bit0 必须置 1，且**每个 MC 一份**
 *   （MC0 DA10h / MC1 1DA10h）；ACT 总数 = MC0 计数 + MC1 计数。
 * ═══════════════════════════════════════════════════════════════════════════ */
namespace mc {

constexpr u32 MCHBAR_MC0_SHARED_OFFSET = 0xD800;  // 相对 MCHBAR 基址
constexpr u32 MC_BLOCK_STRIDE          = 0x10000; // MC1 = MC0 + 64 KB
constexpr u32 MC_BLOCK_BYTES           = 0x2000;  // shared/ch0/ch1/bcast 各 2 KB
constexpr u32 MC_WINDOW_BYTES          = 0x0800;  // 单个 shared / channel 窗口
constexpr u32 MC_COUNT                 = 2;
constexpr u32 CHANNELS_PER_MC          = 2;

// ── 地址解码枚举（MAD_* 字段取值）──────────────────────────────────────
enum ddr_type_t : u8 {
    DDR_TYPE_RSVD    = 0,
    DDR_TYPE_DDR5    = 1,
    DDR_TYPE_LPDDR5  = 2,
    DDR_TYPE_LPDDR4  = 3,
};

enum ch_width_t : u8 {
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
enum hash_bit_t : u8 {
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
    u32 raw;
    struct {
        u32 ddr_type   : 3;  // [2:0]   ddr_type_t
        u32 reserved0  : 1;  // [3]
        u32 ch_l_map   : 1;  // [4]     虚拟通道 L → 物理通道
        u32 reserved1  : 7;  // [11:5]
        u32 ch_s_size  : 8;  // [19:12] 通道 S 大小，单位 0.5 GB
        u32 reserved2  : 7;  // [26:20]
        u32 ch_width   : 2;  // [28:27] ch_width_t
        u32 reserved3  : 3;  // [31:29]
    };
};
static_assert(sizeof(mad_inter_channel_t) == 4, "mad_inter_channel_t size");

// ── +0x004 / +0x008 MAD_INTRA_CH0 / CH1：通道内 bank 哈希 ──────────────
union mad_intra_ch_t {
    u32 raw;
    struct {
        u32 dimm_l_map   : 1;  // [0]     虚拟 DIMM L → 物理 DIMM
        u32 reserved0    : 7;  // [7:1]
        u32 eim          : 1;  // [8]     Enhanced Interleaving Mode
        u32 reserved1    : 3;  // [11:9]
        u32 ecc          : 2;  // [13:12] 0=无 ECC；3=IO+逻辑都开
        u32 reserved2    : 1;  // [14]
        u32 bg0hash      : 3;  // [17:15] hash_bit_t，XOR 进 BG[0]
        u32 bg1hash      : 3;  // [20:18] hash_bit_t，XOR 进 BG[1]
        u32 bg2hash      : 3;  // [23:21] hash_bit_t，XOR 进 BG[2]
        u32 decoder_ebh  : 1;  // [24]    扩展 bank 哈希（bit0=XaB, bit1=XbB）
        u32 reserved3    : 7;  // [31:25]
    };
};
static_assert(sizeof(mad_intra_ch_t) == 4, "mad_intra_ch_t size");

// ── +0x00C / +0x010 MAD_DIMM_CH0 / CH1：通道上的 DIMM 形态 ─────────────
// 所有 size 字段单位 0.5 GB。本机：size=16 → 8.0 GB，x8，1 rank。
union mad_dimm_ch_t {
    u32 raw;
    struct {
        u32 dimm_l_size : 7;  // [6:0]   单位 0.5 GB
        u32 dlw         : 1;  // [7]     0=x8, 1=x16
        u32 reserved0   : 1;  // [8]
        u32 dlnor       : 1;  // [9]     0=1 rank, 1=2 ranks
        u32 reserved1   : 6;  // [15:10]
        u32 dimm_s_size : 7;  // [22:16] 单位 0.5 GB
        u32 reserved2   : 1;  // [23]
        u32 dsw         : 1;  // [24]    0=x8, 1=x16
        u32 reserved3   : 1;  // [25]
        u32 dsnor       : 1;  // [26]    0=1 rank, 1=2 ranks
        u32 reserved4   : 5;  // [31:27]
    };
};
static_assert(sizeof(mad_dimm_ch_t) == 4, "mad_dimm_ch_t size");

// ── +0x038 PM_OPP_SREF_IDLE_TIMER ─────────────────────────────────────
// 空闲多少个 DCLK 就进 self refresh。本机 0x320 = 800 DCLK ≈ 571 ns。
// 这个值是"读一行 → 行不会再保持打开"的直接解释（draft §3 已排除时延法）。
union pm_opp_sref_idle_timer_t {
    u32 raw;
    struct {
        u32 idle_timer : 16;  // [15:0]  DCLK 周期数，支持范围 512 ~ 64K-1
        u32 reserved   : 16;  // [31:16]
    };
};
static_assert(sizeof(pm_opp_sref_idle_timer_t) == 4, "pm_opp_sref_idle_timer_t size");

// ── +0x090 REMAPBASE / +0x098 REMAPLIMIT：高位重映射窗口 ───────────────
// base > limit 时窗口关闭。1 MB 对齐，落在 38:20。
union remap_base_t {
    u64 raw;
    struct {
        u64 reserved0  : 20;  // [19:0]
        u64 base       : 19;  // [38:20]  单位 1 MB
        u64 reserved1  : 25;  // [63:39]
    };
};
static_assert(sizeof(remap_base_t) == 8, "remap_base_t size");

union remap_limit_t {
    u64 raw;
    struct {
        u64 reserved0  : 20;  // [19:0]
        u64 limit      : 19;  // [38:20]  单位 1 MB
        u64 reserved1  : 25;  // [63:39]
    };
};
static_assert(sizeof(remap_limit_t) == 8, "remap_limit_t size");

// ── +0x210 OS_TELEMETRY_CONTROL ───────────────────────────────────────
// bit0 = 1 才让 PWM_ACT_COUNT / PWM_NON_SR_COUNT / READ_OCCUPANCY_COUNT
// 统计真实流量。每个 MC 一份（MC0 DA10h / MC1 1DA10h），两边都要开。
union os_telemetry_control_t {
    u32 raw;
    struct {
        u32 enable_os_telemetry : 1;   // [0]
        u32 reserved            : 31;  // [31:1]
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
    u8               reserved_014[0x38 - 0x14];

    pm_opp_sref_idle_timer_t pm_opp_sref_idle_timer;  // 0x038
    u8               reserved_03c[0x40 - 0x3c];

    u64              pwm_total_reqcount;  // 0x040  进入 MC 的 32B/64B 请求数
    u8               reserved_048[0x58 - 0x48];
    u64              pwm_rdcas_count;     // 0x058  RdCAS 条数
    u8               reserved_060[0x68 - 0x60];
    u64              read_occupancy_count; // 0x068
    u8               reserved_070[0x88 - 0x70];
    u64              ecc_inj_addr_compare; // 0x088 （注入用，未解读）
    remap_base_t          remapbase;           // 0x090
    remap_limit_t         remaplimit;          // 0x098
    u64              pwm_wrcas_count;     // 0x0A0  WrCAS 条数
    u8               reserved_0a8[0xb0 - 0xa8];
    u64              pwm_non_sr_count;    // 0x0B0  非 self refresh 的 DCLK 数
    u8               reserved_0b8[0xc0 - 0xb8];  // D8B8h-D8BFh 手册未列
    u64              pwm_act_count;       // 0x0C0  硬件 ACT 计数器（行锤的仪表）
    u8               reserved_0c8[0x158 - 0xc8];
    u64              ecc_inj_addr_mask;   // 0x158 （注入用，未解读）
    u8               reserved_160[0x1c0 - 0x160];

    // PMON（可编程计数器），本阶段不用；只钉住窗口位置，字段不解读
    u32              pmon_global_control; // 0x1C0
    u32              pmon_unit_control;   // 0x1C4
    u32              pmon_global_status;  // 0x1C8
    u32              pmon_unit_status;    // 0x1CC
    u8               reserved_1d0[0x210 - 0x1d0];

    os_telemetry_control_t os_telemetry_control; // 0x210
    u8               reserved_214[MC_WINDOW_BYTES - 0x214];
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
    u64 raw;
    struct {
        u64 t_rppb       : 8;   // [7:0]    PRE 到 ACT（同 bank）
        u64 reserved0    : 2;   // [9:8]
        u64 t_rpab       : 8;   // [17:10]  PREALL 到 ACT
        u64 reserved1    : 2;   // [19:18]
        u64 t_rdpre      : 7;   // [26:20]
        u64 reserved2    : 1;   // [27]
        u64 t_ppd        : 4;   // [31:28]  DDR5 不使用
        u64 reserved3    : 1;   // [32]
        u64 t_wrpre      : 10;  // [42:33]
        u64 reserved4    : 2;   // [44:43]
        u64 t_ras        : 9;   // [53:45]  ACT 到 PRE（同 bank）
        u64 reserved5    : 5;   // [58:54]
        u64 derating_ext : 4;   // [62:59] LPDDR 高温降额，DDR 填 0
        u64 reserved6    : 1;   // [63]
    };
};
static_assert(sizeof(tc_pre_t) == 8, "tc_pre_t size");

// ── +0x00C TC_RDRD / +0x010 TC_RDWR / +0x014 TC_WRRD / +0x018 TC_WRWR ──
// 四个 turn-around 寄存器各 4 组：同 bank group / 异 bank group /
// 异 rank / 异 DIMM。R4（同 bank 不同 row 判定）会用到 _sg 与 _dg 的差值。
union tc_rdrd_t {
    u32 raw;
    struct {
        u32 t_rdrd_sg : 7;   // [6:0]   同 bank group
        u32 reserved0 : 1;   // [7]
        u32 t_rdrd_dg : 7;   // [14:8]  异 bank group
        u32 reserved1 : 1;   // [15]
        u32 t_rdrd_dr : 8;   // [23:16] 异 rank
        u32 t_rdrd_dd : 8;   // [31:24] 异 DIMM
    };
};
static_assert(sizeof(tc_rdrd_t) == 4, "tc_rdrd_t size");

union tc_rdwr_t {
    u32 raw;
    struct {
        u32 t_rdwr_sg : 8;   // [7:0]
        u32 t_rdwr_dg : 8;   // [15:8]
        u32 t_rdwr_dr : 8;   // [23:16]
        u32 t_rdwr_dd : 8;   // [31:24]
    };
};
static_assert(sizeof(tc_rdwr_t) == 4, "tc_rdwr_t size");

union tc_wrrd_t {
    u32 raw;
    struct {
        u32 t_wrrd_sg : 9;   // [8:0]
        u32 t_wrrd_dg : 9;   // [17:9]
        u32 t_wrrd_dr : 7;   // [24:18]
        u32 t_wrrd_dd : 7;   // [31:25]
    };
};
static_assert(sizeof(tc_wrrd_t) == 4, "tc_wrrd_t size");

union tc_wrwr_t {
    u32 raw;
    struct {
        u32 t_wrwr_sg : 7;   // [6:0]
        u32 reserved0 : 1;   // [7]
        u32 t_wrwr_dg : 7;   // [14:8]
        u32 reserved1 : 1;   // [15]
        u32 t_wrwr_dr : 7;   // [22:16]
        u32 reserved2 : 1;   // [23]
        u32 t_wrwr_dd : 8;   // [31:24]
    };
};
static_assert(sizeof(tc_wrwr_t) == 4, "tc_wrwr_t size");

// ── +0x020 SC_Roundtrip_latency：每个 rank 的读往返延迟（QCLK）────────
union sc_roundtrip_latency_t {
    u64 raw;
    struct {
        u64 rank0_latency : 8;   // [7:0]
        u64 rank1_latency : 8;   // [15:8]
        u64 rank2_latency : 8;   // [23:16]
        u64 rank3_latency : 8;   // [31:24]
        u64 reserved0     : 32;  // [63:32]
    };
};
static_assert(sizeof(sc_roundtrip_latency_t) == 8, "sc_roundtrip_latency_t size");

// ── +0x048 ECCERRLOG0 ─────────────────────────────────────────────────
// 注意：没有 sideband ECC 时 on-die ECC 只纠不报，这里是全 0（本机实测）。
union eccerrlog0_t {
    u32 raw;
    struct {
        u32 cerrsts       : 1;   // [0]      可纠正错已记录
        u32 cerr_overflow : 1;   // [1]
        u32 merrsts       : 1;   // [2]      不可纠正错已记录
        u32 merr_overflow : 1;   // [3]
        u32 reserved0     : 12;  // [15:4]
        u32 errsynd       : 8;   // [23:16]  0xFF = poison
        u32 errchunk      : 3;   // [26:24]
        u32 errrank       : 2;   // [28:27]
        u32 errbank       : 3;   // [31:29]
    };
};
static_assert(sizeof(eccerrlog0_t) == 4, "eccerrlog0_t size");

// ── +0x04C ECCERRLOG1：出错访问的 DRAM 坐标（R6 的 oracle）────────────
union eccerrlog1_t {
    u32 raw;
    struct {
        u32 errrow       : 18;  // [17:0]
        u32 errcol       : 8;   // [25:18]
        u32 errbankgroup : 3;   // [28:26]
        u32 reserved0    : 3;   // [31:29]
    };
};
static_assert(sizeof(eccerrlog1_t) == 4, "eccerrlog1_t size");

// ── +0x050 TC_PWRDN：掉电/自刷新时序（tXP / tCKE 等）──────────────────
union tc_pwrdn_t {
    u64 raw;
    struct {
        u64 tcke    : 7;   // [6:0]    CKE 最小脉宽
        u64 txp     : 7;   // [13:7]   掉电退出到任意命令
        u64 tcpded  : 5;   // [18:14]
        u64 trdpden : 8;   // [26:19]
        u64 twrpden : 10;  // [36:27]
        u64 tckckeh : 5;   // [41:37]
        u64 tcsh    : 6;   // [47:42]
        u64 tcsl    : 6;   // [53:48]
        u64 tcacsh  : 5;   // [58:54]
        u64 tprpden : 5;   // [63:59]
    };
};
static_assert(sizeof(tc_pwrdn_t) == 8, "tc_pwrdn_t size");

// ── +0x070 TC_CAS ─────────────────────────────────────────────────────
union tc_cas_t {
    u32 raw;
    struct {
        u32 tccd_32_byte_cas_delta : 6;   // [5:0]
        u32 reserved0              : 10;  // [15:6]
        u32 tcl                    : 7;   // [22:16]
        u32 reserved1              : 1;   // [23]
        u32 tcwl                   : 8;   // [31:24]
    };
};
static_assert(sizeof(tc_cas_t) == 4, "tc_cas_t size");

// ── +0x088 SC_GS_CFG：调度器配置（gear mode / address mirror）────────
union sc_gs_cfg_t {
    u64 raw;
    struct {
        u64 reserved0                    : 3;   // [2:0]
        u64 cmd_stretch                  : 1;   // [3]      0=1N, 1=2N
        u64 reserved1                    : 4;   // [7:4]
        u64 address_mirror               : 4;   // [11:8]
        u64 reserved2                    : 4;   // [15:12]
        u64 no_gear4_param_divide        : 1;   // [16]
        u64 reserved3                    : 13;  // [29:17]
        u64 no_gear2_param_divide        : 1;   // [30]
        u64 gear_mode                    : 1;   // [31]     0=Gear2, 1=Gear4
        u64 ddr_1dpc_split_ranks_on_subch: 2;   // [33:32]  DDR5 合法值只有 1/2
        u64 reserved4                    : 15;  // [48:34]
        u64 write0_enable                : 1;   // [49]
        u64 reserved5                    : 4;   // [53:50]
        u64 wckdifflowinidle             : 1;   // [54]
        u64 reserved6                    : 9;   // [63:55]
    };
};
static_assert(sizeof(sc_gs_cfg_t) == 8, "sc_gs_cfg_t size");

// ── +0x130 TC_WCK：WCK 相关时序（LPDDR5 用，DDR5 只占位）──────────────
union tc_wck_t {
    u64 raw;
    struct {
        u64 rd_wck_async_gap : 10;  // [9:0]
        u64 wr_wck_async_gap : 10;  // [19:10]
        u64 reserved0        : 27;  // [46:20]
        u64 t_wckstop        : 5;   // [51:47]
        u64 t_cslck          : 5;   // [56:52]
        u64 reserved1        : 7;   // [63:57]
    };
};
static_assert(sizeof(tc_wck_t) == 8, "tc_wck_t size");

// ── +0x138 TC_ACT：ACT 相关时序（本机 0x1a06841020）──────────────────
union tc_act_t {
    u64 raw;
    struct {
        u64 tfaw      : 9;   // [8:0]    tFAW，四激活窗口
        u64 trrd_sg   : 6;   // [14:9]   tRRD_L（同 bank group）
        u64 trrd_dg   : 7;   // [21:15]  tRRD（异 bank group）
        u64 trcd      : 8;   // [29:22]  ACT 到 RD（同 bank）
        u64 reserved0 : 2;   // [31:30]
        u64 trcdw     : 8;   // [39:32]  ACT 到 WR（LPDDR5x）
        u64 reserved1 : 24;  // [63:40]
    };
};
static_assert(sizeof(tc_act_t) == 8, "tc_act_t size");

// ── +0x40C TC_REFm：RFM 命令时长（本机 0xD0 = 208 tCK ≈ 148.6 ns）─────
union tc_refm_t {
    u32 raw;
    struct {
        u32 trfm      : 11;  // [10:0]  RFMpb to Any Command Delay
        u32 reserved0 : 21;  // [31:11]
    };
};
static_assert(sizeof(tc_refm_t) == 4, "tc_refm_t size");

// ── +0x424 RANK_TEMPERATURE：本阶段不解读（每 rank 一字节）────────────
// ── +0x448 TC_ZQCAL ──────────────────────────────────────────────────
union tc_zqcal_t {
    u32 raw;
    struct {
        u32 t_zqlat    : 11;  // [10:0]
        u32 reserved0  : 5;   // [15:11]
        u32 t_zqcal    : 13;  // [28:16]  单位 4×tCK
        u32 reserved1  : 3;   // [31:29]
    };
};
static_assert(sizeof(tc_zqcal_t) == 4, "tc_zqcal_t size");

// ── +0x438 RFP：刷新参数（本机 0x00588640）────────────────────────────
union rfp_t {
    u32 raw;
    struct {
        u32 oref_ri          : 8;   // [7:0]   rank idle 刷新机会，DCLK
        u32 refresh_hp_wm    : 4;   // [11:8]  高优先级水位
        u32 refresh_panic_wm : 4;   // [15:12] panic 水位
        u32 reserved0        : 16;  // [31:16]
    };
};
static_assert(sizeof(rfp_t) == 4, "rfp_t size");

// ── +0x490 TC_MR：MRS/MRR 相关时序 ────────────────────────────────────
union tc_mr_t {
    u64 raw;
    struct {
        u64 reserved0 : 8;   // [7:0]
        u64 premrr    : 8;   // [15:8]
        u64 reserved1 : 7;   // [22:16]
        u64 t_mrr     : 8;   // [30:23]
        u64 reserved2 : 1;   // [31]
        u64 t_mrd     : 7;   // [38:32]
        u64 reserved3 : 25;  // [63:39]
    };
};
static_assert(sizeof(tc_mr_t) == 8, "tc_mr_t size");

// ── +0x4A0 TC_RFTP：tREFI / tRFC —— R5 算 RFM 触发点的输入 ────────────
union tc_rftp_t {
    u64 raw;
    struct {
        u64 t_refi      : 18;  // [17:0]  平均刷新间隔（tCK）
        u64 t_rfc       : 13;  // [30:18] 刷新占用时间
        u64 reserved0   : 1;   // [31]
        u64 t_refi_x9   : 8;   // [39:32] 单位 1024 DCLK
        u64 t_rfcpb     : 11;  // [50:40] per-bank 刷新
        u64 t_refsbrd   : 8;   // [58:51] REFsb 到 ACT
        u64 reserved1   : 5;   // [63:59]
    };
};
static_assert(sizeof(tc_rftp_t) == 8, "tc_rftp_t size");

// ── +0x4C0 TC_SREXITTP：自刷新退出时序 ────────────────────────────────
union tc_srexittp_t {
    u64 raw;
    struct {
        u64 t_xsr      : 13;  // [12:0]
        u64 reserved0  : 32;  // [44:13]
        u64 t_sr       : 6;   // [50:45]  最小自刷新驻留
        u64 t_xsdll    : 13;  // [63:51]
    };
};
static_assert(sizeof(tc_srexittp_t) == 8, "tc_srexittp_t size");

// ── +0x4D0 TC_RETRAINING_OSCL：DQS 振荡器重训练 ───────────────────────
union tc_retraining_oscl_t {
    u32 raw;
    struct {
        u32 t_osco           : 8;   // [7:0]
        u32 wr_oscl_runtime  : 12;  // [19:8]
        u32 rd_oscl_runtime  : 12;  // [31:20]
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
    u8       reserved_008[0x00c - 0x08];
    tc_rdrd_t     tc_rdrd;                 // 0x00C
    tc_rdwr_t     tc_rdwr;                 // 0x010
    tc_wrrd_t     tc_wrrd;                 // 0x014
    tc_wrwr_t     tc_wrwr;                 // 0x018
    u8       reserved_01c[0x020 - 0x1c];
    sc_roundtrip_latency_t sc_roundtrip_latency;  // 0x020
    u8       reserved_028[0x048 - 0x28];
    eccerrlog0_t  eccerrlog0;              // 0x048
    eccerrlog1_t  eccerrlog1;              // 0x04C
    tc_pwrdn_t    tc_pwrdn;                // 0x050
    u8       reserved_058[0x070 - 0x58];
    tc_cas_t      tc_cas;                  // 0x070
    u8       reserved_074[0x080 - 0x74];
    u32      sc_odt_matrix;           // 0x080 （ODT，未解读）
    u8       reserved_084[0x088 - 0x84];
    sc_gs_cfg_t   sc_gs_cfg;               // 0x088
    u8       reserved_090[0x130 - 0x90];
    tc_wck_t      tc_wck;                  // 0x130
    tc_act_t      tc_act;                  // 0x138
    u8       reserved_140[0x40c - 0x140];
    tc_refm_t     tc_refm;                 // 0x40C
    u8       reserved_410[0x424 - 0x410];
    u32      rank_temperature;        // 0x424 （未解读）
    u8       reserved_428[0x438 - 0x428];
    rfp_t         rfp;                     // 0x438
    u8       reserved_43c[0x448 - 0x43c];
    tc_zqcal_t    tc_zqcal;                // 0x448
    u8       reserved_44c[0x490 - 0x44c];
    tc_mr_t       tc_mr;                   // 0x490
    u8       reserved_498[0x4a0 - 0x498];  // E498h-E49Fh 手册未列
    tc_rftp_t     tc_rftp;                 // 0x4A0
    u8       reserved_4a8[0x4c0 - 0x4a8];
    tc_srexittp_t tc_srexittp;             // 0x4C0
    u8       reserved_4c8[0x4d0 - 0x4c8];
    tc_retraining_oscl_t tc_retraining_oscl;  // 0x4D0
    u8       reserved_4d4[0x4fc - 0x4d4];
    u32      ecc_inject_count;        // 0x4FC （注入用，未解读）
    u8       reserved_500[MC_WINDOW_BYTES - 0x500];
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
inline volatile mc_block_t* mc_block_of(volatile u8* mchbar, u32 mc_index)
{
    return reinterpret_cast<volatile mc_block_t*>(
        mchbar + MCHBAR_MC0_SHARED_OFFSET + mc_index * MC_BLOCK_STRIDE);
}

} // namespace mc

} // namespace MTL
