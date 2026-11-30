/**
 * device_v1_rx.cpp — RX 环：建立 / 轮询排空 / 拆除（e1000e 设备对象 v1，R0）
 *
 * 从 `device_v1.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 这一段的**唯一目标**是回答一个问题：`RCTL.BSEX=1 + SZ_16384` 在这块
 * 硬件上是否真能把 9014 B 的整帧收进单个描述符（草案 §9.1 的 D0）。
 * 因此刻意不接中断、不建槽环、不解析 EtherType；判据全部落在
 * `rx_report_t` 的回读值上，而不是「配了就应该生效」。
 *
 * 生命周期与整体背景见 `device_v1_lifecycle.cpp` 顶部注释；寄存器访问器在
 * `device_v1_mmio.cpp`。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // RCTL / RFCTL 位
#include "Scheduler/bq_system.h"                         // blocked_tasks_clamps_t / bq_flush_pending
#include "Scheduler/kthread_abi.h"                       // block_if_equal_slot / task::event_type_t
#include "ktime.h"                                       // microsecond_polling
#include "memory/FreePagesAllocator.h"                   // FreePagesAllocator
#include "memory/main_phyaddr_access_window.h"           // PHYACC_VA
#include "memory/memory_base.h"                          // page_state_t / BUDDY_ALLOC_DEFAULT_FLAG
#include "log/printk.h"                                  // klog::level（log_line 的级别）

#include "device_v1_internal.hpp"                        // kDrainTimeoutUs

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace dbits = e1000e_abi::desc::bits;
namespace desc = e1000e_abi::desc;

using e1000e_v1_detail::kDrainTimeoutUs;

/// D1：按 arm 状态动态启用的 RX 原因位（与 device_v1_isr.cpp 同源同值）。
constexpr uint32_t kRxCauseMask = cbits::icr::RXT0 | cbits::icr::RXDMT0;

/// D1 位图预算上限：64 Mi 位 = 8 MiB 位图（D1 draft §0.1 第 5 条）。
constexpr uint32_t kRxLimitMax = 64u * 1024u * 1024u;

/// 帧级错误掩码：extended 高位 + legacy 错误字节（status_error bits 8..15）。
///
/// `RCTL.SECRC=1` 只表示“剥掉 FCS”，**不表示硬件会丢 CRC 坏帧**；
/// 当前机器实测坏帧仍可能进环。所以软件必须在入槽前同时查两套错误位，
/// 不能只依赖 `RFCTL.EXTEN` 的 extended 位。
constexpr uint32_t kRxFrameErrMask =
    dbits::RXDEXT_ERR_FRAME_ERR_MASK |
    (static_cast<uint32_t>(dbits::RXD_ERR_FRAME_ERR_MASK) << 8);

/// 一次分配一块页对齐内存；失败不留下半截指针。
bool alloc_dma_region(uint64_t bytes, phyaddr_t* pa_out, uint8_t** va_out)
{
    if (pa_out == nullptr || va_out == nullptr || bytes == 0)
        return false;

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        bytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd))
        return false;

    *pa_out = pa;
    *va_out = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    return true;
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

/// RCTL 里「缓冲尺寸」那两个位（bits 16..17）。BSEX 决定它们的含义。
/// 读写都必须按整个掩码处理：`SZ_1024` 与 `SZ_16384` 共用 `0x00010000`，
/// 只清其中一个会留下另一半（实机 smoke 就是这么把 4096 变成 256 的）。
constexpr uint32_t kRctlSizeMask = 0x00030000u;

/// RCTL 的缓冲尺寸编码（`csr_bits.hpp:141-149` 的全部合法取值）。
///
/// 注意 `SZ_1024` 与 `SZ_16384` **共用** bits 16..17 的 `0x00010000`：
/// 两者的区分只有 `BSEX`。所以「回读 RCTL 看到 0x10000」本身不证明是
/// 16 K —— D0 判据必须同时看 `BSEX` 与实际收到的描述符长度。
///
/// 不在表里的尺寸直接拒绝：尺寸是 D0 的自变量，不就近取整。
inline bool rctl_size_bits(uint32_t bytes, uint32_t* out_bits)
{
    if (out_bits == nullptr)
        return false;
    switch (bytes) {
    case 2048:  *out_bits = cbits::rctl::SZ_2048;  return true;  // BSEX=0
    case 1024:  *out_bits = cbits::rctl::SZ_1024;  return true;  // BSEX=0
    case 4096:  *out_bits = cbits::rctl::SZ_4096;  return true;  // BSEX=1
    case 8192:  *out_bits = cbits::rctl::SZ_8192;  return true;  // BSEX=1
    case 16384: *out_bits = cbits::rctl::SZ_16384; return true;  // BSEX=1
    default:    return false;
    }
}

/// 尺寸编码是否需要 `BSEX=1`（= 4 K 以上的三档）。
inline bool rctl_size_needs_bsex(uint32_t bytes)
{
    return bytes > 2048u;
}

/// 以太类型（网络序 2 B → 主机序）。
inline uint16_t ether_type_at(const uint8_t* frame, uint32_t off)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(frame[off]) << 8) |
                                 static_cast<uint16_t>(frame[off + 1]));
}

/// D1 的纯 14 B 分类器（R2b）。只数**已通过帧级校验**的帧：
/// 调用点在 EOP / frame-error / 长度检查之后，所以这里不再重复判错。
///
/// VLAN：`RCTL.VFE=0`，tag 留在帧内。看到 0x8100/0x88A8 时先记
/// `cls_vlan_seen`，再按偏移 16 的内层 EtherType 归类；内层不可读则记 other。
/// 这里**不解析** SpDB 头，只按 EtherType 进桶；12 B 头与 seq 的语义在
/// 消费者（rx_d1 作业）里做。
using rx_class_t = e1000e_device_v1_t::rx_class_t;

/// v1 单设备的 sink 表（自由函数注册；ISR 锁内只拷指针）。
struct rx_sink_entry_t {
    const e1000e_device_v1_t::rx_sink_ops* ops;
    void*                                  ctx;
};
constexpr uint32_t kRxSinkCount =
    static_cast<uint32_t>(rx_class_t::count);
rx_sink_entry_t g_rx_sinks[kRxSinkCount];
spinlock_cpp_t  g_rx_sink_lock;
/// RX 是否已开（rx_arm 成功后置 true，rx_disarm 进入时置 false）。
/// 注册/注销只允许在 false 窗口内进行。
bool            g_rx_active = false;

struct rx_class_result_t {
    rx_class_t cls;
    uint16_t   ethertype;
    uint16_t   vlan_tci;
    uint8_t    flags;
};

rx_class_result_t classify_frame(const uint8_t* frame, uint16_t len,
                                 e1000e_device_v1_t::rx_stats_t& s)
{
    rx_class_result_t r{rx_class_t::other, 0, 0, 0};
    if (frame == nullptr || len < 14) {
        ++s.cls_other;
        return r;
    }

    uint32_t off = 12;
    const uint16_t outer = ether_type_at(frame, off);
    if (outer == 0x8100u || outer == 0x88A8u) {
        ++s.cls_vlan_seen;
        r.flags |= 1u;                       // 有 VLAN
        r.vlan_tci = ether_type_at(frame, 14);
        off += 4;
        if (len < off + 2) {
            ++s.cls_other;
            return r;
        }
    }

    r.ethertype = ether_type_at(frame, off);
    switch (r.ethertype) {
    case 0x0806u: ++s.cls_arp;  r.cls = rx_class_t::arp;  return r;
    case 0x0800u: ++s.cls_ipv4; r.cls = rx_class_t::ipv4; return r;
    case 0x86DDu: ++s.cls_ipv6; r.cls = rx_class_t::ipv6; return r;
    case 0x88B5u: ++s.cls_spdb; r.cls = rx_class_t::spdb; return r;
    default:      ++s.cls_other; r.cls = rx_class_t::other; return r;
    }
}

}  // namespace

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
    s.algnerrc = read_reg(regs::ALGNERRC);
    s.rlec     = read_reg(regs::RLEC);
    s.rxerrc   = read_reg(regs::RXERRC);
    s.cexterr  = read_reg(regs::CEXTERR);
    return s;
}

// ════════════════════════════════════════════════════════════════
// 接收地址（RAR0）：NVM → MAC
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::rx_addrs_setup()
{
    if (regs_ == nullptr)
        return SRC_LOC();

    uint8_t mac[6] = {0, 0, 0, 0, 0, 0};

    if (!has_nvm_reader()) {
        // 82574 这一代走 EERD，本轮没有实现「读 NVM」。此时 MAC 侧还没有
        // 全芯片复位，RAR0 仍是固件/上游留下的有效地址 —— 不动它。
        const uint32_t ral = read_reg(regs::RAL(0));
        const uint32_t rah = read_reg(regs::RAH(0));
        log_line(klog::level::INFO,
                 "[e1000e] mac: no NVM reader, keep RAR0=%02x:%02x:%02x:%02x:%02x:%02x\n",
                 (unsigned)(ral & 0xFFu), (unsigned)((ral >> 8) & 0xFFu),
                 (unsigned)((ral >> 16) & 0xFFu), (unsigned)((ral >> 24) & 0xFFu),
                 (unsigned)(rah & 0xFFu), (unsigned)((rah >> 8) & 0xFFu));
        return 0;
    }

    uint16_t w[3] = {0, 0, 0};
    if (nvm_read(0, 3, w) != 0) {
        log_line(klog::level::WARNING,
                 "[e1000e] mac: NVM word 0..2 read failed, keep RAR0\n");
        return 0;
    }
    mac[0] = static_cast<uint8_t>(w[0]);
    mac[1] = static_cast<uint8_t>(w[0] >> 8);
    mac[2] = static_cast<uint8_t>(w[1]);
    mac[3] = static_cast<uint8_t>(w[1] >> 8);
    mac[4] = static_cast<uint8_t>(w[2]);
    mac[5] = static_cast<uint8_t>(w[2] >> 8);

    uint8_t or_all = 0;
    uint8_t and_all = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) {
        or_all |= mac[i];
        and_all &= mac[i];
    }
    if (or_all == 0 || and_all == 0xFF || (mac[0] & 0x01u) != 0) {
        log_line(klog::level::WARNING,
                 "[e1000e] mac: NVM MAC invalid (%02x:%02x:%02x:%02x:%02x:%02x), "
                 "keep RAR0\n",
                 (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
                 (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
        return 0;
    }

    // RAL0 低 32 位 = MAC[0..3]（小端），RAH0 低 16 位 = MAC[4..5]，AV 置位
    // 才算「这一条地址有效」（Linux `e1000e_rar_set_generic` 同序）。
    const uint32_t ral = static_cast<uint32_t>(mac[0]) |
                         (static_cast<uint32_t>(mac[1]) << 8) |
                         (static_cast<uint32_t>(mac[2]) << 16) |
                         (static_cast<uint32_t>(mac[3]) << 24);
    const uint32_t rah = static_cast<uint32_t>(mac[4]) |
                         (static_cast<uint32_t>(mac[5]) << 8) | cbits::ra::RAH_AV;

    write_reg(regs::RAL(0), ral);
    write_reg(regs::RAH(0), rah);
    flush_mmio();

    if (read_reg(regs::RAL(0)) != ral ||
        (read_reg(regs::RAH(0)) & 0xFFFFu) != (rah & 0xFFFFu))
        return SRC_LOC();

    log_line(klog::level::INFO,
             "[e1000e] mac: RAR0=%02x:%02x:%02x:%02x:%02x:%02x AV=1 (NVM word 0..2)\n",
             (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
             (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
    return 0;
}

loc_code_t e1000e_rx_sink_register(e1000e_device_v1_t::rx_class_t cls,
                                   const e1000e_device_v1_t::rx_sink_ops* ops,
                                   void* ctx)
{
    if (ops == nullptr || ops->deliver == nullptr)
        return SRC_LOC();
    if (cls >= e1000e_device_v1_t::rx_class_t::count)
        return SRC_LOC();
    if (g_rx_active)
        return SRC_LOC();               // RX 已开：拒绝运行期热插拔

    const uint32_t idx = static_cast<uint32_t>(cls);
    spinlock_interrupt_about_guard g(g_rx_sink_lock);
    if (g_rx_sinks[idx].ops != nullptr) {
        if (g_rx_sinks[idx].ops == ops && g_rx_sinks[idx].ctx == ctx)
            return 0;                   // 幂等
        return SRC_LOC();
    }
    g_rx_sinks[idx].ops = ops;
    g_rx_sinks[idx].ctx = ctx;
    return 0;
}

loc_code_t e1000e_rx_sink_unregister(e1000e_device_v1_t::rx_class_t cls)
{
    if (cls >= e1000e_device_v1_t::rx_class_t::count)
        return SRC_LOC();
    if (g_rx_active)
        return SRC_LOC();

    const uint32_t idx = static_cast<uint32_t>(cls);
    spinlock_interrupt_about_guard g(g_rx_sink_lock);
    g_rx_sinks[idx].ops = nullptr;
    g_rx_sinks[idx].ctx = nullptr;
    return 0;
}

loc_code_t e1000e_device_v1_t::rx_setup(uint32_t buf_bytes,
                                         bool capture_bad_packets)
{
    if (regs_ == nullptr || phase_ != phase_t::tx_ready)
        return SRC_LOC();
    if (rx_.state == rx_state_t::ready)
        return 0;                       // 幂等：同一轮重复 arm 不算失败

    uint32_t size_bits = 0;
    if (!rctl_size_bits(buf_bytes, &size_bits))
        return SRC_LOC();               // 非法尺寸：直接失败，不就近取整

    const uint64_t ring_bytes = uint64_t(rx_desc_count) * sizeof(desc::rx_extended);
    const uint64_t buf_total  = uint64_t(rx_desc_count) * uint64_t(buf_bytes);

    // 16 K × 256 = 4 MiB 一次拿（order 11）。实机内存富裕（H4 的 2.2 MiB
    // burst 块已证），分配失败按**测试失败**上报，不允许悄悄换成小环（草案 §2.2）。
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
        buf_total, params, page_state_t::kernel_pinned, kurd);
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
    // 缓冲填金丝雀而不是 0：`length != 0 + DD=1` 但内容仍是金丝雀，就说明
    // **硬件置了完成位却没写数据**（或者是读到了没被写过的缓冲）；填 0 则
    // 两种可能分不开。金丝雀值 0xA5 不会与任何帧头混淆。
    __builtin_memset(static_cast<void*>(buf_va), 0xA5, buf_total);

    rx_.ring_pa       = ring_pa;
    rx_.ring          = ring;
    rx_.buf_pa        = buf_pa;
    rx_.buf_va        = buf_va;
    rx_.buf_bytes     = buf_bytes;
    rx_.next_to_clean = 0;

    // 描述符只写读方向字段。**地址值**恒定（每个描述符永远指向自己那块
    // 缓冲），但 `buffer_addr` 字段本身每次硬件写回后都会被 wb.mrq/rss
    // 覆盖，`rx_drain` 交还前必须重填；否则第二圈起硬件会用写回字段当
    // 地址（压测里表现为唯一 seq 卡在 ring 深度）。
    for (uint16_t i = 0; i < rx_desc_count; ++i) {
        ring[i].read.buffer_addr =
            buf_pa + uint64_t(i) * uint64_t(buf_bytes);
        ring[i].read.reserved = 0;
    }

    rx_report_.buf_pa_at_setup = buf_pa;
    rx_report_.ring0_buf_addr  = ring[0].read.buffer_addr;

    // 计数/取样按「本次 arm→disarm 一个周期」重置（草案 §5.3）。
    __builtin_memset(&rx_stats_, 0, sizeof rx_stats_);
    rx_stats_.min_len = ~0u;
    __builtin_memset(rx_samples_, 0, sizeof rx_samples_);
    rx_sample_count_ = 0;

    // ── RCTL：读-改-写，只覆盖本功能负责的位 ─────────────────────
    //
    // 目标值（草案 §1.1）：EN / LPE / BSEX+SZ_<buf> / BAM / SECRC / RDMTS_HALF；
    // UPE/MPE/SBP/DPF/PMCF/VFE/CFIEN/DTYP_PS 一律 0。
    // `VFE=0` 意味着 VLAN tag 留在帧内，分类器自己做偏移（§5.2）。
    rx_report_.buffer_bytes = buf_bytes;
    rx_report_.rctl_before = read_reg(regs::RCTL);

    uint32_t rctl = rx_report_.rctl_before;
    rctl &= ~(cbits::rctl::EN | cbits::rctl::UPE | cbits::rctl::MPE |
              cbits::rctl::SBP | cbits::rctl::LBM_TCVR |
              cbits::rctl::DTYP_PS | cbits::rctl::DPF | cbits::rctl::PMCF |
              cbits::rctl::VFE | cbits::rctl::CFIEN |
              cbits::rctl::BSEX | kRctlSizeMask |
              cbits::rctl::SECRC | cbits::rctl::MO_3);
    rctl |= cbits::rctl::LPE | cbits::rctl::BAM |
            cbits::rctl::RDMTS_HALF | size_bits;
    // D0b1 取证：`capture_bad_packets` 时不置 SECRC（FCS 留在缓冲里），
    // 并置 SBP 把 runt / 长度坏的帧也存下来。产品路径是 SECRC=1 + SBP=0。
    //
    // ⚠ SECRC 只表示“剥 FCS”，**不保证硬件丢弃 CRC 坏帧**；本机实测
    // SBP=0 时坏帧仍可能进环。真正的兜底是 `rx_drain` 的
    // `kRxFrameErrMask` 检查：坏帧只记 `bad_frame`，绝不进槽环。
    if (capture_bad_packets)
        rctl |= cbits::rctl::SBP;
    else
        rctl |= cbits::rctl::SECRC;
    if (rctl_size_needs_bsex(buf_bytes))
        rctl |= cbits::rctl::BSEX;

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

    // RCTL 的尺寸编码占 bits 16..17；`BSEX` 决定这两位的含义。
    const bool bsex_ok =
        ((rx_report_.rctl_after & cbits::rctl::BSEX) != 0) ==
        rctl_size_needs_bsex(buf_bytes);
    const bool secrc_ok =
        ((rx_report_.rctl_after & cbits::rctl::SECRC) != 0) ==
        !capture_bad_packets;
    const bool sbp_ok =
        ((rx_report_.rctl_after & cbits::rctl::SBP) != 0) == capture_bad_packets;
    const bool ok =
        (rx_report_.rctl_after & cbits::rctl::EN) != 0 &&
        secrc_ok && sbp_ok &&
        bsex_ok &&
        (rx_report_.rctl_after & kRctlSizeMask) == size_bits &&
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

    // `polls` 只属于轮询路径；ISR 直接进 `rx_drain()`，不增加这个计数。
    ++rx_stats_.polls;
    return rx_drain(max_frames);
}

uint32_t e1000e_device_v1_t::rx_drain(uint32_t max_frames, bool* woke_out)
{
    if (rx_.state != rx_state_t::ready || rx_.ring == nullptr)
        return 0;

    // 一次最多扫完整个环：再多的 budget 也没有意义（环里就这么多槽）。
    const uint32_t budget =
        (max_frames == 0 || max_frames > rx_desc_count) ? rx_desc_count
                                                       : max_frames;

    uint32_t drained = 0;
    uint16_t last_cleaned = rx_.next_to_clean;
    // D2：ISR 每次 drain 最多取走一个等待者（单消费者），出锁后再唤醒。
    task* wake_consumer = nullptr;
    bool  sink_woke = false;

    while (drained < budget) {
        const uint16_t idx = rx_.next_to_clean;
        volatile desc::rx_extended* d = rx_.ring + idx;

        const uint32_t status_error = d->wb.upper.status_error;
        if ((status_error & dbits::rxd_stat::DD) == 0)
            break;                      // 环按序完成：队首没 DD，后面更没有

        dma_rmb();                      // DD 之后才允许读 length / 帧数据

        const uint16_t len = d->wb.upper.length;
        const uint8_t* frame =
            rx_.buf_va + uint64_t(idx) * uint64_t(rx_.buf_bytes);

        ++rx_stats_.frames;
        rx_stats_.bytes += len;
        if (len < rx_stats_.min_len) rx_stats_.min_len = len;
        if (len > rx_stats_.max_len) rx_stats_.max_len = len;

        bool good = false;              // 通过帧级校验，可以进分类/槽环
        if ((status_error & dbits::rxd_stat::EOP) == 0)
            ++rx_stats_.non_eop;        // 帧跨描述符（A/B 对照的预期现象之一）
        else if ((status_error & kRxFrameErrMask) != 0)
            ++rx_stats_.bad_frame;      // 坏帧在这里被软件丢弃（不进槽环）
        else if (len < 60)
            ++rx_stats_.runt;
        else if (len > default_max_frame_bytes)
            ++rx_stats_.oversize;       // D1 帧级上界（stride 之前的第一道）
        else
            good = true;

        rx_class_result_t cls{};
        if (good)
            cls = classify_frame(frame, len, rx_stats_);

        // 正式 RX：分类后交给已注册的 sink（ISR 上下文）。
        // 未注册的类别只计 unhandled，不丢帧语义（描述符照常交还）。
        bool dispatched = false;
        if (good) {
            const uint32_t ci = static_cast<uint32_t>(cls.cls);
            rx_sink_entry_t sink{};
            {
                spinlock_interrupt_about_guard g(g_rx_sink_lock);
                sink = g_rx_sinks[ci];
            }
            if (sink.ops != nullptr && sink.ops->deliver != nullptr) {
                rx_frame_view_t view{};
                view.data      = frame;
                view.len       = len;
                view.ethertype = cls.ethertype;
                view.vlan_tci  = cls.vlan_tci;
                view.flags     = cls.flags;
                const uint32_t r = sink.ops->deliver(sink.ctx, &view);
                ++rx_stats_.sink_delivered;
                if ((r & kRxSinkWoke) != 0) {
                    ++rx_stats_.sink_woke;
                    sink_woke = true;
                }
                dispatched = true;
            } else {
                ++rx_stats_.unhandled[ci];
            }
        }

        // D1 兼容路径：SpDB 帧进驱动槽环；一旦外部 SpDB sink 注册，
        // 这里自动让位（dispatched=true），不再重复拷贝。
        if (good && !dispatched && cls.cls == rx_class_t::spdb &&
            rx_slots_.buf != nullptr) {
            if (len > rx_slots_.stride) {
                // 16 KiB 槽装不下（目前 kMaxL2=9014，正常不会发生）；
                // 只记账，描述符照常交还。
                spinlock_interrupt_about_guard g(rx_slots_.lock);
                ++rx_slots_.oversize_for_slot;
            } else {
                spinlock_interrupt_about_guard g(rx_slots_.lock);
                if (rx_slots_.head - rx_slots_.tail >= rx_slots_.depth) {
                    // 槽满：丢**最新**，不影响 RDT。丢的是哪几个 seq 不可知，
                    // 具体缺号由消费者的位图给出。
                    ++rx_slots_.dropped;
                } else {
                    const uint32_t slot = (uint32_t)(rx_slots_.head % rx_slots_.depth);
                    rx_slots_.meta[slot].len = len;
                    // 两类数组之间不是连续内存，必须按 stride 定位槽缓冲。
                    __builtin_memcpy(rx_slots_.buf +
                                         static_cast<uint64_t>(slot) * rx_slots_.stride,
                                     frame, len);
                    ++rx_slots_.head;
                    ++rx_slots_.enqueued;
                    // D2：锁内只「取走」等待者，出锁后才 bq_flush_pending
                    // （锁序 slot_ring::lock > task_lock；两段式与 TX 回收同纪律）。
                    //
                    // 只在**本次 drain 还没取到等待者**时取：一次 drain 可能
                    // 连发多帧，第二次 enqueue 时 consumer 已是 nullptr，
                    // 若直接赋值会把刚取到的 task* 覆盖掉 → 丢唤醒。
                    if (wake_consumer == nullptr) {
                        wake_consumer = rx_slots_.consumer;
                        rx_slots_.consumer = nullptr;
                    }
                }
            }
        }

        // 交还前必须把 `buffer_addr` 重新填回描述符。
        //
        // e1000e 的 rx_extended 描述符是 read/wb 共用 16 B：
        //   read: buffer_addr(0..7) | reserved(8..15)
        //   wb  : mrq/rss(0..7)    | status/error(8..15)
        // 硬件写回会把 offset 0..7 覆盖成 mrq/rss；如果不再填回地址，
        // 下一圈描述符被复用时硬件就从写回字段里取“地址”，帧会写进
        // 错误位置/旧缓冲。表现正是压测里唯一 seq 卡在 RX ring 深度
        // （255/254/256），而 gprc 仍然接近线速。
        //
        // 只写 buffer_addr，不碰 reserved：reserved 与 wb.status_error
        // 重叠，清 reserved 会把刚读到的 status/length 一起擦掉。
        d->read.buffer_addr =
            rx_.buf_pa + uint64_t(idx) * uint64_t(rx_.buf_bytes);

        if (len >= rx_.buf_bytes) {
            // 满格：要么是被缓冲截断（16 K 档下的异常），要么是本轮缓冲
            // 本来就小于帧长（A/B 对照里 1024/4096 档的**预期**现象）。
            ++rx_stats_.len_saturated;
        }

        if (rx_sample_count_ < rx_sample_capacity) {
            rx_sample_t& s = rx_samples_[rx_sample_count_++];
            s.desc_idx = idx;
            s.length = len;
            s.status_error = status_error;
            const uint32_t copy = (len < sizeof(s.hdr))
                                ? uint32_t(len) : uint32_t(sizeof(s.hdr));
            for (uint32_t i = 0; i < copy; ++i)
                s.hdr[i] = frame[i];
            // 尾 16 B：短帧（<= 64）直接从头拷，长帧取尾部 —— 判「少的字节
            // 在头还是在尾」只能靠它。
            for (uint32_t i = 0; i < sizeof(s.tail); ++i) {
                s.tail[i] = 0;
                if (len <= sizeof(s.hdr)) {
                    s.tail[i] = s.hdr[i];
                } else if (i < len) {
                    s.tail[i] = frame[len - sizeof(s.tail) + i];
                }
            }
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
        // buffer_addr / status 的普通内存写必须先于 RDT 门铃可见；x86 存储
        // 保序，但编译屏障保证编译器不把描述符写拖到 MMIO 之后。
        __atomic_thread_fence(__ATOMIC_RELEASE);
        write_reg(regs::RDT(0), static_cast<uint32_t>(last_cleaned));
        flush_mmio();
    }

    // D2：槽环锁已释放，才做唤醒（bq_flush_pending 内部取 task_lock →
    // sched_lock；与 TX 回收的两段式相同）。ISR 出口据 woke_out 返回调度 token。
    //
    // 安全网（2026-11-30 实机 1.5K 压测暴露）：如果本次 drain 没有从入槽
    // 路径取到等待者，但「有帧 + 还有 consumer 登记」同时成立，说明唤醒在
    // 某个交接窗口里丢了（实测 head-tail=1024、consumer 仍睡着）。这里补一次
    // 取槽 + flush；它只是恢复，不改变正常路径。
    if (wake_consumer == nullptr) {
        spinlock_interrupt_about_guard g(rx_slots_.lock);
        if (rx_slots_.consumer != nullptr && rx_slots_.head != rx_slots_.tail) {
            wake_consumer = rx_slots_.consumer;
            rx_slots_.consumer = nullptr;
            ++rx_slots_.wake_safety;
        }
    }
    if (wake_consumer != nullptr) {
        ++rx_slots_.wake_calls;
        blocked_tasks_clamps_t clamp;
        clamp.arr[0] = wake_consumer;
        clamp.batch_count = 1;
        bq_flush_pending(&clamp);
        if (woke_out != nullptr)
            *woke_out = true;
    }
    if (sink_woke && woke_out != nullptr)
        *woke_out = true;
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
    const uint64_t buf_total  = uint64_t(rx_desc_count) * uint64_t(rx_.buf_bytes);
    const phyaddr_t ring_pa = rx_.ring_pa;
    const phyaddr_t buf_pa  = rx_.buf_pa;

    rx_.ring          = nullptr;
    rx_.ring_pa       = 0;
    rx_.buf_pa        = 0;
    rx_.buf_va        = nullptr;
    rx_.buf_bytes     = 0;
    rx_.next_to_clean = 0;
    rx_.state         = rx_state_t::off;

    if (buf_pa != 0)
        (void)FreePagesAllocator::free(buf_pa, buf_total);
    if (ring_pa != 0)
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);

    return zeroed ? 0 : SRC_LOC();
}

// ════════════════════════════════════════════════════════════════
// D1：arm / disarm / 槽环消费者 / 位图
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::rx_arm(const rx_arm_params_t& p)
{
    if (regs_ == nullptr || phase_ != phase_t::tx_ready)
        return SRC_LOC();
    if (rx_.state == rx_state_t::ready || rx_slots_.buf != nullptr)
        return SRC_LOC();               // 已经 arm：不隐式重入
    if (p.limit == 0 || p.limit > kRxLimitMax)
        return SRC_LOC();
    if (p.expected_len < 60 || p.expected_len > default_max_frame_bytes)
        return SRC_LOC();
    uint32_t size_bits = 0;
    if (!rctl_size_bits(p.buf_bytes, &size_bits))
        return SRC_LOC();
    (void)size_bits;                    // 实际编码由 rx_setup 再算一次

    const uint64_t meta_bytes =
        uint64_t(rx_slot_depth) * sizeof(rx_slot_meta_t);
    const uint64_t slot_bytes =
        uint64_t(rx_slot_depth) * uint64_t(rx_slot_stride);
    const uint32_t bitmap_bytes = (p.limit + 7u) / 8u;

    phyaddr_t meta_pa = 0, slot_pa = 0, bitmap_pa = 0;
    uint8_t* meta_va = nullptr;
    uint8_t* slot_va = nullptr;
    uint8_t* bitmap_va = nullptr;

    // 16 MiB 连续块在目标机上还没证过（H4 只证过 2.2 MiB）。按 draft §7：
    // 拿不到就按测试失败上报，**不**退化成小环。
    if (!alloc_dma_region(meta_bytes, &meta_pa, &meta_va) ||
        !alloc_dma_region(slot_bytes, &slot_pa, &slot_va) ||
        !alloc_dma_region(bitmap_bytes, &bitmap_pa, &bitmap_va)) {
        if (bitmap_pa != 0) (void)FreePagesAllocator::free(bitmap_pa, bitmap_bytes);
        if (slot_pa != 0)   (void)FreePagesAllocator::free(slot_pa, slot_bytes);
        if (meta_pa != 0)   (void)FreePagesAllocator::free(meta_pa, meta_bytes);
        return SRC_LOC();
    }

    // 三块都是字节区：meta 是裸数组、slot 是 DMA 源拷贝、bitmap 是裸位图。
    __builtin_memset(static_cast<void*>(meta_va), 0, meta_bytes);
    __builtin_memset(static_cast<void*>(slot_va), 0, slot_bytes);
    __builtin_memset(static_cast<void*>(bitmap_va), 0, bitmap_bytes);

    rx_slots_.meta = reinterpret_cast<rx_slot_meta_t*>(meta_va);
    rx_slots_.buf = slot_va;
    rx_slots_.buf_pa = slot_pa;
    rx_slots_.depth = rx_slot_depth;
    rx_slots_.stride = rx_slot_stride;
    rx_slots_.head = 0;
    rx_slots_.tail = 0;
    rx_slots_.enqueued = 0;
    rx_slots_.consumed = 0;
    rx_slots_.dropped = 0;
    rx_slots_.oversize_for_slot = 0;
    rx_slots_.wait_calls = 0;
    rx_slots_.wait_wakes = 0;
    rx_slots_.wake_calls = 0;
    rx_slots_.wake_safety = 0;
    rx_slots_.consumer = nullptr;       // D2 单消费者等待槽；arm 前必须为空

    rx_slots_meta_pa_ = meta_pa;
    rx_slots_meta_bytes_ = meta_bytes;
    rx_slots_buf_bytes_ = slot_bytes;
    rx_bitmap_pa_ = bitmap_pa;
    rx_bitmap_ = bitmap_va;
    rx_bitmap_bytes_ = bitmap_bytes;
    rx_limit_ = p.limit;
    rx_received_ = 0;
    rx_duplicate_ = 0;

    // 槽环与位图先发布，再开 RX：ISR 一旦起来就会往这里写。
    const loc_code_t src = rx_setup(p.buf_bytes, false);
    if (src != 0) {
        rx_slots_.meta = nullptr;
        rx_slots_.buf = nullptr;
        rx_slots_.buf_pa = 0;
        rx_slots_meta_pa_ = 0;
        rx_slots_meta_bytes_ = 0;
        rx_slots_buf_bytes_ = 0;
        rx_bitmap_pa_ = 0;
        rx_bitmap_ = nullptr;
        rx_bitmap_bytes_ = 0;
        rx_limit_ = 0;
        (void)FreePagesAllocator::free(bitmap_pa, bitmap_bytes);
        (void)FreePagesAllocator::free(slot_pa, slot_bytes);
        (void)FreePagesAllocator::free(meta_pa, meta_bytes);
        return src;
    }

    // 最后一步才把 RX 原因位 OR 进唯一真值源，并写 IMS。与 ISR 出口同锁。
    {
        spinlock_interrupt_about_guard g(rx_mask_lock_);
        ims_armed_ |= kRxCauseMask;
        write_reg(regs::IMS, ims_armed_);
    }
    flush_mmio();
    g_rx_active = true;
    return 0;
}

loc_code_t e1000e_device_v1_t::rx_disarm()
{
    if (regs_ == nullptr)
        return 0;

    g_rx_active = false;
    const bool was_ready = rx_.state == rx_state_t::ready;
    if (!was_ready && rx_slots_.buf == nullptr &&
        (ims_armed_ & kRxCauseMask) == 0)
        return 0;                       // 从未 arm：幂等成功

    // ① 先停新 DMA；后续 ISR 只会处理已经完成的描述符。
    write_reg(regs::RCTL, read_reg(regs::RCTL) & ~cbits::rctl::EN);
    flush_mmio();

    // ② 锁内清 RX 掩码并 IMC（按位清，不动 TXDW）。ISR 出口用同一把锁，
    //    所以它不可能在本函数之后把旧掩码写回去。
    {
        spinlock_interrupt_about_guard g(rx_mask_lock_);
        ims_armed_ &= ~kRxCauseMask;
        if (ims_armed_ != 0)
            write_reg(regs::IMS, ims_armed_);
        write_reg(regs::IMC, kRxCauseMask);
    }
    flush_mmio();

    // ③ 等已经进入 ISR 的那一发退出：它会读槽环指针。
    constexpr uint64_t kInflightTimeoutUs = 5'000;
    const uint64_t deadline = ktime::get_microsecond_stamp() + kInflightTimeoutUs;
    while (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0 &&
           ktime::get_microsecond_stamp() < deadline) {
        ktime::microsecond_polling(10);
    }

    // ④ 给在飞 DMA 落地（Linux e1000e_down 的 10 ms 口径）。
    ktime::microsecond_polling(kDrainTimeoutUs);

    // ④b 通知各协议前端：RX 要停了，叫醒它们自己的等待者。
    //     必须在 ISR 已停、环指针摘除之前做；回调只碰前端对象，不碰驱动环。
    {
        rx_sink_ops quiesce_ops[5] = {};
        void*       quiesce_ctx[5] = {};
        uint32_t    n = 0;
        {
            spinlock_interrupt_about_guard g(g_rx_sink_lock);
            for (uint32_t i = 0; i < kRxSinkCount; ++i) {
                if (g_rx_sinks[i].ops != nullptr && g_rx_sinks[i].ops->quiesce != nullptr) {
                    quiesce_ops[n] = *g_rx_sinks[i].ops;
                    quiesce_ctx[n] = g_rx_sinks[i].ctx;
                    ++n;
                }
            }
        }
        for (uint32_t i = 0; i < n; ++i)
            quiesce_ops[i].quiesce(quiesce_ctx[i]);
    }

    // ⑤ ISR 已停，摘槽环指针（消费者是本线程，此刻没有并发取槽）。
    //    物理地址/大小来自 arm 时的记录，不从 VA 反推。
    const phyaddr_t meta_pa = rx_slots_meta_pa_;
    const uint64_t  meta_bytes = rx_slots_meta_bytes_;
    const phyaddr_t slot_pa = rx_slots_.buf_pa;
    const uint64_t  slot_bytes = rx_slots_buf_bytes_;
    const phyaddr_t bitmap_pa = rx_bitmap_pa_;
    const uint32_t  bitmap_bytes = rx_bitmap_bytes_;

    task* wake_consumer = nullptr;
    {
        spinlock_interrupt_about_guard g(rx_slots_.lock);
        rx_slots_.buf = nullptr;
        rx_slots_.meta = nullptr;
        // D2：若还有消费者睡着（正常路径不会——disarm 由消费者线程自己调），
        // 一并叫醒，避免它永远等一个已经摘掉的环。
        wake_consumer = rx_slots_.consumer;
        rx_slots_.consumer = nullptr;
    }
    if (wake_consumer != nullptr) {
        blocked_tasks_clamps_t clamp;
        clamp.arr[0] = wake_consumer;
        clamp.batch_count = 1;
        bq_flush_pending(&clamp);
    }

    const loc_code_t trc = was_ready ? rx_teardown() : loc_code_t{};

    // ⑥ 释放槽环与位图。size 必须与 alloc 时一致。
    rx_slots_.buf_pa = 0;
    rx_slots_meta_pa_ = 0;
    rx_slots_meta_bytes_ = 0;
    rx_slots_buf_bytes_ = 0;
    rx_bitmap_pa_ = 0;
    rx_bitmap_ = nullptr;
    rx_bitmap_bytes_ = 0;
    rx_limit_ = 0;

    if (bitmap_pa != 0 && bitmap_bytes != 0)
        (void)FreePagesAllocator::free(bitmap_pa, bitmap_bytes);
    if (slot_pa != 0 && slot_bytes != 0)
        (void)FreePagesAllocator::free(slot_pa, slot_bytes);
    if (meta_pa != 0 && meta_bytes != 0)
        (void)FreePagesAllocator::free(meta_pa, meta_bytes);

    return trc;
}

bool e1000e_device_v1_t::rx_slot_take(rx_slot_view_t* out)
{
    if (out == nullptr || rx_slots_.buf == nullptr)
        return false;

    spinlock_interrupt_about_guard g(rx_slots_.lock);
    if (rx_slots_.tail == rx_slots_.head)
        return false;

    const uint32_t slot = rx_slots_.tail % rx_slots_.depth;
    const uint16_t len = rx_slots_.meta[slot].len;
    out->len = len;

    uint32_t copy = len;
    if (copy > sizeof(out->hdr))
        copy = sizeof(out->hdr);
    const uint8_t* src = rx_slots_.buf +
                         static_cast<uint64_t>(slot) * rx_slots_.stride;
    for (uint32_t i = 0; i < copy; ++i)
        out->hdr[i] = src[i];

    ++rx_slots_.tail;
    ++rx_slots_.consumed;
    return true;
}

void e1000e_device_v1_t::rx_slot_wait()
{
    if (rx_slots_.buf == nullptr)
        return;                         // 未 arm / 已 disarm：没有可等的环

    // 先锁内快判一次：帧可能在 take 之后、wait 之前到达。若环非空直接返回，
    // 让调用方回到 take 循环（谓词重判，别把「醒来」当「有帧」）。
    uint64_t empty_token = 0;
    {
        spinlock_interrupt_about_guard g(rx_slots_.lock);
        if (rx_slots_.head != rx_slots_.tail)
            return;
        empty_token = rx_slots_.tail;
    }

    // 「判谓词（head == empty_token）→ 落槽」由 block_if_equal_slot 在同一把
    // lock 内完成；ISR 入槽时 head++ 且在同锁内取走 consumer，出锁后 flush。
    // 本原语没有超时出口：D2 的唤醒者只有 ISR（设计方 2026-11-30 拍板）。
    ++rx_slots_.wait_calls;
    (void)block_if_equal_slot(&rx_slots_.lock, &rx_slots_.consumer,
                              &rx_slots_.head, empty_token,
                              task::event_type_t::wait_other);
    ++rx_slots_.wait_wakes;
}

int e1000e_device_v1_t::rx_bitmap_mark(uint32_t seq)
{
    if (rx_bitmap_ == nullptr || seq >= rx_limit_)
        return -1;

    const uint32_t byte = seq >> 3;
    const uint8_t mask = static_cast<uint8_t>(1u << (seq & 7u));
    if ((rx_bitmap_[byte] & mask) != 0) {
        ++rx_duplicate_;
        return 1;
    }
    rx_bitmap_[byte] |= mask;
    ++rx_received_;
    return 0;
}
