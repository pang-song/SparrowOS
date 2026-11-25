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

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // TCTL / RCTL / TIPG 位
#include "arch/x86_64/PCIe/pcie_type0_bars.h"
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
constexpr uint64_t kWaitPollUs     = 50;        // tx_wait_on 的轮询粒度
constexpr uint64_t kWaitTimeoutUs  = 2'000'000; // tx_wait_on 的总上界（2 s）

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
      tx_queue_id_(0)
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

    return 0;
}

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

    // ③ 放弃所有在飞批次：清 handle、++generation、唤醒等待者。
    //    本跳的等待是轮询（wait_slots 恒空），所以这里只做记账；将来挂
    //    block_if_equal_slot 时，唤醒指针的收集要照头文件的锁序办。
    {
        spinlock_interrupt_about_guard g(TX.TX_lock);
        uint16_t idx = TX.next_to_clean;
        uint32_t guard = 0;
        while (idx != TX.next_to_use && guard++ < tx_desc_count) {
            const uint16_t tail = TX.batch_last_slot[idx];
            if (tail < tx_desc_count)
                ++TX.slot_generation[tail];
            if (tail < tx_desc_count)
                TX.block_tokens[tail] = token_none;

            // 整批清位图（从 idx 走到 tail）
            uint16_t cur = idx;
            for (uint32_t n = 0; n <= tx_desc_count; ++n) {
                TX.flying_slots[cur] = false;
                if (cur == tail)
                    break;
                cur = next_index(cur);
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

    // ⑤ 失引之后才 free。
    if (TX.ring_pa != 0) {
        const KURD_t kurd = FreePagesAllocator::free(
            TX.ring_pa, uint64_t(tx_desc_count) * sizeof(desc::tx));
        (void)kurd;   // 失败也只是泄漏一页；不在这里 panic
    }
    TX.ring_pa = 0;
    TX.ring = nullptr;
    TX.free_slots = 0;
    TX.flying_slots.disable();
}

loc_code_t e1000e_device_v1_t::offline()
{
    if (regs_ == nullptr)
        return 0;                        // 从未 locate：本来就是离线

    if (phase_ == phase_t::tx_ready)
        tx_teardown();
    else
        (void)quiesce();                 // located / failed：同样要做到静默

    phase_ = phase_t::quiesced;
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

uint16_t e1000e_device_v1_t::tx_reclaim()
{
    spinlock_interrupt_about_guard g(TX.TX_lock);

    if (phase_ < phase_t::tx_ready || TX.ring == nullptr)
        return 0;

    uint16_t reclaimed = 0;

    while (TX.next_to_clean != TX.next_to_use) {
        const uint16_t head = TX.next_to_clean;
        const uint16_t tail = TX.batch_last_slot[head];
        if (tail >= tx_desc_count)
            break;

        // 中间帧永远没有 DD：只看批尾槽。
        const uint8_t st = TX.ring[tail].upper.fields.status;
        if ((st & dbits::txd_stat::DD) == 0) {
            ++stats_.tx_stuck_polls;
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
        if (done_handle != token_none) {
            stats_.last_completed_handle = done_handle;
            ++stats_.batches_completed;
            stats_.frames_completed +=
                static_cast<uint64_t>((tail + tx_desc_count - head) % tx_desc_count) + 1;
        }
        stats_.reclaimed_slots +=
            static_cast<uint64_t>((tail + tx_desc_count - head) % tx_desc_count) + 1;

        // 批尾槽之后还有一槽留空吗？没有：本轮回收把 [head, tail] 全部还回。
        TX.next_to_clean = next_index(tail);
    }

    return reclaimed;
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
    if (phase_ < phase_t::tx_ready || regs_ == nullptr)
        return SRC_LOC();

    const uint64_t deadline = ktime::get_microsecond_stamp() + kWaitTimeoutUs;

    // 本跳是**轮询版**等待：不挂 wait_slots、不进 block 系列。谓词与将来
    // 阻塞版完全一致（block_tokens[批尾] == 我的 handle），换成阻塞时
    // 只需要把循环体换成一个 block_if_equal_slot，不改 handle 语义。
    for (;;) {
        bool done = false;
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            // 槽里已经不是这个 handle = 本批已完成（或更早的批次早已完成）。
            // generation 让「同槽后来的新批次」必然不等于本 handle。
            done = (TX.block_tokens[slot] != wait_token);
        }
        if (done)
            return 0;

        (void)tx_reclaim();

        if (ktime::get_microsecond_stamp() >= deadline) {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            ++stats_.tx_stuck_polls;
            return SRC_LOC();
        }
        ktime::microsecond_polling(kWaitPollUs);
    }
}
