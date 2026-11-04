/**
 * r8169_rx_window.cpp — 轮询收包闭环（W-R1）的实现
 *
 * 流程：
 *   定位 → 开窗 → bus_master_enable → PHY bring-up（固件+自协商）
 *   → hw_reset（清使能）→ rx.setup() → rx.start(variant)
 *   → 等 kPeerForwardSettleMs（对端转发就绪）
 *   → RMON 基线 → 等第一帧（≤ kStimulusTimeoutMs）→ 固定窗口 kWindowMs
 *   → RMON 收尾 → 停 RX / 归还 → 关窗 → 资源归零检查 → 判据
 *
 * 纪律：**热路径不打印**。轮询循环里只累加，日志全部放在收尾。
 * 原因不只是"日志好看"：GOP 是逐像素画字 + 整帧滚屏（UC framebuffer），
 * 打印会把测量的节奏整个改掉（见草案 §9）。
 */
#include "init/core_hardwares/r8169/r8169_rx_window.h"

#include "init/core_hardwares/r8169/r8169_controller.h"
#include "init/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_link.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "init/core_hardwares/r8169/r8169_phy.h"
#include "init/core_hardwares/r8169/r8169_phy_fw.h"
#include "init/core_hardwares/r8169/r8169_platform.h"
#include "init/core_hardwares/r8169/r8169_regs.h"
#include "init/core_hardwares/r8169/r8169_rmon.h"
#include "init/core_hardwares/r8169/r8169_rx.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

// ── 测量参数 ──────────────────────────────────────────────────────
// PHY 等链路：与 tx_hello 同预算（千兆 AN 真机实测最长 4.9 s）。
constexpr uint32_t kPhyLinkTimeoutMs = 8000;

// 等对端开口：W-W3 量到的转发窗口预算，共享常量见 r8169_link.h。
// （RX 侧同样要等：链路刚 up 时对端还没开始转发，那几帧的"没收到"不是 RX 的行为。）
constexpr uint32_t kPeerSettleMs = r8169::kPeerForwardSettleMs;

// 等第一帧的上限。等不到不挂死，判 no_stimulus。
constexpr uint32_t kStimulusTimeoutMs = 10000;

// 拿到第一帧之后的固定计数窗口。对端 200 ms 一档、六类轮流 ⇒ 3 s 约 15 帧、
// 每类约 2~3 帧。够判"能收/不能收"，又不至于把日志撑爆。
constexpr uint32_t kWindowMs = 3000;

// 每圈扫多少描述符。环全扫（256）够了：环空时第一项就 break。
constexpr uint32_t kPollBudget = r8169::rx_ring::kDescCount;

// 两圈之间的间隔。1 ms 足够（对端 200 ms 一档）且不会空转烧 CPU。
constexpr uint32_t kPollGapUs = 1000;

// 等激励时每 ~1 s 打一行进度（上限几行，不是热路径）。
constexpr uint32_t kWaitLogStepMs = 1000;

// 以太网头长 / 每帧 FCS 长（判据要用）。
constexpr uint32_t kEthHeaderLen = 14;
constexpr uint32_t kFcsLen = 4;

// ── 对端 payload 结构体（与 real_mechain_test/tools/spdb_tx.py 逐字节对齐）──
// 线上格式定义为小端；两端都是 x86-64 所以直接读。字段全定宽、打包，禁
// bool/enum/浮点。定义见 kernel 仓 Docs/r8169/rx_first_hop_draft.md §8.2。
struct rx_probe {
    char     magic[4];      // "RXW2"
    uint8_t  ver;           // 2
    uint8_t  cls;           // 'B' 'M' 'U' 'X' 'L' 'R'
    uint16_t flags;         // bit0 = 本类预期被端侧 pad
    uint32_t seq;
    uint16_t payload_len;   // 本帧 payload 实载字节数
    uint16_t rsv0;
    uint64_t t_send_ns;     // 对端 CLOCK_MONOTONIC
    uint32_t interval_ns;
    uint32_t run_id;
    uint8_t  reserved[14];
} __attribute__((packed));
static_assert(sizeof(rx_probe) == 46, "rx_probe 必须与 spdb_tx.py 的 46B 对齐");

constexpr uint8_t kProbeVer = 2;
// 读 t_send_ns 需要 payload 至少覆盖到偏移 24；再加 4B FCS 与 14B 头。
constexpr uint32_t kMinLenForTimestamp = kEthHeaderLen + 24 + kFcsLen;

// 类别 → 下标（与 spdb_tx.py 的 CLASS_ORDER 一致）。
constexpr uint32_t kClassCount = 6;
constexpr char kClassChars[kClassCount] = { 'B', 'M', 'U', 'X', 'L', 'R' };

/// 把类别掩码渲染成字母串（"BUXL"），日志里比十六进制好读。
const char* class_mask_text(uint32_t mask, char* buf)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kClassCount; ++i) {
        if ((mask & (1u << i)) != 0) buf[n++] = kClassChars[i];
    }
    buf[n] = '\0';
    return buf;
}

int class_index(uint8_t ch)
{
    for (uint32_t i = 0; i < kClassCount; ++i) {
        if (static_cast<uint8_t>(kClassChars[i]) == ch) return static_cast<int>(i);
    }
    return -1;
}

// ── 统计容器（热路径只写这里，不打印）────────────────────────────
struct class_stat {
    uint32_t got = 0;
    uint32_t first_seq = 0;     // 本类收到的第一个 seq（对账用）
    uint32_t next_expect = 0;   // 期望的下一个 seq（按类别各自自增）
    uint32_t gaps = 0;          // seq 跳号次数
    uint32_t dups = 0;          // seq 重复/倒序次数
    uint32_t len_min = 0xFFFFu;
    uint32_t len_max = 0;
    uint32_t err_mask = 0;      // RxRES/RxRUNT/RxCRC/RxRWT 或集
    uint32_t len_ok = 0;        // 长度符合"含 FCS"预期的帧数
    uint32_t len_bad = 0;
    uint64_t t_first_us = 0;    // 首帧的本机时刻（相对实验起点）
};

struct sample {
    uint8_t  cls = 0;
    uint32_t seq = 0;
    uint64_t t_send_ns = 0;
    uint64_t t_recv_us = 0;
    uint32_t pass = 0;
    uint32_t n_in_pass = 0;
};

constexpr uint32_t kMaxSamples = 8;

class collector : public r8169::rx_consumer {
public:
    explicit collector(r8169::platform& plat) : plat_(plat) {}


    void on_frame(const r8169::rx_frame_info& f) override
    {
        ++n_in_pass_;
        if (n_in_pass_ > max_in_pass_) max_in_pass_ = n_in_pass_;
        if (n_in_pass_ > 1) ++multi_pass_frames_;

        const uint64_t t_recv = plat_.now_us();
        if (frames_ == 0) t_first_us_ = t_recv;
        ++frames_;

        // 错误位先看：只要 RxRES 置起，长度字段的可信度就下降。
        const uint32_t err = f.status &
            (D::RxRES | D::RxRUNT | D::RxCRC | D::RxRWT);

        // payload 起点固定取 14（无 VLAN）；长度只用来做边界检查。
        const uint8_t* p = f.data;
        if (f.len_with_fcs < kEthHeaderLen + 4) {
            ++too_short_;
            return;
        }
        const char* magic = reinterpret_cast<const char*>(p + kEthHeaderLen);
        if (magic[0] != 'R' || magic[1] != 'X' || magic[2] != 'W' ||
            magic[3] != '2') {
            ++foreign_;      // 别人的帧（交换机/本机其它流量）——只计数
            return;
        }
        const rx_probe* probe = nullptr;
        rx_probe local{};
        if (f.len_with_fcs >= kEthHeaderLen + sizeof(rx_probe) + kFcsLen) {
            probe = reinterpret_cast<const rx_probe*>(p + kEthHeaderLen);
        } else if (f.len_with_fcs >= kMinLenForTimestamp) {
            // 短帧（R 类真 runt）：只把前 24 B 拷出来，够读 t_send_ns。
            const uint8_t* src = p + kEthHeaderLen;
            uint8_t* dst = reinterpret_cast<uint8_t*>(&local);
            for (uint32_t i = 0; i < 24; ++i) dst[i] = src[i];
            probe = &local;
        } else {
            ++too_short_;
            return;
        }
        if (probe->ver != kProbeVer) {
            ++bad_ver_;
            return;
        }

        const int ci = class_index(probe->cls);
        if (ci < 0) {
            ++bad_class_;
            return;
        }
        class_stat& st = stats_[ci];
        if (st.got == 0) {
            st.t_first_us = t_recv;
            st.first_seq = probe->seq;
        }
        ++st.got;

        // seq 连续性：缺号/重号是"轮询或环有问题"的早期信号。
        //
        // ⚠️ 第一帧不能按"从 0 开始连续"判：对端是 `--count 0` 一直发的，
        //    开机期间它已经发了很多帧，SUT 看到的第一个 seq 一般不是 0。
        //    拿 0 当起点会把"开机之前的帧"全算成跳号（假阳性）。
        if (st.got == 1) {
            st.next_expect = probe->seq + 1;
        } else if (probe->seq == st.next_expect) {
            ++st.next_expect;
        } else if (probe->seq > st.next_expect) {
            st.gaps += probe->seq - st.next_expect;
            st.next_expect = probe->seq + 1;
        } else {
            ++st.dups;
        }

        // 长度：判"含不含 FCS"。
        const uint32_t len = f.len_with_fcs;
        if (len < st.len_min) st.len_min = len;
        if (len > st.len_max) st.len_max = len;
        const uint32_t want = want_len_for(probe->cls);
        if (len == want) ++st.len_ok;
        else             ++st.len_bad;
        st.err_mask |= err;

        // 只有"我们的帧"才占 sample 槽位。对端主机自己会在这根线上发
        // IPv6/MLD/mDNS（foreign），它们不是激励，不能把样本槽吃光。
        ++own_frames_;
        if (own_frames_ <= kMaxSamples) {
            sample& s = samples_[own_frames_ - 1];
            s.cls = probe->cls;
            s.seq = probe->seq;
            s.t_send_ns = probe->t_send_ns;
            s.t_recv_us = t_recv;
            s.pass = pass_id_;
            s.n_in_pass = n_in_pass_;
        }
    }

    /// 每个 poll() 之前调用：固定本圈编号（poll 内部结束时才自增）+ 清零本圈计数。
    void begin_pass(uint32_t pass)
    {
        pass_id_ = pass;
        n_in_pass_ = 0;
    }

    const class_stat& stat(uint32_t i) const { return stats_[i]; }
    const class_stat* stat_base() const { return stats_; }
    const sample& sample_at(uint32_t i) const { return samples_[i]; }
    uint32_t frames() const { return frames_; }
    uint32_t own_frames() const { return own_frames_; }
    uint32_t max_in_pass() const { return max_in_pass_; }
    uint32_t multi_pass_frames() const { return multi_pass_frames_; }
    uint32_t foreign() const { return foreign_; }
    uint32_t too_short() const { return too_short_; }
    uint32_t bad_ver() const { return bad_ver_; }
    uint32_t bad_class() const { return bad_class_; }
    uint64_t t_first_us() const { return t_first_us_; }

private:
    /// 期望的线上长度（含 4B FCS）：60 B 帧 ⇒ 64；1514 B 帧 ⇒ 1518。
    static uint32_t want_len_for(uint8_t cls)
    {
        if (cls == 'L') return 1514 + kFcsLen;
        if (cls == 'R') return 40 + kFcsLen;   // 真 runt；被 pad 则对不上，只作信息
        return 60 + kFcsLen;
    }

    r8169::platform& plat_;
    class_stat stats_[kClassCount]{};
    sample     samples_[kMaxSamples]{};
    uint32_t frames_ = 0;        ///< 描述符取到的全部帧（含 foreign）
    uint32_t own_frames_ = 0;    ///< 其中真的是我们 ^RXW2^ 帧
    uint32_t n_in_pass_ = 0;
    uint32_t max_in_pass_ = 0;
    uint32_t multi_pass_frames_ = 0;
    uint32_t foreign_ = 0;
    uint32_t too_short_ = 0;
    uint32_t bad_ver_ = 0;
    uint32_t bad_class_ = 0;
    uint32_t pass_id_ = 0;
    uint64_t t_first_us_ = 0;
};

/// 有几类收到了帧（判据行用）。
uint32_t count_classes_with_frames(const class_stat* stats)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kClassCount; ++i) {
        if (stats[i].got > 0) ++n;
    }
    return n;
}

} // namespace

namespace r8169 {

bool rx_window(mmu_partition& mmio_partition, const char* variant,
               uint32_t variant_len)
{
    // 变体名（默认 base）。未知变体直接拒绝：跑一个"我不知道是什么"的配置
    // 比不跑更糟。
    if (variant == nullptr || variant_len == 0) {
        variant = "base";
        variant_len = 4;
    }
    const rx_config* cfg = rx_config_by_name(variant, variant_len);
    if (cfg == nullptr) {
        init_printk("r8169: rx: unknown variant '%s' — refusing to run "
                    "(known:", variant);
        for (uint32_t i = 0; i < rx_config_count(); ++i) {
            init_printk("r8169: rx:   %s", rx_config_at(i)->name);
        }
        init_printk("r8169: rx: )");
        return false;
    }

    init_printk("r8169: rx: begin (variant=%s; PASSIVE — peer must be sending; "
                "settle=%u ms, stimulus timeout=%u ms, window=%u ms)",
                cfg->name,
                static_cast<unsigned>(kPeerSettleMs),
                static_cast<unsigned>(kStimulusTimeoutMs),
                static_cast<unsigned>(kWindowMs));

    init_platform host(mmio_partition);
    log_timebase_banner(host, "rx");

    // DMA 之前先关 DMAR（VT-d）：与其它 r8169 实验同一纪律。
    (void)nvme::dmar_disable(host, g_init_xsdt_pbase);

    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: rx: no Realtek Ethernet (class 02/00) on PCIe/ECAM");
        return false;
    }
    if (!d.has_window()) {
        init_printk("r8169: rx: no MMIO register window — cannot drive RX");
        release_ecam(host, &d);
        return false;
    }

    window w{};
    if (!open_window(host, d, &w)) {
        init_printk("r8169: rx: open_window failed");
        release_ecam(host, &d);
        return false;
    }

    controller ctl(host, w.bar, w.bytes, d.config, d.cmd);
    bool ok = (ctl.bus_master_enable() == 0);
    if (!ok) {
        init_printk("r8169: rx: bus_master_enable failed");
    }

    // ── PHY bring-up（顺序照 Linux：PHY 在 hw_reset/使能之前，台账 Q7）──
    bool link = false;
    uint32_t link_ms = 0;
    bool fw_ok = true;
    if (ok) {
        phy p(host, ctl);
        if (!p.usable()) {
            init_printk("r8169: rx: PHY channel unusable");
            ok = false;
        } else {
            if (play_phy_firmware(host, p) < 0) {
                fw_ok = false;
                init_printk("r8169: rx: PHY firmware FAILED "
                            "(degraded bring-up)");
            }
            const loc_code_t prc =
                p.reset_and_autoneg(kPhyLinkTimeoutMs, &link_ms, &link);
            init_printk("r8169: rx: link=%u after %u ms (MAC PHYstatus=0x%02x) "
                        "src_loc=0x%lx",
                        link ? 1u : 0u,
                        static_cast<unsigned>(link_ms),
                        static_cast<unsigned>(ctl.r8(R::PHYstatus)),
                        static_cast<unsigned long>(prc));
        }
    }

    // ── RX 环：分配（失败会整体回滚并打日志）──
    rx_ring rx(host, ctl);
    if (ok && rx.setup() != 0) {
        init_printk("r8169: rx: rx_ring::setup failed");
        ok = false;
    }
    if (ok && rx.start(*cfg) != 0) {
        init_printk("r8169: rx: rx_ring::start failed");
        ok = false;
    }

    // RMON 块：给"对端到底有没有发包"提供设备侧证据。
    const dma_buffer rmon = host.dma_alloc(4096, 4096);
    if (ok && !rmon.valid()) {
        init_printk("r8169: rx: RMON dma_alloc failed");
        ok = false;
    }
    const volatile uint8_t* rmon_base =
        rmon.valid() ? static_cast<const volatile uint8_t*>(rmon.va) : nullptr;

    {
        char need[8];
        char never[8];
        init_printk("r8169: rx: prediction required=%s forbidden=%s "
                    "expect_no_frames=%u (判据由数据驱动，不是人肉读)",
                    class_mask_text(cfg->required_mask, need),
                    class_mask_text(cfg->forbidden_mask, never),
                    cfg->expect_no_frames ? 1u : 0u);
    }

    collector col(host);
    const uint64_t t_exp_us = host.now_us();
    bool first_seen = false;
    bool stimulus_timeout = false;
    uint64_t window_end_us = 0;
    uint32_t wait_log_next_ms = kWaitLogStepMs;

    if (ok) {
        // ── 1. 等对端开口（W-W3 的转发窗口）──
        if (link) {
            init_printk("r8169: rx: settling %u ms before counting "
                        "(peer needs time to start forwarding; W-W3 上界 0.7 s)",
                        static_cast<unsigned>(kPeerSettleMs));
            host.delay_us(static_cast<uint64_t>(kPeerSettleMs) * 1000ull);
        }

        // ── 2. RMON 基线 ──
        rmon_snapshot before{};
        bool rmon_ok = false;
        if (rmon_base != nullptr) {
            rmon_ok = rmon_dump(host, ctl, rmon, "rx", "before");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            before = rmon_read(rmon_base);
            rmon_log(host, "rx", "before", before);
        }

        // ── 3. 等第一帧（≤ kStimulusTimeoutMs），拿到后开固定窗口 ──
        while (ok) {
            col.begin_pass(rx.pass_index() + 1);
            (void)rx.poll(kPollBudget, col);
            const uint64_t now_us = host.now_us();

            if (!first_seen && col.frames() > 0) {
                first_seen = true;
                window_end_us = now_us + static_cast<uint64_t>(kWindowMs) * 1000ull;
                init_printk("r8169: rx: first frame at %lu ms after settle "
                            "(pass=%lu frames=%lu)",
                            static_cast<unsigned long>((now_us - t_exp_us) / 1000ull),
                            static_cast<unsigned long>(rx.pass_index()),
                            static_cast<unsigned long>(col.frames()));
            }

            if (first_seen) {
                if (now_us >= window_end_us) break;
            } else if (cfg->expect_no_frames) {
                // 本变体**预期一帧都进不来**：不能"等到第一帧"就走，那样
                // 只能证明"当时没有帧"，证明不了"过滤生效"。等满整段窗口，
                // 记录"这段时间里始终 0 帧"。
                if ((now_us - t_exp_us) / 1000ull >= kStimulusTimeoutMs) break;
            } else {
                const uint64_t waited_ms = (now_us - t_exp_us) / 1000ull;
                if (waited_ms >= kStimulusTimeoutMs) {
                    stimulus_timeout = true;
                    break;
                }
                if (waited_ms >= wait_log_next_ms) {
                    wait_log_next_ms = static_cast<uint32_t>(waited_ms) +
                                       kWaitLogStepMs;
                    init_printk("r8169: rx: waiting for stimulus... %lu ms "
                                "(passes=%lu)",
                                static_cast<unsigned long>(waited_ms),
                                static_cast<unsigned long>(rx.pass_index()));
                }
            }
            host.delay_us(kPollGapUs);
        }

        // ── 4. RMON 收尾：设备侧到底看见了多少帧 ──
        if (rmon_base != nullptr) {
            const bool rmon_ok2 = rmon_dump(host, ctl, rmon, "rx", "after");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            const rmon_snapshot after = rmon_read(rmon_base);
            rmon_log(host, "rx", "after", after);
            if (rmon_ok && rmon_ok2) {
                init_printk("r8169: rx: device delta rx_packets=%ld "
                            "rx_errors=%ld rx_missed=%ld align_errors=%ld "
                            "(descriptor frames=%lu)",
                            static_cast<long>(after.rx_packets - before.rx_packets),
                            static_cast<long>(after.rx_errors - before.rx_errors),
                            static_cast<long>(after.rx_missed - before.rx_missed),
                            static_cast<long>(after.align_errors - before.align_errors),
                            static_cast<unsigned long>(col.frames()));
            }
        }
    }

    // ── 5. 收尾：停 RX、归还 DMA、关窗 ──
    if (rx.ready()) {
        rx.stop();
        rx.release();
    }
    if (rmon.valid()) host.dma_free(rmon);
    close_window(host, d, &w);
    release_ecam(host, &d);

    // ── 6. 判读（全部日志集中在这里，热路径一行都没打）──
    const uint64_t live_dma = host.live_dma_allocations();
    const uint64_t live_mmio = host.live_mmio_mappings();
    const bool clean = (live_dma == 0) && (live_mmio == 0);
    if (!clean) {
        init_printk("r8169: rx: leaked resources (live_dma=%lu live_mmio=%lu)",
                    static_cast<unsigned long>(live_dma),
                    static_cast<unsigned long>(live_mmio));
    }

    for (uint32_t i = 0; i < kClassCount; ++i) {
        const class_stat& st = col.stat(i);
        if (st.got == 0) {
            init_printk("r8169: rx: cls %c got=0",
                        kClassChars[i]);
            continue;
        }
        init_printk("r8169: rx: cls %c got=%u first_seq=%u last_seq=%u gaps=%u "
                    "dups=%u len=%u/%u lenok=%u lenbad=%u err=0x%03lx t_first_ms=%lu",
                    kClassChars[i],
                    static_cast<unsigned>(st.got),
                    static_cast<unsigned>(st.first_seq),
                    static_cast<unsigned>(st.next_expect - 1),
                    static_cast<unsigned>(st.gaps),
                    static_cast<unsigned>(st.dups),
                    static_cast<unsigned>(st.len_min),
                    static_cast<unsigned>(st.len_max),
                    static_cast<unsigned>(st.len_ok),
                    static_cast<unsigned>(st.len_bad),
                    static_cast<unsigned long>(st.err_mask),
                    static_cast<unsigned long>(
                        (st.t_first_us >= t_exp_us) ? (st.t_first_us - t_exp_us) / 1000ull
                                                    : 0ull));
    }

    for (uint32_t i = 0; i < kMaxSamples && i < col.own_frames(); ++i) {
        const sample& s = col.sample_at(i);
        init_printk("r8169: rx: sample[%u] cls=%c seq=%u t_send_ns=%lu "
                    "t_recv_us=%lu pass=%lu n_in_pass=%lu",
                    static_cast<unsigned>(i + 1),
                    static_cast<char>(s.cls),
                    static_cast<unsigned>(s.seq),
                    static_cast<unsigned long>(s.t_send_ns),
                    static_cast<unsigned long>(s.t_recv_us),
                    static_cast<unsigned long>(s.pass),
                    static_cast<unsigned long>(s.n_in_pass));
    }

    // ── 判据：变体感知 ──
    // required/forbidden 是**预测**（来自 Linux 默认行为），不是"想要的结果"：
    // 预测不成立也是有效结论（例如"不清 rxdvgate 仍能收"⇒ 台账 Q3 3.7 要改）。
    // 所以 verdict 的含义是"这次观测是否支持预测"，而原始数据每类都照打。
    uint32_t observed_mask = 0;
    for (uint32_t i = 0; i < kClassCount; ++i) {
        if (col.stat(i).got > 0) observed_mask |= (1u << i);
    }
    const uint32_t required_missing = cfg->required_mask & ~observed_mask;
    const uint32_t forbidden_hit = cfg->forbidden_mask & observed_mask;

    // FCS 完整性：只要收到了非 R 类的帧，长度就必须符合"含 4B FCS"。
    // （R 类是被对端网卡补 pad 的假 runt，长度对不上属预期，不参与。）
    bool fcs_ok = true;
    uint32_t err_frames = 0;
    for (uint32_t i = 0; i < kClassCount; ++i) {
        if (i == 5u) continue;                 // R
        if (col.stat(i).got == 0) continue;
        if (col.stat(i).len_bad != 0) fcs_ok = false;
        err_frames |= col.stat(i).err_mask;
    }

    const bool prediction_ok = cfg->expect_no_frames
        ? (col.own_frames() == 0)
        : (required_missing == 0 && forbidden_hit == 0);

    const bool verdict = ok && clean && fw_ok && link &&
                         (cfg->expect_no_frames || first_seen) &&
                         prediction_ok && fcs_ok && (err_frames == 0);

    {
        char seen[8];
        init_printk("r8169: rx: verdict %s (variant=%s link=%u frames=%lu "
                    "own=%lu observed=%s required_missing=0x%02lx "
                    "forbidden_hit=0x%02lx fcs=%s err=0x%03lx "
                    "stimulus_timeout=%u max_in_pass=%lu multi_pass_frames=%lu "
                    "foreign=%lu short=%lu clean=%lu)",
                    verdict ? "PASS" : "FAIL",
                    cfg->name,
                    link ? 1u : 0u,
                    static_cast<unsigned long>(col.frames()),
                    static_cast<unsigned long>(col.own_frames()),
                    class_mask_text(observed_mask, seen),
                    static_cast<unsigned long>(required_missing),
                    static_cast<unsigned long>(forbidden_hit),
                    fcs_ok ? "ok" : "BAD",
                    static_cast<unsigned long>(err_frames),
                    stimulus_timeout ? 1u : 0u,
                    static_cast<unsigned long>(col.max_in_pass()),
                    static_cast<unsigned long>(col.multi_pass_frames()),
                    static_cast<unsigned long>(col.foreign()),
                    static_cast<unsigned long>(col.too_short()),
                    static_cast<unsigned long>(clean ? 1u : 0u));
    }

    if (!prediction_ok) {
        init_printk("r8169: rx: 预测不成立 —— variant=%s required_missing=0x%02lx "
                    "forbidden_hit=0x%02lx own=%lu。这不是<实验失败>，是"
                    "有效结论：按 Linux 的默认行为，这次观测对不上，"
                    "要回头改台账里的假设。",
                    cfg->name,
                    static_cast<unsigned long>(required_missing),
                    static_cast<unsigned long>(forbidden_hit),
                    static_cast<unsigned long>(col.own_frames()));
    }
    if (cfg->expect_no_frames) {
        init_printk("r8169: rx: 本变体预测<一帧都不进> ⇒ 结论依赖<对端确实在发>；"
                    "离线用 spdb_tx 日志的 t_send_ns 间隔核一遍对端没断流");
    }
    if (stimulus_timeout) {
        init_printk("r8169: rx: no frames in %u ms —— 先看对端 spdb_tx 是否在跑，"
                    "再看上一条 device delta：rx_packets>0 而 frames=0 ⇒ 问题在"
                    "环/DMA，不是对端不发",
                    static_cast<unsigned>(kStimulusTimeoutMs));
    }
    init_printk("r8169: rx: peer 侧不在本判据里 —— 用 spdb_tx 的 run_id/seq "
                "与上面的 sample 行对账（时间戳只做差分，不做单向延迟）");
    return verdict;
}

} // namespace r8169
