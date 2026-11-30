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
void classify_frame(const uint8_t* frame, uint16_t len,
                    e1000e_device_v1_t::rx_stats_t& s)
{
    if (frame == nullptr || len < 14)
        return;

    uint32_t off = 12;
    const uint16_t outer = ether_type_at(frame, off);
    if (outer == 0x8100u || outer == 0x88A8u) {
        ++s.cls_vlan_seen;
        off += 4;
        if (len < off + 2) {
            ++s.cls_other;
            return;
        }
    }

    switch (ether_type_at(frame, off)) {
    case 0x0806u: ++s.cls_arp;   return;
    case 0x0800u: ++s.cls_ipv4;  return;
    case 0x86DDu: ++s.cls_ipv6;  return;
    case 0x88B5u: ++s.cls_spdb;  return;
    default:      ++s.cls_other; return;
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

    // 描述符只写读方向字段。`buffer_addr` 在测试期内恒定：拷贝模型里
    // 收包方把帧拷出去后立刻交还描述符，地址永远不需要重填（草案 §2.1）。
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
    // D0b1 取证：`capture_bad_packets` 时不置 SECRC（坏 FCS 的帧照样进环），
    // 并置 SBP 把 runt / 长度坏的帧也存下来。产品路径恒为 SECRC=1 + SBP=0
    // （上面那次清位已经把 SBP 清掉）。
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

uint32_t e1000e_device_v1_t::rx_drain(uint32_t max_frames)
{
    if (rx_.state != rx_state_t::ready || rx_.ring == nullptr)
        return 0;

    // 一次最多扫完整个环：再多的 budget 也没有意义（环里就这么多槽）。
    const uint32_t budget =
        (max_frames == 0 || max_frames > rx_desc_count) ? rx_desc_count
                                                       : max_frames;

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
            rx_.buf_va + uint64_t(idx) * uint64_t(rx_.buf_bytes);

        ++rx_stats_.frames;
        rx_stats_.bytes += len;
        if (len < rx_stats_.min_len) rx_stats_.min_len = len;
        if (len > rx_stats_.max_len) rx_stats_.max_len = len;

        bool good = false;              // 通过帧级校验，可以进分类/槽环
        if ((status_error & dbits::rxd_stat::EOP) == 0)
            ++rx_stats_.non_eop;        // 帧跨描述符（A/B 对照的预期现象之一）
        else if ((status_error & dbits::RXDEXT_ERR_FRAME_ERR_MASK) != 0)
            ++rx_stats_.bad_frame;      // 坏帧照常交还，只记账（不进槽环）
        else if (len < 60)
            ++rx_stats_.runt;
        else if (len > default_max_frame_bytes)
            ++rx_stats_.oversize;       // D1 帧级上界（stride 之前的第一道）
        else
            good = true;

        if (good)
            classify_frame(frame, len, rx_stats_);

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
