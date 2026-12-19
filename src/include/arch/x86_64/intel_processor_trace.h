#pragma once
#include "stdint.h"
#include "memory/memory_base.h"
#include "abi/src_loc.h"

// ── MSR 地址常量 ──────────────────────────────────────────────────
namespace pt_msr {
    // 输出控制
    constexpr uint16_t OUTPUT_BASE       = 0x560U;  // IA32_RTIT_OUTPUT_BASE
    constexpr uint16_t OUTPUT_MASK_PTRS  = 0x561U;  // IA32_RTIT_OUTPUT_MASK_PTRS
    // 主控制 & 状态
    constexpr uint16_t CTL               = 0x570U;  // IA32_RTIT_CTL
    constexpr uint16_t STATUS            = 0x571U;  // IA32_RTIT_STATUS
    constexpr uint16_t CR3_MATCH         = 0x572U;  // IA32_RTIT_CR3_MATCH
    // 地址范围对
    constexpr uint16_t ADDR0_A           = 0x580U;  // IA32_RTIT_ADDR0_A
    constexpr uint16_t ADDR0_B           = 0x581U;  // IA32_RTIT_ADDR0_B
    constexpr uint16_t ADDR1_A           = 0x582U;  // IA32_RTIT_ADDR1_A
    constexpr uint16_t ADDR1_B           = 0x583U;  // IA32_RTIT_ADDR1_B
    constexpr uint16_t ADDR2_A           = 0x584U;  // IA32_RTIT_ADDR2_A
    constexpr uint16_t ADDR2_B           = 0x585U;  // IA32_RTIT_ADDR2_B
    constexpr uint16_t ADDR3_A           = 0x586U;  // IA32_RTIT_ADDR3_A
    constexpr uint16_t ADDR3_B           = 0x587U;  // IA32_RTIT_ADDR3_B
}

// ── IA32_RTIT_CTL 位域掩码 ─────────────────────────────────────────
namespace pt_ctl {
    constexpr uint64_t TraceEn              = 1ULL << 0;
    constexpr uint64_t CYCEn                = 1ULL << 1;
    constexpr uint64_t OS                   = 1ULL << 2;
    constexpr uint64_t User                 = 1ULL << 3;
    constexpr uint64_t PwrEvtEn             = 1ULL << 4;
    constexpr uint64_t FUPonPTW             = 1ULL << 5;
    constexpr uint64_t FabricEn             = 1ULL << 6;
    constexpr uint64_t CR3Filter            = 1ULL << 7;
    constexpr uint64_t ToPA                 = 1ULL << 8;
    constexpr uint64_t MTCEn                = 1ULL << 9;
    constexpr uint64_t TSCEn                = 1ULL << 10;
    constexpr uint64_t DisRETC              = 1ULL << 11;
    constexpr uint64_t PTWEn                = 1ULL << 12;
    constexpr uint64_t BranchEn             = 1ULL << 13;
    constexpr uint64_t MTCFreq_MASK         = 0xFULL << 14;  // bits 17:14
    constexpr uint64_t CycThresh_MASK       = 0xFULL << 19;  // bits 22:19
    constexpr uint64_t PSBFreq_MASK         = 0xFULL << 24;  // bits 27:24
    constexpr uint64_t EventEn              = 1ULL << 31;
    constexpr uint64_t ADDR0_CFG_MASK       = 0xFULL << 32;  // bits 35:32
    constexpr uint64_t ADDR1_CFG_MASK       = 0xFULL << 36;  // bits 39:36
    constexpr uint64_t ADDR2_CFG_MASK       = 0xFULL << 40;  // bits 43:40
    constexpr uint64_t ADDR3_CFG_MASK       = 0xFULL << 44;  // bits 47:44
    constexpr uint64_t DisTNT               = 1ULL << 55;
    constexpr uint64_t InjectPsbPmiOnEnable = 1ULL << 56;
}

// ── IA32_RTIT_STATUS 位域掩码 ──────────────────────────────────────
namespace pt_status {
    constexpr uint64_t FilterEn             = 1ULL << 0;  // 只读
    constexpr uint64_t ContextEn            = 1ULL << 1;  // 只读
    constexpr uint64_t TriggerEn            = 1ULL << 2;  // 只读
    constexpr uint64_t Error                = 1ULL << 4;
    constexpr uint64_t Stopped              = 1ULL << 5;
    constexpr uint64_t PendPSB              = 1ULL << 6;
    constexpr uint64_t PendToPAPMI          = 1ULL << 7;
    constexpr uint64_t PacketByteCnt_MASK   = 0x1FFFFULL << 32;  // bits 48:32
}

// ── IA32_RTIT_OUTPUT_MASK_PTRS 位域 ────────────────────────────────
namespace pt_output_mask {
    constexpr uint32_t LowerMask_7BITS      = 0x7FU;          // bits 6:0, 硬件强制 1
    constexpr uint32_t MaskOrTableOffset_SHIFT = 7;
    constexpr uint32_t OutputOffset_SHIFT   = 32;
}

// ── IA32_RTIT_CR3_MATCH 位域 ────────────────────────────────────────
namespace pt_cr3_match {
    constexpr uint64_t ADDR_MASK           = ~0x1FULL;       // bits 63:5 低 5 位忽略
}

// ── ADDRn_CFG 编码 ────────────────────────────────────────────────
namespace pt_addr_cfg {
    constexpr uint64_t Disabled            = 0ULL;  // 未使用
    constexpr uint64_t FilterEn            = 1ULL;  // [A..B] 为 FilterEn 范围
    constexpr uint64_t TraceStop           = 2ULL;  // [A..B] 为 TraceStop 范围
}

// ── 每处理器环形缓冲大小：128 KiB << shift ─────────────────────────
// shift 来自 boot_cfg 的 pt.ring_shift（boot_cfg 已钳在 [0,PT_RING_SHIFT_MAX]）。
// 单区间输出要求：大小 2 的幂、基址按大小对齐、mask 从 bit7 起连续 1。
constexpr uint32_t PT_RING_BASE_BYTES = 128u * 1024u;
constexpr uint8_t  PT_RING_SHIFT_MAX  = 16;
constexpr uint32_t pt_ring_bytes_from_shift(uint8_t shift)
{
    return PT_RING_BASE_BYTES << (shift > PT_RING_SHIFT_MAX ? PT_RING_SHIFT_MAX : shift);
}

// 从缓冲区字节数计算 OUTPUT_MASK_PTRS 的 mask 值（bits 31:7）。
// 例：8 MiB → 0x007FFF80（低 7 位由硬件强制为 1，合起来是 0x7FFFFF）。
constexpr uint32_t pt_output_mask_from_size(uint32_t buf_bytes)
{
    return ((buf_bytes - 1) >> 7) << 7;
}

// ── 黑匣子状态机 ──────────────────────────────────────────────────
enum class pt_blackbox_state : uint8_t {
    not_prepared,   // 缓冲区未分配 / 环境不支持
    prepared,       // 缓冲区已分配，MSR 可配，但 TraceEn=0
    running,        // 已使能，PT 正在向缓冲区写入
};

// 状态转换:
//   not_prepared ──prepare()──→ prepared ──enable()──→ running
//                     ↑                            │
//                     │        recycle()            │ disable()
//                     └──── prepared ←──────────────┘
//
// 停机语义：disable() 只清 TraceEn、其余配置位原样写回（见 .cpp），
// 因此停机后 OUTPUT_BASE / OUTPUT_MASK_PTRS 都可信，是离线解码的唯一元数据。
struct pt_blackbox {
    vm_interval        ring_interval;    // 物理连续环形缓冲区
    uint64_t           ctl;              // 写入的 CTL 原值（停机时用它清 bit0 写回）
    uint32_t           tail_offset;      // 停录时的硬件 OutputOffset 快照
    uint8_t            verify_status;    // enable 后回读的 IA32_RTIT_STATUS[7:0]
    pt_blackbox_state  state;            // 三态
};

// per-CPU 数组，BSP 在 APs_bringup 之前一次分配（见 pt_bringup_at_kernel_start）。
extern pt_blackbox* global_pt_blackboxes;
extern uint32_t     g_pt_blackbox_count;

// ── 能力位 ────────────────────────────────────────────────────────
// BSP 用一次 CPUID 探测代表全体处理器：同一封装内各核只在子能力上分化
// （实测唯一差异是 14H.00H:ECX[31] 的 RIP/LIP，64 位下不可分辨），
// 不会出现「有的核完全没有 PT」。0 = 未探测/不可用，1 = 可用。
extern uint8_t g_pt_capable;

inline bool pt_capable() { return g_pt_capable != 0; }

// BSP 一次探测（CPUID.07H.00H:EBX[25] + CPUID.14H.00H/01H）；返回是否置位。
bool pt_probe_bsp_capability();

// kernel_start、APs_bringup 之前调用：探测 → 视能力分配全部 per-CPU 环 →
// 开 BSP 自己那颗。分配失败或空闲内存跌破总预算 25% → init_printk + boot fatal。
void pt_bringup_at_kernel_start();

// AP 在 ap_init 里调用：消费 BSP 预分配的槽，开自己那颗（未置位则空操作）。
void pt_blackbox_enable_self();

// panic 冻结：只清 TraceEn 并记下 OutputOffset。
// panic 路径不要用 _self 版本（它读 GS，而 GS 正是 panic 现场最容易坏的东西）。
void pt_blackbox_disable_self();
void pt_blackbox_disable_pid(uint32_t pid);

// 单槽原语（BSP bring-up 与自检工具用；非成熟期内部接口）
// 返回：0 成功；非 0 = loc_code_t 源码位置码（失败）。调用方只判 != 0。
loc_code_t prepare_blackbox(pt_blackbox* bb, uint32_t ring_bytes);
loc_code_t recycle_blackbox(pt_blackbox* bb);
void   enable_blackbox(pt_blackbox* bb);
void   disable_blackbox(pt_blackbox* bb);
void   calibrate_offset(pt_blackbox* bb);
