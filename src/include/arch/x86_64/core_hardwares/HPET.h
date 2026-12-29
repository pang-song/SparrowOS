#pragma once
#include "abi/base_types.h"
#include "memory/memory_base.h"
#include "abi/boot.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * ACPI HPET Table
 * ═══════════════════════════════════════════════════════════════════════════ */
namespace HPET { namespace ACPItb {
    struct ACPI_Table_Header {
        char     Signature[4];
        u32 Length;
        u8  Revision;
        u8  Checksum;
        char     OEMID[6];
        char     OEM_Table_ID[8];
        u32 OEM_Revision;
        char     Creator_ID[4];
        u32 Creator_Revision;
    } __attribute__((packed));

    struct HPET_Table {
        ACPI_Table_Header Header;
        u32  Hardware_Rev_ID;
        u32  reserved;
        phyaddr_t Base_Address;   // HPET 寄存器物理基址
        u32  reserved2;
    } __attribute__((packed));
}}

/* ═══════════════════════════════════════════════════════════════════════════
 * HPET MMIO 寄存器布局 (head_regs_t)
 *
 * 遵照 IA-PC HPET Spec Rev 1.0a §2.1.1 / §2.3.1，64-bit 对齐，
 * 总大小 1024 字节。
 * ═══════════════════════════════════════════════════════════════════════════ */
namespace HPET { namespace reg_layout {

    // ── General Capabilities & ID Register (RO) §2.3.4 ────────────────
    union GCAP_ID {
        u64 raw;
        struct {
            u64 rev_id             : 8;  // [7:0]
            u64 num_tim_cap        : 5;  // [12:8]  定时器数 = num_tim_cap + 1
            u64 count_size_cap     : 1;  // [13]    0=32-bit 计数器, 1=64-bit
            u64 reserved           : 1;  // [15:14]
            u64 leg_rt_cap         : 1;  // [15]
            u64 vendor_id          : 16; // [31:16]
            u64 counter_clk_period : 32; // [63:32] femptoseconds (10^-15 s)
        };
    };
    static_assert(sizeof(GCAP_ID) == 8, "GCAP_ID size");

    // ── General Configuration Register (RW) §2.3.5 ────────────────────
    union GEN_CONFIG {
        u64 raw;
        struct {
            u64 enable_cnf         : 1;  // [0]     总体使能
            u64 leg_rt_cnf         : 1;  // [1]     LegacyReplacement 路由
            u64 reserved           : 14; // [15:2]
            u64 vendor_reserved    : 8;  // [23:16] 厂商保留，OS 不可修改
            u64 reserved2          : 40; // [63:24]
        };
    };
    static_assert(sizeof(GEN_CONFIG) == 8, "GEN_CONFIG size");

    // ── General Interrupt Status Register (R/WC) §2.3.6 ───────────────
    union GEN_INT_STS {
        u64 raw;
        struct {
            u64 t0_int_sts         : 1;
            u64 t1_int_sts         : 1;
            u64 t2_int_sts         : 1;
            u64 tn_int_sts         : 29;
            u64 reserved           : 32;
        };
    };
    static_assert(sizeof(GEN_INT_STS) == 8, "GEN_INT_STS size");

    // ── Timer N Configuration & Capability Register (RW) §2.3.8 ────────
    union TIMER_CONFIG_CAP {
        u64 raw;
        struct {
            u64 reserved0          : 1;  // [0]
            u64 tn_int_type_cnf    : 1;  // [1]     0=edge, 1=level
            u64 tn_int_enb_cnf     : 1;  // [2]     中断使能
            u64 tn_type_cnf        : 1;  // [3]     0=one-shot, 1=periodic
            u64 tn_per_int_cap     : 1;  // [4]     periodic capable
            u64 tn_size_cap        : 1;  // [5]     0=32-bit cmp, 1=64-bit cmp
            u64 tn_val_set_cnf     : 1;  // [6]     value set
            u64 reserved1          : 1;  // [7]
            u64 tn_32moe_cnf       : 1;  // [8]     32-bit mode enable
            u64 tn_route_cap       : 15; // [23:9]  IOxAPIC 路由能力位图
            u64 tn_fsb_int_dly_cnf : 1;  // [24]    FSB 延迟
            u64 tn_fsb_en_cnf      : 1;  // [25]    FSB 消息使能
            u64 reserved2          : 6;  // [31:26]
            u64 tn_int_route_cnf   : 5;  // [36:32] 中断路由选择
            u64 reserved3          : 27; // [63:37]
        };
    };
    static_assert(sizeof(TIMER_CONFIG_CAP) == 8, "TIMER_CONFIG_CAP size");

    // ── MMIO 寄存器块 ─────────────────────────────────────────────────
    struct head_regs_t {
        volatile u64 capabilities_id;        // 0x000 GCAP_ID (RO)
        u64          reserved_008[1];        // 0x008
        volatile u64 general_config;         // 0x010 GEN_CONFIG (RW)
        u64          reserved_018[1];        // 0x018
        volatile u64 general_int_status;     // 0x020 GEN_INT_STATUS (R/WC)
        u64          reserved_028[25];       // 0x028–0x0E8
        volatile u64 main_counter_value;     // 0x0F0 MAIN_CNT (RW)
        u64          reserved_0F8[1];        // 0x0F8

        // Timer 0  (0x100–0x11F)
        volatile u64 timer0_config_cap;      // 0x100
        volatile u64 timer0_comparator;      // 0x108
        volatile u64 timer0_fsb_route;       // 0x110
        u64          timer0_reserved[1];     // 0x118

        // Timer 1  (0x120–0x13F)
        volatile u64 timer1_config_cap;      // 0x120
        volatile u64 timer1_comparator;      // 0x128
        volatile u64 timer1_fsb_route;       // 0x130
        u64          timer1_reserved[1];     // 0x138

        // Timer 2  (0x140–0x15F)
        volatile u64 timer2_config_cap;      // 0x140
        volatile u64 timer2_comparator;      // 0x148
        volatile u64 timer2_fsb_route;       // 0x150
        u64          timer2_reserved[1];     // 0x158

    } __attribute__((packed));
    static_assert(sizeof(head_regs_t) == 0x160, "head_regs size must be 0x160 (timer 0-2)");
    static_assert(offsetof(head_regs_t, general_config)     == 0x010, "GEN_CONFIG offset");
    static_assert(offsetof(head_regs_t, main_counter_value)  == 0x0F0, "MAIN_CNT offset");
    static_assert(offsetof(head_regs_t, timer0_config_cap)   == 0x100, "T0_CONFIG offset");
    static_assert(offsetof(head_regs_t, timer2_fsb_route)    == 0x150, "T2_FSB offset");

}} // namespace HPET::reg_layout

// ── 向后兼容：offset / bit 常量（供 init.elf 的 mem_loads.cpp 使用） ──
namespace HPET { namespace regs {
    constexpr u32 offset_General_Capabilities_and_ID            = 0x000;
    constexpr u32 offset_General_Config                         = 0x010;
    constexpr u32 offset_main_counter_value                     = 0x0F0;
    constexpr u32 offset_Timer0_Configuration_and_Capabilities  = 0x100;
    constexpr u32 size_per_timer                                = 0x020;
    constexpr u8  COMPARATOR_COUNT_LEFT_OFFSET                  = 8;
    constexpr u8  COMPARATOR_COUNT_MASK                         = 0x1F;
    constexpr u8  COUNTER_CLK_PERIOD_LEFT_OFFSET                = 32;
    constexpr u64 GCONFIG_ENABLE_BIT                            = 1ULL << 0;
    constexpr u64 Tn_INT_ENB_CNF_BIT                            = 1ULL << 2;
}}

/* ═══════════════════════════════════════════════════════════════════════════
 * HPET 驱动程序
 *
 * 作为系统只读时钟源：
 *   1. Init 时清零主计数器并启动，读取 counter_clk_period 算出飞秒/微秒换算
 *   2. get_time_stamp_in_us() 返回自使能以来的微秒数
 *   3. 不提供中断定时器编程（后续 timer 配置可选）
 * ═══════════════════════════════════════════════════════════════════════════ */
class HPET_driver {
    HPET::reg_layout::head_regs_t* regs;
    u64 hpet_timer_period_fs;     // 每 tick 飞秒（来自 GCAP_ID[63:32]）

public:
    HPET_driver() : regs(nullptr), hpet_timer_period_fs(0) {}

    /*
     * 语义：接管已映射的 HPET MMIO，校验周期并（必要时）清零/启动主计数器。
     * 返回：
     *   0        成功
     *   -EINVAL  entry 为空、entry->vbase() 为 0，或 counter_clk_period 为 0
     * 失败副作用：无（regs/hpet_timer_period_fs 不被修改到可用态）。
     */
    int Init(vm_interval* entry);

    /* 返回自计数器使能以来的微秒数 */
    u64 get_time_stamp_in_us();

    /* 低开销：直接返回主计数器原始值 */
    u64 get_raw_count() {
        return regs ? regs->main_counter_value : 0;
    }

    /* 调试：打印全部寄存器 */
    void dump_regs();
};

extern HPET_driver* readonly_timer;
