/**
 * device_v1_rx.cpp — RX 环：建立 / 轮询取证 / tally / 拆除（r8169 v1）
 *
 * 本跳边界（设计方 2026-12-02 口径，`Docs/r8169/rx_d2_draft.md`）
 * ---------------------------------------------------------------
 *   **D0：纯轮询取证。** 只证四件事，别的一概不做：
 *     ① 这颗 8168H 的 RX 环 / 描述符 OWN 语义在这条 bring-up 序列下真的工作；
 *     ② 长度口径（描述符长度**含 4 B FCS**，交付前减 4）；
 *     ③ 过滤/放行位（accept + MAR + `CPlusCmd` 关 VLAN/校验和卸载）符合契约；
 *     ④ 硬件 anchor：`DTCCR` tally 的 `RxOk / RxEr / MissPkt / FAE` 能读出来。
 *   不 arm RX 中断、不建 spdb 槽环、不做位图 —— 那些是 D1/D2（RX1b/RX2）。
 *
 * 与 e1000e 的三个硬差异（照抄会错，逐条写在代码里）
 * -------------------------------------------------
 *   1. **没有 DD 位，没有 RDT**：完成判据是 `opts1.DescOwn == 0`；交还方式
 *      是**逐描述符整写** `opts2`/`opts1`（Linux `rtl8169_mark_to_asic`），
 *      不存在「推尾指针」。因此「槽满丢帧」与「描述符交还」天然解耦。
 *   2. **描述符长度含 FCS**：`opts1[13:0]` 是线上长度（60 B 帧读 64），
 *      交付长度 = 它减 4。缓冲大小写的是 `R8169_RX_BUF_SIZE = 16383`
 *      （长度字段只有 14 位，16384 写不进去）。
 *   3. **环尾靠 `RingEnd` 位**，不是 `RDLEN`；重写 `opts1` 时必须保留它。
 *
 * 顺序纪律（Linux `rtl_hw_start()`，不接受「看起来等价」的重排）
 * ------------------------------------------------------------
 *   `RxMaxSize` / `RxDescStartAddr` 必须在 `Cfg9346` 解锁窗口内写；
 *   `ChipCmd.CmdRxEnb` **先使能**、`RxConfig` **后配置**。
 *
 * 内存纪律：环 4 KiB + 256 块 16 KiB 缓冲**逐块申请**（每块自己连续即可，
 * 不赌 4 MiB 整片连续）；任何一块失败都整体回滚，不留半套环。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"

#include "Scheduler/bq_system.h"                     // blocked_tasks_clamps_t
#include "Scheduler/kthread_abi.h"                   // block_if_equal_slot（D2）
#include "ktime.h"                                   // microsecond_polling
#include "log/printk.h"                              // klog::level
#include "memory/FreePagesAllocator.h"               // FreePagesAllocator
#include "memory/main_phyaddr_access_window.h"       // PHYACC_VA
#include "memory/memory_base.h"                      // page_state_t
#include "util/lock.h"                               // spinlock_interrupt_about_guard

namespace {

namespace regs  = r8169_abi::regs;
namespace rbits = r8169_abi::bits;
namespace dabi  = r8169_abi::desc;
namespace tabi  = r8169_abi::tally;

/// 一帧的错误位集合（`RxRES` 是汇总位，展开是 CRC / RUNT / RWT / FAE）。
/// 只要沾到任何一位就**不进分类、不入槽**：坏帧的载荷可能已经错了，
/// 交出去就是静默数据损坏（`Docs/r8169/rx_first_hop_draft.md` §3.3）。
constexpr uint32_t kRxFrameErrMask =
    dabi::RxRES | dabi::RxCRC | dabi::RxRUNT | dabi::RxRWT;

/// opts1 高位里「状态位」的并集（取样/对账用，不含 OWN/FS/LS 与长度）。
constexpr uint32_t kRxStatusMask =
    dabi::RxMAR | dabi::RxPAM | dabi::RxBAR | dabi::RxRWT | dabi::RxRES |
    dabi::RxRUNT | dabi::RxCRC | dabi::RxProtoMask | dabi::RxCSFailMask;

/// `RxConfig` 基值：Linux 对 VER_40..52 的取值 + 默认 accept。
/// `RX128_INT_EN` 表示「按 128 字节粒度报 RxOK」，所以**中断次数不能当帧数**
/// —— D0 根本没 arm 它，D1 的帧数也只数描述符。
constexpr uint32_t kRxConfigBase =
    rbits::RX128_INT_EN | rbits::RX_MULTI_EN | rbits::RX_DMA_BURST |
    rbits::RX_EARLY_OFF;

constexpr uint32_t kRxAcceptDefault =
    rbits::AcceptBroadcast | rbits::AcceptMulticast | rbits::AcceptMyPhys;

/// 交还描述符前的写屏障：先让 opts2 可见，最后一笔才立 OWN。
/// x86-64 是 TSO，这里只需要挡住编译器重排（Linux 用 `dma_wmb()`）。
inline void rx_store_fence() { __atomic_thread_fence(__ATOMIC_RELEASE); }
/// OWN 清零之后才允许读 length / 帧数据的负载屏障（Linux `dma_rmb()`）。
inline void rx_load_fence() { __atomic_thread_fence(__ATOMIC_ACQUIRE); }

/// 一次页对齐分配；失败不留半截指针。
bool alloc_pages(uint64_t bytes, uint32_t align_log2, phyaddr_t* pa_out,
                 uint8_t** va_out)
{
    if (pa_out == nullptr || va_out == nullptr || bytes == 0)
        return false;
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = align_log2;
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

uint16_t ether_type_at(const uint8_t* frame, uint32_t off)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(frame[off]) << 8) |
                                 static_cast<uint16_t>(frame[off + 1]));
}

using rx_class_t = net::rx_class_t;

struct rx_class_result_t {
    rx_class_t cls;
    uint16_t   ethertype;
    uint16_t   vlan_tci;
    uint8_t    flags;
};

/// 纯 14 B 头分类：不解析载荷、不做 ARP 应答、不看 IP 头。
/// `CPlusCmd.RxVlan=0`，tag 留在帧内，所以 `0x8100/0x88A8` 时按偏移 16
/// 取内层 EtherType，并单独记 `vlan_seen`（否则带 tag 的 SpDB 会被算 other）。
rx_class_result_t classify_frame(const uint8_t* frame, uint16_t len,
                                 r8169_device_v1_t::rx_stats_t& s)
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
        r.flags |= 1u;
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

/// v1 单设备 sink 表（与 e1000e 同构：自由函数注册、ISR 锁内只拷指针）。
struct rx_sink_entry_t {
    const net::rx_sink_ops* ops;
    void*                   ctx;
};

rx_sink_entry_t g_rx_sinks[net::kRxClassCount];
spinlock_cpp_t  g_rx_sink_lock;

/// RX 是否已起（`rx_start()` / `rx_arm()` 成功后置 true，stop 进入时置 false）。
/// 注册/注销只允许在这个窗口之外进行。
bool g_rx_active = false;

}  // namespace

// ════════════════════════════════════════════════════════════════
// 交还 / 取样
// ════════════════════════════════════════════════════════════════

void r8169_device_v1_t::rx_rearm(uint16_t idx)
{
    if (rx_.ring == nullptr || idx >= rx_desc_count)
        return;
    volatile dabi::rx_desc* d = rx_.ring + idx;
    const uint32_t eor =
        (static_cast<uint16_t>(idx + 1u) == rx_desc_count) ? dabi::RingEnd : 0u;

    d->opts2 = 0;
    rx_store_fence();
    // 长度写**缓冲大小**（14 位上限 16383），不是帧长。
    d->opts1 = dabi::DescOwn | eor | rx_buffer_bytes;
}

void r8169_device_v1_t::rx_take_sample(uint16_t idx, uint16_t len_with_fcs,
                                       uint16_t len_l2, uint32_t opts1,
                                       uint32_t opts2)
{
    if (rx_sample_count_ >= rx_sample_capacity)
        return;
    if (idx >= rx_desc_count || rx_.buf_pa[idx] == 0)
        return;

    rx_sample_t& s = rx_samples_[rx_sample_count_];
    s.len_with_fcs = len_with_fcs;
    s.len_l2       = len_l2;
    s.opts1        = opts1;
    s.opts2        = opts2;

    const auto* frame = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(rx_.buf_pa[idx])));
    const uint32_t copy = (len_l2 < rx_sample_header_bytes)
                              ? len_l2 : rx_sample_header_bytes;
    for (uint32_t i = 0; i < copy; ++i)
        s.hdr[i] = frame[i];
    for (uint32_t i = copy; i < rx_sample_header_bytes; ++i)
        s.hdr[i] = 0;
    ++rx_sample_count_;
}

const r8169_device_v1_t::rx_sample_t*
r8169_device_v1_t::rx_samples(uint32_t* count_out) const
{
    if (count_out != nullptr)
        *count_out = rx_sample_count_;
    return rx_samples_;
}

// ════════════════════════════════════════════════════════════════
// tally_dump — DTCCR 的 DMA 协议
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::tally_dump(rx_hw_counters_t* out)
{
    if (out == nullptr)
        return false;
    __builtin_memset(out, 0, sizeof(*out));
    if (regs_ == nullptr || rx_.tally_pa == 0 || rx_.tally_va == nullptr)
        return false;

    // Linux 注释：部分芯片在接收关掉时不肯 dump；`0xff` 说明芯片在省电态。
    const uint8_t cmd = read_reg8(regs::ChipCmd);
    if ((cmd & rbits::CmdRxEnb) == 0 || cmd == 0xFFu)
        return false;

    // 目标区清零：dump 若只写了部分字段，残留值会被误读成增量。
    volatile uint8_t* dst = rx_.tally_va;
    for (uint32_t i = 0; i < tabi::kBytes8168; ++i)
        dst[i] = 0;

    const uint64_t pa = rx_.tally_pa;
    write_reg(regs::CounterAddrHigh, static_cast<uint32_t>(pa >> 32));
    flush_mmio();                            // Linux `rtl_pci_commit()`
    write_reg(regs::CounterAddrLow, static_cast<uint32_t>(pa));
    write_reg(regs::CounterAddrLow,
              static_cast<uint32_t>(pa) | rbits::CounterDump);

    bool done = false;
    for (uint32_t i = 0; i < 1000; ++i) {
        if ((read_reg(regs::CounterAddrLow) & tabi::DTCCR_CMD_MASK) == 0) {
            done = true;
            break;
        }
        ktime::microsecond_polling(10);
    }
    if (!done) {
        log_line(klog::level::WARNING, "rx: tally dump timeout");
        return false;
    }

    rx_load_fence();                         // dump 完成 → 读 DMA 区

    uint8_t raw[tabi::kBytes8168];
    for (uint32_t i = 0; i < tabi::kBytes8168; ++i)
        raw[i] = dst[i];

    tabi::counters c{};
    __builtin_memcpy(&c, raw, sizeof(raw));

    out->valid       = true;
    out->rx_packets  = c.rx_packets;
    out->rx_errors   = c.rx_errors;
    out->rx_missed   = c.rx_missed;
    out->align_errors = c.align_errors;
    out->rx_unicast  = c.rx_unicast;
    out->rx_broadcast = c.rx_broadcast;
    out->rx_multicast = c.rx_multicast;
    out->tx_errors   = c.tx_errors;
    out->tx_underrun = c.tx_underrun;
    return true;
}

// ════════════════════════════════════════════════════════════════
// sink 注册表（自由函数 + net::device 成员入口，共用同一张表）
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_rx_sink_register(r8169_rx::rx_class_t cls,
                                  const r8169_rx::rx_sink_ops* ops,
                                  void* ctx)
{
    if (ops == nullptr || ops->deliver == nullptr)
        return SRC_LOC();
    if (cls >= net::rx_class_t::count)
        return SRC_LOC();
    if (g_rx_active)
        return SRC_LOC();               // RX 已起：拒绝运行期热插拔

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

loc_code_t r8169_rx_sink_unregister(r8169_rx::rx_class_t cls)
{
    if (cls >= net::rx_class_t::count)
        return SRC_LOC();
    if (g_rx_active)
        return SRC_LOC();

    const uint32_t idx = static_cast<uint32_t>(cls);
    spinlock_interrupt_about_guard g(g_rx_sink_lock);
    g_rx_sinks[idx].ops = nullptr;
    g_rx_sinks[idx].ctx = nullptr;
    return 0;
}

loc_code_t r8169_device_v1_t::rx_sink_register(net::rx_class_t cls,
                                               const net::rx_sink_ops* ops,
                                               void* ctx)
{
    return r8169_rx_sink_register(cls, ops, ctx);
}

loc_code_t r8169_device_v1_t::rx_sink_unregister(net::rx_class_t cls)
{
    return r8169_rx_sink_unregister(cls);
}

// ════════════════════════════════════════════════════════════════
// rx_setup — 环 / RxMaxSize / RDSA / CmdRxEnb / RxConfig / MAR
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::rx_setup()
{
    if (regs_ == nullptr || phase_ != phase_t::tx_ready)
        return SRC_LOC();
    if (rx_.state == rx_state_t::ready)
        return SRC_LOC();                    // 幂等由调用方（作业）保证

    const uint64_t ring_bytes = uint64_t(rx_desc_count) * sizeof(dabi::rx_desc);

    phyaddr_t ring_pa = 0;
    uint8_t* ring_va = nullptr;
    if (!alloc_pages(ring_bytes, 12, &ring_pa, &ring_va))
        return SRC_LOC();

    auto* ring = reinterpret_cast<dabi::rx_desc*>(ring_va);
    __builtin_memset(static_cast<void*>(ring), 0, ring_bytes);   // 字节环：允许

    // 缓冲逐块申请：每块 16 KiB 自身连续即可，不要求整片 4 MiB。
    uint32_t allocated = 0;
    for (; allocated < rx_desc_count; ++allocated) {
        phyaddr_t bpa = 0;
        uint8_t* bva = nullptr;
        if (!alloc_pages(rx_max_size_reg, 12, &bpa, &bva))
            break;
        rx_.buf_pa[allocated] = bpa;
        ring[allocated].addr  = bpa;
        ring[allocated].opts2 = 0;
        ring[allocated].opts1 = dabi::DescOwn | rx_buffer_bytes;
    }
    if (allocated != rx_desc_count) {
        log_line(klog::level::ERROR,
                 "rx: buffer alloc failed at %u/%u (16 KiB each)",
                 static_cast<unsigned>(allocated),
                 static_cast<unsigned>(rx_desc_count));
        for (uint32_t i = 0; i < allocated; ++i)
            (void)FreePagesAllocator::free(rx_.buf_pa[i], rx_max_size_reg);
        rx_.buf_pa[allocated] = 0;
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        return SRC_LOC();
    }

    // 环尾：最后一格打 RingEnd（重写 opts1 时由 `rx_rearm()` 保留）。
    ring[rx_desc_count - 1].opts1 |= dabi::RingEnd;

    // tally dump 的目标页（64 B 对齐由页对齐覆盖）。
    phyaddr_t tally_pa = 0;
    uint8_t* tally_va = nullptr;
    if (!alloc_pages(4096, 12, &tally_pa, &tally_va)) {
        for (uint32_t i = 0; i < rx_desc_count; ++i)
            (void)FreePagesAllocator::free(rx_.buf_pa[i], rx_max_size_reg);
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        return SRC_LOC();
    }
    for (uint32_t i = 0; i < 4096; ++i)
        tally_va[i] = 0;

    rx_.ring_pa = ring_pa;
    rx_.ring = ring;
    rx_.next_to_clean = 0;
    rx_.tally_pa = tally_pa;
    rx_.tally_va = tally_va;

    // 交还前的写屏障：描述符内容必须先于硬件取指可见。
    rx_store_fence();

    // ── 回读基线（判据用，不是「配了就该生效」）────────────────────
    rx_report_.buffer_bytes    = rx_max_size_reg;
    rx_report_.ring_pa         = ring_pa;
    rx_report_.buf0_pa         = rx_.buf_pa[0];
    rx_report_.ring0_addr      = ring[0].addr;
    rx_report_.rxconfig_before = read_reg(regs::RxConfig);
    rx_report_.cpluscmd_before = read_reg16(regs::CPlusCmd);
    rx_report_.misc_before     = read_reg(regs::MISC);

    // ① Cfg9346 解锁：RxMaxSize / RDSA 必须在这个窗口内写。
    write_reg8(regs::Cfg9346, static_cast<uint8_t>(rbits::Cfg9346_Unlock));

    // ② RxMaxSize = 16384（Linux: R8169_RX_BUF_SIZE + 1）。
    write_reg16(regs::RxMaxSize, static_cast<uint16_t>(rx_max_size_reg));

    // ③ CPlusCmd：按契约关掉 RX 侧的 VLAN 剥离与校验和卸载。
    //    Linux probe 期保留 CPCMD_MASK 里的这两位（features 再决定）；
    //    我们的交付契约是「tag 留在帧内、校验和走软件」，所以显式清。
    write_reg16(regs::CPlusCmd,
                static_cast<uint16_t>(read_reg16(regs::CPlusCmd) &
                                      ~(rbits::RxVlan | rbits::RxChkSum)));

    // ④ RDSA：Linux 的 magic spell 是先 high 后 low。
    write_reg(regs::RxDescAddrHigh,
              static_cast<uint32_t>(ring_pa >> 32));
    write_reg(regs::RxDescAddrLow,
              static_cast<uint32_t>(ring_pa & 0xFFFFFFFFu));
    flush_mmio();

    write_reg8(regs::Cfg9346, static_cast<uint8_t>(rbits::Cfg9346_Lock));
    flush_mmio();

    const uint64_t rdsa_back =
        static_cast<uint64_t>(read_reg(regs::RxDescAddrLow)) |
        (static_cast<uint64_t>(read_reg(regs::RxDescAddrHigh)) << 32);
    rx_report_.rdsa_readback = rdsa_back;
    if (rdsa_back != ring_pa) {
        log_line(klog::level::ERROR,
                 "rx: RDSA write-back mismatch (wrote 0x%lx read 0x%lx)",
                 static_cast<unsigned long>(ring_pa),
                 static_cast<unsigned long>(rdsa_back));
        (void)FreePagesAllocator::free(tally_pa, 4096);
        rx_.tally_pa = 0;
        rx_.tally_va = nullptr;
        for (uint32_t i = 0; i < rx_desc_count; ++i)
            (void)FreePagesAllocator::free(rx_.buf_pa[i], rx_max_size_reg);
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        rx_.ring_pa = 0;
        rx_.ring = nullptr;
        return SRC_LOC();
    }

    // ⑤ 先使能（Linux `ChipCmd = CmdTxEnb | CmdRxEnb`；TX 已由 tx_setup 置位，
    //    这里只 OR 自己的那一半，绝不整写 —— 否则会把 TE 抹掉）。
    write_reg8(regs::ChipCmd,
               static_cast<uint8_t>(read_reg8(regs::ChipCmd) |
                                    rbits::CmdRxEnb));
    flush_mmio();

    // ⑥ 后配置 RxConfig（accept 只占低 4 位，基值不动）。
    write_reg(regs::RxConfig, kRxConfigBase | kRxAcceptDefault);

    // ⑦ 组播哈希全通（Linux `rx_mode` 的默认 mc_filter）。**只有两个 dword**
    //    （MAR0 / MAR0+4）；csr.hpp 里「8 个 dword」的注释是错的，
    //    照它写会把 DTCCR(0x10) 与 TNPDS(0x20) 一起踩掉。
    write_reg(regs::MAR0, 0xFFFFFFFFu);
    write_reg(regs::MAR0 + 4, 0xFFFFFFFFu);
    flush_mmio();

    rx_report_.rxconfig_after    = read_reg(regs::RxConfig);
    rx_report_.rxmaxsize_readback = read_reg16(regs::RxMaxSize);
    rx_report_.mar0              = read_reg(regs::MAR0);
    rx_report_.mar4              = read_reg(regs::MAR0 + 4);
    rx_report_.chipcmd_readback  = read_reg8(regs::ChipCmd);
    rx_report_.cpluscmd_after    = read_reg16(regs::CPlusCmd);
    rx_report_.misc_after        = read_reg(regs::MISC);

    // 每次 arm/setup 都是一个新的观测窗口：统计与取样清零，否则报告里
    // 的 drained/enqueued 会跨窗口累加，计数恒等式当场失效。
    __builtin_memset(&rx_stats_, 0, sizeof rx_stats_);
    rx_sample_count_ = 0;

    rx_.state = rx_state_t::ready;

    // ⑧ 硬件基线（tally 只在 CmdRxEnb=1 时可读）。
    (void)tally_dump(&rx_report_.at_setup);

    log_line(klog::level::INFO,
             "rx: setup ok ring_pa=0x%lx buf=%u rdsa=0x%lx rxconfig=0x%08x "
             "rxmaxsize=%u cpluscmd=0x%04x chipcmd=0x%02x mar=0x%08x/0x%08x",
             static_cast<unsigned long>(ring_pa),
             static_cast<unsigned>(rx_max_size_reg),
             static_cast<unsigned long>(rdsa_back),
             static_cast<unsigned>(rx_report_.rxconfig_after),
             static_cast<unsigned>(rx_report_.rxmaxsize_readback),
             static_cast<unsigned>(rx_report_.cpluscmd_after),
             static_cast<unsigned>(rx_report_.chipcmd_readback),
             static_cast<unsigned>(rx_report_.mar0),
             static_cast<unsigned>(rx_report_.mar4));
    return 0;
}

// ════════════════════════════════════════════════════════════════
// rx_teardown
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::rx_teardown()
{
    if (rx_.state != rx_state_t::ready || regs_ == nullptr)
        return 0;                            // 幂等

    // ① 最后的硬件快照：`CmdRxEnb=0` 之后部分芯片不肯 dump。
    (void)tally_dump(&rx_report_.at_teardown);

    // ② 停接收，给在飞 DMA 10 ms 落地（Linux `e1000e_down` 同量级）。
    write_reg8(regs::ChipCmd,
               static_cast<uint8_t>(read_reg8(regs::ChipCmd) &
                                    ~rbits::CmdRxEnb));
    flush_mmio();
    ktime::microsecond_polling(10000);

    // ③ 零化 RDSA 并回读（复位不清环基址，真机已证）。
    const uint64_t ring_pa = rx_.ring_pa;
    for (uint32_t i = 0; i < 100; ++i) {
        write_reg(regs::RxDescAddrHigh, 0);
        write_reg(regs::RxDescAddrLow, 0);
        flush_mmio();
        if (read_reg(regs::RxDescAddrHigh) == 0 &&
            read_reg(regs::RxDescAddrLow) == 0)
            break;
        ktime::microsecond_polling(100);
    }
    if (read_reg(regs::RxDescAddrLow) != 0 ||
        read_reg(regs::RxDescAddrHigh) != 0) {
        log_line(klog::level::ERROR,
                 "rx: RDSA did not zero (high=0x%08x low=0x%08x)",
                 static_cast<unsigned>(read_reg(regs::RxDescAddrHigh)),
                 static_cast<unsigned>(read_reg(regs::RxDescAddrLow)));
    }

    // ④ 摘指针后再释放：顺序反了就是让硬件往已释放的页里写。
    const uint64_t ring_bytes = uint64_t(rx_desc_count) * sizeof(dabi::rx_desc);
    for (uint32_t i = 0; i < rx_desc_count; ++i) {
        if (rx_.buf_pa[i] != 0) {
            (void)FreePagesAllocator::free(rx_.buf_pa[i], rx_max_size_reg);
            rx_.buf_pa[i] = 0;
        }
    }
    if (ring_pa != 0)
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
    if (rx_.tally_pa != 0)
        (void)FreePagesAllocator::free(rx_.tally_pa, 4096);

    rx_.ring_pa = 0;
    rx_.ring = nullptr;
    rx_.tally_pa = 0;
    rx_.tally_va = nullptr;
    rx_.state = rx_state_t::off;
    rx_.armed = false;      // 环没了，armed 标志不能留成 true（诊断会撒谎）

    log_line(klog::level::INFO, "rx: teardown ok");
    return 0;
}

// ════════════════════════════════════════════════════════════════
// rx_poll — 非交付式环扫描（RX4 之后不再对外暴露为命令；
// 保留给内核内诊断使用，与 ISR 的 rx_drain 共用 rx_scan）
// ════════════════════════════════════════════════════════════════

uint32_t r8169_device_v1_t::rx_poll(uint32_t max_frames)
{
    return rx_scan(max_frames, /*deliver=*/false, nullptr);
}

uint32_t r8169_device_v1_t::rx_drain(bool* woke_out)
{
    return rx_scan(0, /*deliver=*/true, woke_out);
}

uint64_t r8169_device_v1_t::rx_slot_wait()
{
    if (!rx_.slot_ready)
        return 0;

    uint64_t empty_token = 0;
    {
        spinlock_interrupt_about_guard g(rx_slot_lock_);
        if (rx_.slot_head != rx_.slot_tail)
            return 0;                  // take 与 wait 之间到了帧
        empty_token = rx_.slot_tail;
    }

    // 判谓词 + 落槽由 `block_if_equal_slot` 在**同一把** `rx_slot_lock_`
    // 内完成；ISR 入槽与取 consumer 也在这把锁里，所以不存在
    // 「消费者读到空、ISR 看不到等待者」的窗口。
    return block_if_equal_slot(&rx_slot_lock_, &rx_.slot_consumer,
                               &rx_.slot_head, empty_token,
                               task::event_type_t::wait_other);
}

uint32_t r8169_device_v1_t::rx_scan(uint32_t max_frames, bool deliver,
                                    bool* woke_out)
{
    if (woke_out != nullptr)
        *woke_out = false;
    if (rx_.state != rx_state_t::ready || rx_.ring == nullptr)
        return 0;

    const uint32_t budget =
        (max_frames == 0 || max_frames > rx_desc_count) ? rx_desc_count
                                                       : max_frames;

    uint32_t drained = 0;
    while (drained < budget) {
        const uint16_t idx = rx_.next_to_clean;
        volatile dabi::rx_desc* d = rx_.ring + idx;

        const uint32_t opts1 = d->opts1;
        if ((opts1 & dabi::DescOwn) != 0)
            break;                    // 环按序完成：队首没交还，后面更没有

        rx_load_fence();              // OWN 清 → 才允许读长度/状态/数据

        const uint32_t opts2      = d->opts2;
        const uint32_t len_with_fcs =
            static_cast<uint32_t>(opts1 & dabi::DESC_LEN_MASK);

        ++rx_stats_.frames;
        rx_stats_.err_bits_ored |= (opts1 & kRxStatusMask);

        if (len_with_fcs == rx_buffer_bytes)
            ++rx_stats_.len_saturated;

        bool good = false;
        if ((opts1 & (dabi::FirstFrag | dabi::LastFrag)) !=
            (dabi::FirstFrag | dabi::LastFrag)) {
            ++rx_stats_.fragmented;   // 一帧跨多描述符：本契约不成立
        } else if ((opts1 & kRxFrameErrMask) != 0) {
            ++rx_stats_.bad_frame;    // RxRES/CRC/RUNT/RWT：绝不进分类
        } else if (len_with_fcs < 64) {
            ++rx_stats_.runt;
        } else if (len_with_fcs > rx_buffer_bytes) {
            ++rx_stats_.oversize;     // 理论上不会发生（硬件不会写超缓冲）
        } else {
            good = true;
        }

        if (good) {
            const uint16_t len_l2 =
                static_cast<uint16_t>(len_with_fcs - 4u);   // 去 FCS
            const auto* frame = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(rx_.buf_pa[idx])));

            rx_stats_.bytes += len_l2;
            if (len_l2 < rx_stats_.min_len) rx_stats_.min_len = len_l2;
            if (len_l2 > rx_stats_.max_len) rx_stats_.max_len = len_l2;

            rx_take_sample(idx, static_cast<uint16_t>(len_with_fcs), len_l2,
                           opts1, opts2);
            const rx_class_result_t cls =
                classify_frame(frame, len_l2, rx_stats_);

            if (deliver) {
                // 正式 RX：已注册 sink 先拿；没有 sink 才回落到 D1 槽环
                // （SpDB 一类专属）。两者互斥，避免同一帧投递两次。
                net::rx_sink_ops sink{};
                void* sink_ctx = nullptr;
                const uint32_t ci = static_cast<uint32_t>(cls.cls);
                {
                    spinlock_interrupt_about_guard g(g_rx_sink_lock);
                    if (g_rx_sinks[ci].ops != nullptr) {
                        sink = *g_rx_sinks[ci].ops;
                        sink_ctx = g_rx_sinks[ci].ctx;
                    }
                }

                if (sink.deliver != nullptr) {
                    net::rx_frame_view_t view{};
                    view.data      = frame;
                    view.len       = len_l2;
                    view.ethertype = cls.ethertype;
                    view.vlan_tci  = cls.vlan_tci;
                    view.flags     = cls.flags;
                    const uint32_t r = sink.deliver(sink_ctx, &view);
                    ++rx_stats_.sink_delivered;
                    if ((r & net::kRxSinkWoke) != 0) {
                        ++rx_stats_.sink_woke;
                        if (woke_out != nullptr)
                            *woke_out = true;
                    }
                } else if (rx_.slot_ready && cls.cls == net::rx_class_t::spdb) {
                    bool woke = false;
                    (void)rx_slot_enqueue(frame, len_l2, &woke);
                    if (woke && woke_out != nullptr)
                        *woke_out = true;
                } else {
                    ++rx_stats_.unhandled[ci];
                    // 过渡期兼容：D1 的计数恒等式按 cls_dropped 闭合。
                    if (rx_.slot_ready)
                        ++rx_stats_.cls_dropped;
                }
            }
        }

        rx_rearm(idx);
        rx_.next_to_clean = next_rx_index(rx_.next_to_clean);
        ++drained;
    }

    return drained;
}

// ════════════════════════════════════════════════════════════════
// rx_start / rx_stop（正式 RX 生命周期，S0）
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::rx_start()
{
    if (regs_ == nullptr || phase_ != phase_t::tx_ready)
        return SRC_LOC();
    if (rx_.state == rx_state_t::ready)
        return 0;                            // 幂等

    if (rx_setup() != 0)
        return SRC_LOC();                    // rx_setup 内部已回滚

    // EN 之后才开中断：早开只会收到上一任的残留原因。
    // 只 OR 自己的原因位，绝不动 TX 位；`intr_mask_armed_` 是唯一真值源。
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        intr_mask_armed_ =
            static_cast<uint16_t>(intr_mask_armed_ | rx_intr_mask);
        if (msix_active_)
            write_reg16(regs::IntrMask, intr_mask_armed_);
    }
    flush_mmio();

    rx_.armed = true;
    g_rx_active = true;

    log_line(klog::level::INFO, "rx: start ok ring_pa=0x%lx irq_mask=0x%04x",
             static_cast<unsigned long>(rx_.ring_pa),
             static_cast<unsigned>(intr_mask_armed_));
    return 0;
}

loc_code_t r8169_device_v1_t::rx_stop()
{
    if (regs_ == nullptr)
        return 0;

    g_rx_active = false;
    const bool was_ready = (rx_.state == rx_state_t::ready);
    bool was_armed = false;
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        was_armed = (intr_mask_armed_ & rx_intr_mask) != 0;
    }
    if (!was_ready && !was_armed)
        return 0;                            // 从未 start：幂等成功

    // ① 先断新 DMA，后续 ISR 只处理已经完成的描述符。
    write_reg8(regs::ChipCmd,
               static_cast<uint8_t>(read_reg8(regs::ChipCmd) &
                                    ~rbits::CmdRxEnb));
    flush_mmio();

    // ② 摘 RX 掩码并写回（只按位清，不动 TX 位；ISR 出口用同一把锁）。
    {
        spinlock_interrupt_about_guard g(intr_mask_lock_);
        intr_mask_armed_ =
            static_cast<uint16_t>(intr_mask_armed_ & ~rx_intr_mask);
        if (msix_active_)
            write_reg16(regs::IntrMask, intr_mask_armed_);
    }
    flush_mmio();

    // ③ 有界等已经进入 ISR 的那一发退出。
    const uint64_t deadline = ktime::get_microsecond_stamp() + 5000ull;
    while (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0 &&
           ktime::get_microsecond_stamp() < deadline)
        ktime::microsecond_polling(50);

    // ④ 在拆环之前叫醒各前端消费者：否则它们会永远等一个不存在的环。
    {
        net::rx_sink_ops quiesce_ops[net::kRxClassCount] = {};
        void*            quiesce_ctx[net::kRxClassCount] = {};
        uint32_t         n = 0;
        {
            spinlock_interrupt_about_guard g(g_rx_sink_lock);
            for (uint32_t i = 0; i < net::kRxClassCount; ++i) {
                if (g_rx_sinks[i].ops != nullptr &&
                    g_rx_sinks[i].ops->quiesce != nullptr) {
                    quiesce_ops[n] = *g_rx_sinks[i].ops;
                    quiesce_ctx[n] = g_rx_sinks[i].ctx;
                    ++n;
                }
            }
        }
        for (uint32_t i = 0; i < n; ++i)
            quiesce_ops[i].quiesce(quiesce_ctx[i]);
    }

    // ⑤ 拆环（内部：dump tally → 停 CmdRxEnb → 10 ms → 零化 RDSA → 释放）。
    rx_.armed = false;
    const loc_code_t rc = was_ready ? rx_teardown() : loc_code_t{};

    log_line(klog::level::INFO, "rx: stop ok irq_mask=0x%04x",
             static_cast<unsigned>(intr_mask_armed_));
    return rc;
}

// ════════════════════════════════════════════════════════════════
// D1 槽环：入槽 / 取槽 / 快照
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::rx_slot_enqueue(const uint8_t* frame, uint16_t len,
                                        bool* woke_out)
{
    if (woke_out != nullptr)
        *woke_out = false;
    if (frame == nullptr || !rx_.slot_ready)
        return false;

    bool enqueued = false;
    task* wake = nullptr;
    {
        // ISR 侧 IF 已为 0；guard 只是把「保存/恢复中断状态」的纪律统一。
        spinlock_interrupt_about_guard g(rx_slot_lock_);

        if (len > rx_.slot_stride) {
            ++rx_.slot_oversize;          // 帧比槽步长大：丢，不截断
        } else if (rx_.slot_head - rx_.slot_tail >= rx_.slot_depth) {
            ++rx_.slot_dropped;           // 槽满：丢**最新**，描述符照常交还
        } else {
            const uint32_t slot =
                static_cast<uint32_t>(rx_.slot_head % rx_.slot_depth);
            rx_.slot_len[slot] = len;
            auto* dst = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(rx_.slot_pa[slot])));
            __builtin_memcpy(static_cast<void*>(dst), frame, len);
            ++rx_.slot_head;
            ++rx_.slot_enqueued;
            enqueued = true;

            // D2：一次 drain 只取走一个等待者。取走后立刻置空，消费者被唤醒
            // 可以马上重新落槽；若被同一次 drain 的后续入槽覆盖成 nullptr，
            // 任务会永远睡着（e1000e 2026-11-30 首跑事故）。
            if (rx_.slot_consumer != nullptr) {
                wake = rx_.slot_consumer;
                rx_.slot_consumer = nullptr;
                ++rx_.slot_wake_calls;
            }
        }
    }
    // 锁内只取槽，出锁才 flush：`bq_flush_pending` 内部要取
    // task_lock → sched_lock（与 TX `reclaim_core` 同一套两段式）。
    if (wake != nullptr) {
        blocked_tasks_clamps_t clamp;
        clamp.arr[0] = wake;
        clamp.batch_count = 1;
        bq_flush_pending(&clamp);
        if (woke_out != nullptr)
            *woke_out = true;
    }
    return enqueued;
}

bool r8169_device_v1_t::rx_slot_take(uint8_t* dst, uint32_t cap,
                                     uint16_t* len_out)
{
    if (dst == nullptr || len_out == nullptr || !rx_.slot_ready)
        return false;

    spinlock_interrupt_about_guard g(rx_slot_lock_);
    if (rx_.slot_tail == rx_.slot_head)
        return false;

    const uint32_t slot =
        static_cast<uint32_t>(rx_.slot_tail % rx_.slot_depth);
    const uint16_t len = rx_.slot_len[slot];
    *len_out = len;

    uint32_t copy = len;
    if (copy > cap)
        copy = cap;
    const auto* src = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(rx_.slot_pa[slot])));
    __builtin_memcpy(static_cast<void*>(dst), src, copy);

    ++rx_.slot_tail;
    ++rx_.slot_consumed;
    return true;
}

r8169_device_v1_t::rx_slot_stats_t r8169_device_v1_t::rx_slot_stats() const
{
    rx_slot_stats_t s{};
    spinlock_interrupt_about_guard g(const_cast<spinlock_cpp_t&>(rx_slot_lock_));
    s.depth     = rx_.slot_depth;
    s.stride    = rx_.slot_stride;
    s.head      = rx_.slot_head;
    s.tail      = rx_.slot_tail;
    s.enqueued  = rx_.slot_enqueued;
    s.consumed  = rx_.slot_consumed;
    s.dropped   = rx_.slot_dropped;
    s.oversize  = rx_.slot_oversize;
    s.wake_calls = rx_.slot_wake_calls;
    s.wake_safety = rx_.slot_wake_safety;
    s.consumer_waiting = (rx_.slot_consumer != nullptr);
    s.ready     = rx_.slot_ready;
    return s;
}

// ════════════════════════════════════════════════════════════════
// rx_arm / rx_disarm（D1 过渡脚手架）
//
// S0 起 RX 由 `online()` 常开：`rx_arm()` 在环已 ready 时**只挂槽环**，
// 不再重复建环/开中断；`rx_disarm()` 也只摘槽环，不拆 online 拥有的环。
// 只有「online 没开 RX、由 rx_arm 自己起环」时才由 disarm 负责 rx_stop。
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::rx_arm(uint32_t depth, uint32_t stride)
{
    if (regs_ == nullptr || phase_ != phase_t::tx_ready)
        return SRC_LOC();
    if (rx_.slot_ready)
        return SRC_LOC();
    if (depth == 0 || depth > rx_slot_depth_max)
        return SRC_LOC();
    if (stride < 64 || stride > rx_slot_stride_max)
        return SRC_LOC();

    // ① 槽环缓冲区逐槽申请：16 MiB 整片连续在本机未证过，而「每槽连续」
    //    就够（槽之间不需要连续）。失败整体回滚，不退化。
    uint32_t allocated = 0;
    for (; allocated < depth; ++allocated) {
        phyaddr_t pa = 0;
        uint8_t* va = nullptr;
        if (!alloc_pages(stride, 12, &pa, &va))
            break;
        rx_.slot_pa[allocated] = pa;
    }
    if (allocated != depth) {
        log_line(klog::level::ERROR,
                 "rx: slot alloc failed at %u/%u (stride=%u)",
                 static_cast<unsigned>(allocated), static_cast<unsigned>(depth),
                 static_cast<unsigned>(stride));
        for (uint32_t i = 0; i < allocated; ++i) {
            (void)FreePagesAllocator::free(rx_.slot_pa[i], stride);
            rx_.slot_pa[i] = 0;
        }
        return SRC_LOC();
    }

    // ② 槽环先发布：ISR 一旦起来就会往里写。计数清零在这里做，
    //    `rx_setup()` 之后才 arm 中断（顺序见步骤 ④）。
    {
        spinlock_interrupt_about_guard g(rx_slot_lock_);
        rx_.slot_depth    = depth;
        rx_.slot_stride   = stride;
        rx_.slot_head     = 0;
        rx_.slot_tail     = 0;
        rx_.slot_enqueued = 0;
        rx_.slot_consumed = 0;
        rx_.slot_dropped  = 0;
        rx_.slot_oversize = 0;
        rx_.slot_consumer = nullptr;
        rx_.slot_ready    = true;
    }

    // ③ 硬件环：online 已常开时只挂槽环；否则自己起环（旧 D1 路径）。
    bool started_here = false;
    if (rx_.state != rx_state_t::ready) {
        if (rx_start() != 0) {
            for (uint32_t i = 0; i < depth; ++i) {
                (void)FreePagesAllocator::free(rx_.slot_pa[i], stride);
                rx_.slot_pa[i] = 0;
            }
            {
                spinlock_interrupt_about_guard g(rx_slot_lock_);
                rx_.slot_ready = false;
                rx_.slot_depth = 0;
            }
            return SRC_LOC();
        }
        started_here = true;
    }
    rx_.arm_started_rx = started_here;

    log_line(klog::level::INFO,
             "rx: arm ok depth=%u stride=%u ring_pa=0x%lx irq_mask=0x%04x",
             static_cast<unsigned>(depth), static_cast<unsigned>(stride),
             static_cast<unsigned long>(rx_.ring_pa),
             static_cast<unsigned>(intr_mask_armed_));
    return 0;
}

loc_code_t r8169_device_v1_t::rx_disarm()
{
    if (regs_ == nullptr)
        return 0;

    // ① 如果 RX 是 rx_arm 自己起的，先按正式路径停掉（停 CmdRxEnb →
    //    摘掩码 → 等 in-flight ISR/DMA → sink quiesce → 拆环）。
    //    online 常开的环不归 disarm 所有：只摘槽环，RX 继续跑。
    const bool owned = rx_.arm_started_rx;
    rx_.arm_started_rx = false;
    if (owned) {
        (void)rx_stop();
    } else if (rx_.state == rx_state_t::ready) {
        // online 常开时 RX 不归 disarm 停：但仍要在环还活着时抓一次
        // tally 快照，否则 D1 报告的前后差恒为 0（tally 只在
        // `CmdRxEnb=1` 时可读）。
        (void)tally_dump(&rx_report_.at_teardown);
    }

    // ② 先摘槽环（持锁把 ready 置假，`rx_slot_enqueue` 在同一把锁内
    //    复查，所以置假之后不会再有新的拷贝），再释放缓冲。
    const uint32_t depth  = rx_.slot_depth;
    const uint32_t stride = rx_.slot_stride;
    task* wake = nullptr;
    {
        spinlock_interrupt_about_guard g(rx_slot_lock_);
        rx_.slot_ready = false;
        rx_.slot_depth = 0;
        rx_.slot_stride = 0;
        wake = rx_.slot_consumer;      // 防御性：正常路径消费者自己在跑
        rx_.slot_consumer = nullptr;
    }
    for (uint32_t i = 0; i < depth; ++i) {
        if (rx_.slot_pa[i] != 0) {
            (void)FreePagesAllocator::free(rx_.slot_pa[i], stride);
            rx_.slot_pa[i] = 0;
        }
    }
    if (wake != nullptr) {
        blocked_tasks_clamps_t clamp;
        clamp.arr[0] = wake;
        clamp.batch_count = 1;
        bq_flush_pending(&clamp);
    }

    log_line(klog::level::INFO, "rx: disarm ok irq_mask=0x%04x",
             static_cast<unsigned>(intr_mask_armed_));
    return 0;
}
