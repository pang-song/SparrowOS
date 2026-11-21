/**
 * r8169_kernel_msix.cpp — MSI-X 管线（M0.3：不接事件源）
 *
 * 逐步骤与"为什么是这个顺序"
 * ------------------------
 *   1. **快照配置空间再解析**：解码器是纯函数（`msix_decode`），给它 256 B
 *      副本而不是让它自己去读 —— 宿主单测能编同一份代码，真机路径也不会
 *      因为"读一半被改动"而解析出半新半旧的 cap。
 *   2. **先据解码结果校验 BIR 指向的 BAR**：`kernel_locate` 只映射了第一个
 *      可用内存 BAR（这颗芯片是 BAR2，4 KiB）。MSI-X 表在 **BAR4**，所以这里
 *      必须自己从 `dev.bars` 取 BAR4 的基址再单独映射。直接拿 BAR2 去加
 *      table_offset 会得到"看起来能读、写的却不是一个东西"的假成功。
 *   3. **映射表 → 全表项置 Mask**：表刚映射进来时内容可能是固件/前一个驱动
 *      留下的（Linux 就跑过这张表）。不先全 mask 就编程 entry，中间任何一刻
 *      都可能带着旧 addr/data 被使能。
 *   4. **申请向量**：先拿到向量号，才能把 addr/data 写对；申请失败就解映射退出。
 *   5. **编程 entry 0**：地址/数据按 NVMe 那份已验证的时序写
 *      （upper → addr → upper=0 → data），然后**保持 Mask**——M0.3 不放事件。
 *   6. **最后才 Enable**：`ctrl = Enable | FunctionMask`。Function Mask 为 1
 *      时即使硬件发消息也会被 function 级丢弃，这是"管线通了但不收事件"的
 *      双保险（另一道是芯片 `IntrMask=0`）。
 *
 * 反序拆除：Enable=0 → 全 Mask → 释放向量 → 解映射。先关 enable 再释放向量，
 * 否则向量归还后硬件还可能往那个向量号发消息。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_msix.h"

#include <arch/x86_64/cpuid_intel.h>              /* fast_get_processor_id / tran_get_x2apic_id */
#include "abi/os_error_definitions.h"             /* error_kurd */
#include "arch/x86_64/Interrupt_system/Interrupt.h"             /* interrupt_token_t */
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"  /* out_interrupt_vec_alloc/free */
#include "arch/x86_64/PCIe/base.h"                /* MSIX_entry_t */
#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_isr.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;

namespace r8169 {
namespace kernel {

namespace {

msix_state g_msix{};

/// 表项结构体大小（PCIe 规范固定 16 B）。
constexpr uint64_t kMsixEntryBytes = 16;

inline volatile MSIX_entry_t* entry_at(uint32_t index)
{
    // MSI-X 表项是 MMIO（UC 内存），必须保持 volatile 视图：
    // 只靠 mfence 挡不住编译器做死存储消除/重排（draft §4.2/§4.3）。
    // map_va 是"表起点"（map_mmio 已处理页内 delta），所以直接按索引偏移。
    auto* base = reinterpret_cast<volatile MSIX_entry_t*>(g_msix.map_va);
    if (base == nullptr) return nullptr;
    return base + index;
}

inline void fence() { asm volatile("mfence" ::: "memory"); }

// 编译屏障：表项写序列（upper → addr → upper=0 → data → ctrl）不容许编译器
// 重排或合并。mfence 只保证 CPU 侧可见顺序，不约束编译器。
inline void compiler_barrier() { asm volatile("" ::: "memory"); }

void mask_entry(volatile MSIX_entry_t* e)
{
    compiler_barrier();
    e->vector_control |= 1u;
    compiler_barrier();
    fence();
}

/// 编程地址/数据；**保持 Mask**。时序照 NVMe 那份（d6749eb7 实测过的顺序）。
void program_entry(volatile MSIX_entry_t* e, uint32_t x2apic_id, uint8_t vec)
{
    const uint32_t addr = 0xFEE00000u | ((x2apic_id & 0xFFu) << 12);
    const uint32_t upper = x2apic_id & ~0xFFu;

    compiler_barrier();
    e->vector_control |= 1u;
    compiler_barrier();
    e->message_upper_addr = upper;
    e->message_addr = addr;
    e->message_upper_addr = 0;
    e->message_data = vec;
    e->vector_control |= 1u;      // 明确保持 masked（M0.3 不放事件）
    compiler_barrier();
    fence();
}

void log_layout(platform& plat, const msix_layout& L)
{
    plat.log(log_level::info,
             "msix: cap=0x%02x ctrl=0x%04x vectors=%u enable=%u fmask=%u "
             "(chain %u hop(s))",
             (unsigned)L.cap_offset, (unsigned)L.ctrl, (unsigned)L.vectors,
             L.enabled ? 1u : 0u, L.function_masked ? 1u : 0u,
             (unsigned)L.hops);
    plat.log(log_level::info,
             "msix: table bir=%u off=0x%03x | pba bir=%u off=0x%03x",
             (unsigned)L.table_bir, (unsigned)L.table_offset,
             (unsigned)L.pba_bir, (unsigned)L.pba_offset);
}

}  // namespace

bool msix_active() { return g_msix.active; }
bool msix_armed()  { return g_msix.armed; }
const msix_state& msix_current() { return g_msix; }

// ── 建立 ───────────────────────────────────────────────────────
loc_code_t msix_up(platform& plat, const kernel_device& dev)
{
    if (g_msix.active) {
        plat.log(log_level::error, "msix: already active — run `r8169 msix off` first");
        return SRC_LOC();
    }

    // ① 配置空间快照 + 纯解码
    uint8_t snap[256];
    if (dev.config == nullptr) {
        plat.log(log_level::error, "msix: no ECAM window (locate 未成功?)");
        return SRC_LOC();
    }
    for (uint32_t i = 0; i < sizeof(snap); ++i)
        snap[i] = pcie_cfg::read8(dev.bdf, (uint16_t)i);

    msix_layout L{};
    const msix_decode_status st = msix_decode(snap, (uint32_t)sizeof(snap), &L);
    if (st != msix_decode_status::ok) {
        plat.log(log_level::error,
                 "msix: config-space decode failed (status=%u)",
                 (unsigned)st);
        return SRC_LOC();
    }
    if (!L.present) {
        plat.log(log_level::error, "msix: this function has no MSI-X capability");
        return SRC_LOC();
    }
    log_layout(plat, L);

    // ② 表格所在 BAR 必须已探测且是内存 BAR
    if (L.table_bir >= 6) {
        plat.log(log_level::error, "msix: table BIR=%u out of range", (unsigned)L.table_bir);
        return SRC_LOC();
    }
    const pcie_type0::bar_probe& tb = dev.bars.bars[L.table_bir];
    if (!tb.valid || !tb.assigned ||
        (tb.kind != pcie_type0::bar_kind::mem32 &&
         tb.kind != pcie_type0::bar_kind::mem64)) {
        plat.log(log_level::error,
                 "msix: table BAR%u is not an assigned memory BAR "
                 "(kind=%u valid=%u assigned=%u)",
                 (unsigned)L.table_bir, (unsigned)tb.kind,
                 tb.valid ? 1u : 0u, tb.assigned ? 1u : 0u);
        return SRC_LOC();
    }

    const uint64_t table_pa = tb.base + L.table_offset;
    const uint64_t table_bytes = (uint64_t)L.vectors * kMsixEntryBytes;
    if (L.table_offset + table_bytes > tb.size) {
        plat.log(log_level::error,
                 "msix: table [0x%lx+0x%lx) exceeds BAR%u size 0x%lx",
                 (unsigned long)L.table_offset, (unsigned long)table_bytes,
                 (unsigned)L.table_bir, (unsigned long)tb.size);
        return SRC_LOC();
    }

    // ③ 映射表
    volatile void* va = plat.map_mmio(table_pa, table_bytes);
    if (va == nullptr) {
        plat.log(log_level::error, "msix: mapping table pa=0x%lx failed",
                 (unsigned long)table_pa);
        return SRC_LOC();
    }
    g_msix.map_pa = table_pa;
    g_msix.map_bytes = table_bytes;
    g_msix.map_va = va;
    g_msix.table_pa = table_pa;
    g_msix.table_bytes = table_bytes;
    g_msix.layout = L;
    g_msix.bdf = dev.bdf;
    plat.log(log_level::info,
             "msix: table pa=0x%lx bytes=%lu mapped (BAR%u base=0x%lx)",
             (unsigned long)table_pa, (unsigned long)table_bytes,
             (unsigned)L.table_bir, (unsigned long)tb.base);

    // ④ 全表项先 Mask：表里可能躺着前一个驱动留下的 addr/data
    for (uint32_t i = 0; i < L.vectors; ++i) {
        volatile MSIX_entry_t* e = entry_at(i);
        if (e == nullptr) {
            (void)msix_down(plat);
            return SRC_LOC();
        }
        e->vector_control |= 1u;
    }
    fence();

    // ⑤ 申请向量
    //
    // handler 从 M1b 起就是真正的 ISR。这一步不放开任何事件源
    // （FunctionMask=1 + IntrMask=0），所以 handler 不会被打到；
    // 一旦被打到，ISR 会把"没有可处理位"记进 isr_stats.stray。
    g_msix.processor_id = fast_get_processor_id();
    __uint128_t priv = (__uint128_t)(uint64_t)(uintptr_t)&g_msix;
    interrupt_token_t token = { priv, 0, r8169_isr };
    KURD_t kurd{};
    const uint8_t vec = out_interrupt_vec_alloc(&token, g_msix.processor_id, &kurd);
    if (error_kurd(kurd) || vec == INVALID_INTERRUPT_VEC) {
        plat.log(log_level::error,
                 "msix: out_interrupt_vec_alloc failed (proc=%u)",
                 (unsigned)g_msix.processor_id);
        (void)msix_down(plat);
        return SRC_LOC();
    }
    g_msix.vector = vec;

    const uint32_t apic = tran_get_x2apic_id(g_msix.processor_id);
    if (apic == 0xFFFFFFFFu) {
        plat.log(log_level::error, "msix: cannot resolve x2apic id for proc=%u",
                 (unsigned)g_msix.processor_id);
        (void)msix_down(plat);
        return SRC_LOC();
    }
    g_msix.x2apic_id = apic;

    // ⑥ 编程 entry 0（保持 Mask）
    volatile MSIX_entry_t* e0 = entry_at(0);
    program_entry(e0, apic, vec);
    plat.log(log_level::info,
             "msix: vec=0x%02x proc=%u apic=%u entry[0] addr=0x%08x data=0x%02x "
             "vc=0x%08x (masked)",
             (unsigned)vec, (unsigned)g_msix.processor_id, (unsigned)apic,
             (unsigned)e0->message_addr, (unsigned)e0->message_data,
             (unsigned)e0->vector_control);

    // ⑦ 最后 Enable：Function Mask=1 ⇒ 即使硬件发消息也会被丢弃
    uint16_t ctrl = 0x8000u | 0x4000u;      // Enable | FunctionMask
    if (!pcie_cfg::write16(dev.bdf, (uint16_t)(L.cap_offset + 2), ctrl)) {
        plat.log(log_level::error, "msix: writing Message Control failed");
        (void)msix_down(plat);
        return SRC_LOC();
    }
    const uint16_t readback = pcie_cfg::read16(dev.bdf, (uint16_t)(L.cap_offset + 2));
    if ((readback & 0xC000u) != 0xC000u) {
        plat.log(log_level::error,
                 "msix: ctrl readback 0x%04x (want Enable|FunctionMask)",
                 (unsigned)readback);
        (void)msix_down(plat);
        return SRC_LOC();
    }

    g_msix.active = true;
    plat.log(log_level::info,
             "msix: up — ctrl=0x%04x, function masked, no event source open",
             (unsigned)readback);
    return 0;
}

// ── 放开 / 收回事件源（M1b）────────────────────────────────────
loc_code_t msix_arm(platform& plat, controller& ctl, uint16_t mask)
{
    if (!g_msix.active) {
        plat.log(log_level::error,
                 "msix: arm before up — run `r8169 msix on` first");
        return SRC_LOC();
    }
    if (mask == 0) {
        plat.log(log_level::error, "msix: arm with empty mask");
        return SRC_LOC();
    }

    // ① 二级闸：芯片侧 IntrMask。此刻 FunctionMask 仍为 1，消息出不去。
    const uint16_t before = ctl.r16(R::IntrMask);
    ctl.w16(R::IntrMask, mask);

    // ② 清掉上一任留下的挂起位（W1C），别开门就吃一发旧的。
    ctl.w16(R::IntrStatus, 0xFFFF);

    // ③ 解除表项 Mask。MSI-X 有**两级** mask：表项 Vector Control.Mask
    //    与 capability 的 Function Mask。msix_up 为安全把全表都置了 Mask，
    //    program_entry 也保持 Mask；只开 FunctionMask 而不管表项位，
    //    中断永远发不出来（arm 看着 OK，包一帧都不进 ISR）。
    volatile MSIX_entry_t* e0 = entry_at(0);
    if (e0 == nullptr) {
        ctl.w16(R::IntrMask, before);
        plat.log(log_level::error, "msix: arm cannot reach entry[0]");
        return SRC_LOC();
    }
    e0->vector_control &= ~1u;                 // 0 = unmasked
    fence();

    // ④ 总闸：Enable=1 + FunctionMask=0。
    const uint16_t cap = static_cast<uint16_t>(g_msix.layout.cap_offset + 2);
    if (!pcie_cfg::write16(g_msix.bdf, cap, 0x8000u)) {
        e0->vector_control |= 1u;              // 回滚表项闸
        fence();
        ctl.w16(R::IntrMask, before);
        plat.log(log_level::error, "msix: arm write Message Control failed");
        return SRC_LOC();
    }
    const uint16_t rb = pcie_cfg::read16(g_msix.bdf, cap);
    if ((rb & 0xC000u) != 0x8000u) {
        e0->vector_control |= 1u;
        fence();
        ctl.w16(R::IntrMask, before);
        plat.log(log_level::error,
                 "msix: arm readback 0x%04x (want Enable=1 FunctionMask=0)", rb);
        return SRC_LOC();
    }

    g_msix.armed = true;
    plat.log(log_level::info,
             "msix: armed mask=0x%04x (IntrMask 0x%04x -> 0x%04x, ctrl=0x%04x, "
             "entry[0].vc=0x%08x)",
             (unsigned)mask, (unsigned)before,
             (unsigned)ctl.r16(R::IntrMask), (unsigned)rb,
             (unsigned)e0->vector_control);
    return 0;
}

loc_code_t msix_disarm(platform& plat, controller& ctl)
{
    if (!g_msix.active)
        return 0;                                  // 幂等

    // ① 先关二级闸：芯片不再拉中断线。
    ctl.w16(R::IntrMask, 0x0000);
    // ② 清挂起，避免"关了闸还挂着一发"。
    ctl.w16(R::IntrStatus, 0xFFFF);
    // ③ 掩掉表项闸（entry 0 是唯一在用的）。
    if (g_msix.map_va != nullptr) {
        volatile MSIX_entry_t* e0 = entry_at(0);
        if (e0 != nullptr) {
            e0->vector_control |= 1u;
            fence();
        }
    }
    // ④ 再关总闸：Enable=1 + FunctionMask=1（Enable 位留给 msix_down 去清）。
    if (g_msix.layout.present)
        (void)pcie_cfg::write16(g_msix.bdf,
                                static_cast<uint16_t>(g_msix.layout.cap_offset + 2),
                                0xC000u);

    const bool was = g_msix.armed;
    g_msix.armed = false;
    if (was)
        plat.log(log_level::info, "msix: disarmed (IntrMask=0, function masked)");
    return 0;
}

// ── 拆除 ───────────────────────────────────────────────────────
loc_code_t msix_down(platform& plat)
{
    if (!g_msix.active && g_msix.map_va == nullptr && g_msix.vector == 0xFF) {
        plat.log(log_level::info, "msix: already down (idempotent, no-op)");
        return 0;
    }

    // ⓪ 先收回事件源：M1b 起 ISR 会敲 RX 门铃，必须"不会再有人敲门"之后再拆。
    if (g_msix.active) {
        controller* ctl = online_controller();
        if (ctl != nullptr)
            (void)msix_disarm(plat, *ctl);
    }

    // ① 关 Enable + 置 Function Mask
    if (g_msix.layout.present) {
        (void)pcie_cfg::write16(g_msix.bdf,
                                (uint16_t)(g_msix.layout.cap_offset + 2),
                                0x4000u);      // Enable=0, FunctionMask=1
    }

    // ② 全表项 Mask
    if (g_msix.map_va != nullptr) {
        for (uint32_t i = 0; i < g_msix.layout.vectors; ++i) {
            volatile MSIX_entry_t* e = entry_at(i);
            if (e != nullptr) e->vector_control |= 1u;
        }
        fence();
    }

    // ③ 释放向量
    if (g_msix.vector != 0xFF) {
        const KURD_t kurd = out_interrupt_vec_free(g_msix.vector, g_msix.processor_id);
        if (error_kurd(kurd))
            plat.log(log_level::warn, "msix: vector 0x%02x free reported error",
                     (unsigned)g_msix.vector);
        else
            plat.log(log_level::info, "msix: vector 0x%02x released",
                     (unsigned)g_msix.vector);
    }

    // ④ 解映射表
    if (g_msix.map_va != nullptr) {
        plat.unmap_mmio(g_msix.map_va, g_msix.map_bytes);
        plat.log(log_level::info, "msix: table unmapped (pa=0x%lx)",
                 (unsigned long)g_msix.map_pa);
    }

    const isr_stats& isr = isr_current();
    plat.log((isr.stray == 0 && isr.no_ctl == 0) ? log_level::info : log_level::error,
             "msix: down (isr irqs=%lu rx=%lu stray=%lu no_ctl=%lu)",
             (unsigned long)isr.irqs, (unsigned long)isr.rx,
             (unsigned long)isr.stray, (unsigned long)isr.no_ctl);

    g_msix = msix_state{};
    return 0;
}

}  // namespace kernel
}  // namespace r8169
