#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/abi/tls_experiment.h"   // FS 选择子实验旋钮（0.1 TLS）
#include "arch/x86_64/cpuid_intel.h"

// ── asm 原语所需的数据类型（与 runtime_processor_regist.asm 一致） ──
// ⚠ 字段偏移与 asm 里的 `[rdi + 0x..]` 一一对应，改顺序必须同步改 asm。
struct load_resources_struct {
    GDTR* gdtr;                 // 0x00
    IDTR* idtr;                 // 0x08（当前未使用）
    uint64_t K_CS_selector;     // 0x10
    uint64_t K_DS_selector;     // 0x18（DS/ES/SS 共用）
    uint64_t FS_selector;       // 0x20（0.1 TLS 实验：A/B/C 三档）
    uint64_t TSS_selector;      // 0x28
};

// 低层 asm 原语：LGDT + 远跳转重载 CS + 数据段 + LTR
extern "C" void runtime_processor_regist(load_resources_struct* resources);

// ============================================================================
// gs_complex_load_gdt_tss — 无条件加载 GS 复合体的 GDT/TSS
// ============================================================================
//
// 前置条件：gs_complex_prepare_all 已完成所有描述符填充。
// 本函数仅构造 GDTR 并委托 asm 原语执行：
//   1. LGDT（GDT 已包含 GDT 条目 + TSS 描述符）
//   2. 远跳转重载 CS
//   3. 重载 DS/ES/FS/GS/SS
//   4. LTR
//
extern "C" void gs_complex_load_gdt_tss(gs_complex_t* complex) {
    // ── 构造 GDTR ────────────────────────────────────────────────────────
    // GDT 区域覆盖 gdt[6] + tss_descriptor，连续位于 gs_complex_t 内
    GDTR gdtr;
    gdtr.base = reinterpret_cast<uint64_t>(&complex->gdt);
    gdtr.limit = static_cast<uint16_t>(
        offsetof(gs_complex_t, tss_descriptor) + sizeof(TSSDescriptorEntry)
        - offsetof(gs_complex_t, gdt) - 1);

    // ── 构造加载资源包 ────────────────────────────────────────────────────
    load_resources_struct resources;
    resources.gdtr            = &gdtr;
    resources.idtr            = nullptr;
    resources.K_CS_selector   = K_cs_idx << 3;   // 0x08
    resources.K_DS_selector   = K_ds_ss_idx << 3; // 0x10
    // 0.1 TLS 选择子实验：FS 选择子由编译期常量决定（A=0 / B=0x23 / C=0x10）。
    // 三档都只是「装选择子」；base 由任务切换写 IA32_FS_BASE，与选择子无关。
    // GS 不在这里装（见 tls_experiment.h 头注）。
    resources.FS_selector     = tls_experiment::FS_SELECTOR;
    resources.TSS_selector    = gdt_headcount << 3; // 0x30

    // ── 委托 asm 原语 ─────────────────────────────────────────────────────
    runtime_processor_regist(&resources);
}
