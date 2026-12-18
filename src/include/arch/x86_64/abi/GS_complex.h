#pragma once
#include <stdint.h>
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
// ============================================================================
// GS 复合体 — per-processor 元数据 + 硬件栈 统一区域
// ============================================================================
//
// 每个逻辑处理器的 GS 段指向一个 gs_complex_t 实例。
// 所有 per-CPU 元数据、GDT/TSS、硬件栈**一次分配**，物理连续。
//
// 本结构**不持有 FPU 状态区**（2026-12-09 删除 fpu_area，设计方拍板）：
// 内核/内核线程不碰 FPU，用户态 xstate 按任务放在 u_ctx_t::xsave_area
// （懒分配 slab，576/832/2432 B 三档）。per-CPU 固定 8 KiB 画布既超出
// AVX-512 压缩区（2432 B），又装不下 AMX（TILEDATA 单组件 8 KiB），
// 没有可扮演的角色。FPU 纪律见 CONSTITUTION §3.4 / fpu_xstate_storage_draft §5.3。
//
// gs_complex_t 使用 __attribute__((packed)) + alignas() 精确控制布局，
// 不依赖手动 hex 偏移常数。所有成员位置由 offsetof 导出。
//
// per_processor_hardware_stack_t 保留原始 guard 页设计：
//   各栈前后有 4K guard 页（映射时不映射），用于捕获栈溢出。
//
// 物理区间（每个逻辑处理器）：
//   per_processor_hardware_stack_t hw_stacks[logical_processor_count]
//   uint8_t guard_tail[4096]
//
// 逻辑区间占用 vm_interval 的虚拟地址区间，只对栈真实占用空间
// 进行 WB_RW 映射，guard 页不映射以捕获页错误。

struct per_processor_hardware_stack_t;
struct pcid_entry_t{
    void* addrSpace;
    uint64_t last_accees_microsecond_timestamp;
    /* 该 PCID 槽本核已应用到的 per-AS TLB epoch（0 = 尚无有效 TLB/未同步）。
     * 只由本核的 shift_addresSpace（IF=0）与 IPI handler（IF=0）读写，
     * 无需跨核锁。2026-12-15 mmap_mt 前置：见 AddresSpace.cpp 失效协议。 */
    uint64_t tlb_epoch;
};
struct pcid_complex_t{
    pcid_entry_t entries[6];//0号槽清0
    uint8_t now_using_pcid_idx;
};

// ── 每核硬件异常计数（原 excstats::g_cpu[] 的 per-CPU 槽，v0.0.0.2） ─────
// 只统计 IDT 架构异常向量 0..31；32 以上属于软中断/IPI/外部中断，走
// out_interrupt_count（本结构之外的独立口径）。
// 写入：异常入口（本核，IF=0）只做数组自增；读侧（kshell excstat）允许
// 看到 64 位字段的半更新快照 —— 诊断用，不做事务语义。
struct exc_stats_t {
    uint64_t count[32];       // 进入该向量的次数（任意 CPL）
    uint64_t user_count[32];  // 其中 CS.RPL == 3
    uint64_t user_kills;      // 用户态异常触发斩杀的总次数
    // 最近一次用户态斩杀（写者 = 发生核；读者 = 任意核）
    uint64_t last_tid;        // task*（内核 VA）
    uint64_t last_vector;     // 向量号
    uint64_t last_errcode;    // 硬件错误码（无错误码向量为 0）
    uint64_t last_rip;        // 故障指令 RIP
    uint64_t last_cr2;        // #PF 的 CR2；其余为 0
};
static_assert(sizeof(exc_stats_t) == 560, "exc_stats_t layout changed");
// ── GS 复合体结构 ─────────────────────────────────────────────────────────
struct  alignas(4096) gs_complex_t {
    // ═══════════════════════════════════════════════════════════════════════
    // SLOT_IS_SLOT 区 — 固定 256 × uint64_t，索引见 GS_Slots_index_definitions.h
    // ═══════════════════════════════════════════════════════════════════════
    uint64_t slots[256];
    // ── 中断函数指针表 ─────────────────────────────────────────────────────
    interrupt_token_t tokens[256];
    spinlock_cpp_t    tokens_lock;  // 保护 tokens[] 读写

    // ── 每核硬件中断递送计数（公共 demux 点自增，含 IPI/spurious） ────────
    // 索引 = 中断向量 32..255（入口已排除 <32）；与 exc_stats（架构异常
    // 0..31）是两套独立口径：excstat reset 不清这张表。
    uint64_t out_interrupt_count[256];
    // ── 每核软中断递送计数（int N / FRED type 4，命中 soft_interrupt_functions 时自增） ──
    // 函数表 soft_interrupt_functions[256] 全局唯一，但计数按核独立。
    uint64_t soft_interrupt_count[256];
    // ── 每核硬件异常统计（溶解自 excstats::g_cpu[]） ──────────────────────
    exc_stats_t exc_stats;

    // ── GDT + TSS ─────────────────────────────────────────────────────────
    x64_gdtentry        gdt[6];
    TSSDescriptorEntry  tss_descriptor;
    TSSentry            tss;
    alignas(64) __uint128_t local_ipi_complex;
    uint64_t padding[6]; // 填充至 64B，方便umwait监视
    pcid_complex_t pcid_complex;
    /* 用户态 AS 定向 TLB shootdown 专用 per-CPU 计数（不复用
     * out_interrupt_count[253]，避免与调度/定时器 returnable RPC 混计）。
     * 写入：本核 IPI handler（IF=0 叶子）；读/清零：kshell tlbstat。 */
    uint64_t utlb_ipi_handled;   /* 命中本核 AS PCID 槽并执行失效的次数 */
    uint64_t utlb_ipi_miss;      /* 本核无目标 AS PCID 槽的空操作次数 */
    // ── 硬件栈区指针 ───────────────────────────────────────────────────────
    per_processor_hardware_stack_t* stacks_ptr;
};
static_assert(sizeof(gs_complex_t)%4096 == 0, "gs_complex_t must be 4096-byte aligned");
// ── 每处理器硬件栈区 ─────────────────────────────────────────────────────
// 必须严格布局控制，guard 页内容不映射，仅占用物理/虚拟地址空间。
struct __attribute__((packed)) per_processor_hardware_stack_t {
    uint8_t guard1[4096];            // rsp0 前 guard

    // rsp0 — 核心态入口栈（CPL3→0 切换时自动加载到 RSP）
    uint8_t stack_rsp0[RSP0_STACKSIZE];

    uint8_t guard2[4096];            // stack_rsp0 → IST1 间 guard

    // IST1 — Double Fault 栈
    uint8_t stack_ist1[DF_STACKSIZE];

    uint8_t guard3[4096];

    // IST2 — Machine Check 栈
    uint8_t stack_ist2[MC_STACKSIZE];

    uint8_t guard4[4096];

    // IST3 — NMI 栈
    uint8_t stack_ist3[NMI_STACKSIZE];

    uint8_t guard5[4096];
    // idle task 栈（非 IST，仅作为每个 CPU 的 idle 任务私有栈）

    uint8_t stack_idle_task[IDLE_TASK_STACKSIZE];
};

// ── 栈偏移常数（基于 offsetof，编译器保证精确） ──────────────────────────
constexpr uint64_t RSP0_BASE_OFF = offsetof(per_processor_hardware_stack_t, stack_rsp0);
constexpr uint64_t IST1_BASE_OFF = offsetof(per_processor_hardware_stack_t, stack_ist1);
constexpr uint64_t IST2_BASE_OFF = offsetof(per_processor_hardware_stack_t, stack_ist2);
constexpr uint64_t IST3_BASE_OFF = offsetof(per_processor_hardware_stack_t, stack_ist3);
constexpr uint64_t IDLE_TASK_STACK_BASE_OFF = offsetof(per_processor_hardware_stack_t, stack_idle_task);

// 栈底 = 基址 + 大小 - 安全裕量 (0x40, red zone margin)
constexpr uint64_t RED_ZONE         = 0x40;
constexpr uint64_t RSP0_BOTTOM_OFF  = RSP0_BASE_OFF + RSP0_STACKSIZE - RED_ZONE;
constexpr uint64_t IST1_BOTTOM_OFF  = IST1_BASE_OFF + DF_STACKSIZE   - RED_ZONE;
constexpr uint64_t IST2_BOTTOM_OFF  = IST2_BASE_OFF + MC_STACKSIZE   - RED_ZONE;
constexpr uint64_t IST3_BOTTOM_OFF  = IST3_BASE_OFF + NMI_STACKSIZE  - RED_ZONE;
constexpr uint64_t IDLE_TASK_STACK_BOTTOM_OFF = IDLE_TASK_STACK_BASE_OFF + IDLE_TASK_STACKSIZE - RED_ZONE;

// ── 编译期校验 ───────────────────────────────────────────────────────────
static_assert(sizeof(gs_complex_t::slots) == 256 * sizeof(uint64_t),
              "slot zone must be exactly 256 slots");

static_assert(sizeof(gs_complex_t::out_interrupt_count) == 256 * 8,
              "out_interrupt_count must index all 256 vectors");
static_assert(sizeof(gs_complex_t::soft_interrupt_count) == 256 * 8,
              "soft_interrupt_count must index all 256 vectors");

static_assert(sizeof(gs_complex_t) % 4096 == 0,
              "gs_complex_t size must be 4096-byte aligned (alignas(4096))");

static_assert(offsetof(per_processor_hardware_stack_t, stack_rsp0) % 4096 == 0,
              "stack_rsp0 must be page-aligned");

// ── per-processor stride ─────────────────────────────────────────────────
// gs_complex_t 已 alignas(4096)，sizeof 自然为 4096 倍数
constexpr uint64_t GS_COMPLEX_STRIDE = (sizeof(gs_complex_t) + 4095) & ~4095ULL;

// ── 读取 GS 段基址 ───────────────────────────────────────────────────
// 走 RDMSR IA32_GS_BASE（0xC0000101），不用 RDGSBASE：
//   · CR4.FSGSBASE 本内核刻意关闭（用户态只能经 arch_prctl 改 base），
//     RDGSBASE/RDGSBASE 族指令在 ring0 也会 #UD；
//   · RDMSR 与 RDGSBASE 读的是同一个架构状态（IA32_GS_BASE），语义等价。
// 调用点全在内核 C++（CPL0），RDMSR 特权级足够。
static inline gs_complex_t* get_gs_base()
{
    uint32_t lo = 0, hi = 0;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000101u));
    return (gs_complex_t*)(((uint64_t)hi << 32) | lo);
}

// ── GS_BASE 合法性钳位 ────────────────────────────────────────────────
// 判定一个外来的 "GS_BASE"（典型来源：panic_context，可能已被内存损坏污染）
// 是否可信到可以解引用。依据：gs_complex_t 为 alignas(4096) 且 sizeof 为
// 4096 倍数，故任何真实实例地址必然落在内核高半区且 4096 对齐。
// 损坏时该值常为 0x86 之类的野值；若不加检查直接解引用会引发 #GP，
// 进而把 panic 处理程序自身也卡死（panic 中的 panic）。
static inline bool gs_base_is_sane(uint64_t gs_base)
{
    constexpr uint64_t KERNEL_HALF_BASE = 0xFFFF800000000000ULL; // PGLV_4 高半区基址
    return gs_base >= KERNEL_HALF_BASE && (gs_base & 0xFFFULL) == 0;
}

// ── GDT/TSS 加载接口 ──────────────────────────────────────────────────
// 从 gs_complex_t 的内嵌 GDT + TSS 描述符中加载 GDT 和 TSS（LGDT + LTR）。
// 调用前需确保 GDT 条目、TSS 描述符和栈指针已就绪。
// BSP 和 AP 在正式资源加载阶段均调用此接口。
extern "C" void gs_complex_load_gdt_tss(gs_complex_t* complex);
extern "C" void* gs_offsetptr_dumper(uint64_t offset);