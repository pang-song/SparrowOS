/**
 * r8169_rx_reset.cpp — 同轮开机内多次复位后仍能收（W-R3）
 *
 * 契约与动机见 `r8169_rx_reset.h` 与 `Docs/r8169/rx_first_hop_draft.md` §7。
 * 这里只强调三条**顺序**，写错了现象会很像"硬件坏了"：
 *
 *   1. 复位/停 RX 之后，**先 rearm 再 start**。`rearm` 是零分配的整环重写；
 *      `start` 里写 RxDescAddr 会把 MAC 的取描述符指针复位到环首，软件游标
 *      必须同时归零（否则就是 TX 侧 `accf8c8` 那个 bug 的 RX 版）。
 *   2. `start` 只**置** CmdRxEnb（read-modify-write），不整写 ChipCmd ——
 *      panic 路径要求"复位后既收又发"，整写会把 TX 使能抹掉。
 *   3. RMON 基线取在 start 之后、窗口之内。`CmdRxEnb=0` 时部分芯片不肯
 *      dump（`r8169_rmon.h` 的既有坑），所以不在停 RX 的状态下取基线。
 *
 * 判据：每个周期都要满足
 *   · 收到 ≥1 帧我们的激励，且 B/U/X/L 四类齐；
 *   · 周期内 seq 无跳号/重号（跨周期跳号是**预期**的：复位窗口里对端还在发，
 *     那几帧被 MAC 丢了，正好用来量"复位代价"）；
 *   · 正常帧错误位为 0、长度符合"含 4B FCS"；
 *   · 设备侧 RMON 增量 ≥ 本周期取走的描述符数，且差值 ≤ 3（差值 = 最后一次
 *     轮询到 RMON dump 完成之间被 MAC 写进环、但没被取走的帧）。
 */
#include "init/core_hardwares/r8169/r8169_rx_reset.h"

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
using r8169::rxprobe::kClassChars;
using r8169::rxprobe::kEthHeaderLen;
using r8169::rxprobe::kFcsLen;
using r8169::rxprobe::kMatrixClassCount;
using r8169::rxprobe::kProbeVer;
using r8169::rxprobe::rx_probe;

// ── 测量参数 ──────────────────────────────────────────────────────
constexpr uint32_t kPhyLinkTimeoutMs = 8000;
// 对端转发窗口（W-W3 上界 0.7 s）。只在开机后等一次：四个周期共用同一个
// 持续发包的对端，复位窗口里它不会停。
constexpr uint32_t kPeerSettleMs = r8169::kPeerForwardSettleMs;
// 每次重新武装之后等一小段再计数：让"复位后第一帧"有机会落地。
// 300 ms ≈ 1.5 个 200 ms 帧间隔，够一帧排队；再长就是白等。
constexpr uint32_t kCycleSettleMs = 300;
// 每个周期的固定计数窗口。1.5 s ≈ 7 帧 ≈ 每类 1 帧（六类轮流）。
constexpr uint32_t kCycleWindowMs = 1500;
constexpr uint32_t kPollBudget = r8169::rx_ring::kDescCount;
constexpr uint32_t kPollGapUs = 1000;

// 四个周期：control / soft / mac_reset / reinit。
constexpr uint32_t kCycleCount = 4;
const char* const kCycleNames[kCycleCount] = {
    "control", "soft", "mac_reset", "reinit"
};

// 周期内 RMON 增量允许比取走的描述符多几帧（最后一次轮询 → dump 完成之间）。
constexpr int64_t kRmonSlack = 3;

// ── 每周期统计（热路径只写这里，不打印）──────────────────────────
struct cls_stat {
    uint32_t got = 0;
    uint32_t gaps = 0;       ///< 本周期内缺掉的 seq 个数
    uint32_t dups = 0;
    uint32_t len_min = 0xFFFFu;
    uint32_t len_max = 0;
    uint32_t len_bad = 0;
    uint32_t err_mask = 0;
    uint32_t first_seq = 0;
    uint32_t expect = 0;
};

class cycle_stats : public r8169::rx_consumer {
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
            pr->magic[2] != 'W' || pr->magic[3] != '2') {
            ++foreign_;                // 对端主机自己的 IPv6/MLD 等
            return;
        }
        if (pr->ver != kProbeVer) { ++foreign_; return; }
        const int ci = class_index(pr->cls);
        if (ci < 0 || static_cast<uint32_t>(ci) >= kMatrixClassCount) {
            ++foreign_;
            return;
        }

        ++own_;
        cls_stat& s = cls_[ci];
        if (s.got == 0) {
            s.first_seq = pr->seq;
            s.expect = pr->seq + 1;
        } else if (pr->seq == s.expect) {
            ++s.expect;
        } else if (pr->seq > s.expect) {
            s.gaps += pr->seq - s.expect;
            s.expect = pr->seq + 1;
        } else {
            ++s.dups;
        }
        ++s.got;

        const uint32_t len = f.len_with_fcs;
        if (len < s.len_min) s.len_min = len;
        if (len > s.len_max) s.len_max = len;
        if (len == want_len(pr->cls)) ++len_ok_;
        else { ++s.len_bad; }
        s.err_mask |= err;
    }

    uint32_t descs() const { return descs_; }
    uint32_t own() const { return own_; }
    uint32_t foreign() const { return foreign_; }
    const cls_stat& cls(uint32_t i) const { return cls_[i]; }
    /// 只看"长度有硬判据"的类别：R（runt）被对端网卡补 pad 后长度本就对不上。
    uint32_t len_bad() const
    {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMatrixClassCount; ++i) {
            if (i == 5u) continue;             // R
            n += cls_[i].len_bad;
        }
        return n;
    }
    uint32_t gaps() const
    {
        uint32_t g = 0;
        for (uint32_t i = 0; i < kMatrixClassCount; ++i) g += cls_[i].gaps;
        return g;
    }
    uint32_t dups() const
    {
        uint32_t d = 0;
        for (uint32_t i = 0; i < kMatrixClassCount; ++i) d += cls_[i].dups;
        return d;
    }
    uint32_t err_mask() const
    {
        uint32_t m = 0;
        for (uint32_t i = 0; i < kMatrixClassCount; ++i) m |= cls_[i].err_mask;
        return m;
    }

private:
    static uint32_t want_len(uint8_t cls)
    {
        if (cls == 'L') return 1514 + kFcsLen;
        if (cls == 'R') return 40 + kFcsLen;   // 被 pad 时对不上，R 只作信息
        return 60 + kFcsLen;
    }

    cls_stat cls_[kMatrixClassCount]{};
    uint32_t descs_ = 0;
    uint32_t own_ = 0;
    uint32_t foreign_ = 0;
    uint32_t len_ok_ = 0;
};

/// 窗口开始前用来排空 settle 期间攒下的帧：不统计，直接还给 MAC。
class discard_sink : public r8169::rx_consumer {
public:
    void on_frame(const r8169::rx_frame_info&) override { ++n_; }
    uint32_t n() const { return n_; }
private:
    uint32_t n_ = 0;
};

// ── 寄存器快照：回答"复位到底把哪些位还原了" ────────────────────
struct reg_snap {
    uint32_t rxconfig;
    uint32_t misc;
    uint32_t mar0;
    uint32_t mar4;
    uint32_t maxsize;
    uint64_t rxaddr;
    uint8_t  chipcmd;
    uint8_t  phystat;
};

reg_snap take_snap(r8169::controller& ctl)
{
    reg_snap s{};
    s.rxconfig = ctl.r32(R::RxConfig);
    s.misc     = ctl.r32(R::MISC);
    s.mar0     = ctl.r32(R::MAR0);
    s.mar4     = ctl.r32(R::MAR0 + 4);
    s.maxsize  = ctl.r16(R::RxMaxSize);
    s.rxaddr   = static_cast<uint64_t>(ctl.r32(R::RxDescAddrLow)) |
                 (static_cast<uint64_t>(ctl.r32(R::RxDescAddrHigh)) << 32);
    s.chipcmd  = ctl.r8(R::ChipCmd);
    s.phystat  = ctl.r8(R::PHYstatus);
    return s;
}

void log_snap(uint32_t cycle, const char* when, const reg_snap& s)
{
    init_printk("r8169: rx_reset: cycle %u %s: chipcmd=0x%02x "
                "rxconfig=0x%08lx accept=0x%lx maxsize=%lu "
                "mar0=0x%08lx/0x%08lx rxdvgate=%s rxaddr=0x%lx phy=0x%02x",
                static_cast<unsigned>(cycle), when,
                static_cast<unsigned>(s.chipcmd),
                static_cast<unsigned long>(s.rxconfig),
                static_cast<unsigned long>(s.rxconfig & D::RX_CONFIG_ACCEPT_MASK),
                static_cast<unsigned long>(s.maxsize),
                static_cast<unsigned long>(s.mar0),
                static_cast<unsigned long>(s.mar4),
                (s.misc & D::RXDV_GATED_EN) ? "SET" : "clear",
                static_cast<unsigned long>(s.rxaddr),
                static_cast<unsigned>(s.phystat));
}

// ── panic 转储广播的样板帧（60 B，广播，0x88B5）──────────────────
constexpr uint32_t kEthZLen = 60;

void build_panic_frame(uint8_t* frame, const uint8_t mac[6], uint32_t seq,
                       uint32_t* out_len)
{
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = 0x88;
    frame[13] = 0xB5;
    const char text[] = "PANIC3";
    for (uint32_t i = 0; i < sizeof(text) - 1; ++i) {
        frame[kEthHeaderLen + i] = static_cast<uint8_t>(text[i]);
    }
    frame[kEthHeaderLen + 6] = static_cast<uint8_t>('0' + (seq % 10));
    for (uint32_t i = kEthHeaderLen + 7; i < kEthZLen; ++i) frame[i] = 0;
    *out_len = kEthZLen;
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

/// 一周期的判据（apply 到 control 与三个复位周期是同一套）。
bool cycle_ok(const cycle_stats& st, int64_t rmon_delta, bool require_all)
{
    if (st.own() == 0) return false;
    // B=0 U=2 X=3 L=4；M 与 R 只作信息（见 W-R1 的免责）。
    if (require_all) {
        const uint32_t need[4] = { 0u, 2u, 3u, 4u };
        for (uint32_t k = 0; k < 4; ++k) {
            if (st.cls(need[k]).got == 0) return false;
        }
    }
    if (st.gaps() != 0 || st.dups() != 0) return false;
    if (st.len_bad() != 0 || st.err_mask() != 0) return false;
    if (rmon_delta < static_cast<int64_t>(st.descs())) return false;
    if (rmon_delta - static_cast<int64_t>(st.descs()) > kRmonSlack) return false;
    return true;
}

} // namespace

namespace r8169 {

bool rx_reset(mmu_partition& mmio_partition)
{
    init_platform host(mmio_partition);
    log_timebase_banner(host, "rx_reset");

    // DMA 之前先关 DMAR（VT-d）：与本项目其它 r8169 实验同一纪律。
    (void)nvme::dmar_disable(host, g_init_xsdt_pbase);

    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: rx_reset: no Realtek Ethernet (class 02/00) on PCIe/ECAM");
        return false;
    }
    if (!d.has_window()) {
        init_printk("r8169: rx_reset: no MMIO register window — cannot drive RX");
        release_ecam(host, &d);
        return false;
    }

    window w{};
    if (!open_window(host, d, &w)) {
        init_printk("r8169: rx_reset: open_window failed");
        release_ecam(host, &d);
        return false;
    }

    controller ctl(host, w.bar, w.bytes, d.config, d.cmd);
    bool ok = (ctl.bus_master_enable() == 0);
    if (!ok) init_printk("r8169: rx_reset: bus_master_enable failed");

    // ── PHY bring-up（顺序照 Linux：PHY 在 hw_reset/使能之前，台账 Q7）──
    bool link = false;
    bool fw_ok = true;
    if (ok) {
        phy p(host, ctl);
        if (!p.usable()) {
            init_printk("r8169: rx_reset: PHY channel unusable");
            ok = false;
        } else {
            if (play_phy_firmware(host, p) < 0) {
                fw_ok = false;
                init_printk("r8169: rx_reset: PHY firmware FAILED (degraded)");
            }
            uint32_t link_ms = 0;
            const loc_code_t prc =
                p.reset_and_autoneg(kPhyLinkTimeoutMs, &link_ms, &link);
            init_printk("r8169: rx_reset: link=%u after %u ms "
                        "(MAC PHYstatus=0x%02x) src_loc=0x%lx",
                        link ? 1u : 0u,
                        static_cast<unsigned>(link_ms),
                        static_cast<unsigned>(ctl.r8(R::PHYstatus)),
                        static_cast<unsigned long>(prc));
        }
    }

    const rx_config* cfg = rx_config_by_name("base", 4);
    if (cfg == nullptr) {   // 不可能发生；宁可显式失败也不猜配置
        init_printk("r8169: rx_reset: base variant missing");
        ok = false;
    }

    rx_ring rx(host, ctl);
    if (ok && rx.setup() != 0) {
        init_printk("r8169: rx_reset: rx_ring::setup failed");
        ok = false;
    }
    // TX 环只给 cycle 3 用，但**提前分配**：panic 路径同样是"复用已存在的
    // 环"，不是崩溃现场再去要内存。
    if (ok && ctl.tx_setup() != 0) {
        init_printk("r8169: rx_reset: tx_setup failed");
        ok = false;
    }
    if (ok && !cfg->expect_no_frames && rx.start(*cfg) != 0) {
        init_printk("r8169: rx_reset: initial rx.start failed");
        ok = false;
    }

    // RMON 块（一次分配，四个周期共用）。
    const dma_buffer rmon = ok ? host.dma_alloc(4096, 4096) : dma_buffer{};
    const volatile uint8_t* rmon_base =
        rmon.valid() ? static_cast<const volatile uint8_t*>(rmon.va) : nullptr;
    if (ok && rmon_base == nullptr) {
        init_printk("r8169: rx_reset: RMON dma_alloc failed");
        ok = false;
    }

    if (ok) {
        init_printk("r8169: rx_reset: begin (%u cycles: control/soft/mac_reset/"
                    "reinit; settle=%u ms, cycle settle=%u ms, window=%u ms) "
                    "[PASSIVE — peer must be sending]",
                    static_cast<unsigned>(kCycleCount),
                    static_cast<unsigned>(kPeerSettleMs),
                    static_cast<unsigned>(kCycleSettleMs),
                    static_cast<unsigned>(kCycleWindowMs));
        if (link) {
            host.delay_us(static_cast<uint64_t>(kPeerSettleMs) * 1000ull);
        }
    }

    uint32_t cycles_ok = 0;
    bool need_all = true;

    for (uint32_t cycle = 0; ok && cycle < kCycleCount; ++cycle) {
        // ── 复位动作（cycle 0 什么都不做）──
        if (cycle == 1) {
            rx.stop();
            init_printk("r8169: rx_reset: cycle %u (%s): soft stop (CmdRxEnb=0), "
                        "chipcmd=0x%02x",
                        static_cast<unsigned>(cycle), kCycleNames[cycle],
                        static_cast<unsigned>(ctl.r8(R::ChipCmd)));
        } else if (cycle >= 2) {
            if (ctl.hw_reset() != 0) {
                init_printk("r8169: rx_reset: cycle %u: hw_reset failed",
                            static_cast<unsigned>(cycle));
                break;
            }
            log_snap(cycle, "after reset", take_snap(ctl));
        }

        if (cycle >= 1) {
            const uint32_t lost = rx.rearm();
            if (lost != 0) {
                init_printk("r8169: rx_reset: cycle %u: rearm discarded %u "
                            "completed-but-unread descriptor(s)",
                            static_cast<unsigned>(cycle),
                            static_cast<unsigned>(lost));
            }
            if (rx.start(*cfg) != 0) {
                init_printk("r8169: rx_reset: cycle %u: rx.start failed",
                            static_cast<unsigned>(cycle));
                ok = false;
                break;
            }
            log_snap(cycle, "after start", take_snap(ctl));
        }

        // ── cycle 3：复位后还要能发（panic 转储广播的形状）──
        uint32_t tx_sent = 0;
        if (cycle == 3) {
            if (ctl.tx_start() != 0) {
                init_printk("r8169: rx_reset: cycle 3: tx_start failed");
                ok = false;
                break;
            }
            uint8_t mac[6];
            mac_from_regs(ctl.r32(R::MAC0), ctl.r32(R::MAC4), mac);
            init_printk("r8169: rx_reset: cycle 3: tx_start done chipcmd=0x%02x "
                        "(TxEnb|RxEnb must both be set)",
                        static_cast<unsigned>(ctl.r8(R::ChipCmd)));
            for (uint32_t f = 0; f < 3; ++f) {
                uint8_t frame[kEthZLen];
                uint32_t len = 0;
                build_panic_frame(frame, mac, f, &len);
                if (ctl.send_frame(frame, len, 300000) == 0) ++tx_sent;
                if (f + 1u < 3u) host.delay_us(200000);
            }
            init_printk("r8169: rx_reset: cycle 3: panic-style broadcast "
                        "sent %u/3 frames (60B, ethertype 0x88b5)",
                        static_cast<unsigned>(tx_sent));
            if (tx_sent != 3) ok = false;
        }

        if (cycle >= 1) {
            host.delay_us(static_cast<uint64_t>(kCycleSettleMs) * 1000ull);
        }

        // ── 先排空 settle 期间攒下的帧，再取基线 ──
        // 不排空会算错账：那些帧的 RMON 已经计过数、但不在"基线之后"的
        // 增量里，却会被本窗口的描述符计数收进来 ⇒ delta < desc，看起来像
        // "设备漏记"（2026-11-04 真机首轮就是这么误判的）。
        discard_sink discard;
        if (ok) {
            for (;;) {
                const uint32_t n = rx.poll(kPollBudget, discard);
                if (n == 0) break;
            }
            if (discard.n() != 0) {
                init_printk("r8169: rx_reset: cycle %u: drained %u frame(s) "
                            "settled before baseline (not counted)",
                            static_cast<unsigned>(cycle),
                            static_cast<unsigned>(discard.n()));
            }
        }

        // ── RMON 基线（start 之后取：RxEnb=0 时部分芯片不肯 dump）──
        rmon_snapshot before{};
        bool rmon_ok1 = false;
        if (rmon_base != nullptr) {
            rmon_ok1 = rmon_dump(host, ctl, rmon, "rx_reset", "cycle-before");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            before = rmon_read(rmon_base);
        }

        // ── 计数窗口 ──
        cycle_stats st;
        const uint64_t t_end = host.now_us() +
                               static_cast<uint64_t>(kCycleWindowMs) * 1000ull;
        while (host.now_us() < t_end) {
            (void)rx.poll(kPollBudget, st);
            host.delay_us(kPollGapUs);
        }

        rmon_snapshot after{};
        bool rmon_ok2 = false;
        if (rmon_base != nullptr) {
            rmon_ok2 = rmon_dump(host, ctl, rmon, "rx_reset", "cycle-after");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            after = rmon_read(rmon_base);
        }
        const int64_t rx_delta =
            (rmon_ok1 && rmon_ok2)
                ? static_cast<int64_t>(after.rx_packets - before.rx_packets)
                : -1;
        const int64_t err_delta =
            (rmon_ok1 && rmon_ok2)
                ? static_cast<int64_t>(after.rx_errors - before.rx_errors)
                : -1;

        const bool this_ok = (rx_delta >= 0) &&
                             cycle_ok(st, rx_delta, need_all);
        if (this_ok) ++cycles_ok;

        init_printk("r8169: rx_reset: cycle %u (%s) %s: desc=%lu own=%lu "
                    "foreign=%lu gaps=%lu dups=%lu lenbad=%lu err=0x%03lx "
                    "rmon_rx_delta=%ld rmon_err_delta=%ld",
                    static_cast<unsigned>(cycle), kCycleNames[cycle],
                    this_ok ? "ok" : "FAIL",
                    static_cast<unsigned long>(st.descs()),
                    static_cast<unsigned long>(st.own()),
                    static_cast<unsigned long>(st.foreign()),
                    static_cast<unsigned long>(st.gaps()),
                    static_cast<unsigned long>(st.dups()),
                    static_cast<unsigned long>(st.len_bad()),
                    static_cast<unsigned long>(st.err_mask()),
                    static_cast<long>(rx_delta),
                    static_cast<long>(err_delta));

        // 每类一行（got/gaps/len），四个周期 × 六行，够定位但不刷屏。
        for (uint32_t i = 0; i < kMatrixClassCount; ++i) {
            const cls_stat& c = st.cls(i);
            if (c.got == 0 && c.gaps == 0) continue;
            init_printk("r8169: rx_reset:   cycle %u cls %c got=%u gaps=%u "
                        "dups=%u len=%u/%u lenbad=%u first_seq=%u err=0x%03lx",
                        static_cast<unsigned>(cycle),
                        kClassChars[i],
                        static_cast<unsigned>(c.got),
                        static_cast<unsigned>(c.gaps),
                        static_cast<unsigned>(c.dups),
                        static_cast<unsigned>(c.len_min),
                        static_cast<unsigned>(c.len_max),
                        static_cast<unsigned>(c.len_bad),
                        static_cast<unsigned>(c.first_seq),
                        static_cast<unsigned long>(c.err_mask));
        }
    }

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
        init_printk("r8169: rx_reset: leaked resources (live_dma=%lu live_mmio=%lu)",
                    static_cast<unsigned long>(live_dma),
                    static_cast<unsigned long>(live_mmio));
    }

    const bool verdict = ok && clean && fw_ok && link &&
                         cycles_ok == kCycleCount;
    init_printk("r8169: rx_reset: verdict %s (cycles_ok=%u/%u link=%u fw=%u "
                "clean=%lu) — 复位边界上丢的帧数看各周期 gaps",
                verdict ? "PASS" : "FAIL",
                static_cast<unsigned>(cycles_ok),
                static_cast<unsigned>(kCycleCount),
                link ? 1u : 0u,
                fw_ok ? 1u : 0u,
                static_cast<unsigned long>(clean ? 1u : 0u));
    return verdict;
}

} // namespace r8169
