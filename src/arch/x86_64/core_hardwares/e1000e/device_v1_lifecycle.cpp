/**
 * device_v1_lifecycle.cpp — 设备对象的生命周期：构造 / 定位 / 只读挂载 /
 * 静默 / probe / offline（e1000e 设备对象 v1）
 *
 * 从 `device_v1.cpp` 拆出（纯移动，无逻辑变化）。本文件是「阶段」的家：
 * 四态推进（absent → located → quiesced → phy_ready → tx_ready）里所有
 * **不经由 TX/RX/PHY/中断子模块**的步骤都在这里。
 *
 * 跨世界的边界
 * ------------
 *   · MMIO：`pcie_cfg` 找 ECAM → `pcie_type0::probe` 探 BAR → 第一个
 *     `valid && assigned` 的内存 BAR 用 `Kspace_pinterval_alloc_and_map`
 *     开 UC 窗口；与 r8169 kernel 层同一套（不复用其代码，扫描面不同）。
 *   · DMA：`FreePagesAllocator::alloc` + `PHYACC_VA`；环按页对齐，
 *     天然满足 e1000e 的 16 B 环基址要求（分配在 tx/rx 子模块）。
 *   · 时间：`ktime::get_microsecond_stamp` 只用于「有界等待」的上界，
 *     不参与任何寄存器时序。
 *
 * 执行上下文（H2b 实机“无响应”修复，2026-11-26）
 * ----------------------------------------------
 *   `probe()` / PHY 段（含 `observe_link` 的 50 ms 轮询）现在要求**线程上下文
 *   且允许睡眠**（H1.5 的 job worker）：≥ 1 ms 的等待一律 `kthread_sleep`，
 *   忙等只保留 < 1 ms 的短时序。实机上 3 s 的 link 忙等会饿死同 CPU 的 shell /
 *   i8042 LED worker，看起来像死锁。
 *   **panic 路径以后必须走单独入口，不能直接复用本函数**（panic 里不能睡眠）。
 *
 * 只读取证（H0）在边界上加了两条**只读**通道：
 *   · `identify()` 把身份 + BAR 版面从 `locate()` 里拆出来，家族门禁后移到
 *     `probe()` 的写段入口；
 *   · `read_phy_report()`（在 `device_v1_phy.cpp`）没有已映射对象时用
 *     「只置 MEM、读完恢复 Command」的临时挂载。
 *
 * 文件拆分的落点
 * --------------
 *   · 本文件：构造 + MMIO 之外的阶段推进（identify/locate/quiesce/probe/offline）
 *     与只读临时挂载；
 *   · `device_v1_mmio.cpp`：read_reg / write_reg / flush_mmio；
 *   · `device_v1_phy.cpp`：PHY 段（prepare/reset/ID/power-up/copper/link 观测）
 *     与 `e1000e phy*` 的底座；
 *   · `device_v1_tx.cpp`：TX 环 + 提交/回收/等待；
 *   · `device_v1_rx.cpp`：RX 环 + 轮询排空；
 *   · `device_v1_isr.cpp`：MSI 面与 ISR 本体。
 *   家族差异仍全部在 `family_*.cpp` 的 `family_ops` 里；本文件不出现任何
 *   设备 ID 判断。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // TCTL / RCTL / ICR 位
#include "arch/x86_64/PCIe/pcie_type0_bars.h"
#include "memory/AddresSpace.h"                          // Kspace_pinterval_alloc_and_map / unmap
#include "memory/memory_base.h"                          // KSPACE_RW_UC_ACCESS
#include "log/printk.h"                                  // log_line 的 klog::level

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace phyacc = e1000e_phy;                          // family_ops / phy_ctx / mdic_*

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
      profile_(nullptr),
      log_sink_{nullptr, nullptr},
      phy_id_(0),
      link_state_(link_state_t::unknown),
      link_speed_(0),
      link_fd_(false),
      mac_{0, 0, 0, 0, 0, 0},
      mac_valid_(false),
      bar_pa_(0),
      bar_bytes_(0),
      regs_(nullptr),
      ro_attached_(false),
      ro_cmd_valid_(false),
      ro_cmd_saved_(0),
      ro_vbase_(0),
      ro_ppn_(0),
      ro_npages_(0),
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

    // RX（R0）：环未建立。字段逐个置值，不 memset 结构体本身（含指针语义）。
    rx_.ring_pa = 0;
    rx_.ring = nullptr;
    rx_.buf_pa = 0;
    rx_.buf_va = nullptr;
    rx_.buf_bytes = 0;
    rx_.next_to_clean = 0;
    rx_.state = rx_state_t::off;
    __builtin_memset(&rx_stats_, 0, sizeof rx_stats_);
    rx_stats_.min_len = ~0u;          // 「还没见过帧」的哨兵
    __builtin_memset(&rx_report_, 0, sizeof rx_report_);
    __builtin_memset(rx_samples_, 0, sizeof rx_samples_);
    rx_sample_count_ = 0;

    // D1 槽环：只置指针/游标/计数，锁由 spinlock_cpp_t 的 constexpr 构造负责。
    // 真正内存由 rx_arm() 分配；这里保持「未发布」状态。
    rx_slots_.meta = nullptr;
    rx_slots_.buf = nullptr;
    rx_slots_.buf_pa = 0;
    rx_slots_.depth = rx_slot_depth;
    rx_slots_.stride = rx_slot_stride;
    rx_slots_.head = 0;
    rx_slots_.tail = 0;
    rx_slots_.enqueued = 0;
    rx_slots_.consumed = 0;
    rx_slots_.dropped = 0;
    rx_slots_.oversize_for_slot = 0;
    rx_slots_meta_pa_ = 0;
    rx_slots_meta_bytes_ = 0;
    rx_slots_buf_bytes_ = 0;
    rx_bitmap_pa_ = 0;
    rx_bitmap_ = nullptr;
    rx_bitmap_bytes_ = 0;
    rx_limit_ = 0;
    rx_received_ = 0;
    rx_duplicate_ = 0;

    // 正式 RX：sink 表初始为空；锁由 spinlock_cpp_t 的构造负责。
    for (uint32_t i = 0; i < static_cast<uint32_t>(rx_class_t::count); ++i) {
        rx_sinks_[i].ops = nullptr;
        rx_sinks_[i].ctx = nullptr;
    }
}

// ════════════════════════════════════════════════════════════════
// identify / locate — 身份与 BAR 窗口（H0：门禁后移）
// ════════════════════════════════════════════════════════════════

const e1000e_phy::family_profile* e1000e_device_v1_t::profile_for(uint16_t device_id)
{
    // H1：82574 / 82574LA / 82583V。H2a：追加 I219 MTP（PCH HV 只读）。
    // 门禁语义仍是「查得到 profile」；这里没有 `if (pch)`。
    const e1000e_phy::family_profile* p =
        e1000e_phy::family_82574_lookup(device_id);
    if (p != nullptr)
        return p;
    return e1000e_phy::family_pch_lookup(device_id);
}

bool e1000e_device_v1_t::mac_type_for(uint16_t device_id,
                                      e1000e_abi::device::mac_type* out)
{
    using namespace e1000e_abi::device;
    if (out == nullptr)
        return false;
    switch (device_id) {
    case id::E82574L:
    case id::E82574LA:
        *out = mac_type::i82574;
        return true;
    case id::E82583V:
        *out = mac_type::i82583;
        return true;
    // I219 MTP（PSLaptop 目标硅片）。H0 不启用它的写路径，只为了让
    // `status` 不把 PCH 设备显示成 82574；家族门禁仍会拒绝 probe。
    case id::PCH_MTP_I219_LM18:
    case id::PCH_MTP_I219_V18:
        *out = mac_type::pch_mtp;
        return true;
    default:
        return false;
    }
}

loc_code_t e1000e_device_v1_t::identify(pcie_type0::result* bars)
{
    if (bars == nullptr)
        return SRC_LOC();

    vendor_id_ = pcie_cfg::read16(bdf_, kOffVendor);
    if (vendor_id_ == 0xFFFFu)
        return SRC_LOC();

    device_id_ = pcie_cfg::read16(bdf_, kOffDevice);
    revision_  = pcie_cfg::read8(bdf_, kOffRevision);

    // H1：家族判断的唯一落点。identify() 在 `e1000e phy` 的只读挂载里也会
    // 走到，所以 `phyrd/phywr` 不必先跑 probe 就能拿到 profile。
    profile_ = profile_for(device_id_);

    // ECAM 页（global_container 必须已就绪）。只在本函数里当临时句柄用：
    // ECAM 指针不是设备身份，长期缓存一个可能失效的地址没有意义。
    uint64_t cfg_va = 0;
    if (!pcie_cfg::lookup(bdf_, &cfg_va) || cfg_va == 0)
        return SRC_LOC();

    auto* cfg = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(cfg_va));
    if (pcie_type0::probe(cfg, bars) != 0)
        return SRC_LOC();   // probe 内部已恢复 Command
    return 0;
}

loc_code_t e1000e_device_v1_t::map_first_mem_bar(const pcie_type0::result& bars,
                                                 vm_interval* mapped_out,
                                                 volatile uint8_t** regs_out)
{
    if (mapped_out == nullptr || regs_out == nullptr)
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
    *regs_out  = reinterpret_cast<volatile uint8_t*>(
                     static_cast<uintptr_t>(vbase + delta));

    // 交给调用方的是**已解析**的区间（vpn 由分配器选定），unmap 必须用它。
    vm_interval mapped = {};
    mapped.vpn    = static_cast<uint64_t>(vbase) >> 12;
    mapped.ppn    = pa_lo >> 12;
    mapped.npages = npages;
    mapped.access = KSPACE_RW_UC_ACCESS;
    *mapped_out = mapped;
    return 0;
}

loc_code_t e1000e_device_v1_t::locate()
{
    pcie_type0::result bars{};
    if (identify(&bars) != 0)
        return SRC_LOC();

    // 家族分类只写 mac_type_（显示/后续 profile 用），**不拒绝**设备：
    // 门禁后移到 probe() 的写段入口（H0 D1），这样 I219 也能拿到映射做只读诊断。
    // H1：能查到 profile 就以 profile 的 mac 为准（唯一权威）；查不到才退回
    // `mac_type_for()` 的显示分类（I219 = pch_mtp，不进写路径）。
    if (profile_ != nullptr) {
        mac_type_ = profile_->mac;
    } else {
        e1000e_abi::device::mac_type mt{};
        if (mac_type_for(device_id_, &mt))
            mac_type_ = mt;
    }

    // Memory 解码：`Kspace_pinterval_alloc_and_map` 之后要读 BAR0，映射本身
    // 只需要 MEM。**BusMaster 不在这里开** —— 它要等家族门禁通过后由 probe()
    // 置起，否则 I219 被拒时会留下开着的 DMA 使能（破坏 H0 只读承诺）。
    const uint16_t cmd = pcie_cfg::read16(bdf_, kOffCommand);
    const uint16_t want = static_cast<uint16_t>(cmd | kCmdMemory);
    if (want != cmd) {
        if (!pcie_cfg::write16(bdf_, kOffCommand, want))
            return SRC_LOC();
        if ((pcie_cfg::read16(bdf_, kOffCommand) & want) != want)
            return SRC_LOC();
    }

    vm_interval mapped{};
    volatile uint8_t* regs = nullptr;
    if (map_first_mem_bar(bars, &mapped, &regs) != 0)
        return SRC_LOC();
    regs_ = regs;

    phase_ = phase_t::located;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// 只读临时挂载（H0：`e1000e phy` 在没有已映射对象时用）
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::attach_readonly()
{
    if (regs_ != nullptr)
        return SRC_LOC();          // 已有映射：调用方应直接读，不该临时挂载

    // ① 先记账 Command 原值。即便下面任何一步失败，detach_readonly() 也会恢复。
    if (!ro_cmd_valid_) {
        ro_cmd_saved_ = pcie_cfg::read16(bdf_, kOffCommand);
        ro_cmd_valid_ = true;
    }

    // ② 只置 MEM，不置 BusMaster：只读窗口不发起 DMA，也不该让设备能 DMA。
    const uint16_t want = static_cast<uint16_t>(ro_cmd_saved_ | kCmdMemory);
    if (want != ro_cmd_saved_) {
        if (!pcie_cfg::write16(bdf_, kOffCommand, want))
            return SRC_LOC();
        if ((pcie_cfg::read16(bdf_, kOffCommand) & want) != want)
            return SRC_LOC();
    }

    // ③ BAR 版面（identify 内 probe 会临时关解码，返回时恢复到 MEM）。
    pcie_type0::result bars{};
    if (identify(&bars) != 0)
        return SRC_LOC();

    // ④ UC 映射窗口。
    vm_interval mapped{};
    volatile uint8_t* regs = nullptr;
    if (map_first_mem_bar(bars, &mapped, &regs) != 0)
        return SRC_LOC();

    regs_       = regs;
    ro_vbase_   = mapped.vbase();
    ro_ppn_     = mapped.ppn;
    ro_npages_  = mapped.npages;
    ro_attached_ = true;
    return 0;
}

void e1000e_device_v1_t::detach_readonly()
{
    if (ro_attached_) {
        vm_interval iv = {};
        iv.vpn    = static_cast<uint64_t>(ro_vbase_) >> 12;
        iv.ppn    = ro_ppn_;
        iv.npages = ro_npages_;
        iv.access = KSPACE_RW_UC_ACCESS;
        // 卸载失败只泄漏一段内核 VA 窗口（不影响设备）；不在这里放大成 panic。
        (void)Kspace_phyaddr_direct_unmap(iv);

        ro_attached_ = false;
        ro_vbase_    = 0;
        ro_ppn_      = 0;
        ro_npages_   = 0;
        regs_        = nullptr;
        bar_pa_      = 0;
        bar_bytes_   = 0;
    }

    // 恢复 Command 原值。即使映射/读失败，这一步也必须发生（H0 只读承诺）。
    if (ro_cmd_valid_) {
        (void)pcie_cfg::write16(bdf_, kOffCommand, ro_cmd_saved_);
        ro_cmd_valid_ = false;
    }
}

// ════════════════════════════════════════════════════════════════
// quiesce — → quiesced：接管残留现场
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::quiesce()
{
    if (regs_ == nullptr)
        return SRC_LOC();

    log_line(klog::level::INFO, "[e1000e] quiesce: begin\n");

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
    log_line(klog::level::INFO, "[e1000e] quiesce: ok\n");
    return 0;
}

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

    // 写段门禁（H0 D1 / H1）：定位已完成、映射已建立，但**在 quiesce() 写任何
    // 硬件之前**必须确认家族。判断只有一处：`profile_`（identify() 里由
    // `profile_for()` 解析）。I219 等 PCH 设备停在 located：`e1000e phy` /
    // `e1000e regs` 能读（只读诊断），但不会进入 quiesce()（那会写
    // TCTL/RCTL/环寄存器）。不认识的 ID 同样在这里拒绝。
    if (vendor_id_ != 0x8086u || profile_ == nullptr) {
        phase_ = phase_t::located;
        return SRC_LOC();
    }

    // 门禁通过后才允许 DMA：置 Memory|BusMaster（RMW，不覆盖其它位）。
    // 这一段**每次 probe 都执行**——对象可能是先跑过 `e1000e phy` 的
    // located 实例，那时 locate() 只置了 MEM。
    // 顺序注意：pcie_type0::probe() 内部会临时清掉 MEM/BM 再恢复，所以
    // 本段必须放在 identify()/locate() 之后，避免刚置的 BM 被探测覆盖掉。
    const uint16_t cmd = pcie_cfg::read16(bdf_, kOffCommand);
    const uint16_t want = static_cast<uint16_t>(cmd | kCmdMemory | kCmdBusMaster);
    if (want != cmd) {
        if (!pcie_cfg::write16(bdf_, kOffCommand, want)) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
        if ((pcie_cfg::read16(bdf_, kOffCommand) & want) != want) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    if (quiesce() != 0) {
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // H1 PHY 段：prepare → reset → ID → power-up → copper_setup → link 观测。
    // 任一步失败都在这里停住（phase=failed），**不会**继续开 TCTL.EN：
    // 「PHY 没就绪却 TCTL 开着」正是门禁要防的半上线状态（计划 §3.1）。
    if (phy_bringup() != 0) {
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // MAC 地址：全芯片复位会把 RAR0 清零，所以复位之后必须自己把地址写回来。
    // 非致命（保留固件值也是可用状态），失败只记 WARNING。
    if (rx_addrs_setup() != 0)
        log_line(klog::level::WARNING,
                 "[e1000e] mac: RAR0 write/verify failed (keep firmware value)\n");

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
// offline — → quiesced：停中断 / 停 TX / 释放环，保留 BAR 映射
// ════════════════════════════════════════════════════════════════


loc_code_t e1000e_device_v1_t::offline()
{
    if (regs_ == nullptr)
        return 0;                        // 从未 locate：本来就是离线

    // located = 只读定位过，从未被本对象接管（典型：I219 在 probe 门禁处
    // 被拒、`e1000e phy` 只读挂载已卸载）。这里**不做任何 MAC 写**：quiesce()
    // 会写 IMC/TCTL/RCTL/环寄存器，那属于「接管」语义，H0 不碰。
    // 保留 BAR 映射，phase 仍是 located，后续 regs/phy 继续可用。
    if (phase_ == phase_t::located)
        return 0;

    // RX 环先拆：它依赖 tx_ready 与 BAR 映射。R0 阶段没有中断要等，
    // R2 接入中断后这里要先摘 RX 的 IMS 位再等 in-flight（草案 §4.3）。
    if (rx_.state == rx_state_t::ready)
        (void)rx_teardown();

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
