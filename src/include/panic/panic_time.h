#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"

// ════════════════════════════════════════════════════════════════════
// panic_time — panic 世界的只读时间源（RTC / TSC / HPET 三层）
//
// 基调（设计方 2026-10-31 拍板）：
//   panic.elf 对时间源**只解读、不写、不改变状态**。
//   · 不写 HPET GEN_CONFIG（不是"不启停"而已：连清主计数器都不做）；
//   · 不写 RTC 控制寄存器（CMOS 只做"选索引端口 → 读数据端口"这一种协议；
//     地址锁存是读的前提，不是状态改写）；
//   · 不写 MSR —— 包括 KVM 的 pvclock（MSR 0x4b564d01 的语义就是"注册"，
//     写它等于给 hypervisor 交一块页，panic 世界不做这件事）。
//   这就是 panic 与 init/kernel 的分界：那边是"接管硬件"，这里是"取证"。
//
// 三层：
//   RTC  —— 墙钟锚点（CMOS 端口 0x70/0x71，秒级）。只提供一个 epoch 秒。
//   TSC  —— 微观主力（KVM 与实体机）：rdtsc 不碰任何设备与页表，
//           是 panic 世界唯一"零映射、零副作用"的计时手段。
//   HPET —— TCG/虚拟机的微秒时基 + TSC 的实测校准源（只读 MMIO）。
//
// TSC 频率「三端解析」（三路证据，互证后择一）：
//   端 1  CPUID.15H：晶体频率 ECX × 比值 EBX/EAX —— 名义精确值；
//   端 2  CPUID.16H：基频 EAX MHz —— 标称值，只有前两端都空时兜底；
//   端 3  HPET 实测：一段固定窗口内 Δticks / Δns —— 唯一能自证的经验值。
//   15H 与实测同时可用时互证（相对误差 ≤ 1% 记 confirmed），
//   不一致以实测为准（实测包含固件/虚拟化层的真实倍率）。
//
// 环境三端（TCG / KVM / BARE）的分派与 kernel tsc_regist() 同一口径：
//   TCG  → TSC 不作为时基（QEMU 虚拟时钟下 TSC 不可信），HPET 当微秒源；
//   KVM/BARE → TSC 当微秒源（若 TSC 非 invariant 且 HPET 可用，退回 HPET）。
//   TCG 下仍解析三端并打日志：TCG 是这套解析代码唯一可自动验收的环境。
//
// 依赖：HPET 需要运行期 UC 映射（panic_mmu_map_mmio），因此在
// panic_mmu_rebuild 之后调用；TSC/RTC 无依赖。任何一层失败只降级，
// 串口/屏幕出口不受影响。
// ════════════════════════════════════════════════════════════════════

// 实际承担"微秒源"的那一层。none = 只有 RTC 秒（或连 RTC 都没有）。
enum panic_clock_src : uint8_t {
    PANIC_CLOCK_NONE = 0,
    PANIC_CLOCK_RTC  = 1,   ///< 只有秒级锚点（无 TSC / 无 HPET）
    PANIC_CLOCK_TSC  = 2,   ///< 微秒主力：rdtsc × fs_per_cycle
    PANIC_CLOCK_HPET = 3,   ///< 微秒主力：HPET 只读 MMIO
};

struct panic_time_report {
    // ── 环境与 CPU 能力（只记录，不驱动任何写操作）──
    uint8_t  env;               ///< runtime_env：0=BARE 1=KVM 2=TCG
    uint8_t  tsc_present;       ///< CPUID.1H:EDX[4]
    uint8_t  tsc_invariant;     ///< CPUID.80000007H:EDX[8]（跨 P-state 恒定）
    uint8_t  tsc_deadline;      ///< CPUID.1H:ECX[24]（仅记录：panic 不设定时器）

    // ── TSC 三端 ──
    uint8_t  has_cpuid15;       ///< 端 1 可用
    uint8_t  has_cpuid16;       ///< 端 2 可用
    uint8_t  has_measured;      ///< 端 3 可用（HPET 窗口实测成功）
    uint8_t  tsc_confirmed;     ///< 15H 与实测互证通过（≤1%）
    uint8_t  tsc_trusted;       ///< 最终频率是否被"15H 或实测"背书

    // ── HPET ──
    uint8_t  hpet_mapped;       ///< UC 映射成功（不保证可用）
    uint8_t  hpet_enabled;      ///< GEN_CONFIG.ENABLE_CNF（init 已开；只读位）
    uint8_t  hpet_64bit;        ///< GCAP_ID.COUNT_SIZE_CAP
    uint8_t  hpet_usable;       ///< 以上都成立才置位

    // ── RTC / 结果 ──
    uint8_t  has_rtc;           ///< CMOS 读出合法时间
    uint8_t  clock_src;         ///< panic_clock_src
    uint8_t  reserved0;
    uint8_t  reserved1;

    uint32_t tsc_fs_per_cycle;  ///< 最终采用的飞秒/tick（0 = 不可用）
    uint32_t cpuid15_crystal_hz;///< 端 1 的晶体频率（ECX）
    uint32_t cpuid15_ratio_num; ///< 端 1 的 EBX（TSC:晶体 = EBX:EAX）
    uint32_t cpuid15_ratio_den; ///< 端 1 的 EAX

    uint64_t tsc_hz_cpuid15;    ///< 端 1 结果（Hz）
    uint64_t tsc_hz_cpuid16;    ///< 端 2 结果（Hz）
    uint64_t tsc_hz_measured;   ///< 端 3 结果（Hz）
    uint64_t tsc_hz;            ///< 最终采用（Hz）
    uint64_t hpet_period_fs;    ///< GCAP_ID.COUNTER_CLK_PERIOD
    vaddr_t  hpet_va;           ///< 运行期分区里的 UC VA（0 = 未映射）
    uint64_t rtc_epoch_s;       ///< RTC 锚点（Unix 秒；0 = 未读到）
    uint64_t anchor_ticks;      ///< 锚点时刻所选时基的原始 tick（TSC 或 HPET）
    uint64_t anchor_ns;         ///< 锚点时刻的 epoch 纳秒
};

struct panic_wall_clock {
    uint64_t posix_s;     ///< Unix 秒
    uint32_t nanoseconds; ///< 秒内纳秒
    uint8_t  src;         ///< panic_clock_src（本次换算用的微秒源）
    uint8_t  reserved[3];
};

// 解析三层时间源并锚定。必须在 panic_mmu_rebuild 之后调用（HPET 要 UC 映射），
// 但 TSC/RTC 在 MMU 失败时依然可用（HPET 层单独降级）。
// 返回 true = 至少有一个"可外推"的微秒源（TSC 或 HPET）；只有 RTC 秒也返回
// false（调用方仍可 panic_time_now 取秒级墙钟）。
bool panic_time_init(const panic_bbs_t* bbs);

// 当前墙钟。任何时刻可调（未 init 时返回 0 并 src=none）。
void panic_time_now(panic_wall_clock* out);

// 自 epoch 起的纳秒（未锚定 = 自 init 起的纳秒；两者都可用于间隔测量）。
uint64_t panic_time_now_ns();
uint64_t panic_time_now_us();

// 裸 TSC（不换算、不锚定）：给"只想知道 tick 差"的取证点用。
uint64_t panic_time_raw_tsc();

// 忙等（只读当前时基；给设备超时/校准用）。没有时基时直接返回。
void panic_time_spin_us(uint64_t us);

const panic_time_report* panic_time_get();
