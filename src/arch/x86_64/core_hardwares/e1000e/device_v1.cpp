/**
 * device_v1.cpp — e1000e 设备对象 v1 实现（第一跳：QEMU 82574L 上跑通 TX）
 *
 * 本文件只做三件事：把 device_v1.hpp 的四态推进落到寄存器上、把 TX 环的
 * 记账做成可回收的批、把 handle 的等待做成**轮询**（本跳不安装中断，也不
 * 进 block 系列原语）。硬件契约（偏移 / 位 / 描述符）全部来自同目录的
 * `csr.hpp` / `csr_bits.hpp` / `desc.hpp`，本文件不重复定义任何数值。
 *
 * 跨世界的边界
 * ------------
 *   · MMIO：`pcie_cfg` 找 ECAM → `pcie_type0::probe` 探 BAR → 第一个
 *     `valid && assigned` 的内存 BAR 用 `Kspace_pinterval_alloc_and_map`
 *     开 UC 窗口；与 r8169 kernel 层同一套（不复用其代码，扫描面不同）。
 *   · DMA：`FreePagesAllocator::alloc` + `PHYACC_VA`；环按页对齐，
 *     天然满足 e1000e 的 16 B 环基址要求。
 *   · 时间：`ktime::get_microsecond_stamp` 只用于「有界等待」的上界，
 *     不参与任何寄存器时序。
 *
 * 不在这里做的事（第一跳的边界，别顺手扩）
 * ----------------------------------------
 *   不读 NVM / 不初始化 PHY / 不读 MAC / 不建 RX 环 / 不装中断 /
 *   不碰电源管理 / 不写任何复位位 / 不碰 TXDCTL / TARC。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // TCTL / RCTL / TIPG / ICR 位
#include "arch/x86_64/PCIe/pcie_type0_bars.h"
#include "arch/x86_64/cpuid_intel.h"                     // fast_get_processor_id / fast_get_x2apic_id
#include "arch/x86_64/Interrupt_system/Interrupt.h"      // interrupt_token_t / TOKEN_FLAG_MASK_TOKEN_SCHEDULE
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h" // out_interrupt_vec_alloc/free
#include "Scheduler/bq_system.h"                         // blocked_tasks_clamps_t / bq_flush_pending
#include "Scheduler/kthread_abi.h"                       // block_if_equal_slot
#include "ktime.h"                                       // get_microsecond_stamp
#include "memory/AddresSpace.h"                          // Kspace_pinterval_alloc_and_map / unmap / kernel_va_to_phys_contiguous
#include "memory/FreePagesAllocator.h"                   // FreePagesAllocator
#include "memory/main_phyaddr_access_window.h"           // PHYACC_VA
#include "memory/memory_base.h"                          // page_state_t / KSPACE_RW_UC_ACCESS / BUDDY_ALLOC_DEFAULT_FLAG
#include "util/lock.h"                                   // spinlock_interrupt_about_guard

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace dbits = e1000e_abi::desc::bits;
namespace desc = e1000e_abi::desc;

// ── PCI 配置空间偏移（只用于身份与 Command.MEM/BME）──────────────
constexpr uint16_t kOffVendor    = 0x00;
constexpr uint16_t kOffDevice    = 0x02;
constexpr uint16_t kOffCommand   = 0x04;
constexpr uint16_t kOffRevision  = 0x08;
constexpr uint16_t kCmdMemory    = 0x0002u;
constexpr uint16_t kCmdBusMaster = 0x0004u;

// ── 硬件窗口下限 ──────────────────────────────────────────────────
// 本跳只碰 queue 0；TDBAL(0)..TDT(0) 在 0x3800..0x3818，TIPG 在 0x410，
// ICR 在 0xC0。0x4000 是「留足一个窗口且不假装认识更大的阵列」。
constexpr uint64_t kMinBarBytes = 0x4000;

// ── 有界等待（只是上界，不是定时器）──────────────────────────────
constexpr uint64_t kDrainTimeoutUs = 10'000;    // offline：等在飞 DMA 停
constexpr uint64_t kIsrDrainTimeoutUs = 5'000;  // offline：等 in-flight ISR 退出

// ── MSI 能力链（PCI 配置空间）────────────────────────────────────
constexpr uint16_t kOffCapPointer = 0x34;
constexpr uint8_t  kCapIdMsi   = 0x05;
constexpr uint8_t  kCapIdMsix  = 0x11;
constexpr uint32_t kCapWalkMax = 48;             // 防御坏链（规范上限 48 跳）
constexpr uint16_t kMsiCtrlEnable = 0x0001u;     // Message Control.Enable
constexpr uint16_t kMsixCtrlEnable = 0x8000u;    // Message Control.Enable
constexpr uint16_t kMsiCtrl64Bit  = 0x0080u;     // Message Control.64-bit capable
constexpr uint16_t kMsiCtrlPerVecMask = 0x0100u; // Message Control.per-vector mask

/// 所有「写完立刻回读校验」的路径都过它：读一个与写无关的寄存器（STATUS）。
inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

/// 描述符/门铃之间的写屏障。x86 的普通存储已保序，这里仍显式给编译器
/// 一道 release 栅栏：描述符必须先于 TDT 门铃可见（不能靠「看起来对」）。
inline void tx_store_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/**
 * 隔离区：offline 的环寄存器回读不通过时，把 DMA 引子指到这里再释放原环。
 * 它**必须**一直有效（静态存储），且全零（描述符环里没有可执行项）。
 * 用页对齐 + 4096 B = 本跳最大合法环长（256 × 16）。
 */
alignas(4096) uint8_t g_isolated_ring[4096];
uint64_t g_isolated_ring_pa = 0;

bool isolated_ring_pa(phyaddr_t* out)
{
    if (out == nullptr)
        return false;
    if (g_isolated_ring_pa == 0) {
        phyaddr_t pa = 0;
        if (!kernel_va_to_phys_contiguous(
                reinterpret_cast<vaddr_t>(g_isolated_ring), sizeof(g_isolated_ring), &pa)) {
            return false;
        }
        g_isolated_ring_pa = pa;
    }
    *out = g_isolated_ring_pa;
    return true;
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// 构造 / 观测
// ════════════════════════════════════════════════════════════════

e1000e_device_v1_t::e1000e_device_v1_t(const pcie_cfg::bdf_t& bdf)
    : bdf_(bdf),
      phase_(phase_t::absent),
      vendor_id_(0),
      device_id_(0),
      revision_(0),
      mac_type_(e1000e_abi::device::mac_type::i82574),
      bar_pa_(0),
      bar_bytes_(0),
      regs_(nullptr),
      ctrl_ext_at_probe_(0),
      icr_at_probe_(0),
      tctl_at_probe_(0),
      rctl_at_probe_(0),
      tx_queue_id_(0),
      msi_cap_off_(0),
      msi_vector_(0xFF),
      msi_cpu_id_(0),
      msi_x2apic_id_(0),
      msi_ctrl_at_probe_(0),
      msix_ctrl_at_probe_(0),
      ims_at_probe_(0),
      ims_armed_(0),
      msi_enabled_(false),
      msix_enable_cleared_(false),
      isr_inflight_(0)
{
    // `bitmap_base` 没有构造函数：必须显式 enable 才有自指针。
    // TX_complex_t / stats_t 是值初始化（上面的初始化列表只覆盖标量；
    // 其余成员在这里逐项置初值，禁止 memset —— 见头文件「清零 ≠ 构造」）。
    TX.ring_pa = 0;
    TX.ring = nullptr;
    TX.next_to_use = 0;
    TX.next_to_clean = 0;
    TX.free_slots = 0;
    TX.flying_slots.enable(TX.flying_slots_raw_map, tx_desc_count);
    for (uint32_t w = 0; w < 4; ++w)
        TX.flying_slots_raw_map[w] = 0;
    for (uint16_t i = 0; i < tx_desc_count; ++i) {
        TX.batch_last_slot[i] = 0;
        TX.block_tokens[i] = token_none;
        TX.slot_generation[i] = slot_generation_init;
        TX.wait_slots[i] = nullptr;
    }
    __builtin_memset(&stats_, 0, sizeof stats_);
}

uint32_t e1000e_device_v1_t::read_reg(uint32_t off) const
{
    if (regs_ == nullptr)
        return 0xFFFFFFFFu;
    return mmio_read32(regs_, off);
}

void e1000e_device_v1_t::write_reg(uint32_t off, uint32_t value)
{
    if (regs_ == nullptr)
        return;
    mmio_write32(regs_, off, value);
}

void e1000e_device_v1_t::flush_mmio() const
{
    if (regs_ == nullptr)
        return;
    (void)mmio_read32(regs_, regs::STATUS);
}

// ════════════════════════════════════════════════════════════════
// locate — absent → located：身份 + 门禁 + Command + BAR 窗口
// ════════════════════════════════════════════════════════════════

bool e1000e_device_v1_t::family_allowed(uint16_t device_id)
{
    using namespace e1000e_abi::device::id;
    return device_id == E82574L || device_id == E82574LA || device_id == E82583V;
}

loc_code_t e1000e_device_v1_t::locate()
{
    vendor_id_ = pcie_cfg::read16(bdf_, kOffVendor);
    if (vendor_id_ == 0xFFFFu)
        return SRC_LOC();

    device_id_ = pcie_cfg::read16(bdf_, kOffDevice);
    revision_  = pcie_cfg::read8(bdf_, kOffRevision);

    // 第一跳门禁：只放 82574 家族。I219 等 PCH 设备进 TX-only 半上线会
    // 留下「TCTL 开了、PHY/NVM 没初始化」的状态 —— 宁可显式失败。
    if (vendor_id_ != 0x8086u || !family_allowed(device_id_))
        return SRC_LOC();

    switch (device_id_) {
    case e1000e_abi::device::id::E82574L:
    case e1000e_abi::device::id::E82574LA:
        mac_type_ = e1000e_abi::device::mac_type::i82574;
        break;
    case e1000e_abi::device::id::E82583V:
        mac_type_ = e1000e_abi::device::mac_type::i82583;
        break;
    default:
        return SRC_LOC();
    }

    // ECAM 页（global_container 必须已就绪）
    uint64_t cfg_va = 0;
    if (!pcie_cfg::lookup(bdf_, &cfg_va))
        return SRC_LOC();
    auto* cfg = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(cfg_va));

    // Memory 解码与 BusMaster：TX 要 DMA，两者都必须开。固件/PXE 可能
    // 把 BusMaster 留着关（r8169 真机见过 cmd=0x0000），这里不做假设。
    const uint16_t cmd = pcie_cfg::read16(bdf_, kOffCommand);
    const uint16_t want = static_cast<uint16_t>(cmd | kCmdMemory | kCmdBusMaster);
    if (want != cmd) {
        if (!pcie_cfg::write16(bdf_, kOffCommand, want))
            return SRC_LOC();
        if ((pcie_cfg::read16(bdf_, kOffCommand) & want) != want)
            return SRC_LOC();
    }

    // BAR 版面（probe 内部会临时关 IO/MEM/BME，返回前恢复）
    pcie_type0::result bars{};
    if (pcie_type0::probe(cfg, &bars) != 0)
        return SRC_LOC();

    const int idx = static_cast<int>(bars.first_mem);
    if (idx < 0 || idx >= 6)
        return SRC_LOC();
    const pcie_type0::bar_probe& b = bars.bars[idx];
    if (!b.valid || b.size < kMinBarBytes)
        return SRC_LOC();

    // e1000e 的寄存器窗口就是第一个内存 BAR；本跳不认其它 BAR。
    const uint64_t pa_lo = b.base & ~0xFFFull;
    const uint64_t delta = b.base - pa_lo;
    const uint64_t npages = (delta + b.size + 0xFFFull) >> 12;

    vm_interval iv = {};
    iv.vpn    = 0;                       // 0 = 内核 VA 分配器选窗
    iv.ppn    = pa_lo >> 12;
    iv.npages = npages;
    iv.access = KSPACE_RW_UC_ACCESS;

    KURD_t kurd{};
    const vaddr_t vbase = Kspace_pinterval_alloc_and_map(iv, &kurd);
    if (vbase == 0 || error_kurd(kurd))
        return SRC_LOC();

    bar_pa_    = b.base;
    bar_bytes_ = b.size;
    regs_      = reinterpret_cast<volatile uint8_t*>(
                     static_cast<uintptr_t>(vbase + delta));

    phase_ = phase_t::located;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// quiesce — → quiesced：接管残留现场
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::quiesce()
{
    if (regs_ == nullptr)
        return SRC_LOC();

    // 现场证据：这几项只在 probe 里采样一次，供 status/regs 说明「上游留了
    // 什么」；不要在循环里覆盖，否则看不出来接管前的状态。
    ctrl_ext_at_probe_ = read_reg(regs::CTRL_EXT);
    icr_at_probe_      = read_reg(regs::ICR);
    tctl_at_probe_     = read_reg(regs::TCTL);
    rctl_at_probe_     = read_reg(regs::RCTL);

    // ① 关中断（本跳恒关，纯轮询）→ 读 ICR 清 residue。
    write_reg(regs::IMC, 0xFFFFFFFFu);
    (void)read_reg(regs::ICR);
    flush_mmio();

    // ② 停 TX/RX：读-改-写，不覆盖其它位（上游可能开了流控等）。
    write_reg(regs::TCTL, read_reg(regs::TCTL) & ~cbits::tctl::EN);
    write_reg(regs::RCTL, read_reg(regs::RCTL) & ~cbits::rctl::EN);
    flush_mmio();

    // ③ 零化 10 个环寄存器并回读。TDH/TDT 在硬件里可写（Linux 同样写 0），
    //    回读必须为 0，否则说明设备不接受清环 —— 那就不要假装 quiesced。
    const uint32_t ring_regs[10] = {
        regs::TDBAL(0), regs::TDBAH(0), regs::TDLEN(0), regs::TDH(0), regs::TDT(0),
        regs::RDBAL(0), regs::RDBAH(0), regs::RDLEN(0), regs::RDH(0), regs::RDT(0),
    };
    for (uint32_t off : ring_regs)
        write_reg(off, 0);
    flush_mmio();

    for (uint32_t off : ring_regs) {
        if (read_reg(off) != 0)
            return SRC_LOC();
    }

    phase_ = phase_t::quiesced;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// tx_setup — → tx_ready：环 + 寄存器 + EN
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::tx_setup()
{
    if (regs_ == nullptr || phase_ < phase_t::quiesced)
        return SRC_LOC();

    // 上一轮 teardown 若因「ISR 仍在飞」保留了环（teardown_isr_busy），
    // 这里补收：probe 是单线程路径，进入本函数前 isr_teardown 已经等过
    // in-flight，若仍不为 0 就不要再分配第二张环（宁可失败，不双开）。
    if (TX.ring_pa != 0) {
        if (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0)
            return SRC_LOC();
        (void)FreePagesAllocator::free(
            TX.ring_pa, uint64_t(tx_desc_count) * sizeof(desc::tx));
        TX.ring_pa = 0;
        TX.ring = nullptr;
    }

    const uint64_t ring_bytes = uint64_t(tx_desc_count) * sizeof(desc::tx);

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;                   // 环基址 16 B 对齐的充分条件

    KURD_t kurd{};
    const phyaddr_t ring_pa = FreePagesAllocator::alloc(
        ring_bytes, params, page_state_t::kernel_pinned, kurd);
    if (ring_pa == 0 || ring_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd))
        return SRC_LOC();

    auto* ring = reinterpret_cast<desc::tx*>(
        static_cast<uintptr_t>(PHYACC_VA(ring_pa)));

    // 环是**字节区**（DMA ring），不是对象：允许整片清零。
    __builtin_memset(static_cast<void*>(ring), 0, ring_bytes);

    TX.ring_pa       = ring_pa;
    TX.ring          = ring;
    TX.next_to_use   = 0;
    TX.next_to_clean = 0;
    TX.free_slots    = tx_desc_count - 1;     // 永远留一个空槽

    // 位图重新 enable（offline 会 disable）；generation **不清**：
    // 跨 offline/probe 的旧 handle 必须继续被判为「已完成」。
    TX.flying_slots.enable(TX.flying_slots_raw_map, tx_desc_count);
    for (uint32_t i = 0; i < 4; ++i)
        TX.flying_slots_raw_map[i] = 0;
    for (uint16_t i = 0; i < tx_desc_count; ++i) {
        TX.batch_last_slot[i] = 0;
        TX.block_tokens[i]    = token_none;
        TX.wait_slots[i]      = nullptr;
        // slot_generation[] 保留上一周期的值（从 1 起，只增不减）
    }

    // ① 环基址 / 长度 / 游标。TDLEN 必须是 128 的倍数（4096 满足）。
    write_reg(regs::TDBAL(0), static_cast<uint32_t>(ring_pa & 0xFFFFFFFFu));
    write_reg(regs::TDBAH(0), static_cast<uint32_t>(ring_pa >> 32));
    write_reg(regs::TDLEN(0), static_cast<uint32_t>(ring_bytes));
    write_reg(regs::TDH(0), 0);
    write_reg(regs::TDT(0), 0);

    // ② 本跳不延迟写回：TIDV/TADV=0，DD 在帧发完立刻回写，轮询才看得到。
    write_reg(regs::TIDV, 0);
    write_reg(regs::TADV, 0);

    // ③ 82574 的默认 IPG（Linux 的 82543 copper 缺省值）。
    write_reg(regs::TIPG,
              cbits::tipg::IPGT_COPPER_82543_DEFAULT |
              (cbits::tipg::IPGR1_82543_DEFAULT << cbits::tipg::IPGR1_SHIFT) |
              (cbits::tipg::IPGR2_82543_DEFAULT << cbits::tipg::IPGR2_SHIFT));

    // ④ TCTL：照 Linux e1000_configure_tx 的读-改-写节奏，先落配置再单独置 EN。
    uint32_t tctl = read_reg(regs::TCTL);
    tctl &= ~cbits::tctl::CT;
    tctl |= cbits::tctl::PSP | cbits::tctl::RTLC |
            (cbits::tctl::COLLISION_THRESHOLD << cbits::tctl::CT_SHIFT);
    write_reg(regs::TCTL, tctl);
    flush_mmio();
    tctl = read_reg(regs::TCTL);
    write_reg(regs::TCTL, tctl | cbits::tctl::EN);
    flush_mmio();

    // ⑤ 回读确认：环长与 EN 都必须站起来，否则这次 tx_setup 不算数。
    const uint32_t len_after = read_reg(regs::TDLEN(0));
    const uint32_t tctl_after = read_reg(regs::TCTL);
    if (len_after != static_cast<uint32_t>(ring_bytes) ||
        (tctl_after & cbits::tctl::EN) == 0) {
        // 停 TX 并把环寄存器清回 0，再释放（顺序不能反：先失引后 free）。
        write_reg(regs::TCTL, read_reg(regs::TCTL) & ~cbits::tctl::EN);
        write_reg(regs::TDBAL(0), 0);
        write_reg(regs::TDBAH(0), 0);
        write_reg(regs::TDLEN(0), 0);
        write_reg(regs::TDH(0), 0);
        write_reg(regs::TDT(0), 0);
        flush_mmio();
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
        return SRC_LOC();
    }

    phase_ = phase_t::tx_ready;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// offline / tx_teardown
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::probe()
{
    if (phase_ == phase_t::tx_ready) {
        if (offline() != 0) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    if (regs_ == nullptr) {
        if (locate() != 0) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    if (quiesce() != 0) {
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    if (tx_setup() != 0) {
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // TX 环已在跑；最后一步才是把中断面接上。失败时 isr_setup 自己回滚
    // 已申请的向量，这里再把 TX 拆掉——不留「TCTL.EN=1 但中断关着」的
    // 半上线状态给下一次 probe 猜。
    //
    // 先离开 tx_ready 再拆：万一有等待者（probe 失败路径理论上不该有），
    // 它被 tx_teardown 唤醒后看到的是 failed，会返回 SRC_LOC() 而不是
    // 把「被放弃」当「已完成」。
    if (isr_setup() != 0) {
        phase_ = phase_t::failed;
        isr_teardown();
        tx_teardown();
        return SRC_LOC();
    }

    phase_ = phase_t::tx_ready;
    return 0;
}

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

        // 本跳只启用 TXDW。别的位若被硬件置起（固件残留 / LSC / 未来业务），
        // 只计数并从 IMS 永久摘掉，避免「读到了但没人处理」在 MSI 单向量上
        // 反复投递成风暴。
        const uint32_t unhandled = icr & ~(cbits::icr::TXDW | cbits::icr::INT_ASSERTED);
        if (unhandled != 0) {
            __atomic_add_fetch(&stats_.isr_unhandled, 1ull, __ATOMIC_RELAXED);
            write_reg(regs::IMC, unhandled);
        }

        if (woke)
            ret |= TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
    }

    // 上游若开着 CTRL_EXT.IAME，读 ICR 会把 IMS 整体掩掉；这里无条件重写
    // 本对象的 arm 掩码（IMS 只置位，重复写是幂等的）。
    if (ims_armed_ != 0)
        write_reg(regs::IMS, ims_armed_);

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

// ════════════════════════════════════════════════════════════════
// offline / tx_teardown
// ════════════════════════════════════════════════════════════════

void e1000e_device_v1_t::tx_teardown()
{
    if (regs_ == nullptr)
        return;

    // ① 停 TX。之后不再有新描述符被取走。
    write_reg(regs::TCTL, read_reg(regs::TCTL) & ~cbits::tctl::EN);
    flush_mmio();

    // ② 有界等 TDH 追上 TDT（在飞 DMA 停）。只是上界，不做定时器。
    const uint64_t deadline = ktime::get_microsecond_stamp() + kDrainTimeoutUs;
    while (read_reg(regs::TDH(0)) != read_reg(regs::TDT(0)) &&
           ktime::get_microsecond_stamp() < deadline) {
        ktime::microsecond_polling(50);
    }

    // ③ 放弃所有在飞批次：清 handle、++generation、**取走等待者并唤醒**。
    //    锁内只搬 task*，出锁后才 bq_flush_pending（锁序 TX_lock > task_lock）。
    {
        blocked_tasks_clamps_t clamp;
        clamp.batch_count = 0;
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            uint16_t idx = TX.next_to_clean;
            uint32_t walked = 0;
            while (idx != TX.next_to_use && walked++ < tx_desc_count) {
                const uint16_t tail = TX.batch_last_slot[idx];
                if (tail >= tx_desc_count)
                    break;

                uint16_t cur = idx;
                for (uint32_t n = 0; n <= tx_desc_count; ++n) {
                    TX.flying_slots[cur] = false;
                    if (cur == tail)
                        break;
                    cur = next_index(cur);
                }

                ++TX.slot_generation[tail];
                task* waiter = TX.wait_slots[tail];
                TX.wait_slots[tail] = nullptr;
                TX.block_tokens[tail] = token_none;
                if (waiter != nullptr && clamp.batch_count <
                        (uint8_t)(sizeof(clamp.arr) / sizeof(task*))) {
                    clamp.arr[clamp.batch_count++] = waiter;
                }
                idx = next_index(tail);
            }
            TX.next_to_use = 0;
            TX.next_to_clean = 0;
            TX.free_slots = tx_desc_count - 1;
            for (uint16_t i = 0; i < tx_desc_count; ++i) {
                TX.batch_last_slot[i] = 0;
                TX.block_tokens[i] = token_none;
            }
        }
        if (clamp.batch_count != 0)
            bq_flush_pending(&clamp);
    }

    // ④ 零化环寄存器并回读；不通过 → 隔离区兜底后再释放原环。
    const uint32_t ring_regs[10] = {
        regs::TDBAL(0), regs::TDBAH(0), regs::TDLEN(0), regs::TDH(0), regs::TDT(0),
        regs::RDBAL(0), regs::RDBAH(0), regs::RDLEN(0), regs::RDH(0), regs::RDT(0),
    };
    for (uint32_t off : ring_regs)
        write_reg(off, 0);
    flush_mmio();

    bool clean = true;
    for (uint32_t off : ring_regs) {
        if (read_reg(off) != 0) {
            clean = false;
            break;
        }
    }

    if (!clean) {
        phyaddr_t iso_pa = 0;
        if (isolated_ring_pa(&iso_pa)) {
            write_reg(regs::TDBAL(0), static_cast<uint32_t>(iso_pa & 0xFFFFFFFFu));
            write_reg(regs::TDBAH(0), static_cast<uint32_t>(iso_pa >> 32));
            write_reg(regs::TDLEN(0),
                      static_cast<uint32_t>(tx_desc_count * sizeof(desc::tx)));
            write_reg(regs::TDH(0), 0);
            write_reg(regs::TDT(0), 0);
            flush_mmio();
        }
    }

    // ⑤ 失引之后才 free；但若仍有 ISR 在飞（isr_teardown 的有界等待没等到），
    //    **不释放**环，宁可泄漏一页也不让 ISR 读已释放内存。
    const uint32_t inflight = __atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE);
    if (inflight == 0) {
        if (TX.ring_pa != 0) {
            const KURD_t kurd = FreePagesAllocator::free(
                TX.ring_pa, uint64_t(tx_desc_count) * sizeof(desc::tx));
            (void)kurd;   // 失败也只是泄漏一页；不在这里 panic
        }
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
    } else {
        ++stats_.teardown_isr_busy;
        // 环指针保留：对象下一次 probe 会先 offline() 再重新分配，届时
        // isr_inflight 必然已归零；若仍不归零，重复 offline 只会再记一次。
    }
}

loc_code_t e1000e_device_v1_t::offline()
{
    if (regs_ == nullptr)
        return 0;                        // 从未 locate：本来就是离线

    // 先断中断，再拆环：ISR 是唯一会碰环的异步上下文。
    isr_teardown();

    if (phase_ == phase_t::tx_ready) {
        // **先离开 tx_ready，再唤醒被放弃的等待者**：tx_teardown 会翻谓词
        // 并 bq_flush_pending，等待者醒来时必须在锁内看到 quiesced，才能
        // 把「被 offline 放弃」判成 SRC_LOC() 而不是成功。
        phase_ = phase_t::quiesced;
        tx_teardown();
    } else {
        (void)quiesce();                 // located / failed：同样要做到静默
        phase_ = phase_t::quiesced;
    }
    return 0;
}

// ════════════════════════════════════════════════════════════════
// 数据面
// ════════════════════════════════════════════════════════════════

uint16_t e1000e_device_v1_t::free_slots_locked() const
{
    return TX.free_slots;
}

uint16_t e1000e_device_v1_t::tx_free_slots()
{
    spinlock_interrupt_about_guard g(TX.TX_lock);
    return TX.free_slots;
}

loc_code_t e1000e_device_v1_t::send_frame_async(mac_frame_descriptors_t* desc_arr,
                                                uint16_t descs_count,
                                                uint64_t* out_wait_token)
{
    if (desc_arr == nullptr || out_wait_token == nullptr) {
        spinlock_interrupt_about_guard g(TX.TX_lock);
        ++stats_.rejected_bad_arg;
        return SRC_LOC();
    }

    spinlock_interrupt_about_guard g(TX.TX_lock);

    if (phase_ != phase_t::tx_ready) {
        ++stats_.rejected_not_ready;
        return SRC_LOC();
    }
    if (descs_count == 0 || descs_count > tx_desc_count - 1) {
        ++stats_.rejected_bad_arg;
        return SRC_LOC();
    }
    for (uint16_t i = 0; i < descs_count; ++i) {
        if (desc_arr[i].len < min_frame_bytes || desc_arr[i].len > max_frame_bytes) {
            ++stats_.rejected_bad_len;
            return SRC_LOC();
        }
    }
    if (TX.free_slots < descs_count) {
        ++stats_.rejected_no_room;
        return SRC_LOC();
    }

    // 先算出批尾槽：唯一带 RS 的描述符，也是 handle 的槽号来源。
    const uint16_t first = TX.next_to_use;
    const uint16_t last  = static_cast<uint16_t>(
        (first + descs_count - 1) % tx_desc_count);

    uint16_t slot = first;
    for (uint16_t i = 0; i < descs_count; ++i) {
        desc::tx& d = TX.ring[slot];
        d.buffer_addr = desc_arr[i].frame_base;
        d.lower.data = 0;
        d.lower.flags.length = desc_arr[i].len;
        d.lower.flags.cso    = 0;
        d.lower.flags.cmd    = static_cast<uint8_t>(
            dbits::txd_cmd::EOP | dbits::txd_cmd::IFCS |
            (i + 1 == descs_count ? dbits::txd_cmd::RS : 0));
        d.upper.data = 0;       // 清 DD/错误位，回收只看本次的写回

        TX.flying_slots[slot] = true;
        TX.batch_last_slot[slot] = (i == 0) ? last : 0;
        TX.block_tokens[slot] = token_none;

        --TX.free_slots;
        slot = next_index(slot);
    }

    // 整批一个 handle：槽号取批尾，generation 取该槽的当前代数。
    // 只把 handle 记在批尾槽上；中间槽永远不参与等待/唤醒。
    const uint64_t handle = make_handle(
        last, tx_queue_id_, TX.slot_generation[last]);
    TX.block_tokens[last] = handle;

    TX.next_to_use = slot;
    ++stats_.batches_submitted;
    stats_.frames_submitted += descs_count;

    // 描述符必须全部落地后再敲门铃。
    tx_store_fence();
    write_reg(regs::TDT(0), TX.next_to_use);
    ++stats_.doorbells;

    *out_wait_token = handle;
    return 0;
}

uint16_t e1000e_device_v1_t::reclaim_core(bool* woke_out)
{
    if (woke_out != nullptr)
        *woke_out = false;

    if (phase_ < phase_t::tx_ready || TX.ring == nullptr)
        return 0;

    constexpr uint8_t clamp_cap =
        (uint8_t)(sizeof(blocked_tasks_clamps_t::arr) / sizeof(task*));
    blocked_tasks_clamps_t clamp;
    uint16_t reclaimed = 0;

    // 一次可能完成很多批；clamp 只有 64 格，装满就先出锁冲刷再回来。
    // 谓词翻掉之后是重入安全的（等待者槽已被取走），不会重复唤醒。
    for (;;) {
        bool clamp_full = false;
        bool stalled = false;

        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            clamp.batch_count = 0;

            while (TX.next_to_clean != TX.next_to_use) {
                const uint16_t head = TX.next_to_clean;
                const uint16_t tail = TX.batch_last_slot[head];
                if (tail >= tx_desc_count) {
                    stalled = true;
                    break;
                }

                // 中间帧永远没有 DD：只看批尾槽。
                const uint8_t st = TX.ring[tail].upper.fields.status;
                if ((st & dbits::txd_stat::DD) == 0) {
                    ++stats_.tx_stuck_polls;
                    stalled = true;
                    break;
                }

                const uint64_t done_handle = TX.block_tokens[tail];
                if ((st & (dbits::txd_stat::EC | dbits::txd_stat::LC | dbits::txd_stat::TU)) != 0)
                    ++stats_.bad_status_slots;

                // 整批释放：位图逐槽清，批尾槽的 handle 清掉并推进 generation。
                uint16_t cur = head;
                for (uint32_t n = 0; n <= tx_desc_count; ++n) {
                    TX.flying_slots[cur] = false;
                    ++TX.free_slots;
                    ++reclaimed;
                    if (cur == tail)
                        break;
                    cur = next_index(cur);
                }

                ++TX.slot_generation[tail];
                TX.block_tokens[tail] = token_none;

                // 锁内只「取走」等待者，唤醒放到出锁之后。
                task* waiter = TX.wait_slots[tail];
                TX.wait_slots[tail] = nullptr;
                if (waiter != nullptr && clamp.batch_count < clamp_cap)
                    clamp.arr[clamp.batch_count++] = waiter;

                if (done_handle != token_none) {
                    stats_.last_completed_handle = done_handle;
                    ++stats_.batches_completed;
                    stats_.frames_completed +=
                        static_cast<uint64_t>((tail + tx_desc_count - head) % tx_desc_count) + 1;
                }
                stats_.reclaimed_slots +=
                    static_cast<uint64_t>((tail + tx_desc_count - head) % tx_desc_count) + 1;

                TX.next_to_clean = next_index(tail);

                if (clamp.batch_count == clamp_cap) {
                    clamp_full = (TX.next_to_clean != TX.next_to_use);
                    break;
                }
            }
        }

        if (clamp.batch_count != 0) {
            bq_flush_pending(&clamp);
            if (woke_out != nullptr)
                *woke_out = true;
        }

        if (stalled || !clamp_full)
            break;
    }

    return reclaimed;
}

uint16_t e1000e_device_v1_t::tx_reclaim()
{
    bool woke = false;
    const uint16_t n = reclaim_core(&woke);
    (void)woke;   // 唤醒已在 reclaim_core 内完成
    return n;
}

loc_code_t e1000e_device_v1_t::tx_wait_on(uint64_t wait_token)
{
    if (wait_token == token_none)
        return SRC_LOC();

    const uint16_t slot = handle_slot(wait_token);
    const uint8_t  qid  = handle_qid(wait_token);
    const uint32_t gen  = handle_gen(wait_token);

    // 槽号越界 / 队列号不属于本对象 / generation 为 0（= 槽空闲哨兵）都是
    // 参数错误：不要把 SRC_LOC() 当「未完成」去重试。
    if (slot >= tx_desc_count || qid != tx_queue_id_ || gen == 0)
        return SRC_LOC();

    ++stats_.wait_calls;
    bool first_probe = true;

    for (;;) {
        // 先锁内判一次谓词：批次可能在 send 之后、wait 之前就完成了。
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            if (phase_ != phase_t::tx_ready)
                return SRC_LOC();
            if (TX.block_tokens[slot] != wait_token) {
                if (first_probe)
                    ++stats_.wait_races;
                return 0;
            }
        }
        first_probe = false;

        ++stats_.wait_blocks;
        // 本原语内部完成「读谓词 → set_blocked → 落槽」，与唤醒侧互斥；
        // 返回 0 = 谓词已翻没睡，1 = 睡下后被唤醒。两种都要重判谓词。
        (void)block_if_equal_slot(&TX.TX_lock,
                                  &TX.wait_slots[slot],
                                  &TX.block_tokens[slot],
                                  wait_token,
                                  task::event_type_t::wait_io);

        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            // offline() 放弃批次时也会翻谓词叫醒我们：先看 phase，避免把
            // 「被丢弃」当成「已完成」。
            if (phase_ != phase_t::tx_ready) {
                ++stats_.wait_aborted;
                return SRC_LOC();
            }
            if (TX.block_tokens[slot] != wait_token) {
                ++stats_.wait_wakeups;
                return 0;
            }
        }

        // 伪唤醒（谓词仍相等）：睡回去。正常路径不会到这里。
        ++stats_.wait_spurious;
    }
}
