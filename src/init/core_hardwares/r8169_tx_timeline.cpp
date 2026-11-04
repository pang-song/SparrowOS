/**
 * r8169_tx_timeline.cpp — W-C1（完成信号时序分层）+ W-W1（RMON 自证）
 *
 * 契约与安全边界见 r8169_tx_timeline.h。
 *
 * 结构：
 *   1. bring-up：定位 → 开窗 → BusMaster → 分配环/帧缓冲 → 复位 →
 *      写 TSAD/ChipCmd/TxConfig → PHY 固件 + 自协商 → 等链路
 *   2. W-W1 基线 dump（发帧前）
 *   3. W-C1 主循环：每帧记 5 个时刻，逐帧一行；跑完出四路分布
 *   4. W-W1 收尾 dump（发帧后），与基线对账
 *   5. 收尾：停 TX → 复位 → 归还 DMA → 关窗 → 资源归零核对
 *
 * 时间口径：一律 `timing::ns_timer`（TSC），所有时刻都是"相对本帧计时起点"的
 * 纳秒数；`now_us()` 只用于超时判定（W-T1 已证明它有 ~10 µs 粒度地板，
 * 不能当尺子）。
 *
 * 日志预算（§1.4）：每帧一行、每类信号一行分布、RMON 只落有变化的字段。
 */
#include "init/core_hardwares/r8169/r8169_tx_timeline.h"

#include "init/core_hardwares/r8169/r8169_controller.h"
#include "init/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "init/core_hardwares/r8169/r8169_phy.h"
#include "init/core_hardwares/r8169/r8169_phy_fw.h"
#include "init/core_hardwares/r8169/r8169_regs.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */
#include "util/ns_timer.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

// ── 帧与节奏 ──────────────────────────────────────────────────────
constexpr uint32_t kFrames = 12;              // 统计样本数
// 帧间隔必须大于"最慢的那一路信号"，否则后一帧会盖掉前一帧的信号来源。
// 历史上 TxOK 约 100 ms，取 400 ms 留余量；这个值同时就是 W-C2 的起点。
constexpr uint32_t kFrameGapMs = 400;
// 单帧四个信号的观测预算。给 500 ms：足够覆盖已知 ~100 ms，又能让真卡死
// 在合理时间内暴露。
constexpr uint32_t kFrameBudgetUs = 500000;
// PHY 等链路预算（与 tx_hello 同一口径：真机最长 4.9 s）。
constexpr uint32_t kPhyLinkTimeoutMs = 8000;

// 最小以太网帧（RTL8168 不替软件补 padding，见 tx_hello 的教训）。
constexpr uint32_t kEthZLen = 60;
constexpr uint32_t kMacHeaderLen = 14;
constexpr char     kPayload[] = "Hello,World";
constexpr uint32_t kPayloadLen = sizeof(kPayload) - 1u;
constexpr uint32_t kFrameLen =
    (kMacHeaderLen + kPayloadLen < kEthZLen) ? kEthZLen
                                             : (kMacHeaderLen + kPayloadLen);

// ── RMON 计数器布局（Linux `struct rtl8169_counters` 的 8168 段）──────
// 来源：Linus tree drivers/net/ethernet/realtek/r8169_main.c 的
// `struct rtl8169_counters`（8125 新增字段在 0x40 之后，本芯片不消费）。
constexpr uint32_t kRmonTxPackets   = 0x00;   // u64
constexpr uint32_t kRmonRxPackets   = 0x08;   // u64
constexpr uint32_t kRmonTxErrors    = 0x10;   // u64
constexpr uint32_t kRmonRxErrors    = 0x18;   // u32
constexpr uint32_t kRmonRxMissed    = 0x1c;   // u16
constexpr uint32_t kRmonAlignErrors = 0x1e;   // u16
constexpr uint32_t kRmonTxAborted   = 0x3c;   // u16
constexpr uint32_t kRmonTxUnderrun  = 0x3e;   // u16

uint64_t rd64(const volatile uint8_t* p, uint32_t off)
{
    return *reinterpret_cast<const volatile uint64_t*>(p + off);
}
uint32_t rd32(const volatile uint8_t* p, uint32_t off)
{
    return *reinterpret_cast<const volatile uint32_t*>(p + off);
}
uint16_t rd16(const volatile uint8_t* p, uint32_t off)
{
    return *reinterpret_cast<const volatile uint16_t*>(p + off);
}

/// 一帧的四个"首次可见"时刻（ns，相对本帧计时起点；0xFFFF... = 没看到）。
/**
 * 一帧的观测结果（时刻都是 ns，相对本帧计时起点）。
 *
 * 为什么 `MCU.TX_EMPTY` / `TXCFG_EMPTY` 要看**先 busy 再 empty**：
 * 空闲时这两位本来就是 1（FIFO 空的），门铃后立刻读也是 1 —— 直接记
 * "首次为 1"永远得到 0 ns，毫无信息量。有意义的量是"先看到 0（忙）、
 * 再看到 1（排空）"，才是真正的排空时刻。
 */
struct frame_trace {
    uint64_t doorbell = timing::ns_timer::invalid;   // 门铃写下去之后的时刻
    uint64_t txok = timing::ns_timer::invalid;       // IntrStatus.TxOK 首次置起
    uint64_t own = timing::ns_timer::invalid;        // 描述符 OWN 首次看到被清
    uint64_t tx_empty = timing::ns_timer::invalid;   // MCU.TX_EMPTY：忙过之后回到 1
    uint64_t cfg_empty = timing::ns_timer::invalid;  // TXCFG_EMPTY：忙过之后回到 1
    bool     mcu_busy = false;    // 见过 MCU.TX_EMPTY == 0
    bool     cfg_busy = false;    // 见过 TxConfig.TXCFG_EMPTY == 0
    uint32_t iters = 0;           // 本轮询循环跑了几圈（换算"每圈多少 ns"）
    bool     timed_out = false;
    uint16_t intr_at_end = 0;
    uint8_t  mcu_at_end = 0;
    uint32_t txcfg_at_end = 0;
    uint32_t opts1_at_end = 0;
    uint8_t  chipcmd_at_end = 0;
};

void sort_u64(uint64_t* a, uint32_t n)
{
    for (uint32_t i = 1; i < n; ++i) {
        const uint64_t v = a[i];
        uint32_t j = i;
        while (j > 0 && a[j - 1] > v) {
            a[j] = a[j - 1];
            --j;
        }
        a[j] = v;
    }
}

void log_dist(r8169::platform& host, const char* name, uint64_t* a, uint32_t n)
{
    if (n == 0) {
        host.log(r8169::log_level::warn, "tx_timeline.dist: %s n/a (no samples)",
                 name);
        return;
    }
    sort_u64(a, n);
    host.log(r8169::log_level::info,
             "tx_timeline.dist: %s n=%u ns=%lu/%lu/%lu",
             name, static_cast<unsigned>(n),
             static_cast<unsigned long>(a[0]),
             static_cast<unsigned long>(a[n / 2u]),
             static_cast<unsigned long>(a[n - 1u]));
}

/// 组帧（与 tx_hello 同一帧型：广播 + 0x88B5 + "Hello,World"，补到 60 B）。
void build_frame(uint8_t* frame, const uint8_t mac[6])
{
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = 0x88;
    frame[13] = 0xB5;
    for (uint32_t i = 0; i < kPayloadLen; ++i) {
        frame[kMacHeaderLen + i] = static_cast<uint8_t>(kPayload[i]);
    }
    for (uint32_t i = kMacHeaderLen + kPayloadLen; i < kFrameLen; ++i) {
        frame[i] = 0;
    }
}

} // namespace

namespace r8169 {

namespace {

/**
 * W-W1：触发一次 tally dump 并解析。
 *
 * Linux 的写法（r8169_main.c `rtl8169_do_counters`）：
 *   写 CounterAddrHigh → 读一个寄存器做 PCI commit → 写 CounterAddrLow=addr
 *   → 再写 CounterAddrLow=addr|CounterDump → 轮询直到 (CounterReset|CounterDump) 自清。
 *
 * 已知限制（Linux 注释原话）：部分芯片在 **CmdRxEnb=0** 时根本不肯 dump。
 * 本驱动第二跳只开 TX，所以这里会遇到两种情况，都要如实落日志。
 *
 * @return true = dump 完成且块已更新
 */
bool rmon_dump(platform& host, controller& ctl, const dma_buffer& block,
               const char* tag)
{
    const uint32_t lo = static_cast<uint32_t>(block.pa & 0xFFFFFFFFull);
    const uint32_t hi = static_cast<uint32_t>(block.pa >> 32);
    ctl.w32(R::CounterAddrHigh, hi);
    (void)ctl.r8(R::ChipCmd);                    // rtl_pci_commit
    ctl.w32(R::CounterAddrLow, lo);
    ctl.w32(R::CounterAddrLow, lo | 0x8u);       // CounterDump = 0x8
    (void)ctl.r8(R::ChipCmd);

    const uint64_t start = host.now_us();
    for (;;) {
        const uint32_t v = ctl.r32(R::CounterAddrLow);
        if ((v & 0x9u) == 0) {                   // CounterReset|CounterDump 都清
            host.log(log_level::debug, "tx_timeline.rmon: %s dump done", tag);
            return true;
        }
        if (host.now_us() - start >= 20000u) {   // 20 ms：Linux 用 10×1000µs
            host.log(log_level::warn,
                     "tx_timeline.rmon: %s dump NOT acknowledged "
                     "(CounterAddrLow=0x%x after 20ms; chipcmd=0x%02x)",
                     tag, static_cast<unsigned>(v),
                     static_cast<unsigned>(ctl.r8(R::ChipCmd)));
            return false;
        }
    }
}

void rmon_log(platform& host, const char* tag, const volatile uint8_t* b)
{
    // 只落与 TX 判据相关的几项；RX 侧留少量上下文（能看出对端有没有在发东西）。
    host.log(log_level::info,
             "tx_timeline.rmon: %s tx_packets=%lu tx_errors=%lu "
             "tx_aborted=%u tx_underrun=%u | rx_packets=%lu rx_errors=%u "
             "rx_missed=%u align_errors=%u",
             tag,
             static_cast<unsigned long>(rd64(b, kRmonTxPackets)),
             static_cast<unsigned long>(rd64(b, kRmonTxErrors)),
             static_cast<unsigned>(rd16(b, kRmonTxAborted)),
             static_cast<unsigned>(rd16(b, kRmonTxUnderrun)),
             static_cast<unsigned long>(rd64(b, kRmonRxPackets)),
             static_cast<unsigned>(rd32(b, kRmonRxErrors)),
             static_cast<unsigned>(rd16(b, kRmonRxMissed)),
             static_cast<unsigned>(rd16(b, kRmonAlignErrors)));
}

} // namespace

bool tx_timeline(mmu_partition& mmio_partition)
{
    init_printk("r8169: tx_timeline: begin (W-C1 four-signal timeline + "
                "W-W1 RMON accounting, no link settle)");

    init_platform host(mmio_partition);
    log_timebase_banner(host, "tx_timeline");

    timing::raw_time_counter* cnt = host.fine_counter();
    timing::ns_timer timer(cnt);
    if (!timer.usable()) {
        host.log(log_level::warn,
                 "tx_timeline: SKIP (ns_timer unusable: fs_per_tick=%lu, "
                 "this experiment yields no verdict)",
                 static_cast<unsigned long>(cnt != nullptr ? cnt->fs_per_tick()
                                                          : 0ul));
        return false;
    }

    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        host.log(log_level::warn,
                 "tx_timeline: SKIP (no Realtek Ethernet on PCIe/ECAM)");
        return false;
    }
    if (!d.has_window()) {
        host.log(log_level::warn, "tx_timeline: SKIP (no MMIO window)");
        release_ecam(host, &d);
        return false;
    }
    window w{};
    if (!open_window(host, d, &w)) {
        host.log(log_level::warn, "tx_timeline: SKIP (open_window failed)");
        release_ecam(host, &d);
        return false;
    }

    controller ctl(host, w.bar, w.bytes, d.config, d.cmd);
    if (!ctl.usable()) {
        host.log(log_level::error, "tx_timeline: window too small");
        close_window(host, d, &w);
        release_ecam(host, &d);
        return false;
    }

    // ── 1. DMA 前提与缓冲 ──────────────────────────────────────
    const dma_buffer ring = host.dma_alloc(256ull * 16ull, 4096);   // 4 KiB
    const dma_buffer frame_buf = host.dma_alloc(2048, 4096);
    const dma_buffer rmon = host.dma_alloc(4096, 4096);             // ≥0x40 即可
    const dma_buffer rx_guard = host.dma_alloc(4096, 4096);         // 全零 = 受控回退用
    if (!ring.valid() || !frame_buf.valid() || !rmon.valid() ||
        !rx_guard.valid()) {
        host.log(log_level::error, "tx_timeline: dma_alloc failed");
        host.dma_free(ring);
        host.dma_free(frame_buf);
        host.dma_free(rmon);
        host.dma_free(rx_guard);
        close_window(host, d, &w);
        release_ecam(host, &d);
        return false;
    }

    if (ctl.bus_master_enable() != 0) {
        host.log(log_level::error, "tx_timeline: bus_master_enable failed");
        host.dma_free(ring);
        host.dma_free(frame_buf);
        host.dma_free(rmon);
        host.dma_free(rx_guard);
        close_window(host, d, &w);
        release_ecam(host, &d);
        return false;
    }

    // ── 2. 复位后从确定状态起步，再写环基址（复位不清环址，真机已证）──
    if (ctl.hw_reset() != 0) {
        host.log(log_level::error, "tx_timeline: hw_reset failed");
        ctl.tx_stop();
        host.dma_free(ring);
        host.dma_free(frame_buf);
        host.dma_free(rmon);
        host.dma_free(rx_guard);
        close_window(host, d, &w);
        release_ecam(host, &d);
        return false;
    }

    // 编程顺序与 controller::tx_start 完全一致（差别只是环是我们自己分配的）。
    const uint32_t xid = D::xid_from_txconfig(ctl.r32(R::TxConfig));
    ctl.w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Unlock));
    // 回读只记录、不作判据：真机上回读值不是 0xc0（芯片对这位的实现与
    // 直觉不一致），但紧接着的 MaxTxPacketSize 写确实生效了 ——
    // 用回读值判"解锁失败"会给出假警报（2026-11-04 首轮就是这么误报的）。
    const uint8_t cfg9346_after_unlock = ctl.r8(R::Cfg9346);
    const uint8_t maxpkt_before = ctl.r8(R::MaxTxPacketSize);
    if (D::is_8168evl_up(xid)) {
        ctl.w8(R::MaxTxPacketSize, static_cast<uint8_t>(D::EarlySize));
    }
    ctl.w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Lock));

    ctl.w32(R::TxDescStartAddrHigh, static_cast<uint32_t>(ring.pa >> 32));
    ctl.w32(R::TxDescStartAddrLow, static_cast<uint32_t>(ring.pa));
    const uint64_t tsad_back =
        static_cast<uint64_t>(ctl.r32(R::TxDescStartAddrLow)) |
        (static_cast<uint64_t>(ctl.r32(R::TxDescStartAddrHigh)) << 32);
    if (tsad_back != ring.pa) {
        host.log(log_level::error,
                 "tx_timeline: TSAD write-back mismatch (wrote 0x%lx read 0x%lx)",
                 static_cast<unsigned long>(ring.pa),
                 static_cast<unsigned long>(tsad_back));
    }
    (void)ctl.r8(R::ChipCmd);
    ctl.w8(R::ChipCmd, static_cast<uint8_t>(D::CmdTxEnb));
    const uint32_t txcfg = (D::TX_DMA_BURST << D::TxDMAShift) |
                           (D::InterFrameGap << D::TxInterFrameGapShift) |
                           D::TXCFG_AUTO_FIFO;
    ctl.w32(R::TxConfig, txcfg);
    ctl.w16(R::IntrMask, 0x0000);
    ctl.w16(R::IntrStatus, 0xFFFF);

    host.log(log_level::info,
             "tx_timeline: setup xid=0x%x maxpkt=0x%02x->0x%02x tsad=0x%lx "
             "txconfig=0x%08x chipcmd=0x%02x cfg9346_readback=0x%02x",
             static_cast<unsigned>(xid), static_cast<unsigned>(maxpkt_before),
             static_cast<unsigned>(ctl.r8(R::MaxTxPacketSize)),
             static_cast<unsigned long>(ring.pa),
             static_cast<unsigned>(txcfg),
             static_cast<unsigned>(ctl.r8(R::ChipCmd)),
             static_cast<unsigned>(cfg9346_after_unlock));

    // ── 3. PHY bring-up（与 tx_hello 同路径；不 settle）────────────
    phy p(host, ctl);
    bool ok = true;
    if (!p.usable()) {
        host.log(log_level::error, "tx_timeline: PHY channel unusable");
        ok = false;
    } else {
        const int fw_rc = play_phy_firmware(host, p);
        if (fw_rc < 0) {
            host.log(log_level::warn,
                     "tx_timeline: PHY firmware FAILED (degraded bring-up)");
        }
        bool link = false;
        uint32_t link_ms = 0;
        const loc_code_t prc =
            p.reset_and_autoneg(kPhyLinkTimeoutMs, &link_ms, &link);
        const uint8_t mac_phys = ctl.r8(R::PHYstatus);
        host.log(link ? log_level::info : log_level::warn,
                 "tx_timeline: link=%u after %u ms (MAC PHYstatus=0x%02x) "
                 "src_loc=0x%lx; NO settle (peer forwarding not exercised)",
                 link ? 1u : 0u, static_cast<unsigned>(link_ms),
                 static_cast<unsigned>(mac_phys),
                 static_cast<unsigned long>(prc));
        if (!link || prc != 0) ok = false;
    }

    // ── 3b. 重新武装 TX 引擎（本轮首测的关键发现）─────────────────
    // 首次门铃**什么都不会发生**：真机上此时 ChipCmd=0x04、描述符 OWN=1，
    // 但 MAC 不取描述符；tx_hello 的历史日志显示它每一轮的第一帧都要靠
    // "recovery stage 2"（ChipCmd 关→开 + 重敲门铃）才动起来，且当时
    // TxDescUnavail=0、IntrStatus 只有 LinkChg。也就是说：PHY 固件/自协商
    // 过程中 MAC 的 TX 状态机被复位过，CmdTxEnb 需要**重新来一次 0→1 边沿**
    // 才真正武装。本实验把这一步显式化并**放在测量之外**，否则每帧都要靠
    // 自救，时间线就不是"自然状态"了。
    if (ok) {
        const uint8_t cmd_before_arm = ctl.r8(R::ChipCmd);
        const uint16_t intr_before_arm = ctl.r16(R::IntrStatus);
        ctl.w8(R::ChipCmd, 0);
        (void)ctl.r8(R::ChipCmd);
        ctl.w8(R::ChipCmd, static_cast<uint8_t>(D::CmdTxEnb));
        (void)ctl.r8(R::ChipCmd);
        host.log(log_level::info,
                 "tx_timeline: re-armed TX engine (chipcmd 0x%02x->0x%02x, "
                 "intr_before=0x%04x) — 首帧门铃前必须走这一次 0→1 边沿",
                 static_cast<unsigned>(cmd_before_arm),
                 static_cast<unsigned>(ctl.r8(R::ChipCmd)),
                 static_cast<unsigned>(intr_before_arm));
    }

    // ── 4. W-W1 基线 + W-C1 主循环 ────────────────────────────
    auto* desc = static_cast<volatile controller::tx_desc*>(ring.va);
    auto* frame_va = static_cast<volatile uint8_t*>(frame_buf.va);
    uint8_t mac[6];
    const uint32_t mac0 = ctl.r32(R::MAC0);
    const uint32_t mac4 = ctl.r32(R::MAC4);
    mac[0] = static_cast<uint8_t>(mac0);
    mac[1] = static_cast<uint8_t>(mac0 >> 8);
    mac[2] = static_cast<uint8_t>(mac0 >> 16);
    mac[3] = static_cast<uint8_t>(mac0 >> 24);
    mac[4] = static_cast<uint8_t>(mac4);
    mac[5] = static_cast<uint8_t>(mac4 >> 8);
    build_frame(static_cast<uint8_t*>(frame_buf.va), mac);

    const volatile uint8_t* rmon_base =
        static_cast<const volatile uint8_t*>(rmon.va);

    bool rmon_ok = rmon_dump(host, ctl, rmon, "before");
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // dump 已确认 → 再看那块内存
    rmon_log(host, "before", rmon_base);
    const uint64_t tx_packets_before = rd64(rmon_base, kRmonTxPackets);

    // 受控回退：芯片拒绝 dump 时临时置 CmdRxEnb（RxDescAddr 指向全零页 ⇒
    // OWN=0 ⇒ 设备不会取描述符，不会产生 RX DMA）。
    bool rx_guard_used = false;
    if (!rmon_ok) {
        ctl.w32(R::RxDescAddrHigh, static_cast<uint32_t>(rx_guard.pa >> 32));
        ctl.w32(R::RxDescAddrLow, static_cast<uint32_t>(rx_guard.pa));
        ctl.w16(R::RxMaxSize, 0x0000);
        ctl.w32(R::RxConfig, 0x00000000u);
        (void)ctl.r8(R::ChipCmd);
        ctl.w8(R::ChipCmd, static_cast<uint8_t>(D::CmdRxEnb | D::CmdTxEnb));
        rx_guard_used = true;
        host.log(log_level::info,
                 "tx_timeline.rmon: retrying dump with CmdRxEnb=1 "
                 "(RxDescAddr→zero page, RxConfig=0, no OWN descriptor ⇒ no RX DMA)");
        rmon_ok = rmon_dump(host, ctl, rmon, "before(retry)");
        if (rmon_ok) rmon_log(host, "before(retry)", rmon_base);
        ctl.w8(R::ChipCmd, static_cast<uint8_t>(D::CmdTxEnb));
    }

    uint64_t s_doorbell[kFrames];
    uint64_t s_txok[kFrames];
    uint64_t s_own[kFrames];
    uint64_t s_txempty[kFrames];
    uint64_t s_cfgempty[kFrames];
    uint32_t n_ok = 0;        // 两个决策性信号都到齐的帧（txok + own）
    uint32_t n_timeout = 0;   // 预算内什么都没到
    uint32_t n_txok = 0, n_own = 0, n_te = 0, n_ce = 0;

    for (uint32_t i = 0; i < kFrames; ++i) {
        const uint32_t idx = i & 0xFFu;                   // 环有 256 槽
        volatile controller::tx_desc* dd = &desc[idx];

        dd->opts2 = 0;
        dd->addr = frame_buf.pa;
        uint32_t opts1 = kFrameLen & 0xFFFFu;
        opts1 |= D::FirstFrag | D::LastFrag;
        if (idx == 255u) opts1 |= D::RingEnd;
        dd->opts1 = opts1;

        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        // 清掉上一帧遗留的 TxOK（W1C），否则"首次置起"是旧信号。
        ctl.w16(R::IntrStatus, static_cast<uint16_t>(D::TxOK));

        frame_trace tr{};
        (void)timer.start();

        dd->opts1 = opts1 | D::DescOwn;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        ctl.w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
        tr.doorbell = timer.count();

        // 超时判定每 32 圈才看一次 now_us()：W-T1 已量到一次 now_us 取值
        // 约 5 µs，每圈都读会把轮询周期从 ~6 µs 拖到 ~11 µs，直接把
        // µs 级的事件顺序糊掉。32 圈 ≈ 200 µs 的判定粒度，配 500 ms 预算
        // 完全够用。
        const uint64_t t_start_us = host.now_us();
        uint32_t since_check = 0;
        for (;;) {
            ++tr.iters;
            const uint32_t o1 = dd->opts1;
            const uint16_t intr = ctl.r16(R::IntrStatus);
            const uint8_t mcu = ctl.r8(R::MCU);
            const uint32_t tc = ctl.r32(R::TxConfig);

            tr.intr_at_end = intr;
            tr.mcu_at_end = mcu;
            tr.txcfg_at_end = tc;
            tr.opts1_at_end = o1;

            if (tr.txok == timing::ns_timer::invalid && (intr & D::TxOK) != 0)
                tr.txok = timer.count();
            if (tr.own == timing::ns_timer::invalid && (o1 & D::DescOwn) == 0)
                tr.own = timer.count();
            if ((mcu & D::TX_EMPTY) == 0) {
                tr.mcu_busy = true;          // FIFO 里还有东西 = 真的在发
            } else if (tr.mcu_busy && tr.tx_empty == timing::ns_timer::invalid) {
                tr.tx_empty = timer.count();
            }
            if ((tc & D::TXCFG_EMPTY) == 0) {
                tr.cfg_busy = true;
            } else if (tr.cfg_busy && tr.cfg_empty == timing::ns_timer::invalid) {
                tr.cfg_empty = timer.count();
            }

            const bool all =
                tr.txok != timing::ns_timer::invalid &&
                tr.own != timing::ns_timer::invalid &&
                tr.tx_empty != timing::ns_timer::invalid &&
                tr.cfg_empty != timing::ns_timer::invalid;
            if (all) break;

            // 收手条件：两个"决策性"信号都到了，再给 20 ms 让 FIFO 那两位
            // 也有机会翻转；到点就收，避免"某位根本不会翻"把每帧拖满预算。
            if (++since_check >= 32u) {
                since_check = 0;
                const uint64_t elapsed = host.now_us() - t_start_us;
                // 两个决策性信号都到了 → 再给 20 ms 让 FIFO 那两位翻完就收手。
                if (tr.txok != timing::ns_timer::invalid &&
                    tr.own != timing::ns_timer::invalid && elapsed >= 20000u) {
                    break;
                }
                if (elapsed >= kFrameBudgetUs) {
                    tr.timed_out = true;
                    break;
                }
            }

        }

        (void)timer.halt();   // 冻结：本帧的计数窗口到此为止（下帧重新 start）

        // 逐帧一行。时刻都是"相对本帧计时起点"的 ns。
        // mask 的每一位 = 该信号本次是否出现过（bit0 门铃 / 1 TxOK / 2 OWN /
        // 3 MCU.TX_EMPTY / 4 TXCFG_EMPTY）—— 没出现的位对应数字是 0，
        // 必须靠 mask 区分"0 ns"与"没看到"。
        tr.chipcmd_at_end = ctl.r8(R::ChipCmd);
        // mask：bit0 门铃 / 1 TxOK / 2 OWN 清 / 3 MCU 曾忙 / 4 MCU 回空 /
        //       5 TXCFG 曾忙 / 6 TXCFG 回空
        const uint32_t mask =
            (tr.doorbell != timing::ns_timer::invalid ? 0x01u : 0u) |
            (tr.txok != timing::ns_timer::invalid ? 0x02u : 0u) |
            (tr.own != timing::ns_timer::invalid ? 0x04u : 0u) |
            (tr.mcu_busy ? 0x08u : 0u) |
            (tr.tx_empty != timing::ns_timer::invalid ? 0x10u : 0u) |
            (tr.cfg_busy ? 0x20u : 0u) |
            (tr.cfg_empty != timing::ns_timer::invalid ? 0x40u : 0u);
        host.log(tr.timed_out ? log_level::warn : log_level::info,
                 "tx_timeline.frame: i=%u mask=0x%02x doorbell=%lu txok=%lu "
                 "own=%lu txempty=%lu cfgempty=%lu intr=0x%04x mcu=0x%02x "
                 "txcfg=0x%08x opts1=0x%08x chipcmd=0x%02x iters=%u",
                 static_cast<unsigned>(i), static_cast<unsigned>(mask),
                 static_cast<unsigned long>(
                     tr.doorbell == timing::ns_timer::invalid ? 0 : tr.doorbell),
                 static_cast<unsigned long>(
                     tr.txok == timing::ns_timer::invalid ? 0 : tr.txok),
                 static_cast<unsigned long>(
                     tr.own == timing::ns_timer::invalid ? 0 : tr.own),
                 static_cast<unsigned long>(
                     tr.tx_empty == timing::ns_timer::invalid ? 0 : tr.tx_empty),
                 static_cast<unsigned long>(
                     tr.cfg_empty == timing::ns_timer::invalid ? 0 : tr.cfg_empty),
                 static_cast<unsigned>(tr.intr_at_end),
                 static_cast<unsigned>(tr.mcu_at_end),
                 static_cast<unsigned>(tr.txcfg_at_end),
                 static_cast<unsigned>(tr.opts1_at_end),
                 static_cast<unsigned>(tr.chipcmd_at_end),
                 static_cast<unsigned>(tr.iters));

        // 每个信号各自入自己的数组：某一位没出现时不能拿 0 去污染分布。
        if (tr.doorbell != timing::ns_timer::invalid)
            s_doorbell[n_ok] = tr.doorbell;
        if (tr.txok != timing::ns_timer::invalid) s_txok[n_txok++] = tr.txok;
        if (tr.own != timing::ns_timer::invalid) s_own[n_own++] = tr.own;
        if (tr.tx_empty != timing::ns_timer::invalid)
            s_txempty[n_te++] = tr.tx_empty;
        if (tr.cfg_empty != timing::ns_timer::invalid)
            s_cfgempty[n_ce++] = tr.cfg_empty;

        if (tr.timed_out) {
            ++n_timeout;
            // 超时样本不进任何分布：它没有"首次可见时刻"，进去会把中位数带歪。
            ctl.w16(R::IntrStatus, 0xFFFF);
            ctl.w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
        } else if (tr.txok != timing::ns_timer::invalid &&
                   tr.own != timing::ns_timer::invalid) {
            ++n_ok;
        }

        if (i + 1u < kFrames) {
            host.delay_us(static_cast<uint64_t>(kFrameGapMs) * 1000ull);
        }
    }

    host.log(log_level::info,
             "tx_timeline: frames=%u complete=%u timeout=%u gap=%ums "
             "budget=%uus",
             static_cast<unsigned>(kFrames), static_cast<unsigned>(n_ok),
             static_cast<unsigned>(n_timeout),
             static_cast<unsigned>(kFrameGapMs),
             static_cast<unsigned>(kFrameBudgetUs));

    // 分布：门铃本身（写 MMIO 的代价）+ 三路完成信号 + 一个组合视图。
    log_dist(host, "doorbell_write_ns", s_doorbell, n_ok);
    log_dist(host, "txok_since_start_ns", s_txok, n_txok);
    log_dist(host, "own_clear_since_start_ns", s_own, n_own);
    log_dist(host, "mcu_txempty_after_busy_ns", s_txempty, n_te);
    log_dist(host, "txcfg_empty_after_busy_ns", s_cfgempty, n_ce);

    // ── 5. W-W1 收尾 dump 与对账 ──────────────────────────────
    const bool rmon_ok2 = rmon_dump(host, ctl, rmon, "after");
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    rmon_log(host, "after", rmon_base);
    const uint64_t tx_packets_after = rd64(rmon_base, kRmonTxPackets);
    if (rmon_ok && rmon_ok2) {
        const int64_t delta =
            static_cast<int64_t>(tx_packets_after - tx_packets_before);
        host.log(delta == static_cast<int64_t>(n_ok + n_timeout)
                     ? log_level::info
                     : log_level::warn,
                 "tx_timeline.rmon: reconcile sent=%u device_tx_packets_delta=%ld "
                 "verdict=%s",
                 static_cast<unsigned>(n_ok + n_timeout),
                 static_cast<long>(delta),
                 (delta == static_cast<int64_t>(n_ok + n_timeout)) ? "MATCH"
                                                                  : "MISMATCH");
    } else {
        host.log(log_level::warn,
                 "tx_timeline.rmon: no device-side accounting this round "
                 "(dump not acknowledged even with CmdRxEnb retry=%u)",
                 rx_guard_used ? 1u : 0u);
    }

    // ── 6. 收尾 ──────────────────────────────────────────────
    if (rx_guard_used) {
        // 回退时我们动过 RxDescAddr/RxConfig/RxMaxSize，复位一次把状态收干净。
        (void)ctl.hw_reset();
    }
    ctl.tx_stop();
    (void)ctl.hw_reset();
    host.dma_free(ring);
    host.dma_free(frame_buf);
    host.dma_free(rmon);
    host.dma_free(rx_guard);
    close_window(host, d, &w);
    release_ecam(host, &d);

    const uint64_t live_dma = host.live_dma_allocations();
    const uint64_t live_mmio = host.live_mmio_mappings();
    const bool clean = (live_dma == 0) && (live_mmio == 0);
    if (!clean) {
        host.log(log_level::error,
                 "tx_timeline: leaked resources (live_dma=%lu live_mmio=%lu)",
                 static_cast<unsigned long>(live_dma),
                 static_cast<unsigned long>(live_mmio));
    }

    init_printk("r8169: tx_timeline: verdict %s (frames_complete=%u/%u "
                "timeout=%u rmon=%s live_dma=%lu live_mmio=%lu)",
                (ok && n_ok != 0 && clean) ? "DONE" : "INCOMPLETE",
                static_cast<unsigned>(n_ok), static_cast<unsigned>(kFrames),
                static_cast<unsigned>(n_timeout),
                rmon_ok ? "ok" : "unavailable",
                static_cast<unsigned long>(live_dma),
                static_cast<unsigned long>(live_mmio));

    return ok && n_ok != 0 && clean;
}

} // namespace r8169
