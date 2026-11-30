/**
 * device_v1_isr.cpp — 中断面：MSI 建立 / 拆除 + ISR 本体（e1000e 设备对象 v1）
 *
 * 从 `device_v1.cpp` 拆出（纯移动，无逻辑变化）。本跳只放 `TXDW` 一个原因：
 * 建立时先定 `IMS` 再开 MSI 总闸；ISR 读 ICR 得到原因，命中 TXDW 就调
 * `reclaim_core()`（在 `device_v1_tx.cpp`），出锁后由 `bq_flush_pending`
 * 唤醒等待者。
 *
 * 拆除顺序（与建立反序）：`IMC=~0` → 清 MSI Enable → 有界等 ISR in-flight
 * 归零 → 释放向量。**不碰** TX 环/等待者——那些归 `tx_teardown()`。
 *
 * 生命周期与整体背景见 `device_v1_lifecycle.cpp` 顶部注释。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // ICR / IMS 位
#include "arch/x86_64/cpuid_intel.h"                     // fast_get_processor_id / fast_get_x2apic_id
#include "arch/x86_64/Interrupt_system/Interrupt.h"      // interrupt_token_t / TOKEN_FLAG_MASK_TOKEN_SCHEDULE
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h" // out_interrupt_vec_alloc/free
#include "ktime.h"                                       // get_microsecond_stamp

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;

// ── 有界等待（只是上界，不是定时器）──────────────────────────────
constexpr uint64_t kIsrDrainTimeoutUs = 5'000;  // offline：等 in-flight ISR 退出

// ── RX 原因集合（R2a）────────────────────────────────────────────
//
// 这两个位属于「按 arm 状态动态启用」的一族，**不能**进 mask-on-fault 的
// 永久摘除集合：D1 的 rx_arm() 会在运行期把它们 OR 进 `ims_armed_`。
// 未 arm 时它们仍按「未启用原因」记账并摘掉（行为与旧 TXDW-only 一致），
// 是否允许处理只看 `ims_armed_` 的当前值。
constexpr uint32_t kRxCauseMask = cbits::icr::RXT0 | cbits::icr::RXDMT0;

// ── MSI 能力链（PCI 配置空间）────────────────────────────────────
constexpr uint16_t kOffCapPointer = 0x34;
constexpr uint8_t  kCapIdMsi   = 0x05;
constexpr uint8_t  kCapIdMsix  = 0x11;
constexpr uint32_t kCapWalkMax = 48;             // 防御坏链（规范上限 48 跳）
constexpr uint16_t kMsiCtrlEnable = 0x0001u;     // Message Control.Enable
constexpr uint16_t kMsixCtrlEnable = 0x8000u;    // Message Control.Enable
constexpr uint16_t kMsiCtrl64Bit  = 0x0080u;     // Message Control.64-bit capable
constexpr uint16_t kMsiCtrlPerVecMask = 0x0100u; // Message Control.per-vector mask

}  // namespace

// ════════════════════════════════════════════════════════════════
// 中断面（第二跳：MSI 单向量，只放 TXDW）
// ════════════════════════════════════════════════════════════════

uint8_t e1000e_device_v1_t::find_capability(uint8_t cap_id) const
{
    // Status.CapList（bit 4）为 0 时 0x34 不是能力链头；此时直接判「没有」，
    // 不拿 0x34 里的任意字节当偏移去读（坏链会读到 BAR/命令寄存器）。
    const uint16_t status = pcie_cfg::read16(bdf_, 0x06);
    if ((status & 0x0010u) == 0)
        return 0;

    uint8_t off = (uint8_t)(pcie_cfg::read8(bdf_, kOffCapPointer) & 0xFCu);
    for (uint32_t hop = 0; hop < kCapWalkMax; ++hop) {
        if (off < 0x40)
            return 0;                      // 0 或指向标准头 = 链尾
        const uint8_t id = pcie_cfg::read8(bdf_, off);
        if (id == cap_id)
            return off;

        const uint8_t next = (uint8_t)(pcie_cfg::read8(bdf_, (uint16_t)(off + 1)) & 0xFCu);
        if (next == 0 || next <= off)
            return 0;                      // 链尾或环
        off = next;
    }
    return 0;                              // 超长链按「没有」处理
}

loc_code_t e1000e_device_v1_t::isr_setup()
{
    if (regs_ == nullptr)
        return SRC_LOC();

    msi_cap_off_ = find_capability(kCapIdMsi);
    if (msi_cap_off_ == 0)
        return SRC_LOC();                  // 本跳不做 legacy INTx 回退

    const uint8_t msix_off = find_capability(kCapIdMsix);
    ims_at_probe_ = read_reg(regs::IMS);

    // ── ① MSI-X 防御：Enable=1 时硬件不会走 MSI ─────────────────
    // 只清 Enable，不动 FunctionMask/表项：我们既不启用也不拆除别人留下的
    // MSI-X 管线，只把「会吞掉 MSI」的总闸关掉，并把原值记进现场证据。
    if (msix_off != 0) {
        const uint16_t mc = pcie_cfg::read16(bdf_, (uint16_t)(msix_off + 2));
        msix_ctrl_at_probe_ = mc;
        if ((mc & kMsixCtrlEnable) != 0) {
            if (!pcie_cfg::write16(bdf_, (uint16_t)(msix_off + 2),
                                   (uint16_t)(mc & ~kMsixCtrlEnable)))
                return SRC_LOC();
            if ((pcie_cfg::read16(bdf_, (uint16_t)(msix_off + 2)) & kMsixCtrlEnable) != 0)
                return SRC_LOC();
            msix_enable_cleared_ = true;
        }
    }

    // ── ② 关闭投递、取 MSI 控制寄存器、清残留原因 ───────────────
    write_reg(regs::IMC, 0xFFFFFFFFu);
    (void)read_reg(regs::ICR);

    const uint16_t ctrl = pcie_cfg::read16(bdf_, (uint16_t)(msi_cap_off_ + 2));
    msi_ctrl_at_probe_ = ctrl;
    if ((ctrl & kMsiCtrlEnable) != 0) {
        // 上游已启用 MSI：先关，再按我们的地址/数据重编程。
        if (!pcie_cfg::write16(bdf_, (uint16_t)(msi_cap_off_ + 2),
                               (uint16_t)(ctrl & ~kMsiCtrlEnable)))
            return SRC_LOC();
    }
    const bool addr64 = (ctrl & kMsiCtrl64Bit) != 0;

    // ── ③ 申请向量（当前 CPU；ISR 就在这个 CPU 上跑）────────────
    msi_cpu_id_    = fast_get_processor_id();
    msi_x2apic_id_ = fast_get_x2apic_id();

    interrupt_token_t token{};
    token.token_private = (__uint128_t)(uint64_t)this;
    token.flags         = 0;
    token.func          = e1000e_v1_tx_isr;

    KURD_t kurd{};
    const uint8_t vec = out_interrupt_vec_alloc(&token, msi_cpu_id_, &kurd);
    if (vec < 32 || error_kurd(kurd))
        return SRC_LOC();
    msi_vector_ = vec;

    // ── ④ 编程 Message Address / Data（Enable 仍为 0）───────────
    const uint32_t addr  = 0xFEE00000u | ((msi_x2apic_id_ & 0xFFu) << 12);
    const uint32_t upper = msi_x2apic_id_ & ~0xFFu;

    if (!pcie_cfg::write_msi32(bdf_, (uint16_t)(msi_cap_off_ + 4), addr)) {
        isr_teardown();
        return SRC_LOC();
    }

    uint16_t data_off = 0;
    if (addr64) {
        if (!pcie_cfg::write_msi32(bdf_, (uint16_t)(msi_cap_off_ + 8), upper)) {
            isr_teardown();
            return SRC_LOC();
        }
        data_off = (uint16_t)(msi_cap_off_ + 12);
    } else {
        // 32 位地址布局承载不了 x2APIC ID > 255；82574 的 MSI 是 64 位能力，
        // 走到这里说明设备/平台组合超出本跳假设，显式失败而不是写错目标。
        if (upper != 0) {
            isr_teardown();
            return SRC_LOC();
        }
        data_off = (uint16_t)(msi_cap_off_ + 8);
    }

    if (!pcie_cfg::write_msi16(bdf_, data_off, (uint16_t)vec)) {
        isr_teardown();
        return SRC_LOC();
    }

    // per-vector mask 能力存在时，Mask 寄存器必须先清 0，否则消息被吞。
    if ((ctrl & kMsiCtrlPerVecMask) != 0) {
        const uint16_t mask_off = addr64 ? (uint16_t)(msi_cap_off_ + 16)
                                         : (uint16_t)(msi_cap_off_ + 12);
        if (!pcie_cfg::write_msi32(bdf_, mask_off, 0)) {
            isr_teardown();
            return SRC_LOC();
        }
    }

    // ── ⑤ 先定原因掩码，最后开总闸 ─────────────────────────────
    // 顺序不能反：MSI Enable=1 之后、IMS 还没定好之前，任何已置起的 ICR 位
    // 都可能立刻投递一发「上一任的原因」。
    ims_armed_ = cbits::icr::TXDW;
    write_reg(regs::IMS, ims_armed_);
    if ((read_reg(regs::IMS) & ims_armed_) != ims_armed_) {
        isr_teardown();
        return SRC_LOC();
    }

    const uint16_t new_ctrl = (uint16_t)((ctrl & ~0x0070u) | kMsiCtrlEnable);
    if (!pcie_cfg::write16(bdf_, (uint16_t)(msi_cap_off_ + 2), new_ctrl)) {
        isr_teardown();
        return SRC_LOC();
    }
    if ((pcie_cfg::read16(bdf_, (uint16_t)(msi_cap_off_ + 2)) & kMsiCtrlEnable) == 0) {
        isr_teardown();
        return SRC_LOC();
    }

    msi_enabled_ = true;
    return 0;
}

void e1000e_device_v1_t::isr_teardown()
{
    // ① 先断投递：芯片侧原因掩码全清（IMS 没有赋值语义，必须走 IMC）。
    if (regs_ != nullptr) {
        write_reg(regs::IMC, 0xFFFFFFFFu);
        flush_mmio();
    }

    // ② 再关配置空间总闸。
    if (msi_cap_off_ != 0) {
        const uint16_t ctrl = pcie_cfg::read16(bdf_, (uint16_t)(msi_cap_off_ + 2));
        if ((ctrl & kMsiCtrlEnable) != 0) {
            (void)pcie_cfg::write16(bdf_, (uint16_t)(msi_cap_off_ + 2),
                                    (uint16_t)(ctrl & ~kMsiCtrlEnable));
        }
    }
    msi_enabled_ = false;

    // ③ 等已经进入 ISR 的那一发退出。**不能持 TX_lock 等**：ISR 自己会拿它。
    const uint64_t deadline = ktime::get_microsecond_stamp() + kIsrDrainTimeoutUs;
    while (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0 &&
           ktime::get_microsecond_stamp() < deadline) {
        ktime::microsecond_polling(10);
    }

    // ④ 最后归还向量：此后 demux 不再把任何消息送进本对象。
    if (msi_vector_ != 0xFF) {
        (void)out_interrupt_vec_free(msi_vector_, msi_cpu_id_);
        msi_vector_ = 0xFF;
    }
    ims_armed_ = 0;
}

uint64_t e1000e_device_v1_t::on_interrupt()
{
    __atomic_add_fetch(&isr_inflight_, 1u, __ATOMIC_ACQ_REL);

    uint64_t ret = 0;
    const uint32_t icr = read_reg(regs::ICR);   // 读 = 应答 + 取原因（不可重复）
    __atomic_add_fetch(&stats_.isr_entries, 1ull, __ATOMIC_RELAXED);

    if (icr == 0) {
        __atomic_add_fetch(&stats_.isr_spurious, 1ull, __ATOMIC_RELAXED);
    } else {
        bool woke = false;
        if ((icr & cbits::icr::TXDW) != 0) {
            __atomic_add_fetch(&stats_.tx_irqs, 1ull, __ATOMIC_RELAXED);
            (void)reclaim_core(&woke);
        }

        // R2a：`ims_armed_` 是唯一真值源。RX 位只有在**当前已 arm** 时才算
        // 「本 ISR 处理得了」；未 arm 的 RX 位与其它未启用原因一样，只计数
        // 并 mask-on-fault，避免「读到了但没人处理」反复投递成风暴。
        //
        // 关键：已 arm 的 RX 位绝不能进 unhandled。旧实现按 `TXDW` 常量算
        // handled，RX 位一旦进 IMS 就会被当作未处理而永久 IMC —— 第一次
        // RXDMT0 之后 RX 中断静默死亡（stream draft §4.2）。
        //
        // `ims_armed_` 在 R2a 仍只由 isr_setup 写成 TXDW；RX 位的 OR 发生在
        // R2c 的 rx_arm()/rx_disarm()，两处都在同一把 rx_mask_lock 下改。
        uint32_t rx_armed = 0;
        {
            spinlock_interrupt_about_guard g(rx_mask_lock_);
            rx_armed = ims_armed_ & kRxCauseMask;
        }
        const uint32_t handled  = cbits::icr::TXDW | rx_armed;

        if ((icr & rx_armed) != 0) {
            __atomic_add_fetch(&stats_.rx_irqs, 1ull, __ATOMIC_RELAXED);
            // D1：扫环 → 分类 → 拷槽 → 推 RDT。槽环锁在 drain 内单独取，
            // 出锁后才回到这里取掩码锁（两者不嵌套）。
            // D2：drain 若取走了阻塞的槽环消费者并唤醒，用 woke 让本 ISR
            // 返回调度 token（与 TXDW 回收同一条路径）。
            bool rx_woke = false;
            (void)rx_drain(0, &rx_woke);
            if (rx_woke)
                woke = true;
        }

        const uint32_t unhandled = icr & ~(handled | cbits::icr::INT_ASSERTED);
        if (unhandled != 0) {
            __atomic_add_fetch(&stats_.isr_unhandled, 1ull, __ATOMIC_RELAXED);
            write_reg(regs::IMC, unhandled);
        }

        if (woke)
            ret |= TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
    }

    // 上游若开着 CTRL_EXT.IAME，读 ICR 会把 IMS 整体掩掉；这里重写本对象的
    // arm 掩码（IMS 只置位，重复写是幂等的）。
    //
    // 必须与 arm/disarm 的掩码修改同锁：否则 disarm 先 IMC、本出口后写回
    // 旧掩码 → 环已释放在飞 → UAF（D1 draft §4.3 第 2 条）。
    {
        spinlock_interrupt_about_guard g(rx_mask_lock_);
        if (ims_armed_ != 0)
            write_reg(regs::IMS, ims_armed_);
    }

    __atomic_sub_fetch(&isr_inflight_, 1u, __ATOMIC_ACQ_REL);
    return ret;
}

uint64_t e1000e_v1_tx_isr(interrupt_token_t* token)
{
    if (token == nullptr)
        return 0;
    auto* dev = reinterpret_cast<e1000e_device_v1_t*>((uint64_t)token->token_private);
    if (dev == nullptr)
        return 0;
    return dev->on_interrupt();
}
