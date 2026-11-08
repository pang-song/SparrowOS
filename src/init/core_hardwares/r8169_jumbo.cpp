/**
 * r8169_jumbo.cpp — 9K 巨帧收发（W-J1）
 *
 * 判据与动机见 `r8169_jumbo.h`。实现上只有两件事值得单独说：
 *
 *   1. **RX 侧不新开配置**：`base` 变体（Linux 全量：accept=BC|MC|MyPhys、
 *      MAR0 全 1、RxMaxSize=16384）本来就该收下 9018 B 的帧。如果收不到，
 *      那说明"巨帧免费"这条推断不成立，要回头改的是环/缓冲假设，不是
 *      加一个新的过滤变体。所以这里测的是**既有驱动**，不是新配置。
 *   2. **TX 侧复用 `send_frame`**：帧缓冲刚从 2048 抬到 16384（88b52aa），
 *      常规帧与巨帧走同一条发送路径 —— 巨帧没有专用分支，也就不用担心
 *      两条路径漂移。
 *
 * 长度口径：线上 L2 = MTU 9000 + 14 B 头 = 9014 B（不含 FCS，MAC 补）；
 * SUT 的 RTL8168 把 FCS 写进缓冲并计入描述符长度 ⇒ 应读 **9018**。
 */
#include "init/core_hardwares/r8169/r8169_jumbo.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_link.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rmon.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx_probe.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

using r8169::rxprobe::class_index;
using r8169::rxprobe::kEthHeaderLen;
using r8169::rxprobe::kFcsLen;
using r8169::rxprobe::kProbeVer;
using r8169::rxprobe::rx_probe;

constexpr uint32_t kPhyLinkTimeoutMs = 8000;
constexpr uint32_t kPeerSettleMs = r8169::kPeerForwardSettleMs;
// 对端 B/L/J 三类轮流、200 ms 一档 ⇒ 3 s ≈ 15 帧，每类 5 帧。
constexpr uint32_t kRxWindowMs = 3000;
constexpr uint32_t kPollBudget = r8169::rx_ring::kDescCount;
constexpr uint32_t kPollGapUs = 1000;

// 巨帧长度口径（不含 FCS / 含 FCS）。
constexpr uint32_t kJumboMtu = 9000;
constexpr uint32_t kJumboWire = kJumboMtu + kEthHeaderLen;   // 9014
constexpr uint32_t kJumboWithFcs = kJumboWire + kFcsLen;     // 9018

constexpr uint32_t kTxNormalLen = 60;
constexpr uint32_t kTxJumboFrames = 3;
constexpr uint32_t kTxTimeoutUs = 300000;

/// 窗口开始前排空 settle 期间攒下的帧（不统计），否则 RMON 增量会比
/// 描述符数小 —— 那些帧的计数在基线之前，看起来像"设备漏记"。
class discard_sink : public r8169::rx_consumer {
public:
    void on_frame(const r8169::rx_frame_info&) override { ++n_; }
    uint32_t n() const { return n_; }
private:
    uint32_t n_ = 0;
};

struct cls_count {
    uint32_t got = 0;
    uint32_t len_min = 0xFFFFu;
    uint32_t len_max = 0;
    uint32_t len_bad = 0;
    uint32_t err_mask = 0;
    uint32_t gaps = 0;
    uint32_t dups = 0;
    uint32_t expect = 0;
};

class jumbo_collector : public r8169::rx_consumer {
public:
    void on_frame(const r8169::rx_frame_info& f) override
    {
        ++descs_;
        const uint32_t err = f.status &
            (D::RxRES | D::RxRUNT | D::RxCRC | D::RxRWT);
        const uint8_t* p = f.data;
        if (f.len_with_fcs < kEthHeaderLen + sizeof(rx_probe) + kFcsLen) {
            ++foreign_;
            return;
        }
        const rx_probe* pr = reinterpret_cast<const rx_probe*>(p + kEthHeaderLen);
        if (pr->magic[0] != 'R' || pr->magic[1] != 'X' ||
            pr->magic[2] != 'W' || pr->magic[3] != '2' ||
            pr->ver != kProbeVer) {
            ++foreign_;
            return;
        }
        const int ci = class_index(pr->cls);
        if (ci < 0) { ++foreign_; return; }

        cls_count& c = cls_[ci];
        if (c.got == 0) c.expect = pr->seq + 1;
        else if (pr->seq == c.expect) ++c.expect;
        else if (pr->seq > c.expect) { c.gaps += pr->seq - c.expect; c.expect = pr->seq + 1; }
        else ++c.dups;
        ++c.got;

        const uint32_t len = f.len_with_fcs;
        if (len < c.len_min) c.len_min = len;
        if (len > c.len_max) c.len_max = len;
        if (len == want_len(pr->cls)) { /* ok */ } else ++c.len_bad;
        c.err_mask |= err;
        if (pr->cls == 'J') ++jumbo_;
    }

    const cls_count& cls(uint8_t ch) const { return cls_[static_cast<uint32_t>(class_index(ch))]; }
    uint32_t descs() const { return descs_; }
    uint32_t foreign() const { return foreign_; }
    uint32_t jumbo() const { return jumbo_; }

private:
    static uint32_t want_len(uint8_t cls)
    {
        if (cls == 'J') return kJumboWithFcs;
        if (cls == 'L') return 1514 + kFcsLen;
        return 60 + kFcsLen;
    }

    cls_count cls_[r8169::rxprobe::kClassCount]{};
    uint32_t descs_ = 0;
    uint32_t foreign_ = 0;
    uint32_t jumbo_ = 0;
};

/// 造一帧广播帧：ethertype 0x88B5，payload 以 "TJ9K"/"TN60" 开头，补零到 len。
void build_frame(uint8_t* frame, uint32_t len, const uint8_t mac[6],
                 const char* tag, uint32_t seq)
{
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = 0x88;
    frame[13] = 0xB5;
    uint32_t n = 0;
    while (tag[n] != '\0') { frame[kEthHeaderLen + n] = static_cast<uint8_t>(tag[n]); ++n; }
    frame[kEthHeaderLen + n] = static_cast<uint8_t>('0' + (seq % 10));
    for (uint32_t i = kEthHeaderLen + n + 1; i < len; ++i) frame[i] = 0;
}

void mac_from_regs(uint32_t mac0, uint32_t mac4, uint8_t mac[6])
{
    mac[0] = static_cast<uint8_t>(mac0);
    mac[1] = static_cast<uint8_t>(mac0 >> 8);
    mac[2] = static_cast<uint8_t>(mac0 >> 16);
    mac[3] = static_cast<uint8_t>(mac0 >> 24);
    mac[4] = static_cast<uint8_t>(mac4);
    mac[5] = static_cast<uint8_t>(mac4 >> 8);
}

} // namespace

namespace r8169 {

bool jumbo(mmu_partition& mmio_partition)
{
    init_platform host(mmio_partition);
    log_timebase_banner(host, "jumbo");

    (void)nvme::dmar_disable(host, g_init_xsdt_pbase);

    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: jumbo: no Realtek Ethernet (class 02/00) on PCIe/ECAM");
        return false;
    }
    if (!d.has_window()) {
        init_printk("r8169: jumbo: no MMIO register window — cannot drive");
        release_ecam(host, &d);
        return false;
    }

    window w{};
    if (!open_window(host, d, &w)) {
        init_printk("r8169: jumbo: open_window failed");
        release_ecam(host, &d);
        return false;
    }

    controller ctl(host, w.bar, w.bytes, d.config, d.cmd);
    bool ok = (ctl.bus_master_enable() == 0);
    if (!ok) init_printk("r8169: jumbo: bus_master_enable failed");

    bool link = false;
    bool fw_ok = true;
    if (ok) {
        phy p(host, ctl);
        if (!p.usable()) {
            init_printk("r8169: jumbo: PHY channel unusable");
            ok = false;
        } else {
            if (play_phy_firmware(host, p) < 0) {
                fw_ok = false;
                init_printk("r8169: jumbo: PHY firmware FAILED (degraded)");
            }
            uint32_t link_ms = 0;
            const loc_code_t prc =
                p.reset_and_autoneg(kPhyLinkTimeoutMs, &link_ms, &link);
            init_printk("r8169: jumbo: link=%u after %u ms "
                        "(MAC PHYstatus=0x%02x) src_loc=0x%lx",
                        link ? 1u : 0u,
                        static_cast<unsigned>(link_ms),
                        static_cast<unsigned>(ctl.r8(R::PHYstatus)),
                        static_cast<unsigned long>(prc));
        }
    }

    const rx_config* cfg = rx_config_by_name("base", 4);
    if (cfg == nullptr) { ok = false; }

    rx_ring rx(host, ctl);
    if (ok && rx.setup() != 0) {
        init_printk("r8169: jumbo: rx_ring::setup failed");
        ok = false;
    }
    if (ok && rx.start(*cfg) != 0) {
        init_printk("r8169: jumbo: rx.start failed");
        ok = false;
    }
    if (ok && ctl.tx_setup() != 0) {
        init_printk("r8169: jumbo: tx_setup failed");
        ok = false;
    }
    if (ok && ctl.tx_start() != 0) {
        init_printk("r8169: jumbo: tx_start failed");
        ok = false;
    }

    const dma_buffer rmon = ok ? host.dma_alloc(4096, 4096) : dma_buffer{};
    const volatile uint8_t* rmon_base =
        rmon.valid() ? static_cast<const volatile uint8_t*>(rmon.va) : nullptr;
    if (ok && rmon_base == nullptr) {
        init_printk("r8169: jumbo: RMON dma_alloc failed");
        ok = false;
    }

    if (ok) {
        init_printk("r8169: jumbo: begin (RX window=%u ms; TX 1x%uB + %ux%uB; "
                    "MTU %u ⇒ wire %u ⇒ SUT expects %u with FCS) "
                    "[peer must send B/L/J with MTU 9000]",
                    static_cast<unsigned>(kRxWindowMs),
                    static_cast<unsigned>(kTxNormalLen),
                    static_cast<unsigned>(kTxJumboFrames),
                    static_cast<unsigned>(kJumboWire),
                    static_cast<unsigned>(kJumboMtu),
                    static_cast<unsigned>(kJumboWire),
                    static_cast<unsigned>(kJumboWithFcs));
        if (link) host.delay_us(static_cast<uint64_t>(kPeerSettleMs) * 1000ull);
    }

    // ── 1. RX 窗口：B / L / J ──
    jumbo_collector col;
    discard_sink discard;
    if (ok) {
        for (;;) {
            if (rx.poll(kPollBudget, discard) == 0) break;
        }
        if (discard.n() != 0) {
            init_printk("r8169: jumbo: drained %u frame(s) settled before "
                        "baseline (not counted)",
                        static_cast<unsigned>(discard.n()));
        }
    }
    rmon_snapshot rx_before{};
    if (ok && rmon_base != nullptr) {
        (void)rmon_dump(host, ctl, rmon, "jumbo", "rx-before");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        rx_before = rmon_read(rmon_base);
    }
    if (ok) {
        const uint64_t t_end = host.now_us() +
                               static_cast<uint64_t>(kRxWindowMs) * 1000ull;
        while (host.now_us() < t_end) {
            (void)rx.poll(kPollBudget, col);
            host.delay_us(kPollGapUs);
        }
    }
    if (ok && rmon_base != nullptr) {
        (void)rmon_dump(host, ctl, rmon, "jumbo", "rx-after");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const rmon_snapshot after = rmon_read(rmon_base);
        init_printk("r8169: jumbo: rmon rx delta rx_packets=%ld rx_errors=%ld "
                    "(descriptors=%lu)",
                    static_cast<long>(after.rx_packets - rx_before.rx_packets),
                    static_cast<long>(after.rx_errors - rx_before.rx_errors),
                    static_cast<unsigned long>(col.descs()));
    }

    const cls_count& b = col.cls('B');
    const cls_count& l = col.cls('L');
    const cls_count& j = col.cls('J');
    init_printk("r8169: jumbo: rx B got=%u len=%u/%u lenbad=%u err=0x%03lx | "
                "L got=%u len=%u/%u lenbad=%u | J got=%u len=%u/%u lenbad=%u "
                "err=0x%03lx | foreign=%lu",
                static_cast<unsigned>(b.got),
                static_cast<unsigned>(b.len_min), static_cast<unsigned>(b.len_max),
                static_cast<unsigned>(b.len_bad), static_cast<unsigned long>(b.err_mask),
                static_cast<unsigned>(l.got),
                static_cast<unsigned>(l.len_min), static_cast<unsigned>(l.len_max),
                static_cast<unsigned>(l.len_bad),
                static_cast<unsigned>(j.got),
                static_cast<unsigned>(j.len_min), static_cast<unsigned>(j.len_max),
                static_cast<unsigned>(j.len_bad), static_cast<unsigned long>(j.err_mask),
                static_cast<unsigned long>(col.foreign()));

    const bool rx_ok = ok &&
        (j.got > 0) &&
        (j.len_min == kJumboWithFcs && j.len_max == kJumboWithFcs) &&
        (j.len_bad == 0) && (j.err_mask == 0) &&
        (j.gaps == 0) && (j.dups == 0) &&
        (l.got > 0) && (b.got > 0);
    if (ok && j.got == 0) {
        init_printk("r8169: jumbo: 巨帧一帧没收到 —— 先查对端："
                    "`ip link set <iface> mtu 9000` + `--classes BLJ`；"
                    "两端 MTU 任一为 1500 时 AF_PACKET 会直接 EMSGSIZE");
    }

    // ── 2. TX：1 帧常规 + 3 帧巨帧 ──
    uint32_t tx_ok_frames = 0;
    rmon_snapshot tx_before{};
    if (ok && rmon_base != nullptr) {
        (void)rmon_dump(host, ctl, rmon, "jumbo", "tx-before");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        tx_before = rmon_read(rmon_base);
    }
    if (ok) {
        uint8_t mac[6];
        mac_from_regs(ctl.r32(R::MAC0), ctl.r32(R::MAC4), mac);
        init_printk("r8169: jumbo: tx: MaxTxPacketSize=0x%02x "
                    "(VER_46 的 jumbo 配置在 Linux 里是 default 分支 = 不写)",
                    static_cast<unsigned>(ctl.r8(R::MaxTxPacketSize)));

        uint8_t frame[kJumboWire];
        build_frame(frame, kTxNormalLen, mac, "TN60", 0);
        if (ctl.send_frame(frame, kTxNormalLen, kTxTimeoutUs) == 0) ++tx_ok_frames;
        host.delay_us(200000);

        for (uint32_t f = 0; f < kTxJumboFrames; ++f) {
            build_frame(frame, kJumboWire, mac, "TJ9K", f);
            if (ctl.send_frame(frame, kJumboWire, kTxTimeoutUs) == 0) ++tx_ok_frames;
            if (f + 1u < kTxJumboFrames) host.delay_us(200000);
        }
        init_printk("r8169: jumbo: tx done %u/%u frames (1x%uB + %ux%uB)",
                    static_cast<unsigned>(tx_ok_frames),
                    static_cast<unsigned>(kTxJumboFrames + 1u),
                    static_cast<unsigned>(kTxNormalLen),
                    static_cast<unsigned>(kTxJumboFrames),
                    static_cast<unsigned>(kJumboWire));
    }
    int64_t tx_delta = -1;
    int64_t txerr_delta = -1;
    if (ok && rmon_base != nullptr) {
        (void)rmon_dump(host, ctl, rmon, "jumbo", "tx-after");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const rmon_snapshot after = rmon_read(rmon_base);
        tx_delta = static_cast<int64_t>(after.tx_packets - tx_before.tx_packets);
        txerr_delta = static_cast<int64_t>(after.tx_errors - tx_before.tx_errors);
        init_printk("r8169: jumbo: rmon tx delta tx_packets=%ld tx_errors=%ld "
                    "(sent_ok=%lu)",
                    static_cast<long>(tx_delta), static_cast<long>(txerr_delta),
                    static_cast<unsigned long>(tx_ok_frames));
    }

    const bool tx_ok = ok &&
        (tx_ok_frames == kTxJumboFrames + 1u) &&
        (tx_delta == static_cast<int64_t>(kTxJumboFrames + 1u)) &&
        (txerr_delta == 0);

    // ── 收尾 ──
    if (ok) {
        rx.stop();
        rx.release();
        ctl.tx_release();
    }
    if (rmon.valid()) host.dma_free(rmon);   // 忘释放的指纹：leaked resources
    release_ecam(host, &d);

    const uint32_t live_dma = host.live_dma_allocations();
    const uint32_t live_mmio = host.live_mmio_mappings();
    const bool clean = (live_dma == 0) && (live_mmio == 0);
    if (!clean) {
        init_printk("r8169: jumbo: leaked resources (live_dma=%lu live_mmio=%lu)",
                    static_cast<unsigned long>(live_dma),
                    static_cast<unsigned long>(live_mmio));
    }

    const bool verdict = rx_ok && tx_ok && fw_ok && link && clean;
    init_printk("r8169: jumbo: verdict %s (rx=%u tx=%u link=%u fw=%u clean=%lu) "
                "— 对端是否真收到巨帧要看 spdb_rx.py 日志（内核看不见对端）",
                verdict ? "PASS" : "FAIL",
                rx_ok ? 1u : 0u, tx_ok ? 1u : 0u,
                link ? 1u : 0u, fw_ok ? 1u : 0u,
                static_cast<unsigned long>(clean ? 1u : 0u));
    return verdict;
}

} // namespace r8169
