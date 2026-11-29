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
 *   不读 NVM / 不建 RX 环 / 不碰电源管理 / 不碰 TXDCTL / TARC。
 *   复位位在 H1 的 PHY 段里只用于 `CTRL.PHY_RST`（计划 D1：内部复位不受限，
 *   但**不向上暴露 reset 命令**）。
 *
 * H0 只读取证（2026-11-26）在边界上加了两条**只读**通道，其余不变：
 *   · `identify()` 把身份 + BAR 版面从 `locate()` 里拆出来，家族门禁后移到
 *     `probe()` 的写段入口；
 *   · `read_phy_report()` 读 MDIC（addr=1 的 PHY ID/BMCR/BMSR）与 MAC 侧
 *     快照（FWSM/EXTCNF_CTRL/CTRL/CTRL_EXT/STATUS/KMRNCTRLSTA/RAR0/PBA），
 *     没有已映射对象时用「只置 MEM、读完恢复 Command」的临时挂载。
 *
 * H1 复用过桥（2026-11-26）：PHY 不再是「完全不碰」，而是**由家族 profile
 * 驱动的一段固定骨架**（`phy_bringup()`）：
 *   prepare → reset → PHY ID 比对 → power-up → copper_setup → link 观测
 * 家族差异（分页 / 复位时序 / advertise 组合）在 `family_*.cpp` 的
 * `family_ops` 里；本文件不出现任何设备 ID 判断。PHY 段日志走
 * `log_sink_`（kshell 命令输出）或 `klog::printk`（持久环），逐行可 grep。
 * link 状态**只观测**，不是 online 的成败条件。
 *
 * 执行上下文（H2b 实机“无响应”修复，2026-11-26）
 * ----------------------------------------------
 *   `probe()` / PHY 段（含 `observe_link` 的 50 ms 轮询）现在要求**线程上下文
 *   且允许睡眠**（H1.5 的 job worker）：≥ 1 ms 的等待一律 `kthread_sleep`，
 *   忙等只保留 < 1 ms 的短时序。实机上 3 s 的 link 忙等会饿死同 CPU 的 shell /
 *   i8042 LED worker，看起来像死锁。
 *   **panic 路径以后必须走单独入口，不能直接复用本函数**（panic 里不能睡眠）。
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
#include "log/printk.h"                                  // log_line 格式化（vprintkv2）+ 持久环兜底

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace dbits = e1000e_abi::desc::bits;
namespace desc = e1000e_abi::desc;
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

// ── 有界等待（只是上界，不是定时器）──────────────────────────────
constexpr uint64_t kDrainTimeoutUs = 10'000;    // offline：等在飞 DMA 停
constexpr uint64_t kIsrDrainTimeoutUs = 5'000;  // offline：等 in-flight ISR 退出
// H1/H2c：link 观测的有界轮询（真机 autoneg 是秒级，且可能先 10M 再回 1G）。
// H2d：上界 8 s → 20 s。实机证据（2026-11-26 20:27，H2c 镜像）：我们这侧
// 在 ~1.9 s 落 10M，对端 r8169 直到 11 s 后才重新协商到 1G —— 8 s 的等待
// 在 1G 出现之前就退出了，PCH 的 post-link workaround（K1_CLK_REQ 等）
// 从未在 1G 上被应用。20 s 覆盖这段窗口，前端等待是 30 s，够用。
//
// 稳定判据分两种（对端是否支持 1000BASE-T 由 page 0 reg 10 决定）：
//   · 对端支持 1000：只有 speed==1000（full 时还要求 fd）连续 10 次（1 s）
//     才算 stable；10/100 即使稳定也继续等，每次变速仍重新应用 link_up；
//   · 对端确实不支持 1000（读到非 0 且不含 1000 位）：同一 (speed,fd) 连续
//     3 次（300 ms）即 stable；
//   · stat1000 读到 0 或读失败 = **未知**（H2d.1 实机证据 2026-11-26 20:33：
//     10M 时 LPA 位尚未生效，读到 0x0000），继续等、每次 LU=1 重读，
//     期间不判 stable，直到 20 s 上界兜底。
// 超时只记 down/unstable，不是失败（计划 §0.3）。
constexpr uint64_t kLinkPollIntervalUs = 100'000;
constexpr uint64_t kLinkStableTimeoutUs = 20'000'000;
constexpr uint32_t kLinkStableSamples   = 3;
constexpr uint32_t kLinkStable1000Samples = 10;
// link_up 失败后（同一 (speed,fd)）每 1 s 重试一次；随 20 s 上界自然收敛。
constexpr uint64_t kLinkUpRetryUs = 1'000'000;

// MII_STAT1000（reg 10）的 LPA 位（Linux mii.h）：
//   LPA_1000FULL = 0x0800，LPA_1000HALF = 0x0400（0x0400 **不是** full），
//   0x8000 = LPA_1000MSFAIL，0x4000 = LPA_1000MSRES（协商结果，不是能力）。
// 「对端是否支持 1000」= (LPA_1000FULL | LPA_1000HALF) 任一置位。
constexpr uint16_t kStat1000LpaFull = 0x0800;
constexpr uint16_t kStat1000LpaHalf = 0x0400;

/**
 * 对端 1000BASE-T 能力四态。
 *
 * `unknown` 不是「不支持」：MII_STAT1000 的 LPA 位在自协商完成后才有效，
 * 10M 阶段读到 0（实机 2026-11-26 20:33：stat1000=0x0000，而对端 r8169
 * 随后协商到 1G）或读失败都不能据此判定对端没有 1000 能力。未知时继续等，
 * 每次 LU=1 重读，直到看到明确的 1000 位或回退到「读到非 0 且无 1000 位」。
 */
enum class partner_1000_t : uint8_t { unknown, none, half, full };

inline const char* partner_1000_name(partner_1000_t p)
{
    switch (p) {
    case partner_1000_t::full: return "full";
    case partner_1000_t::half: return "half";
    case partner_1000_t::none: return "none";
    default:                   return "unknown";
    }
}

inline partner_1000_t classify_partner_1000(loc_code_t rc, uint16_t stat1000)
{
    if (rc != 0 || stat1000 == 0)
        return partner_1000_t::unknown;
    if ((stat1000 & kStat1000LpaFull) != 0)
        return partner_1000_t::full;
    if ((stat1000 & kStat1000LpaHalf) != 0)
        return partner_1000_t::half;
    return partner_1000_t::none;
}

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

/// RX 侧的读屏障（对应 Linux `dma_rmb()`）。
///
/// x86-64 是 load-load 强序（TSO）：设备用 DMA 写回的 `DD → length → 帧数据`
/// 在硬件层面已经有序，不需要 `lfence`。这里只需要挡住**编译器**把
/// `length` / 数据拷贝提到 `DD` 判定之前（否则会读到上一轮的旧长度）。
/// Linux x86 的 `dma_rmb()` 同样只是一个 `barrier()`。
inline void dma_rmb()
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

// ── PHY 访问常量（MDIC 传输本身在 phy_mdic.cpp）────────────────────
//
// IEEE 802.3 clause 22 寄存器号（Linux e1000e phy.h：MII_BMCR / MII_BMSR /
// MII_PHYSID1 / MII_PHYSID2）。page 0 的 MDIO 地址按家族取：82574 = 1，
// I219（PCH HV）= 2（family_profile::page0_addr）；这里是未知家族的缺省值。
constexpr uint16_t kPhyMdioAddr    = 1;
constexpr uint32_t kMiiBmcr        = 0x00;
constexpr uint32_t kMiiBmsr        = 0x01;
constexpr uint32_t kMiiPhysId1     = 0x02;
constexpr uint32_t kMiiPhysId2     = 0x03;
constexpr uint32_t kMiiAdvertise   = 0x04;     // MII_ADVERTISE（只用于回读日志）
constexpr uint32_t kMiiCtrl1000    = 0x09;     // MII_CTRL1000（只用于回读日志）
constexpr uint32_t kMiiStat1000    = 0x0A;     // MII_STAT1000（对端 1000BASE-T 能力）
constexpr uint16_t kBmsrLstatus    = 0x0004;   // BMSR_LSTATUS（Linux mii.h）
// MII_STAT1000 的 LPA 位定义见文件顶部常量区（kStat1000LpaFull/Half/Mask）。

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
    rx_.next_to_clean = 0;
    rx_.state = rx_state_t::off;
    __builtin_memset(&rx_stats_, 0, sizeof rx_stats_);
    rx_stats_.min_len = ~0u;          // 「还没见过帧」的哨兵
    __builtin_memset(&rx_report_, 0, sizeof rx_report_);
    __builtin_memset(rx_samples_, 0, sizeof rx_samples_);
    rx_sample_count_ = 0;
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
// 只读取证（H0：`e1000e phy` 的数据来源）
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::read_phy_report(phy_report_t* out)
{
    if (out == nullptr)
        return SRC_LOC();
    __builtin_memset(out, 0, sizeof *out);

    // 已有映射（online 走到的 located 及以上）就直接读：那次映射的 Command
    // 是 MEM|BM，属于对象自己的持久状态，不归本次只读流程改。
    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();               // 失败也恢复 Command
            return SRC_LOC();
        }
    }

    // ── MAC 侧：BAR0 直读，不依赖 PHY 是否可达 ──────────────────
    out->fwsm        = read_reg(regs::FWSM);
    out->extcnf_ctrl = read_reg(regs::EXTCNF_CTRL);
    // H2e：PHY 速率的三个 MAC 侧判据（只读）。FEXTNVM.SW_CONFIG_ICH8M
    // 决定 sw_lcd/oem_bits 是不是空操作；EXTCNF_SIZE 决定 NVM 扩展配置区
    // 有没有内容；PHY_CTRL 是 oem_bits_config 的输入（GBE_DISABLE/LPLU）。
    out->extcnf_size = read_reg(regs::EXTCNF_SIZE);
    out->fextnvm     = read_reg(regs::FEXTNVM);
    out->phy_ctrl    = read_reg(regs::PHY_CTRL);
    out->ctrl        = read_reg(regs::CTRL);
    out->ctrl_ext    = read_reg(regs::CTRL_EXT);
    out->status      = read_reg(regs::STATUS);
    out->kmrnctrlsta = read_reg(regs::KMRNCTRLSTA);
    out->pba         = read_reg(regs::PBA);

    // RAR0：RAL0 是 MAC[0..3]（小端），RAH0 低 16 位是 MAC[4..5]。
    // 真机 I219 的硬件预载值就是线上 src 的权威来源（H3 直接用它）。
    const uint32_t ral = read_reg(regs::RAL(0));
    const uint32_t rah = read_reg(regs::RAH(0));
    out->rar[0] = static_cast<uint8_t>(ral);
    out->rar[1] = static_cast<uint8_t>(ral >> 8);
    out->rar[2] = static_cast<uint8_t>(ral >> 16);
    out->rar[3] = static_cast<uint8_t>(ral >> 24);
    out->rar[4] = static_cast<uint8_t>(rah);
    out->rar[5] = static_cast<uint8_t>(rah >> 8);

    // ── PHY 侧：page 0 的 MDIO 地址来自家族 profile（H2a）────────
    // 82574 是 addr 1；I219（PCH HV）是 addr 2（Linux
    // `e1000_get_phy_addr_for_hv_page`）。这里仍然直接调 `mdic_read`，
    // 保留 ready/error/echo 的逐项诊断（不经 ops.read_reg，避免把
    // 家族错误折叠成一个布尔）。
    // H1：走 phy_mdic.cpp 的共用传输（只置 MDIC 命令寄存器，不选页，
    // page 字段传 page_unknown 也不影响，因为这里直接调 mdic_read）。
    e1000e_phy::phy_ctx mdic_ctx{};
    mdic_ctx.regs = regs_;
    mdic_ctx.addr = (profile_ != nullptr) ? profile_->page0_addr : kPhyMdioAddr;
    mdic_ctx.page = e1000e_phy::page_unknown;

    // `e1000e phy` 的 expect 文案跟家族表走；未知家族保留 H0 的默认值。
    out->expect_id = (profile_ != nullptr && profile_->phy_ids[0] != 0)
                         ? profile_->phy_ids[0]
                         : 0x015400A0u;

    e1000e_phy::mdic_detail d1{};
    e1000e_phy::mdic_detail d2{};
    uint16_t id1 = 0;
    uint16_t id2 = 0;
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiPhysId1, &id1, &d1);
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiPhysId2, &id2, &d2);

    out->mdic_ready   = d1.ready && d2.ready;
    out->mdic_error   = d1.error || d2.error;
    out->mdic_echo_ok = d1.echo_ok && d2.echo_ok;
    // Linux e1000e_get_phy_id：PHY_ID1（reg 2）是高 16 位，PHY_ID2（reg 3）
    // 是低 16 位（低 4 位是 revision，id 里保留原样，和 Linux 打印口径一致）。
    out->phy_id       = (static_cast<uint32_t>(id1) << 16) | id2;
    out->id_ok        = out->mdic_ready && !out->mdic_error && out->mdic_echo_ok;

    // ID 失败也继续读 BMCR/BMSR：读不到就是 0，报告里能看出「PHY 不可达」
    // 而 MAC 侧快照仍然完整（H2 从这里判断是 SMBus/ULP 还是别的）。
    uint16_t bmcr = 0;
    uint16_t bmsr = 0;
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiBmcr, &bmcr, nullptr);
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiBmsr, &bmsr, nullptr);
    out->bmcr = bmcr;
    out->bmsr = bmsr;

    if (temporary)
        detach_readonly();

    return out->id_ok ? 0 : SRC_LOC();
}

// ════════════════════════════════════════════════════════════════
// PHY 分页读 / 写（H1：`e1000e phyrd` / `e1000e phywr` 的底座）
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::phy_read(uint32_t page, uint32_t reg, uint16_t* out)
{
    if (out == nullptr || profile_ == nullptr || profile_->ops == nullptr ||
        profile_->ops->read_reg == nullptr)
        return SRC_LOC();

    // 与 read_phy_report 同一条临时挂载规则：没有窗口时只置 Command.MEM，
    // 访问完恢复原值（H1 不上真机，但这条承诺从 H0 延续下来）。
    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();
            return SRC_LOC();
        }
    }

    phyacc::phy_ctx ctx{};
    ctx.regs = regs_;
    ctx.addr = kPhyMdioAddr;
    ctx.page = phyacc::page_unknown;   // 页未知 → 第一次访问先写页选择

    const loc_code_t rc = profile_->ops->read_reg(ctx, page, reg, out);

    if (temporary)
        detach_readonly();
    return rc;
}

loc_code_t e1000e_device_v1_t::phy_write(uint32_t page, uint32_t reg, uint16_t value)
{
    if (profile_ == nullptr || profile_->ops == nullptr ||
        profile_->ops->write_reg == nullptr)
        return SRC_LOC();

    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();
            return SRC_LOC();
        }
    }

    phyacc::phy_ctx ctx{};
    ctx.regs = regs_;
    ctx.addr = kPhyMdioAddr;
    ctx.page = phyacc::page_unknown;

    const loc_code_t rc = profile_->ops->write_reg(ctx, page, reg, value);

    if (temporary)
        detach_readonly();
    return rc;
}

// ════════════════════════════════════════════════════════════════
// PHY 段（H1：quiesced → phy_ready）
// ════════════════════════════════════════════════════════════════

/**
 * PHY 段日志。格式串只在这里过一次 `vprintkv2`，然后：
 *   · 有 sink（kshell）→ `sink.print(ud, level, "%s", body)`：进命令输出切片，
 *     逐行上串口 —— TCG 没有日志卷也能看到证据；
 *   · 没有 sink → `klog::printk(level, "%s", body)`：落持久环（实机 log flush 用）。
 * 两条路径的正文完全一致，前缀 `[e1000e] ` 由调用点的格式串提供。
 */
void e1000e_device_v1_t::log_line(uint8_t level, const char* fmt, ...)
{
    if (fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    va_end(ap);

    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= static_cast<uint32_t>(sizeof(body)))
        n = static_cast<uint32_t>(sizeof(body)) - 1u;
    body[n] = '\0';

    if (log_sink_.print != nullptr)
        log_sink_.print(log_sink_.ud, level, "%s", body);
    else
        klog::printk(static_cast<klog::level_t>(level), "%s", body);
}

/**
 * 顺序照计划 §3 H1：
 *   prepare → reset → PHY ID 比对 → power-up → copper_setup → link 观测
 * 家族差异全部在 `profile_->ops`；这里没有任何设备 ID 判断。
 * 失败即返回，由 probe() 统一置 `failed`；日志按步一行，能定位到具体步骤。
 */
loc_code_t e1000e_device_v1_t::phy_bringup()
{
    if (regs_ == nullptr || profile_ == nullptr || profile_->ops == nullptr)
        return SRC_LOC();

    const phyacc::family_ops& ops = *profile_->ops;
    if (ops.read_reg == nullptr || ops.write_reg == nullptr ||
        ops.prepare == nullptr || ops.reset == nullptr ||
        ops.copper_setup == nullptr)
        return SRC_LOC();

    phyacc::phy_ctx ctx{};
    ctx.regs = regs_;
    ctx.addr = kPhyMdioAddr;
    ctx.page = phyacc::page_unknown;   // 不继承固件留下的页号

    // ① 家族准备（82574：空。PCH 在 H2 放 gate/ULP/SMBus/LANPHYPC/K1）
    log_line(klog::level::INFO, "[e1000e] phy: prepare begin\n");
    if (ops.prepare(ctx) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: prepare failed\n");
        return SRC_LOC();
    }
    log_line(klog::level::INFO, "[e1000e] phy: prepare ok\n");

    // ② PHY 复位（82574：CTRL.PHY_RST 脉冲 + reset_delay_us）
    log_line(klog::level::INFO, "[e1000e] phy: reset begin\n");
    if (ops.reset(ctx) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: reset failed\n");
        return SRC_LOC();
    }
    log_line(klog::level::INFO, "[e1000e] phy: reset ok\n");

    // ③ PHY ID 必须命中 profile 的型号表：读不到/型号不符都不继续。
    log_line(klog::level::INFO, "[e1000e] phy: id begin\n");
    uint32_t id = 0;
    if (phyacc::phy_read_id(ctx, ops, &id) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: id read failed\n");
        return SRC_LOC();
    }
    phy_id_ = id;
    const bool id_ok = phyacc::phy_id_matches(*profile_, id);
    log_line(id_ok ? klog::level::INFO : klog::level::ERROR,
             "[e1000e] phy: id=0x%08x rev=0x%x (expect %s)\n",
             (unsigned)id, (unsigned)(id & 0xFu), id_ok ? "ok" : "mismatch");
    if (!id_ok)
        return SRC_LOC();

    // ④ 上电：只清 BMCR.PDOWN（计划 D3），回读确认。
    log_line(klog::level::INFO, "[e1000e] phy: power-up begin\n");
    if (phyacc::phy_power_up(ctx, ops) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: power-up failed\n");
        return SRC_LOC();
    }
    uint16_t bmcr = 0;
    (void)ops.read_reg(ctx, 0, kMiiBmcr, &bmcr);
    log_line(klog::level::INFO, "[e1000e] phy: power-up ok bmcr=0x%04x\n",
             (unsigned)bmcr);

    // ⑤ 铜缆物理层 + 自协商（advertise 的寄存器组合归家族实现）。
    log_line(klog::level::INFO, "[e1000e] phy: copper begin\n");
    if (ops.copper_setup(ctx) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: copper_setup failed\n");
        return SRC_LOC();
    }
    uint16_t adv = 0;
    uint16_t ctrl1000 = 0;
    if (ops.read_reg(ctx, 0, kMiiAdvertise, &adv) == 0 &&
        ops.read_reg(ctx, 0, kMiiCtrl1000, &ctrl1000) == 0) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: autoneg started advertise=0x%04x ctrl1000=0x%04x\n",
                 (unsigned)adv, (unsigned)ctrl1000);
    } else {
        log_line(klog::level::INFO, "[e1000e] phy: autoneg started\n");
    }

    // ⑥ H4：巨帧家族 workaround（PCH 必做；82574 的 jumbo 是 nullptr）。
    // Linux 在 `e1000e_reset` 的 `e1000_setup_rctl` 里调用
    // `e1000_lv_jumbo_workaround_ich8lan(hw, mtu > 1500)`，位置在
    // `setup_link` 之后、链路检查之前。这里同样放在 observe_link 之前：
    // 该 workaround 会短暂关/开 PHY Rx 路径，若放到链路稳定之后，任何
    // 由此引起的掉链都不会再被 link_up 重新应用。我们的 MTU 是编译期
    // 默认 9000，所以恒走 enable 分支；失败只告警（Linux 同）。
    if (mtu_bytes > 1500 && ops.jumbo != nullptr) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: jumbo begin (mtu=%u max_frame=%u)\n",
                 (unsigned)mtu_bytes, (unsigned)max_frame_bytes);
        if (ops.jumbo(ctx) != 0)
            log_line(klog::level::WARNING,
                     "[e1000e] phy: jumbo workaround warn\n");
        else
            log_line(klog::level::INFO, "[e1000e] phy: jumbo ok\n");
    }

    // ⑦ 链路只观测，**不作为成败**（计划 §0.3）：observe_link 内部做
    // 100 ms × 20 s 的有界轮询，等 autoneg 落定（或超时记 down）。
    observe_link(ctx);

    phase_ = phase_t::phy_ready;
    return 0;
}

void e1000e_device_v1_t::observe_link(e1000e_phy::phy_ctx& ctx)
{
    link_state_ = link_state_t::unknown;
    link_speed_ = 0;
    link_fd_    = false;

    if (profile_ == nullptr || profile_->ops == nullptr ||
        profile_->ops->read_reg == nullptr)
        return;

    // H2c：真机 autoneg 可能先落 10M，几秒后再回 1G（对端 r8169 日志可见
    // 10M/1G 反复 Down/Up）。只看第一次 up 会把 10M 当成最终结果，并且漏掉
    // PCH 的 post-link workaround。H2d 进一步确认：对端重新协商到 1G 可以
    // 晚到 11 s。这里改成「有界稳定等待」：
    //   · 每 100 ms 采样 BMSR（连读两次）+ STATUS(LU/SPEED/FD)；
    //   · 上界 20 s，跨过 10M→1G 重新协商窗口；
    //   · 每次 up 且 (speed,fd) 与上次应用不同，就调 ops->link_up；
    //   · 对端支持 1000 时，只有 1000（full 还要求 fd）连续 10 次才算
    //     stable；对端确实不支持 1000 时同一 (speed,fd) 连续 3 次即 stable；
    //     对端能力未知（stat1000=0 / 读失败）则一直等；
    //   · 中途 down 继续等，不算失败。link 仍不是 online 的成败条件。
    log_line(klog::level::INFO, "[e1000e] phy: link poll begin\n");
    const phyacc::family_ops& ops = *profile_->ops;
    const uint64_t start_us = ktime::get_microsecond_stamp();
    uint64_t waited_us = 0;

    // 对端 1000BASE-T 能力：page 0 reg 10 的 LPA 位是**对端通告**的镜像
    // （本侧 advertise 在 copper_setup 里已写）。LPA 在自协商完成后才有效，
    // 所以这里只是「开场快照」，每次 LU=1 的采样都会刷新（见循环内）：
    // 读到 0 / 读失败 = unknown（继续等），出现 1000 位 = full/half，
    // 只有读到**非 0 且无 1000 位**才判定对端确实不支持 1000。
    uint16_t stat1000 = 0;
    loc_code_t last_stat1000_rc = ops.read_reg(ctx, 0, kMiiStat1000, &stat1000);
    partner_1000_t partner = classify_partner_1000(last_stat1000_rc, stat1000);
    if (last_stat1000_rc != 0)
        log_line(klog::level::WARNING,
                 "[e1000e] phy: partner 1000 read failed rc=%d "
                 "(stat1000=0x%04x) -> unknown\n",
                 (int)last_stat1000_rc, (unsigned)stat1000);
    log_line(klog::level::INFO,
             "[e1000e] phy: partner 1000=%s (stat1000=0x%04x rc=%d)\n",
             partner_1000_name(partner), (unsigned)stat1000,
             (int)last_stat1000_rc);

    uint16_t bmsr = 0;
    uint32_t status = 0;
    bool up = false;
    bool stable = false;
    uint32_t samples = 0;
    uint32_t observed_speed = 0;
    bool observed_fd = false;

    // 上一次成功「应用 workaround」的 (speed,fd)。down 后清掉，重新 up 时
    // 重新应用（掉链期间硬件可能改过 K1/PLL 相关状态）。
    bool have_applied = false;
    uint32_t applied_speed = 0;
    bool applied_fd = false;
    bool applied_ok = false;        // 该 (speed,fd) 上的 link_up 是否成功
    uint64_t last_link_up_us = 0;   // 上一次调用 link_up 的时刻（重试用）
    uint32_t stable_run = 0;

    for (;;) {
        // BMSR.LSTATUS 是「link 掉过就锁低」的位：连读两次取第二次
        // （Linux 的 read-once-then-check 同形）。读不到就记 unknown，不猜。
        uint16_t bmsr_first = 0;
        uint16_t bmsr_now = 0;
        if (ops.read_reg(ctx, 0, kMiiBmsr, &bmsr_first) != 0 ||
            ops.read_reg(ctx, 0, kMiiBmsr, &bmsr_now) != 0) {
            log_line(klog::level::WARNING,
                     "[e1000e] phy: link state=unknown (bmsr read failed)\n");
            return;
        }
        bmsr = bmsr_now;
        status = read_reg(regs::STATUS);
        ++samples;

        const bool lu = (status & cbits::status::LU) != 0;
        const bool lstatus = (bmsr & kBmsrLstatus) != 0;
        up = lu || lstatus;

        uint32_t speed = 0;
        bool fd = false;
        if (lu) {
            switch (status & cbits::status::SPEED_MASK) {
            case cbits::status::SPEED_1000: speed = 1000; break;
            case cbits::status::SPEED_100:  speed = 100;  break;
            case cbits::status::SPEED_10:   speed = 10;   break;
            default:                        speed = 0;    break;
            }
            fd = (status & cbits::status::FD) != 0;

            // LPA 只在自协商完成后有效：每次 LU=1 都刷新对端 1000 能力。
            // 读失败按 unknown 处理（打一行 WARNING，不静默当 0），但不把
            // 已经确认过的 full/half 降级——一次 MDIC 抖动不算「对端降级」。
            uint16_t stat1000_now = 0;
            const loc_code_t rc_now =
                ops.read_reg(ctx, 0, kMiiStat1000, &stat1000_now);
            const partner_1000_t now_state =
                classify_partner_1000(rc_now, stat1000_now);
            const bool confirmed_1000 =
                (partner == partner_1000_t::full || partner == partner_1000_t::half);
            if (rc_now != 0) {
                if (rc_now != last_stat1000_rc)
                    log_line(klog::level::WARNING,
                             "[e1000e] phy: partner 1000 read failed rc=%d "
                             "(stat1000=0x%04x) -> unknown\n",
                             (int)rc_now, (unsigned)stat1000_now);
                if (!confirmed_1000)
                    partner = partner_1000_t::unknown;
            } else if (now_state == partner_1000_t::full ||
                       now_state == partner_1000_t::half) {
                if (now_state != partner) {
                    partner = now_state;
                    log_line(klog::level::INFO,
                             "[e1000e] phy: partner 1000=%s (stat1000=0x%04x rc=0)\n",
                             partner_1000_name(partner), (unsigned)stat1000_now);
                }
            } else if (now_state == partner_1000_t::none) {
                // 明确读到「非 0 且无 1000 位」才算不支持；已确认过的
                // full/half 不因后来的 0 或异常值被降级。
                if (!confirmed_1000) {
                    if (partner != partner_1000_t::none) {
                        partner = partner_1000_t::none;
                        log_line(klog::level::INFO,
                                 "[e1000e] phy: partner 1000=none (stat1000=0x%04x rc=0)\n",
                                 (unsigned)stat1000_now);
                    }
                }
            } else {
                // stat1000 == 0：LPA 尚未生效，保持/回落到 unknown（继续等）。
                if (!confirmed_1000 && partner != partner_1000_t::unknown) {
                    partner = partner_1000_t::unknown;
                    log_line(klog::level::INFO,
                             "[e1000e] phy: partner 1000=unknown (stat1000=0x0000 rc=0)\n");
                }
            }
            stat1000 = stat1000_now;
            last_stat1000_rc = rc_now;
        }

        if (!up) {
            // 中途 down：继续等；下次 up 重新应用 workaround。
            stable_run = 0;
            have_applied = false;
            applied_ok = false;
        } else if (lu) {
            const uint64_t now_us = ktime::get_microsecond_stamp();
            const bool pair_changed =
                !have_applied || speed != applied_speed || fd != applied_fd;
            // 同一 (speed,fd) 上 link_up 失败过 → 每 1 s 再试一次；上界
            // 20 s 自然收敛，不会无限重试。
            const bool retry_due = !pair_changed && !applied_ok &&
                                   (now_us - last_link_up_us) >= kLinkUpRetryUs;
            if (pair_changed || retry_due) {
                if (ops.link_up != nullptr) {
                    const loc_code_t rc = ops.link_up(ctx, speed, fd);
                    applied_ok = (rc == 0);
                    if (rc != 0)
                        log_line(klog::level::WARNING,
                                 "[e1000e] phy: link-up workaround warn "
                                 "speed=%u fd=%u\n",
                                 (unsigned)speed, fd ? 1u : 0u);
                    else
                        log_line(klog::level::INFO,
                                 "[e1000e] phy: link-up workaround applied "
                                 "speed=%u fd=%u\n",
                                 (unsigned)speed, fd ? 1u : 0u);
                } else {
                    applied_ok = true;   // 家族没有 post-link workaround
                }
                last_link_up_us = now_us;
                if (pair_changed) {
                    applied_speed = speed;
                    applied_fd = fd;
                    have_applied = true;
                    stable_run = 1;
                } else {
                    ++stable_run;
                }
            } else {
                ++stable_run;
            }
        } else {
            // BMSR 报 up 但 MAC 还没给 LU：速度不可信，不计入稳定样本，
            // 也不调 link_up（LU=0 时 speed 只是解码 0）。
            stable_run = 0;
        }

        observed_speed = speed;
        observed_fd = fd;

        waited_us = ktime::get_microsecond_stamp() - start_us;
        const bool prefer_1000 =
            (partner == partner_1000_t::full || partner == partner_1000_t::half);
        const uint32_t need_samples =
            (partner == partner_1000_t::none) ? kLinkStableSamples
                                              : kLinkStable1000Samples;
        if (up && lu && stable_run >= need_samples) {
            if (prefer_1000) {
                // full 要求 fd；只看到 half 的对端不可能与我们协商 full，
                // 这时接受「speed==1000」（本侧只 advertise 1000 full）。
                const bool got_1000 =
                    (speed == 1000) && (fd || partner == partner_1000_t::half);
                if (got_1000) {
                    stable = true;
                    break;
                }
                // 对端支持 1000 而我们还在 10/100：即使同速已经稳定也继续
                // 等（对端可能几秒后才回 1G）。清零样本，1G 出现后重新数。
                stable_run = 0;
            } else if (partner == partner_1000_t::none) {
                stable = true;
                break;
            } else {
                // unknown：LPA 还没生效（或读失败），不判 stable，继续等，
                // 由 20 s 上界兜底。
                stable_run = 0;
            }
        }
        if (waited_us >= kLinkStableTimeoutUs)
            break;

        kthread_sleep(kLinkPollIntervalUs);   // 100 ms：睡眠，不忙等
    }

    link_state_ = up ? link_state_t::up : link_state_t::down;
    link_speed_ = observed_speed;
    link_fd_    = observed_fd;

    const unsigned long waited_ms = (unsigned long)(waited_us / 1000u);
    const char* const partner_tag = partner_1000_name(partner);
    if (link_speed_ == 0) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: link state=%s speed=unknown fd=%u waited_ms=%lu "
                 "partner1000=%s (bmsr=0x%04x status=0x%08x)\n",
                 up ? "up" : "down",
                 link_fd_ ? 1u : 0u, waited_ms, partner_tag,
                 (unsigned)bmsr, (unsigned)status);
    } else {
        log_line(klog::level::INFO,
                 "[e1000e] phy: link state=%s speed=%u fd=%u waited_ms=%lu "
                 "partner1000=%s (bmsr=0x%04x status=0x%08x)\n",
                 up ? "up" : "down",
                 (unsigned)link_speed_, link_fd_ ? 1u : 0u, waited_ms,
                 partner_tag, (unsigned)bmsr, (unsigned)status);
    }
    log_line(klog::level::INFO,
             "[e1000e] link: stable=%s samples=%u waited_ms=%lu partner1000=%s\n",
             stable ? "yes" : "no", (unsigned)samples, waited_ms, partner_tag);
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

    // ③ TIPG 初始化归家族（H3）：`IPGT` 是运行期参数、`IPGR1/IPGR2` 是厂商
    //    缺省值，两件事不能混在一个整写里。
    //    · 82574：这份代码路径没有链接速率维护者，写 82543 缺省（行为不变）；
    //    · PCH（I219）：`IPGT` 只由 `link_up` 按速率读-改-写
    //      （Linux `e1000_configure_tx` 根本不写 TIPG；`ich8lan.c:1560` 掩
    //      `E1000_TIPG_IPGT_MASK`），整写会把实机 NVM 的 `IPGR2=9` 改成 6。
    //    共用层不出现 `if (pch)`：差异压进 profile 的这个可选 op。
    if (profile_->ops->tx_tipg_init != nullptr)
        profile_->ops->tx_tipg_init(regs_);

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

    // H3：缓存站地址（RAR0）。hello 每轮组帧都要 src，没必要逐轮走 MMIO；
    // RAL0 是 MAC[0..3]（小端），RAH0 低 16 位是 MAC[4..5]，与
    // read_phy_report 同一解包口径。环已建立，RAR0 不会再被本驱动改。
    const uint32_t ral = read_reg(regs::RAL(0));
    const uint32_t rah = read_reg(regs::RAH(0));
    mac_[0] = static_cast<uint8_t>(ral);
    mac_[1] = static_cast<uint8_t>(ral >> 8);
    mac_[2] = static_cast<uint8_t>(ral >> 16);
    mac_[3] = static_cast<uint8_t>(ral >> 24);
    mac_[4] = static_cast<uint8_t>(rah);
    mac_[5] = static_cast<uint8_t>(rah >> 8);
    mac_valid_ = true;
    return 0;
}

bool e1000e_device_v1_t::station_mac(uint8_t out[6]) const
{
    if (out == nullptr || !mac_valid_)
        return false;
    for (uint32_t i = 0; i < 6; ++i)
        out[i] = mac_[i];
    return true;
}

// ════════════════════════════════════════════════════════════════
// RX（R0：纯轮询取证）— 建环 / 排空 / 拆环
//
// 这一段的**唯一目标**是回答一个问题：`RCTL.BSEX=1 + SZ_16384` 在这块
// 硬件上是否真能把 9014 B 的整帧收进单个描述符（草案 §9.1 的 D0）。
// 因此刻意不接中断、不建槽环、不解析 EtherType；判据全部落在
// `rx_report_t` 的回读值上，而不是「配了就应该生效」。
// ════════════════════════════════════════════════════════════════

e1000e_device_v1_t::rx_hw_stats_t e1000e_device_v1_t::read_rx_hw_stats() const
{
    // 全是 `R/clr` 寄存器：读不清零，只能靠前后两读做差（草案 §5.4）。
    rx_hw_stats_t s{};
    s.gprc    = read_reg(regs::GPRC);
    s.mpc     = read_reg(regs::MPC);
    s.rnbc    = read_reg(regs::RNBC);
    s.crcerrs = read_reg(regs::CRCERRS);
    s.ruc     = read_reg(regs::RUC);
    s.roc     = read_reg(regs::ROC);
    s.fcruc   = read_reg(regs::FCRUC);
    return s;
}

loc_code_t e1000e_device_v1_t::rx_setup()
{
    if (regs_ == nullptr || phase_ != phase_t::tx_ready)
        return SRC_LOC();
    if (rx_.state == rx_state_t::ready)
        return 0;                       // 幂等：同一轮重复 arm 不算失败

    const uint64_t ring_bytes = uint64_t(rx_desc_count) * sizeof(desc::rx_extended);
    const uint64_t buf_bytes  = uint64_t(rx_desc_count) * uint64_t(rx_buffer_bytes);

    // 4 MiB 一次拿（order 11）。实机内存富裕（H4 的 2.2 MiB burst 块已证），
    // 分配失败按**测试失败**上报，不允许悄悄换成小环（草案 §2.2）。
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;             // RDBAL 要求 16 B 对齐，页对齐是充分条件

    KURD_t kurd{};
    const phyaddr_t ring_pa = FreePagesAllocator::alloc(
        ring_bytes, params, page_state_t::kernel_pinned, kurd);
    if (ring_pa == 0 || ring_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd))
        return SRC_LOC();

    kurd = KURD_t{};
    const phyaddr_t buf_pa = FreePagesAllocator::alloc(
        buf_bytes, params, page_state_t::kernel_pinned, kurd);
    if (buf_pa == 0 || buf_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        return SRC_LOC();
    }

    auto* ring = reinterpret_cast<desc::rx_extended*>(
        static_cast<uintptr_t>(PHYACC_VA(ring_pa)));
    uint8_t* buf_va = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(buf_pa)));

    // 两块都是**字节区**（DMA 描述符环 / DMA 缓冲），不是对象：允许整片清零。
    __builtin_memset(static_cast<void*>(ring), 0, ring_bytes);
    __builtin_memset(static_cast<void*>(buf_va), 0, buf_bytes);

    rx_.ring_pa       = ring_pa;
    rx_.ring          = ring;
    rx_.buf_pa        = buf_pa;
    rx_.buf_va        = buf_va;
    rx_.next_to_clean = 0;

    // 描述符只写读方向字段。`buffer_addr` 在测试期内恒定：拷贝模型里
    // 收包方把帧拷出去后立刻交还描述符，地址永远不需要重填（草案 §2.1）。
    for (uint16_t i = 0; i < rx_desc_count; ++i) {
        ring[i].read.buffer_addr =
            buf_pa + uint64_t(i) * uint64_t(rx_buffer_bytes);
        ring[i].read.reserved = 0;
    }

    // 计数/取样按「本次 arm→disarm 一个周期」重置（草案 §5.3）。
    __builtin_memset(&rx_stats_, 0, sizeof rx_stats_);
    rx_stats_.min_len = ~0u;
    __builtin_memset(rx_samples_, 0, sizeof rx_samples_);
    rx_sample_count_ = 0;

    // ── RCTL：读-改-写，只覆盖本功能负责的位 ─────────────────────
    //
    // 目标值（草案 §1.1）：EN / LPE / BSEX+SZ_16384 / BAM / SECRC / RDMTS_HALF；
    // UPE/MPE/SBP/DPF/PMCF/VFE/CFIEN/DTYP_PS 一律 0。
    // `VFE=0` 意味着 VLAN tag 留在帧内，分类器自己做偏移（§5.2）。
    rx_report_.rctl_before = read_reg(regs::RCTL);

    uint32_t rctl = rx_report_.rctl_before;
    rctl &= ~(cbits::rctl::EN | cbits::rctl::UPE | cbits::rctl::MPE |
              cbits::rctl::SBP | cbits::rctl::LBM_TCVR |
              cbits::rctl::DTYP_PS | cbits::rctl::DPF | cbits::rctl::PMCF |
              cbits::rctl::VFE | cbits::rctl::CFIEN |
              cbits::rctl::BSEX | cbits::rctl::SZ_16384 |
              cbits::rctl::SECRC | cbits::rctl::MO_3);
    rctl |= cbits::rctl::LPE | cbits::rctl::BAM |
            cbits::rctl::BSEX | cbits::rctl::SZ_16384 |
            cbits::rctl::SECRC | cbits::rctl::RDMTS_HALF;

    write_reg(regs::RCTL, rctl);        // 先落配置，EN 单独置（同 tx_setup 节奏）
    flush_mmio();
    rx_report_.rctl_configured = read_reg(regs::RCTL);

    // 扩展状态位：`rx_ext_staterr::*` 与 32 位 status_error 都依赖它。
    write_reg(regs::RFCTL, read_reg(regs::RFCTL) | cbits::rfctl::EXTEN);

    // 不做中断合并（R0 无中断）、不做 IP 校验和卸载（分类器只读 14 B 头）。
    write_reg(regs::RDTR, 0);
    write_reg(regs::RADV, 0);
    write_reg(regs::RXCSUM, 0);

    // ── 环寄存器 ─────────────────────────────────────────────────
    write_reg(regs::RDBAL(0), static_cast<uint32_t>(ring_pa & 0xFFFFFFFFu));
    write_reg(regs::RDBAH(0), static_cast<uint32_t>(ring_pa >> 32));
    write_reg(regs::RDLEN(0), static_cast<uint32_t>(ring_bytes));
    write_reg(regs::RDH(0), 0);
    write_reg(regs::RDT(0), rx_desc_count - 1);   // 全部 256 槽先交给硬件
    flush_mmio();

    // ── 最后开总闸，并回读自证 ───────────────────────────────────
    write_reg(regs::RCTL, rctl | cbits::rctl::EN);
    flush_mmio();

    rx_report_.rctl_after      = read_reg(regs::RCTL);
    rx_report_.rdlen_readback  = read_reg(regs::RDLEN(0));
    rx_report_.rdh_at_setup    = read_reg(regs::RDH(0));
    rx_report_.rdt_at_setup    = read_reg(regs::RDT(0));
    rx_report_.rfctl_after     = read_reg(regs::RFCTL);
    rx_report_.pba             = read_reg(regs::PBA);
    rx_report_.at_setup        = read_rx_hw_stats();

    // RCTL 的尺寸编码占 bits 16..17（BSEX=1 时：16384/8192/4096）。
    constexpr uint32_t kRctlSizeMask = 0x00030000u;
    const bool ok =
        (rx_report_.rctl_after & cbits::rctl::EN)    != 0 &&
        (rx_report_.rctl_after & cbits::rctl::BSEX)  != 0 &&
        (rx_report_.rctl_after & cbits::rctl::SECRC) != 0 &&
        (rx_report_.rctl_after & kRctlSizeMask) == cbits::rctl::SZ_16384 &&
        rx_report_.rdlen_readback == static_cast<uint32_t>(ring_bytes);

    if (!ok) {
        // 硬件被本函数改过（EN 可能已开）：先置 ready 再走标准拆除路径，
        // 保证「停 EN → 零环 → 失引 → 释放」一步不省。
        rx_.state = rx_state_t::ready;
        (void)rx_teardown();
        return SRC_LOC();
    }

    rx_.state = rx_state_t::ready;
    return 0;
}

uint32_t e1000e_device_v1_t::rx_service(uint32_t max_frames)
{
    if (rx_.state != rx_state_t::ready || rx_.ring == nullptr)
        return 0;

    // 一次最多扫完整个环：再多的 budget 也没有意义（环里就这么多槽）。
    const uint32_t budget =
        (max_frames == 0 || max_frames > rx_desc_count) ? rx_desc_count
                                                       : max_frames;

    ++rx_stats_.polls;

    uint32_t drained = 0;
    uint16_t last_cleaned = rx_.next_to_clean;

    while (drained < budget) {
        const uint16_t idx = rx_.next_to_clean;
        volatile desc::rx_extended* d = rx_.ring + idx;

        const uint32_t status_error = d->wb.upper.status_error;
        if ((status_error & dbits::rxd_stat::DD) == 0)
            break;                      // 环按序完成：队首没 DD，后面更没有

        dma_rmb();                      // DD 之后才允许读 length / 帧数据

        const uint16_t len = d->wb.upper.length;
        const uint8_t* frame =
            rx_.buf_va + uint64_t(idx) * uint64_t(rx_buffer_bytes);

        ++rx_stats_.frames;
        rx_stats_.bytes += len;
        if (len < rx_stats_.min_len) rx_stats_.min_len = len;
        if (len > rx_stats_.max_len) rx_stats_.max_len = len;
        if ((status_error & dbits::rxd_stat::EOP) == 0)
            ++rx_stats_.non_eop;        // 16 K 单描述符下只可能是配置错
        else if ((status_error & dbits::RXDEXT_ERR_FRAME_ERR_MASK) != 0)
            ++rx_stats_.bad_frame;      // 坏帧照常交还，只记账（不进槽环）
        else if (len < 60)
            ++rx_stats_.runt;
        if (len >= rx_buffer_bytes)
            ++rx_stats_.len_saturated;  // 可能被截断：D0 要把它当失败看

        if (rx_sample_count_ < rx_sample_capacity) {
            rx_sample_t& s = rx_samples_[rx_sample_count_++];
            s.desc_idx = idx;
            s.length = len;
            s.status_error = status_error;
            const uint32_t copy = (len < sizeof(s.hdr))
                                ? uint32_t(len) : uint32_t(sizeof(s.hdr));
            for (uint32_t i = 0; i < copy; ++i)
                s.hdr[i] = frame[i];
        }

        // 交还顺序不能反：**先清 DD**，再把 RDT 推过这一格。否则硬件会认为
        // 这个槽还带着完成事件，同一帧会被反复喂进来。
        d->wb.upper.status_error = 0;
        rx_.next_to_clean = next_rx_index(idx);
        last_cleaned = idx;
        ++drained;
    }

    // RDT 每轮写一次而不是每帧一次：全速小帧下 MMIO 写是主要开销，
    // 而环里还有 255 个槽兜着，晚几条不会掉包。
    if (drained != 0) {
        write_reg(regs::RDT(0), static_cast<uint32_t>(last_cleaned));
        flush_mmio();
    }
    return drained;
}

loc_code_t e1000e_device_v1_t::rx_teardown()
{
    if (rx_.state != rx_state_t::ready)
        return 0;
    if (regs_ == nullptr)
        return SRC_LOC();

    // ① 先停新 DMA。
    write_reg(regs::RCTL, read_reg(regs::RCTL) & ~cbits::rctl::EN);
    flush_mmio();

    // ② 给已经启动、还没落地的写回留时间（Linux `e1000e_down` 的 10 ms 口径）。
    //    此刻没有任何事件可等：这里等的是总线上的传输，不是中断/唤醒。
    ktime::microsecond_polling(kDrainTimeoutUs);

    // ③ 快照硬件计数：EN 关后是确定值，压测的 delta 判据靠它（草案 §5.4）。
    rx_report_.at_teardown = read_rx_hw_stats();

    // ④ 零化环寄存器并回读，不接受「清不掉的设备」。
    const uint32_t ring_regs[5] = {
        regs::RDBAL(0), regs::RDBAH(0), regs::RDLEN(0),
        regs::RDH(0),   regs::RDT(0),
    };
    for (uint32_t off : ring_regs)
        write_reg(off, 0);
    flush_mmio();

    bool zeroed = true;
    for (uint32_t off : ring_regs) {
        if (read_reg(off) != 0)
            zeroed = false;
    }

    // ⑤ 先失引，再释放（顺序不能反：描述符里还存着 buffer_addr）。
    const uint64_t ring_bytes = uint64_t(rx_desc_count) * sizeof(desc::rx_extended);
    const uint64_t buf_bytes  = uint64_t(rx_desc_count) * uint64_t(rx_buffer_bytes);
    const phyaddr_t ring_pa = rx_.ring_pa;
    const phyaddr_t buf_pa  = rx_.buf_pa;

    rx_.ring          = nullptr;
    rx_.ring_pa       = 0;
    rx_.buf_pa        = 0;
    rx_.buf_va        = nullptr;
    rx_.next_to_clean = 0;
    rx_.state         = rx_state_t::off;

    if (buf_pa != 0)
        (void)FreePagesAllocator::free(buf_pa, buf_bytes);
    if (ring_pa != 0)
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);

    return zeroed ? 0 : SRC_LOC();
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
