/**
 * device_v1_lifecycle.cpp — 设备对象的生命周期：构造 / 定位 / 静默 /
 * online / offline（r8169 设备对象 v1 第一跳）
 *
 * 本跳范围（设计方 2026-12-01 口径）
 * ---------------------------------
 *   **只落生命周期，不碰数据通路（TX）与 ISR。** 所以：
 *     · 本文件实现构造、identify、locate、map_mem_bar、身份门禁、quiesce、
 *       hw_reset、zero_ring_registers、online 编排、offline 编排、站 MAC 观测；
 *     · `phy_bringup()` / `tx_setup()` / `tx_teardown()` / `isr_setup()` /
 *       `isr_teardown()` 仍只有声明，实现留给后续跳。本 TU 单独编成
 *       object 文件可以通过（未解析符号只到链接期才需要），但**尚未接入
 *       CMake** —— 接入时那几个 TU 必须同时到位，否则链接期会显式报未定义，
 *       这正是我们要的“缺一块就停”，不是静默半上线。
 *
 * 跨世界的边界
 * ------------
 *   · MMIO：`pcie_cfg` 读身份 → `pcie_cfg::lookup` 拿 ECAM 页 →
 *     `pcie_type0::probe` 探 BAR 版面 → **第一个 valid && assigned 的内存
 *     BAR** 用 `Kspace_pinterval_alloc_and_map` 开 UC 窗口。
 *     不假定 BAR0：`Config1.MEMMAP=0` 时 BAR0 是 256 B I/O 窗口。
 *   · 时间：`ktime::microsecond_polling` 只用于 < 1 ms 的寄存器时序
 *     （复位首次 100 µs + 100 × 100 µs 轮询）。更长等待（PHY 自协商 /
 *     链路）属于 phy 段，后续跳会用 `kthread_sleep_hres`，**不在本文件**。
 *
 * 为什么复位不暴露成公共方法
 * --------------------------
 *   复位在 `online()` 内发生两次（接管时、PHY 之后、使能之前），中间夹着
 *   PHY bring-up。暴露 `reset()` 会让调用方绕过这个顺序 —— Q7 事故的指纹
 *   正是 `CmdTxEnb` 置早了：门铃被完全忽略、`DescOwn` 永不清。
 *
 * 复位不清环基址（真机已证）
 * --------------------------
 *   `CmdReset` 只停 MAC，不回滚 `TxDescStartAddr/RxDescAddr/CounterAddr`。
 *   因此 `quiesce()` 必须在复位后**显式写 0 并回读**；不能拿“复位后读回 0”
 *   当判据，也不能指望固件/PXE 留下的环自己消失。
 *
 * 身份门禁的位置
 * --------------
 *   `locate()` 只读身份、开 MEM、映射窗口、读 `TxConfig` 取 XID —— 都是
 *   为“看得见”服务；真正的家族门禁在 `online()` 写 `BusMaster`/复位之前。
 *   其它身份停在 `failed`，除了 Command.MEM（映射所需）之外不再写任何
 *   设备状态。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"

#include <cstdarg>

#include "abi/os_error_definitions.h"                 // KURD_t / error_kurd
#include "Scheduler/kthread_abi.h"                    // kthread_sleep_hres
#include "arch/x86_64/PCIe/pcie_type0_bars.h"
#include "ktime.h"                                    // microsecond_polling
#include "log/printk.h"                               // klog::printk / level
#include "log/vprintkv2.h"                            // vprintkv2（栈上格式化）
#include "memory/AddresSpace.h"                       // Kspace_pinterval_alloc_and_map
#include "memory/memory_base.h"                       // KSPACE_RW_UC_ACCESS

namespace {

namespace regs = r8169_abi::regs;
namespace rbits = r8169_abi::bits;
namespace rdev = r8169_abi::device;

// ── 身份门禁（本跳唯一放行：LpVice 上的 RTL8168H）──────────────────
constexpr uint16_t kAcceptedDevice = 0x8168;
constexpr uint32_t kAcceptedXid    = 0x541;
constexpr rdev::mac_version kAcceptedMac = rdev::RTL_GIGA_MAC_VER_46;

// ── 寄存器窗口下限 ────────────────────────────────────────────────
// 本跳用到的最高偏移是 MaxTxPacketSize(0xec)；0x100 是“至少能把标准寄存器
// 区读全”的下限，与老 r8169 kernel_locate 的判据一致。
constexpr uint64_t kMinBarBytes = 0x100;

// ── 内部复位时序（沿用老 controller::hw_reset 的实测预算）──────────
// 置位后先等 100 µs 再开始轮询；100 轮 × 100 µs 上限；超时不重试。
constexpr uint32_t kResetSettleUs       = 100;
constexpr uint32_t kResetPollCount      = 100;
constexpr uint32_t kResetPollIntervalUs = 100;

// ── PCI Status.Capabilities List（bit 4）───────────────────────────
constexpr uint16_t kStatusCapList = 0x0010;

/**
 * 家族门禁：只认 `0x10ec:0x8168` + XID `0x541`（RTL8168H / VER_46）。
 * 参数全部来自只读探测，本函数不碰硬件。
 */
bool gate_accepts(uint16_t vendor, uint16_t device, uint32_t xid,
                  rdev::mac_version mac)
{
    return vendor == rdev::REALTEK_VENDOR_ID &&
           device == kAcceptedDevice &&
           xid == kAcceptedXid &&
           mac == kAcceptedMac;
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// 构造
// ════════════════════════════════════════════════════════════════

r8169_device_v1_t::r8169_device_v1_t(const pcie_cfg::bdf_t& bdf)
    : bdf_(bdf),
      phase_(phase_t::absent),
      vendor_id_(0),
      device_id_(0),
      revision_(0),
      xid_(0),
      mac_version_(rdev::RTL_GIGA_MAC_NONE),
      chip_name_("unknown"),
      fw_name_(nullptr),
      log_sink_{nullptr, nullptr},
      bar_index_(0),
      bar_pa_(0),
      bar_bytes_(0),
      regs_(nullptr),
      bar_map_{},
      bar_mapped_(false),
      bars_{},
      chipcmd_at_probe_(0),
      intrmask_at_probe_(0),
      intrstatus_at_probe_(0),
      txconfig_at_probe_(0),
      tsad_at_probe_lo_(0),
      tsad_at_probe_hi_(0),
      link_state_(link_state_t::unknown),
      link_speed_mbps_(0),
      link_full_duplex_(false),
      mac_{0, 0, 0, 0, 0, 0},
      mac_valid_(false),
      msix_cap_off_(0),
      msix_vectors_(0),
      msix_ctrl_at_probe_(0),
      msix_table_bir_(0),
      msix_table_offset_(0),
      msix_table_pa_(0),
      msix_table_bytes_(0),
      msix_table_va_(nullptr),
      msix_table_map_{},
      msix_table_mapped_(false),
      msix_vector_(0xFF),
      msix_cpu_id_(0),
      msix_x2apic_id_(0),
      intr_mask_armed_(0),
      msix_active_(false),
      isr_inflight_(0)
{
    // `bitmap_base` 没有构造函数：必须显式 enable 才有自指针。
    // TX_complex_t 含 `spinlock_cpp_t`（非 POD），不能 memset —— 逐项置初值。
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

    // stats_t 是纯标量聚合：无多态、无成员函数依赖，可以整块清零。
    __builtin_memset(&stats_, 0, sizeof stats_);

    // RX（D0）同样是纯标量 + POD 环描述；`rx_state_t::off == 0`，整块清零
    // 即得到「环未建立」的合法初值。
    __builtin_memset(&rx_, 0, sizeof rx_);
    __builtin_memset(&rx_stats_, 0, sizeof rx_stats_);
    __builtin_memset(&rx_report_, 0, sizeof rx_report_);
    __builtin_memset(rx_samples_, 0, sizeof rx_samples_);
    rx_sample_count_ = 0;
}

// ════════════════════════════════════════════════════════════════
// 观测
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::station_mac(uint8_t out[6]) const
{
    if (out == nullptr || !mac_valid_)
        return false;
    for (uint32_t i = 0; i < 6; ++i)
        out[i] = mac_[i];
    return true;
}

void r8169_device_v1_t::log_line(uint8_t level, const char* fmt, ...)
{
    char buf[klog::LOG_LINE_MAX];

    // 统一前缀放在实现侧：调用点只写正文，避免每个 TU 各抄一份前缀、
    // 迟早出现三种拼写。
    constexpr char kPrefix[] = "[r8169] ";
    uint32_t used = 0;
    while (kPrefix[used] != '\0' && used + 1u < sizeof buf) {
        buf[used] = kPrefix[used];
        ++used;
    }

    va_list ap;
    va_start(ap, fmt);
    (void)klog::vprintkv2(fmt, ap, buf + used,
                          static_cast<uint32_t>(sizeof buf - used));
    va_end(ap);

    if (log_sink_.print != nullptr)
        log_sink_.print(log_sink_.ud, level, "%s", buf);
    else
        klog::printk(level, "%s", buf);
}

// ════════════════════════════════════════════════════════════════
// PCI 配置空间 / 能力链
// ════════════════════════════════════════════════════════════════

uint8_t r8169_device_v1_t::find_capability(uint8_t cap_id) const
{
    const uint16_t status = pcie_cfg::read16(bdf_, regs::pci_cfg::STATUS);
    if ((status & kStatusCapList) == 0)
        return 0;

    uint8_t ptr = static_cast<uint8_t>(
        pcie_cfg::read8(bdf_, regs::pci_cfg::CAP_PTR) & 0xFCu);
    for (uint32_t hop = 0; ptr != 0 && hop < 48u; ++hop) {
        if (pcie_cfg::read8(bdf_, ptr) == cap_id)
            return ptr;
        ptr = static_cast<uint8_t>(
            pcie_cfg::read8(bdf_, static_cast<uint16_t>(ptr + 1u)) & 0xFCu);
    }
    return 0;
}

// ════════════════════════════════════════════════════════════════
// identify / locate — 只读身份 + 第一个可用内存 BAR
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::identify(pcie_type0::result* bars)
{
    if (bars == nullptr)
        return SRC_LOC();

    vendor_id_ = pcie_cfg::read16(bdf_, regs::pci_cfg::VENDOR_ID);
    if (vendor_id_ == 0xFFFFu)
        return SRC_LOC();                    // 功能不存在

    device_id_ = pcie_cfg::read16(bdf_, regs::pci_cfg::DEVICE_ID);
    revision_  = pcie_cfg::read8(bdf_, regs::pci_cfg::REVISION_ID);

    // ECAM 页（global_container 必须已就绪）。只当临时句柄用，不长期缓存。
    uint64_t cfg_va = 0;
    if (!pcie_cfg::lookup(bdf_, &cfg_va) || cfg_va == 0)
        return SRC_LOC();

    auto* cfg = reinterpret_cast<volatile uint8_t*>(
        static_cast<uintptr_t>(cfg_va));
    if (pcie_type0::probe(cfg, bars) != 0)
        return SRC_LOC();                    // probe 内部已恢复 Command
    return 0;
}

loc_code_t r8169_device_v1_t::map_mem_bar(const pcie_type0::result& bars,
                                          uint8_t idx,
                                          vm_interval* mapped_out,
                                          volatile uint8_t** regs_out)
{
    if (mapped_out == nullptr || regs_out == nullptr || idx >= 6u)
        return SRC_LOC();

    const pcie_type0::bar_probe& b = bars.bars[idx];
    if (!b.valid || !b.assigned || b.size < kMinBarBytes)
        return SRC_LOC();
    if (b.kind != pcie_type0::bar_kind::mem32 &&
        b.kind != pcie_type0::bar_kind::mem64)
        return SRC_LOC();

    const uint64_t pa_lo = b.base & ~0xFFFull;
    const uint64_t delta = b.base - pa_lo;
    const uint64_t npages = (delta + b.size + 0xFFFull) >> 12;

    vm_interval iv = {};
    iv.vpn    = 0;                    // 0 = 内核 VA 分配器选窗
    iv.ppn    = pa_lo >> 12;
    iv.npages = npages;
    iv.access = KSPACE_RW_UC_ACCESS;

    KURD_t kurd{};
    char bar_name[64];
    klog::format_to(bar_name, sizeof(bar_name), "%x:%x:%x.%x_r8169_bar_%u",
                    (unsigned)bdf_.seg, (unsigned)bdf_.bus,
                    (unsigned)bdf_.dev, (unsigned)bdf_.func, (unsigned)idx);
    const vaddr_t vbase = Kspace_pinterval_alloc_and_map(iv, &kurd, bar_name);
    if (vbase == 0 || error_kurd(kurd))
        return SRC_LOC();

    bar_index_ = idx;
    bar_pa_    = b.base;
    bar_bytes_ = b.size;
    *regs_out  = reinterpret_cast<volatile uint8_t*>(
                     static_cast<uintptr_t>(vbase + delta));

    // unmap 必须用分配器实际选定的 vpn，而不是我们传进去的 0。
    vm_interval mapped = {};
    mapped.vpn    = static_cast<uint64_t>(vbase) >> 12;
    mapped.ppn    = pa_lo >> 12;
    mapped.npages = npages;
    mapped.access = KSPACE_RW_UC_ACCESS;
    *mapped_out = mapped;

    bar_map_    = mapped;
    bar_mapped_ = true;
    return 0;
}

loc_code_t r8169_device_v1_t::locate()
{
    pcie_type0::result bars{};
    if (identify(&bars) != 0)
        return SRC_LOC();
    bars_ = bars;

    // Memory 解码：映射 + 读 TxConfig 只需要 MEM。BusMaster 不在这里开 ——
    // 它要等身份门禁通过后由 online() 置起，避免被拒的身份留下开着的 DMA。
    const uint16_t cmd = pcie_cfg::read16(bdf_, regs::pci_cfg::COMMAND);
    const uint16_t want = static_cast<uint16_t>(
        cmd | regs::PCI_COMMAND_MEMORY);
    if (want != cmd) {
        if (!pcie_cfg::write16(bdf_, regs::pci_cfg::COMMAND, want))
            return SRC_LOC();
        if ((pcie_cfg::read16(bdf_, regs::pci_cfg::COMMAND) & want) != want)
            return SRC_LOC();
    }

    // 第一个 valid && assigned 的内存 BAR；不硬编码 BAR0。
    if (bars.first_mem < 0 || bars.first_mem >= 6)
        return SRC_LOC();
    if (map_mem_bar(bars, static_cast<uint8_t>(bars.first_mem),
                    &bar_map_, &regs_) != 0)
        return SRC_LOC();

    // 芯片身份：XID 在 TxConfig 高 16 位（Linux 同源）。
    txconfig_at_probe_ = read_reg(regs::TxConfig);
    xid_ = rdev::xid_from_txconfig(txconfig_at_probe_);
    const rdev::chip_info* chip =
        rdev::get_chip_version(xid_, rdev::gmii_from_pci_device(device_id_));
    if (chip != nullptr) {
        mac_version_ = chip->version;
        chip_name_   = (chip->name != nullptr) ? chip->name : "unknown";
        fw_name_     = chip->fw_name;
    } else {
        // 无法识别也要把“看得见”的部分交出去：门禁会在 online() 里拒绝。
        mac_version_ = rdev::RTL_GIGA_MAC_NONE;
        chip_name_   = "unknown";
        fw_name_     = nullptr;
    }

    // 接管前现场证据：只在 locate 采样一次，quiesce 的两次复位不覆盖，
    // 否则 status 里看不出“上游留下了什么”。
    chipcmd_at_probe_    = read_reg8(regs::ChipCmd);
    intrmask_at_probe_   = read_reg16(regs::IntrMask);
    intrstatus_at_probe_ = read_reg16(regs::IntrStatus);
    tsad_at_probe_lo_    = read_reg(regs::TxDescStartAddrLow);
    tsad_at_probe_hi_    = read_reg(regs::TxDescStartAddrHigh);

    log_line(klog::level::INFO,
             "locate: %04x:%02x:%02x.%x %04x:%04x rev=0x%02x "
             "bar=%u pa=0x%lx size=0x%lx xid=0x%03x chip=%s fw=%s",
             static_cast<unsigned>(bdf_.seg),
             static_cast<unsigned>(bdf_.bus),
             static_cast<unsigned>(bdf_.dev),
             static_cast<unsigned>(bdf_.func),
             static_cast<unsigned>(vendor_id_),
             static_cast<unsigned>(device_id_),
             static_cast<unsigned>(revision_),
             static_cast<unsigned>(bar_index_),
             static_cast<unsigned long>(bar_pa_),
             static_cast<unsigned long>(bar_bytes_),
             static_cast<unsigned>(xid_),
             chip_name_,
             (fw_name_ != nullptr) ? fw_name_ : "(none)");

    phase_ = phase_t::located;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// 内部复位 / 静默
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::hw_reset(uint32_t* polls_used)
{
    if (regs_ == nullptr)
        return SRC_LOC();

    if (polls_used != nullptr)
        *polls_used = 0;

    // 整写 CmdReset：复位的语义就是“全部停下”，不保留 RxEnb/TxEnb。
    write_reg8(regs::ChipCmd, static_cast<uint8_t>(rbits::CmdReset));
    ktime::microsecond_polling(kResetSettleUs);

    uint8_t last = 0;
    uint32_t polls = 0;
    for (uint32_t i = 0; i < kResetPollCount; ++i) {
        last = read_reg8(regs::ChipCmd);
        ++polls;
        if ((last & rbits::CmdReset) == 0) {
            if (polls_used != nullptr)
                *polls_used = polls;
            return 0;
        }
        ktime::microsecond_polling(kResetPollIntervalUs);
    }

    if (polls_used != nullptr)
        *polls_used = polls;

    // 超时不重试：芯片不响应必须暴露成不响应，而不是被“再等等”掩盖。
    log_line(klog::level::ERROR,
             "reset: CmdReset did NOT clear within %u x %u us (last=0x%02x)",
             static_cast<unsigned>(kResetPollCount),
             static_cast<unsigned>(kResetPollIntervalUs),
             static_cast<unsigned>(last));
    return SRC_LOC();
}

loc_code_t r8169_device_v1_t::zero_ring_registers()
{
    if (regs_ == nullptr)
        return SRC_LOC();

    // 三组环基址：TX / RX / tally。复位不清它们（真机已证），必须显式零化。
    const uint32_t ring_regs[6] = {
        regs::TxDescStartAddrLow,  regs::TxDescStartAddrHigh,
        regs::RxDescAddrLow,       regs::RxDescAddrHigh,
        regs::CounterAddrLow,      regs::CounterAddrHigh,
    };
    for (uint32_t off : ring_regs)
        write_reg(off, 0);
    flush_mmio();

    for (uint32_t off : ring_regs) {
        if (read_reg(off) != 0) {
            stats_.quiesce_zero_verified = false;
            log_line(klog::level::ERROR,
                     "quiesce: ring register 0x%03x did not stay 0 (read 0x%08x)",
                     static_cast<unsigned>(off),
                     static_cast<unsigned>(read_reg(off)));
            return SRC_LOC();
        }
    }

    stats_.quiesce_zero_verified = true;
    return 0;
}

loc_code_t r8169_device_v1_t::quiesce(uint32_t* polls_used)
{
    if (regs_ == nullptr)
        return SRC_LOC();

    // ① 关中断并清残留：IntrStatus 是 W1C（写 1 清），读不清。
    write_reg16(regs::IntrMask, 0);
    const uint16_t pending = read_reg16(regs::IntrStatus);
    if (pending != 0)
        write_reg16(regs::IntrStatus, pending);

    // ② 停 MAC（TX/RX 使能一起清）。
    write_reg8(regs::ChipCmd, 0);
    flush_mmio();

    // ③ 内部复位（有界轮询，不重试）。
    if (hw_reset(polls_used) != 0)
        return SRC_LOC();

    // ④ 显式零化环基址并回读。
    if (zero_ring_registers() != 0)
        return SRC_LOC();

    phase_ = phase_t::quiesced;
    return 0;
}

// ════════════════════════════════════════════════════════════════
// hw_init_8168g — B3：Linux `rtl_hw_init_8168g()`（probe 期状态机）
// ════════════════════════════════════════════════════════════════

/**
 * 8168g 系（VER_40..48，含本机的 VER_46）在 probe 阶段必须走一遍的
 * MCU / link-list 握手。Linux 在 `rtl_hw_initialize()` 里、*第一次复位之前*
 * 调用（r8169_main.c:5499-5512）。
 *
 * 少这一步时，MCU 的 `NOW_IS_OOB` 状态与 link-list share FIFO 的 ready
 * 握手都没归位，后续寄存器写入的可见性没有保证。
 *
 * 时序常量照 Linux：`msleep(1)`；`r8168g_wait_ll_share_fifo_ready` 是
 * 100 次 × 42 µs 的轮询（rtl_loop_wait_high(…, 100, 42)）。
 */
loc_code_t r8169_device_v1_t::hw_init_8168g()
{
    if (regs_ == nullptr)
        return SRC_LOC();

    // ① 先打开 RXDV gate（Linux rtl_enable_rxdvgate），再停 TX/RX。
    write_reg(regs::MISC, read_reg(regs::MISC) | rbits::RXDV_GATED_EN);
    write_reg8(regs::ChipCmd,
               static_cast<uint8_t>(read_reg8(regs::ChipCmd) &
                                    static_cast<uint8_t>(
                                        ~(rbits::CmdTxEnb | rbits::CmdRxEnb))));
    flush_mmio();
    kthread_sleep_hres(1000);   // Linux msleep(1)

    // ② 清 MCU.NOW_IS_OOB。
    write_reg8(regs::MCU,
               static_cast<uint8_t>(read_reg8(regs::MCU) & ~rbits::NOW_IS_OOB));

    // ③ 0xe8de 两次握手，每次都要等 link-list share FIFO ready。
    (void)mac_ocp_modify(0xe8de, 1u << 14, 0u);
    for (uint32_t i = 0; i < 100u; ++i) {
        if ((read_reg8(regs::MCU) & rbits::LINK_LIST_RDY) != 0)
            break;
        ktime::microsecond_polling(42);
    }
    (void)mac_ocp_modify(0xe8de, 0u, 1u << 15);
    for (uint32_t i = 0; i < 100u; ++i) {
        if ((read_reg8(regs::MCU) & rbits::LINK_LIST_RDY) != 0)
            break;
        ktime::microsecond_polling(42);
    }

    return 0;
}

// ════════════════════════════════════════════════════════════════
// raise_max_read_req — Linux `pcie_set_readrq(4096)`
// ════════════════════════════════════════════════════════════════

/**
 * 把 PCIe Device Control 的 MaxReadReq 抬到 4096 B。
 *
 * 依据：Linux `rtl_jumbo_config()`（r8169_main.c:2627）尾部
 *   `if (pci_is_pcie(tp->pci_dev) && tp->supports_gmii)
 *        pcie_set_readrq(tp->pci_dev, readrq);`
 * 其中 `readrq` 默认 **4096**，只有 `jumbo && VER_17..26` 才降到 512。
 * 这段在 `if (jumbo)` **之外**，所以 r8169 每次 hw_start 都无条件抬高它，
 * 与 MTU 无关。
 *
 * 为什么对 9K 特别重要：MRRS 是 NIC 的 **DMA 读请求大小**。一帧 9014 B
 * 在 MRRS=512 时要拆 18 个读请求，4096 只要 3 个；1514 B 两种设置几乎
 * 没差。实机测到「9K 亏 21%、1.5K 只亏 7%」的形状与此吻合。
 *
 * 失败不致命：Linux 也忽略 `pcie_set_readrq()` 的返回值。这是性能提示，
 * 不是正确性前提；读回不一致只记 WARNING。
 */
void r8169_device_v1_t::raise_max_read_req()
{
    // PCI_CAP_ID_EXP = 0x10；DevCtl 在能力结构 +0x08（16 位）。
    constexpr uint8_t kPcieCapId = 0x10u;
    constexpr uint16_t kDevCtlOff = 0x08u;
    constexpr uint16_t kMrrsShift = 12u;
    constexpr uint16_t kMrrs4096  = 5u;    // 编码 5 = 4096 B

    const uint8_t cap = find_capability(kPcieCapId);
    if (cap == 0u) {
        log_line(klog::level::WARNING,
                 "pcie: no PCIe capability; skip MaxReadReq raise");
        return;
    }

    const uint16_t off = static_cast<uint16_t>(cap + kDevCtlOff);
    const uint16_t before = pcie_cfg::read16(bdf_, off);
    const uint16_t want = static_cast<uint16_t>(
        (before & ~(0x7u << kMrrsShift)) | (kMrrs4096 << kMrrsShift));

    if (want != before &&
        !pcie_cfg::write16(bdf_, off, want)) {
        log_line(klog::level::WARNING,
                 "pcie: DevCtl write failed (off=0x%02x want=0x%04x)",
                 static_cast<unsigned>(off), static_cast<unsigned>(want));
        return;
    }

    const uint16_t after = pcie_cfg::read16(bdf_, off);
    // MRRS[14:12] 与 MaxPayload[7:5] 的编码都是 128 B << n。
    const uint32_t mrrs_b = 128u << ((after >> kMrrsShift) & 0x7u);
    const uint32_t mps_b  = 128u << ((after >> 5) & 0x7u);
    log_line(klog::level::INFO,
             "pcie: DevCtl 0x%04x -> 0x%04x (MaxReadReq=%lu B, MaxPayload=%lu B)",
             static_cast<unsigned>(before), static_cast<unsigned>(after),
             static_cast<unsigned long>(mrrs_b),
             static_cast<unsigned long>(mps_b));

    if (after != want) {
        log_line(klog::level::WARNING,
                 "pcie: MaxReadReq readback mismatch (want 0x%04x got 0x%04x) "
                 "— DMA 读请求仍按硬件实际值生效",
                 static_cast<unsigned>(want), static_cast<unsigned>(after));
    }
}

// ════════════════════════════════════════════════════════════════
// online — 生命周期编排（本跳只负责“到 quiesced 为止”的硬顺序）
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::online(const r8169_blob_desc* fw)
{
    // 已在 tx_ready：先完整下电再重来，不在运行态上叠第二份环。
    if (phase_ == phase_t::tx_ready) {
        if (offline() != 0) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    // ① 定位（身份 + 第一个可用内存 BAR + XID）。已经映射过就复用。
    if (regs_ == nullptr || phase_ == phase_t::absent) {
        if (locate() != 0) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    // ② 身份门禁：必须在写 BusMaster / 复位之前。其它身份只读诊断可以，
    //    但绝不进入写状态机的路径。
    if (!gate_accepts(vendor_id_, device_id_, xid_, mac_version_)) {
        log_line(klog::level::ERROR,
                 "online: unsupported chip (%04x:%04x xid=0x%03x mac_ver=%u); "
                 "this hop accepts only 10ec:8168 xid=0x541 (RTL8168H)",
                 static_cast<unsigned>(vendor_id_),
                 static_cast<unsigned>(device_id_),
                 static_cast<unsigned>(xid_),
                 static_cast<unsigned>(mac_version_));
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // ③ 固件预检：8168H 的厂商 PHY 补丁不是可选项。放在任何设备写之前，
    //    这样“没给固件”不会留下半接管状态。
    if (fw == nullptr || !fw->valid()) {
        log_line(klog::level::ERROR,
                 "online: firmware blob missing/invalid (name=%s); "
                 "8168H cannot come up without vendor PHY patch",
                 (fw_name_ != nullptr) ? fw_name_ : "(none)");
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // ③' DMA 前提：Memory | BusMaster（RMW，不覆盖其它位）。门禁通过后才置。
    const uint16_t cmd = pcie_cfg::read16(bdf_, regs::pci_cfg::COMMAND);
    const uint16_t want = static_cast<uint16_t>(
        cmd | regs::PCI_COMMAND_MEMORY | regs::PCI_COMMAND_MASTER);
    if (want != cmd) {
        if (!pcie_cfg::write16(bdf_, regs::pci_cfg::COMMAND, want)) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
        if ((pcie_cfg::read16(bdf_, regs::pci_cfg::COMMAND) & want) != want) {
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    // ③''' Linux `pcie_set_readrq(4096)`：DMA 读请求大小。必须在 BusMaster
    //       之后（设备已获准发起 DMA）才能生效；失败只记日志，不停链路。
    raise_max_read_req();

    // ③'' B3：8168g 系 probe 期 MCU/link-list 握手（Linux rtl_hw_initialize，
    //      位置在第一次复位之前）。失败即停，不带着半初始化状态继续。
    if (hw_init_8168g() != 0) {
        log_line(klog::level::ERROR, "online: hw_init_8168g failed");
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // ④ 第一次静默：清掉固件/PXE 可能留下的别人的环。
    uint32_t polls = 0;
    if (quiesce(&polls) != 0) {
        phase_ = phase_t::failed;
        return SRC_LOC();
    }
    stats_.reset_polls_used = polls;
    // ⑤ PHY bring-up（固件播放 + 自协商 + 链路）。实现见后续跳。
    if (phy_bringup(fw) != 0) {
        log_line(klog::level::ERROR, "online: phy bring-up failed");
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // ⑥ 第二次静默：PHY 之后、使能之前（Q7）。
    if (quiesce(&polls) != 0) {
        phase_ = phase_t::failed;
        return SRC_LOC();
    }
    stats_.reset2_polls_used = polls;

    // ⑦ TX 环编程 → tx_ready 的前半。实现见后续跳。
    if (tx_setup() != 0) {
        log_line(klog::level::ERROR, "online: tx_setup failed");
        phase_ = phase_t::failed;
        return SRC_LOC();
    }

    // ⑧ MSI-X only 中断面。失败则把 TX 一起拆掉，不留半上线状态。
    if (isr_setup() != 0) {
        log_line(klog::level::ERROR, "online: isr_setup failed (MSI-X only)");
        phase_ = phase_t::failed;
        isr_teardown();
        tx_teardown();
        return SRC_LOC();
    }

    // ⑨ 先把阶段置 tx_ready：`rx_setup()` 的前置检查依赖它（与 e1000e 的
    //    `probe()` 同序：先置阶段，再 `rx_start()`）。
    phase_ = phase_t::tx_ready;

    // ⑩ RX 常开：建环 → EN 之后才开中断。失败时把 TX/中断面一起拆掉，
    //    不留「只有 TX 的半上线」。
    if (rx_start() != 0) {
        log_line(klog::level::ERROR, "online: rx_start failed");
        phase_ = phase_t::failed;
        isr_teardown();
        tx_teardown();
        return SRC_LOC();
    }

    log_line(klog::level::INFO,
             "online: data plane up (tx + rx) (reset1=%u polls, reset2=%u polls, "
             "zero_verified=%u, mac_ver=%u)",
             static_cast<unsigned>(stats_.reset_polls_used),
             static_cast<unsigned>(stats_.reset2_polls_used),
             stats_.quiesce_zero_verified ? 1u : 0u,
             static_cast<unsigned>(mac_version_));
    return 0;
}

// ════════════════════════════════════════════════════════════════
// offline — 回到 quiesced，保留 BAR 映射与身份
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::offline()
{
    if (regs_ == nullptr) {
        // 从未定位：本来就是离线，没有可拆的状态。
        phase_ = phase_t::absent;
        return 0;
    }

    // located = 只读过身份与 BAR，从未被本对象接管。这里不做任何 MAC 写：
    // quiesce 会写 IntrMask/ChipCmd/环寄存器，那属于“接管”语义。
    if (phase_ == phase_t::located)
        return 0;
    if (phase_ == phase_t::quiesced)
        return 0;                        // 幂等

    // ① RX 先拆（与 e1000e 的 `offline()` 同序）：停 CmdRxEnb → 摘 RX 掩码
    //    → 等 in-flight ISR/DMA → sink quiesce → 拆环。**必须在
    //    isr_teardown 之前**；未建环时幂等返回 0。
    (void)rx_stop();

    // ①' 再断中断：isr_teardown() 内部做 IntrMask=0 → IntrStatus W1C →
    //     表项 Mask → 配置空间 Enable=0；未 active 时应是 no-op。
    isr_teardown();

    if (phase_ == phase_t::tx_ready) {
        // 先离开 tx_ready，再让 tx_teardown 唤醒被放弃的等待者：等待者醒来
        // 必须在锁内看到 quiesced，才能把“被 offline 放弃”判成失败。
        phase_ = phase_t::quiesced;
        tx_teardown();
    } else {
        // phy_ready / failed：没有环，但同样要停 MAC、清中断、零化寄存器。
        write_reg16(regs::IntrMask, 0);
        const uint16_t pending = read_reg16(regs::IntrStatus);
        if (pending != 0)
            write_reg16(regs::IntrStatus, pending);
        write_reg8(regs::ChipCmd, 0);
        flush_mmio();
        if (zero_ring_registers() != 0) {
            // 环基址回读不为 0：不能假装 quiesced。tx_teardown 落地后这里
            // 还要把 TSAD 指向永久全零隔离区再释放原环；本跳没有环可释放。
            phase_ = phase_t::failed;
            return SRC_LOC();
        }
    }

    phase_ = phase_t::quiesced;
    log_line(klog::level::INFO, "offline: quiesced (bar map kept)");
    return 0;
}
