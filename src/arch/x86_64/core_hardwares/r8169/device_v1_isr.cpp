/**
 * device_v1_isr.cpp — MSI-X only 的中断面与 ISR 本体（r8169 设备对象 v1）
 *
 * 边界（设计方 2026-12-01）
 * ------------------------
 *   **只接受 MSI-X。** 能力链上没有 0x11、表 BAR 不可映射、向量申请失败，
 *   `online()` 直接失败，不回退 MSI / INTx。
 *
 * 建立顺序（每一步都是硬顺序）
 * ---------------------------
 *   1. 能力链找 0x11；读 Message Control 的 Table Size（N-1）。
 *   2. 表所在 BAR 必须是已探测、已分配的内存 BAR；表区间必须完整落在 BAR 内。
 *   3. 映射表 → **全表项先 Mask**（表里可能躺着 Linux/固件留下的 addr/data）。
 *   4. 申请向量 → 解析 x2APIC ID → 编程 entry[0]（保持 Mask）。
 *   5. 最后才放开（B8，Linux 顺序）：芯片 `IntrMask = 0` → `IntrStatus` W1C →
 *      entry[0] 解 Mask → capability `Enable=1 / FunctionMask=0` →
 *      **`IntrMask = 原因位` 是最后一条写**。
 *
 * 拆除是建立的反序：IntrMask=0 → IntrStatus W1C → entry Mask →
 * Enable=0 / FunctionMask=1 → 有界等 in-flight → 释放向量 → 解映射。
 *
 * ISR 只碰本对象，不碰已被 offline 释放的环：offline 先 isr_teardown
 * （含 in-flight 等待）再 tx_teardown。
 *
 * ack 纪律（A2′，2026-12-01 实机丢中断修复）
 * ------------------------------------------
 * 运行期 ISR 的形状照 Linux `rtl8169_interrupt`：**读 st → 关 IntrMask →
 * 处理/回收 → W1C 只清读到的位 → 最后恢复 IntrMask**。不能裸 ack：
 * 事件 B 若在「读 st」与「W1C」之间置位，而事件 A 的位还高着，B 的置位
 * 不产生上升沿（中断行已高）；W1C 又只清 A 读到的位 → 行被 B 撑住永远
 * 不落下 → 后续再无边沿，IntrStatus 里 TxOK 恒挂着而中断永不再来
 * （实机指纹：`intr=0x0004`、ISR entries 冻结）。关 IntrMask 强制行落下；
 * 重新 arm 时任何 pending 位都会补发一次中断，处理期间新到的事件不丢。
 *
 * 掩码单写者（R2a 同构，2026-12-02）
 * ----------------------------------
 *   `intr_mask_armed_` 是**唯一真值源**，改它必须持 `intr_mask_lock_`。
 *   ISR 入口只写寄存器 0、不动真值源；出口在同一把锁内把真值源写回。
 *   这样「处理期间有人 disarm」最后写回的一定是新值 —— 否则 disarm 之后
 *   出口会用旧掩码把 RX 中断重新打开，而环可能已经释放（UAF）。
 *   与 e1000e 的差别只在 ack 机制：r8169 没有 IMC，摘位靠重写 IntrMask。
 *   RX 原因位（`kRxIntrMask`）在 D1 之前不进掩码，故 `handled` 恒等于
 *   `kTxIntrMask` —— 本跳是**行为保持**的纯并发修复。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"

#include "abi/os_error_definitions.h"                        // error_kurd
#include "arch/x86_64/Interrupt_system/Interrupt.h"          // interrupt_token_t
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/PCIe/base.h"                           // MSIX_entry_t
#include "arch/x86_64/cpuid_intel.h"                         // fast_get_processor_id
#include "ktime.h"                                           // 有界等待
#include "log/printk.h"                                      // klog::level
#include "memory/AddresSpace.h"                              // Kspace_*
#include "memory/memory_base.h"                              // KSPACE_RW_UC_ACCESS

namespace {

namespace regs = r8169_abi::regs;
namespace rbits = r8169_abi::bits;

constexpr uint8_t kMsixCapId = 0x11;
constexpr uint32_t kMsixEntryBytes = 16;
// B8：事件掩码对齐 Linux `rtl_set_irq_mask`（TxOK|TxErr|LinkChg）。TDU 我们
// 额外 arm —— 逐帧模式下硬件扫到空闲描述符会报 TDU，这是除 TxOK 之外唯一
// 的「完成侧」事件源（Linux 有 RX/链路事件兜底，我们没有，保留它）。
constexpr uint16_t kTxIntrMask = static_cast<uint16_t>(
    rbits::TxOK | rbits::TxErr | rbits::TxDescUnavail | rbits::LinkChg);


inline void fence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline volatile MSIX_entry_t* entry_at(volatile void* table, uint32_t index)
{
    if (table == nullptr)
        return nullptr;
    return reinterpret_cast<volatile MSIX_entry_t*>(table) + index;
}

void mask_entry(volatile MSIX_entry_t* e)
{
    if (e == nullptr)
        return;
    e->vector_control |= 1u;
    fence();
}

/// 编程 entry[0]（保持 Mask）。时序照 NVMe 已验证的顺序：
/// upper → addr → upper=0 → data → control。
void program_entry(volatile MSIX_entry_t* e, uint32_t x2apic_id, uint8_t vec)
{
    const uint32_t addr = 0xFEE00000u | ((x2apic_id & 0xFFu) << 12);
    const uint32_t upper = x2apic_id & ~0xFFu;

    e->vector_control |= 1u;
    fence();
    e->message_upper_addr = upper;
    e->message_addr = addr;
    e->message_upper_addr = 0;
    e->message_data = vec;
    e->vector_control |= 1u;
    fence();
}

/// 把一段物理区间映射成 UC 窗口；返回已解析的 vm_interval（unmap 用）。
loc_code_t map_region(uint64_t pa, uint64_t bytes, vm_interval* out,
                      volatile void** va_out)
{
    if (out == nullptr || va_out == nullptr || bytes == 0)
        return SRC_LOC();

    const uint64_t pa_lo = pa & ~0xFFFull;
    const uint64_t delta = pa - pa_lo;
    const uint64_t npages = (delta + bytes + 0xFFFull) >> 12;

    vm_interval iv = {};
    iv.vpn    = 0;
    iv.ppn    = pa_lo >> 12;
    iv.npages = npages;
    iv.access = KSPACE_RW_UC_ACCESS;

    vaddr_t vbase = 0;
    int map_rc = Kspace_pinterval_alloc_and_map(iv, &vbase, "r8169_isr_window");
    if (map_rc < 0 || vbase == 0)
        return SRC_LOC();

    vm_interval mapped = {};
    mapped.vpn    = static_cast<uint64_t>(vbase) >> 12;
    mapped.ppn    = pa_lo >> 12;
    mapped.npages = npages;
    mapped.access = KSPACE_RW_UC_ACCESS;
    *out = mapped;
    *va_out = reinterpret_cast<volatile void*>(
        static_cast<uintptr_t>(vbase + delta));
    return 0;
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// isr_setup — MSI-X only
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::isr_setup()
{
    if (regs_ == nullptr || phase_ != phase_t::quiesced)
        return SRC_LOC();
    if (msix_active_)
        return SRC_LOC();

    // ① 能力链找 MSI-X。
    const uint8_t cap = find_capability(kMsixCapId);
    if (cap == 0) {
        log_line(klog::level::ERROR,
                 "msix: no MSI-X capability — refusing MSI/INTx fallback");
        return SRC_LOC();
    }
    msix_cap_off_ = cap;

    const uint16_t ctrl = pcie_cfg::read16(
        bdf_, static_cast<uint16_t>(cap + 2));
    msix_ctrl_at_probe_ = ctrl;

    // 先把总闸关到“Enable=0 / FunctionMask=1”，再碰表项：上游（固件/PXE）
    // 可能把 Enable 留在 1，表里还有旧 addr/data；先断消息再改表。
    (void)pcie_cfg::write16(bdf_, static_cast<uint16_t>(cap + 2), 0x4000u);
    const uint16_t vectors = static_cast<uint16_t>((ctrl & 0x07FFu) + 1u);
    msix_vectors_ = vectors;

    const uint32_t table_reg = pcie_cfg::read32(
        bdf_, static_cast<uint16_t>(cap + 4));
    const uint8_t table_bir = static_cast<uint8_t>(table_reg & 0x7u);
    const uint32_t table_off = table_reg & ~0x7u;
    msix_table_bir_ = table_bir;
    msix_table_offset_ = table_off;

    if (table_bir >= 6u) {
        log_line(klog::level::ERROR, "msix: table BIR=%u out of range",
                 static_cast<unsigned>(table_bir));
        return SRC_LOC();
    }

    // ② 表 BAR 必须是已分配的内存 BAR，且区间完整落在其中。
    const pcie_type0::bar_probe& tb = bars_.bars[table_bir];
    const uint64_t table_bytes = uint64_t(vectors) * kMsixEntryBytes;
    if (!tb.valid || !tb.assigned ||
        (tb.kind != pcie_type0::bar_kind::mem32 &&
         tb.kind != pcie_type0::bar_kind::mem64)) {
        log_line(klog::level::ERROR,
                 "msix: table BAR%u is not an assigned memory BAR "
                 "(kind=%u valid=%u assigned=%u)",
                 static_cast<unsigned>(table_bir),
                 static_cast<unsigned>(tb.kind),
                 tb.valid ? 1u : 0u, tb.assigned ? 1u : 0u);
        return SRC_LOC();
    }
    if (uint64_t(table_off) + table_bytes > tb.size) {
        log_line(klog::level::ERROR,
                 "msix: table [0x%x+0x%lx) exceeds BAR%u size 0x%lx",
                 static_cast<unsigned>(table_off),
                 static_cast<unsigned long>(table_bytes),
                 static_cast<unsigned>(table_bir),
                 static_cast<unsigned long>(tb.size));
        return SRC_LOC();
    }

    const uint64_t table_pa = tb.base + table_off;
    msix_table_pa_ = table_pa;
    msix_table_bytes_ = table_bytes;

    vm_interval mapped{};
    volatile void* table_va = nullptr;
    if (map_region(table_pa, table_bytes, &mapped, &table_va) != 0) {
        log_line(klog::level::ERROR,
                 "msix: mapping table pa=0x%lx bytes=0x%lx failed",
                 static_cast<unsigned long>(table_pa),
                 static_cast<unsigned long>(table_bytes));
        return SRC_LOC();
    }
    msix_table_map_ = mapped;
    msix_table_va_ = table_va;
    msix_table_mapped_ = true;

    // ③ 全表项先 Mask。
    for (uint32_t i = 0; i < vectors; ++i)
        mask_entry(entry_at(table_va, i));

    // ④ 申请向量。
    msix_cpu_id_ = fast_get_processor_id();
    const uint32_t apic = tran_get_x2apic_id(msix_cpu_id_);
    if (apic == 0xFFFFFFFFu) {
        log_line(klog::level::ERROR,
                 "msix: cannot resolve x2apic id for proc=%u",
                 static_cast<unsigned>(msix_cpu_id_));
        isr_teardown();
        return SRC_LOC();
    }
    msix_x2apic_id_ = apic;

    interrupt_token_t token{};
    token.token_private = (__uint128_t)(uintptr_t)this;
    token.flags = 0;
    token.func = r8169_v1_tx_isr;

    const int vec_rc = out_interrupt_vec_alloc(&token, msix_cpu_id_);
    if (vec_rc < 32) {
        log_line(klog::level::ERROR,
                 "msix: out_interrupt_vec_alloc failed (proc=%u rc=%d)",
                 static_cast<unsigned>(msix_cpu_id_), vec_rc);
        isr_teardown();
        return SRC_LOC();
    }
    const uint8_t vec = static_cast<uint8_t>(vec_rc);
    msix_vector_ = vec;

    volatile MSIX_entry_t* e0 = entry_at(table_va, 0);
    if (e0 == nullptr) {
        isr_teardown();
        return SRC_LOC();
    }
    program_entry(e0, apic, vec);

    // ⑤ 放开（B8，顺序照 Linux：整条链全部就位之后，IntrMask 才是最后一条写）：
    //    芯片掩码保持 0 → 清挂起 → entry 解 Mask → capability 总闸 → 最后 arm。
    //    这样 setup 窗口内不会出现「线已抬起、MSI-X 通道还没开」的丢边沿。
    write_reg16(regs::IntrMask, 0x0000);
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        intr_mask_armed_ = 0;
    }
    write_reg16(regs::IntrStatus, 0xFFFF);

    e0->vector_control &= ~1u;
    fence();

    const uint16_t cap_ctrl_off = static_cast<uint16_t>(cap + 2);
    if (!pcie_cfg::write16(bdf_, cap_ctrl_off, 0x8000u)) {
        log_line(klog::level::ERROR, "msix: writing Message Control failed");
        isr_teardown();
        return SRC_LOC();
    }
    const uint16_t rb = pcie_cfg::read16(bdf_, cap_ctrl_off);
    if ((rb & 0xC000u) != 0x8000u) {
        log_line(klog::level::ERROR,
                 "msix: ctrl readback 0x%04x (want Enable=1 FunctionMask=0)",
                 static_cast<unsigned>(rb));
        isr_teardown();
        return SRC_LOC();
    }

    // 最后一条：arm 芯片掩码。此刻 IntrStatus 若已有位（setup 期间的
    // 链路变化等），线抬起即产生一次边沿，正好被 ISR 收掉。
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        intr_mask_armed_ = kTxIntrMask;
        write_reg16(regs::IntrMask, intr_mask_armed_);
    }
    flush_mmio();

    msix_active_ = true;
    log_line(klog::level::INFO,
             "msix: up cap=0x%02x vectors=%u bir=%u off=0x%x vec=0x%02x "
             "proc=%u apic=%u ctrl=0x%04x IntrMask=0x%04x",
             static_cast<unsigned>(cap), static_cast<unsigned>(vectors),
             static_cast<unsigned>(table_bir),
             static_cast<unsigned>(table_off), static_cast<unsigned>(vec),
             static_cast<unsigned>(msix_cpu_id_),
             static_cast<unsigned>(apic), static_cast<unsigned>(rb),
             static_cast<unsigned>(kTxIntrMask));
    return 0;
}

// ════════════════════════════════════════════════════════════════
// isr_teardown
// ════════════════════════════════════════════════════════════════

void r8169_device_v1_t::isr_teardown()
{
    const bool had_cap = (msix_cap_off_ != 0);
    const bool had_table = msix_table_mapped_;

    // ① 关二级闸并清挂起。
    if (regs_ != nullptr) {
        write_reg16(regs::IntrMask, 0);
        write_reg16(regs::IntrStatus, 0xFFFF);
        flush_mmio();
    }
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        intr_mask_armed_ = 0;
    }

    // ② entry[0] 先 Mask。
    if (had_table && msix_table_va_ != nullptr)
        mask_entry(entry_at(msix_table_va_, 0));

    // ③ 关总闸：Enable=0 / FunctionMask=1。
    if (had_cap) {
        (void)pcie_cfg::write16(
            bdf_, static_cast<uint16_t>(msix_cap_off_ + 2), 0x4000u);
    }

    // ④ 有界等 ISR in-flight 归零（最多 5 ms）。
    const uint64_t deadline = ktime::get_microsecond_stamp() + 5000ull;
    while (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0 &&
           ktime::get_microsecond_stamp() < deadline)
        ktime::microsecond_polling(50);

    // ④b 在飞 ISR 的尾部会恢复 IntrMask（A2′ 的最后一步）；等它归零后再
    //    断言一次 0，否则第①步写的 0 可能被收尾中的 ISR 覆盖回去。
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        intr_mask_armed_ = 0;
        if (regs_ != nullptr) {
            write_reg16(regs::IntrMask, 0);
            flush_mmio();
        }
    }

    // ⑤ 释放向量（在 Enable 已关之后）。
    if (msix_vector_ != 0xFF) {
        const int free_rc = out_interrupt_vec_free(msix_vector_, msix_cpu_id_);
        if (free_rc < 0)
            log_line(klog::level::WARNING,
                     "msix: vector 0x%02x free reported error rc=%d",
                     static_cast<unsigned>(msix_vector_), free_rc);
        msix_vector_ = 0xFF;
    }

    // ⑥ 解映射表。
    if (had_table) {
        (void)Kspace_phyaddr_direct_unmap(msix_table_map_);
        msix_table_va_ = nullptr;
        msix_table_mapped_ = false;
        msix_table_map_ = vm_interval{};
    }

    msix_active_ = false;
}

// ════════════════════════════════════════════════════════════════
// ISR 本体
// ════════════════════════════════════════════════════════════════

uint64_t r8169_device_v1_t::on_interrupt()
{
    __atomic_add_fetch(&isr_inflight_, 1u, __ATOMIC_ACQ_REL);
    ++stats_.isr_entries;

    const uint16_t st = read_reg16(regs::IntrStatus);
    if (st == 0) {
        ++stats_.isr_spurious;
        __atomic_sub_fetch(&isr_inflight_, 1u, __ATOMIC_ACQ_REL);
        return 0;
    }

    // A2′：先关掩码让中断行落下（见文件头「ack 纪律」）。Linux 对应
    // `rtl_irq_disable()`；事件位照常置位，只是不再产生边沿。
    //
    // 注意只写寄存器、**不改 `intr_mask_armed_`**：它才是唯一真值源
    // （arm/disarm 在 `intr_mask_lock_` 下改）。本函数出口按真值源回写，
    // 于是「处理期间有人 disarm」最后写回的一定是新值，不会被旧值复活。
    write_reg16(regs::IntrMask, 0);

    // 「本 ISR 处理得了」的集合 = TX 原因 + **当前已 arm** 的 RX 原因。
    // 未 arm 的 RX 位必须算未处理（mask-on-fault 清掉），否则会反复投递；
    // 反过来，已 arm 的 RX 位绝不能进未处理集合，否则第一次 RxOK 之后就被
    // 永久摘掉（e1000e R2a 踩过）。
    uint16_t armed = 0;
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        armed = intr_mask_armed_;
    }
    const uint16_t rx_armed = static_cast<uint16_t>(armed & rx_intr_mask);

    uint16_t ack = 0;
    bool schedule = false;

    if ((st & rx_armed) != 0) {
        ++stats_.rx_irqs;
        // 溢出/错误位单独计数：压测里「帧没进来」到底是 FIFO 溢出还是
        // MAC 侧错误，只有这两个计数能一眼分开（tally 的 MissPkt 不一定涨）。
        if ((st & static_cast<uint16_t>(rbits::RxOverflow | rbits::RxFIFOOver)) != 0)
            ++stats_.rx_overflow_irqs;
        if ((st & static_cast<uint16_t>(rbits::RxErr)) != 0)
            ++stats_.rx_err_irqs;
        bool woke = false;
        (void)rx_drain(&woke);
        if (woke)
            schedule = true;
        ack |= static_cast<uint16_t>(st & rx_armed);
    }

    if ((st & kTxIntrMask) != 0) {
        ++stats_.tx_irqs;
        bool woke = false;
        (void)tx_reclaim_core(&woke);
        if (woke)
            schedule = true;
        ack |= static_cast<uint16_t>(st & kTxIntrMask);
    }

    if ((st & rbits::LinkChg) != 0) {
        const uint8_t ps = read_reg8(regs::PHYstatus);
        const bool up = (ps & rbits::LinkStatus) != 0;
        // 翻转计数：v1 剪枝后只有 online 等稳，运行期链路掉没掉只能靠这两个
        // 计数（+ 事后 kshell status 对比）判定，不能再「靠反推」。
        if (up != stats_.link_up) {
            if (up)
                ++stats_.link_up_events;
            else
                ++stats_.link_down_events;
        }
        link_state_ = up ? link_state_t::up : link_state_t::down;
        stats_.link_up = up;
        ack |= static_cast<uint16_t>(rbits::LinkChg);
        schedule = true;
    }

    const uint16_t handled =
        static_cast<uint16_t>(kTxIntrMask | rx_armed);

    const uint16_t unhandled = static_cast<uint16_t>(st & ~handled);
    if (unhandled != 0) {
        ++stats_.isr_unhandled;
        ack |= unhandled;   // mask-on-fault：不认识的位写 1 清掉
    }

    if (ack != 0)
        write_reg16(regs::IntrStatus, ack);

    // 窗口探针：ack 之后仍置位的位 = 处理期间新到（或重置）的事件。
    // A2′ 下它们会在重新 arm 时补发中断被救回来；这个计数就是「孤儿窗口
    // 被命中」的直接证据（A2′ 之前同样的事件会永久留在 IntrStatus 里）。
    if (read_reg16(regs::IntrStatus) != 0)
        ++stats_.ack_window_events;

    // 最后恢复掩码（必须是本函数最后一条设备写）：pending 位 → 行抬起 →
    // 新边沿 → 补发中断 → 再进一次 ISR 把它们收掉。
    //
    // 与 arm/disarm 的掩码修改同锁：否则 disarm 先写 IMC/0、本出口后写回
    // 旧掩码 → 环已释放后 RX 中断重开 → UAF。
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        write_reg16(regs::IntrMask, intr_mask_armed_);
    }

    __atomic_sub_fetch(&isr_inflight_, 1u, __ATOMIC_ACQ_REL);
    return schedule ? TOKEN_FLAG_MASK_TOKEN_SCHEDULE : 0;
}

uint64_t r8169_v1_tx_isr(interrupt_token_t* token)
{
    if (token == nullptr)
        return 0;
    auto* self = reinterpret_cast<r8169_device_v1_t*>(
        static_cast<uintptr_t>(token->token_private));
    if (self == nullptr)
        return 0;
    return self->on_interrupt();
}

// ════════════════════════════════════════════════════════════════
// 诊断快照（只读）
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::msix_snapshot(msix_snapshot_t* out) const
{
    if (out == nullptr)
        return false;
    __builtin_memset(out, 0, sizeof(*out));
    out->vector   = msix_vector_;
    out->cpu_id   = msix_cpu_id_;
    out->apic_id  = msix_x2apic_id_;
    out->table_pa = msix_table_pa_;
    out->table_mapped = msix_table_mapped_ && (msix_table_va_ != nullptr);

    if (msix_cap_off_ != 0) {
        out->cap_ctrl = pcie_cfg::read16(
            bdf_, static_cast<uint16_t>(msix_cap_off_ + 2));
    }
    if (!out->table_mapped)
        return true;

    volatile const MSIX_entry_t* e0 = entry_at(msix_table_va_, 0);
    if (e0 != nullptr) {
        out->entry_addr    = e0->message_addr;
        out->entry_upper   = e0->message_upper_addr;
        out->entry_data    = e0->message_data;
        out->entry_control = e0->vector_control;
    }
    return true;
}

uint16_t r8169_device_v1_t::hw_intr_status() const
{
    if (regs_ == nullptr)
        return 0xFFFFu;
    return read_reg16(regs::IntrStatus);
}

uint16_t r8169_device_v1_t::hw_intr_mask() const
{
    if (regs_ == nullptr)
        return 0xFFFFu;
    return read_reg16(regs::IntrMask);
}
