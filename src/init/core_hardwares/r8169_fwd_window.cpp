/**
 * r8169_fwd_window.cpp — 对端转发窗口的真实边界（W-W3）
 *
 * 流程（一个窗口、3 个链路周期）：
 *   定位设备 → 开窗 → bus_master_enable → tx_setup → dma_alloc(RMON)
 *   每轮：
 *     PHY 固件 → 自协商/等链路（记 link_ms）
 *     → hw_reset（清使能）→ tx_start（TSAD + CmdTxEnb + TxConfig，PHY 之后）
 *     → RMON before dump
 *     → **不做 settle**，从 t0 起每 100 ms 发 1 帧，共 24 帧
 *       （payload 带档位编号 W3C<cycle>S<slot>）
 *     → RMON after dump + 对账
 *     → PHY 下电 → tx_stop → hw_reset（下一轮重新 AN，制造新的转发窗口）
 *   收尾：tx_release → dma_free → 关窗 → 解除 ECAM → 资源归零检查
 *
 * 为什么每轮都重新 AN：对端转发窗口是**链路事件**的函数，只有重新协商
 * 才会重置它；在一个已 up 的链路上多跑几轮，只会得到"全部收到"。
 */
#include "init/core_hardwares/r8169/r8169_fwd_window.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rmon.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */

namespace R = r8169::regs;

namespace {

// ── 测量参数 ──────────────────────────────────────────────────────
// 24 档 × 100 ms = 2.4 s 的窗口。历史经验值 settle=5000 ms ⇒ 若历史经验
// 是对的，前 24 档应当**一档都到不了**；若不是，我们就在这里看到真实边界。
constexpr uint32_t kSlots = 24;
constexpr uint32_t kSlotGapMs = 100;

// 3 个链路周期：单轮只能给一个点，抖动/固定要靠重复判。
constexpr uint32_t kCycles = 3;

// 单帧完成的预算。W-C1 已证武装后是微秒级；300 ms 只是"卡死别立刻误判"。
// 超时不中止本轮：后面档位的**发送时刻**才是被测量的量，不能因为一帧失败
// 就把整轮的时间轴挪走。
constexpr uint32_t kTxTimeoutUs = 300000;

constexpr uint32_t kPhyLinkTimeoutMs = 8000;

// ── 帧型（与 tx_hello / tx_timeline 同族：广播 + 0x88B5 + 补到 60 B）──
constexpr uint32_t kMacHeaderLen = 14;
constexpr uint32_t kEthZLen = 60;
// payload = "W3C<cycle>S<slot:02>"（7 B）；其余补零。
// 档位编号写进 payload 而不是 EtherType：抓包工具只需要过滤一个 EtherType，
// 而编号仍然逐档可区分（一个 filter 覆盖整轮，少一类"漏档因为筛错协议"）。
constexpr uint32_t kPayloadLen = 7;

/**
 * 组一帧带档位编号的广播帧。
 * @param slot 档位（0..kSlots-1），落到 payload 的最后两位十进制
 */
void build_slot_frame(uint8_t* frame, const uint8_t mac[6], uint32_t cycle,
                      uint32_t slot)
{
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = 0x88;
    frame[13] = 0xB5;
    frame[kMacHeaderLen + 0] = 'W';
    frame[kMacHeaderLen + 1] = '3';
    frame[kMacHeaderLen + 2] = 'C';
    frame[kMacHeaderLen + 3] = static_cast<uint8_t>('0' + (cycle % 10u));
    frame[kMacHeaderLen + 4] = 'S';
    frame[kMacHeaderLen + 5] = static_cast<uint8_t>('0' + ((slot / 10u) % 10u));
    frame[kMacHeaderLen + 6] = static_cast<uint8_t>('0' + (slot % 10u));
    for (uint32_t i = kMacHeaderLen + kPayloadLen; i < kEthZLen; ++i) {
        frame[i] = 0;
    }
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

bool fwd_window(mmu_partition& mmio_partition)
{
    init_printk("r8169: fwd: begin (W-W3: %u cycles x %u slots @ %u ms, "
                "NO settle; slot id in payload W3C<cycle>S<slot>)",
                static_cast<unsigned>(kCycles),
                static_cast<unsigned>(kSlots),
                static_cast<unsigned>(kSlotGapMs));

    init_platform host(mmio_partition);
    log_timebase_banner(host, "fwd");

    // DMA 之前先关 DMAR（VT-d）：与 tx_hello / tx_timeline 同一纪律。
    (void)nvme::dmar_disable(host, g_init_xsdt_pbase);

    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: fwd: no Realtek Ethernet (class 02/00) on PCIe/ECAM");
        return false;
    }
    if (!d.has_window()) {
        init_printk("r8169: fwd: no MMIO register window — cannot drive TX");
        release_ecam(host, &d);
        return false;
    }

    window w{};
    if (!open_window(host, d, &w)) {
        init_printk("r8169: fwd: open_window failed");
        release_ecam(host, &d);
        return false;
    }

    controller ctl(host, w.bar, w.bytes, d.config, d.cmd);
    bool ok = (ctl.bus_master_enable() == 0);
    if (!ok) {
        init_printk("r8169: fwd: bus_master_enable failed");
    } else if (ctl.tx_setup() != 0) {
        init_printk("r8169: fwd: tx_setup failed");
        ok = false;
    }

    // RMON 块：三件套里"M"的来源，跨周期复用（dump 会覆盖内容）。
    const dma_buffer rmon = host.dma_alloc(4096, 4096);
    if (ok && !rmon.valid()) {
        init_printk("r8169: fwd: RMON dma_alloc failed");
        ok = false;
    }
    const volatile uint8_t* rmon_base =
        rmon.valid() ? static_cast<const volatile uint8_t*>(rmon.va) : nullptr;

    bool fw_ok = true;
    uint32_t cycles_run = 0;
    uint32_t total_sent = 0;
    uint32_t total_matched_rmon = 0;

    for (uint32_t cycle = 1; ok && cycle <= kCycles; ++cycle) {
        // ── 1. PHY bring-up（顺序照 Linux：PHY 在 hw_reset/tx_start 之前）──
        phy p(host, ctl);
        if (!p.usable()) {
            init_printk("r8169: fwd: cycle %u: PHY channel unusable",
                        static_cast<unsigned>(cycle));
            ok = false;
            break;
        }
        if (play_phy_firmware(host, p) < 0) {
            fw_ok = false;
            init_printk("r8169: fwd: cycle %u: PHY firmware FAILED "
                        "(degraded bring-up)", static_cast<unsigned>(cycle));
        }

        bool link = false;
        uint32_t link_ms = 0;
        const loc_code_t prc =
            p.reset_and_autoneg(kPhyLinkTimeoutMs, &link_ms, &link);
        const uint8_t mac_phys = ctl.r8(R::PHYstatus);
        init_printk("r8169: fwd: cycle %u: link=%u after %u ms "
                    "(MAC PHYstatus=0x%02x) src_loc=0x%lx",
                    static_cast<unsigned>(cycle), link ? 1u : 0u,
                    static_cast<unsigned>(link_ms),
                    static_cast<unsigned>(mac_phys),
                    static_cast<unsigned long>(prc));

        // ── 2. 复位清使能 → 重新编程（PHY 之后置 CmdTxEnb，台账 Q7）──
        if (ctl.hw_reset() != 0 || ctl.tx_start() != 0) {
            init_printk("r8169: fwd: cycle %u: hw_reset/tx_start failed",
                        static_cast<unsigned>(cycle));
            (void)p.power_down();
            ok = false;
            break;
        }

        // ── 3. RMON 基线（dump 有 20 ms 预算，必须在 t0 之前做完）──
        bool rmon_ok = false;
        uint64_t tx_packets_before = 0;
        if (rmon_base != nullptr) {
            rmon_ok = rmon_dump(host, ctl, rmon, "fwd", "before");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            rmon_snapshot before = rmon_read(rmon_base);
            rmon_log(host, "fwd", "before", before);
            tx_packets_before = before.tx_packets;
        }

        uint8_t mac[6];
        mac_from_regs(ctl.r32(R::MAC0), ctl.r32(R::MAC4), mac);
        uint8_t frame[kEthZLen];

        init_printk("r8169: fwd: cycle %u: t0 now (link already up, "
                    "first slot goes out immediately, no settle)",
                    static_cast<unsigned>(cycle));

        // ── 4. 档位时间轴：t0 起每 kSlotGapMs 发 1 帧 ──
        //     发送时刻按"绝对档位时刻"睡，而不是"发完再睡 100 ms"：
        //     后者会把发送耗时（µs 级）和 sleep 误差逐档累加，24 档下来
        //     编号与实际时刻就对不上了，而编号正是本实验唯一的读数。
        const uint64_t t0_us = host.now_us();
        uint32_t cycle_sent = 0;
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            const uint64_t due_us =
                t0_us + static_cast<uint64_t>(slot) * kSlotGapMs * 1000ull;
            for (;;) {
                const uint64_t now = host.now_us();
                if (now >= due_us) break;
                host.delay_us(due_us - now);
            }

            build_slot_frame(frame, mac, cycle, slot);
            const loc_code_t src = ctl.send_frame(frame, kEthZLen, kTxTimeoutUs);
            const uint64_t t_us = host.now_us() - t0_us;
            if (src == 0) ++cycle_sent;

            // 逐档一行：t_us 是"这一档实际发出去了多少微秒"，
            // 与编号应有值 slot*100000 的偏差能直接看出调度抖动。
            host.log(log_level::info,
                     "fwd.slot: cycle=%u slot=%u t_us=%lu sent=%u",
                     static_cast<unsigned>(cycle),
                     static_cast<unsigned>(slot),
                     static_cast<unsigned long>(t_us),
                     (src == 0) ? 1u : 0u);
        }
        const uint64_t t_end_us = host.now_us() - t0_us;
        total_sent += cycle_sent;
        ++cycles_run;

        // ── 5. RMON 收尾对账（N vs M）──
        int64_t delta = -1;
        bool rmon_pair = false;
        if (rmon_base != nullptr) {
            const bool rmon_ok2 = rmon_dump(host, ctl, rmon, "fwd", "after");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            const rmon_snapshot after = rmon_read(rmon_base);
            rmon_log(host, "fwd", "after", after);
            if (rmon_ok && rmon_ok2) {
                delta = static_cast<int64_t>(after.tx_packets - tx_packets_before);
                rmon_pair = true;
                if (delta == static_cast<int64_t>(cycle_sent)) ++total_matched_rmon;
            }
        }

        init_printk("r8169: fwd: cycle %u: slots=%u sent=%u t_end_us=%lu "
                    "device_tx_packets_delta=%ld reconcile=%s",
                    static_cast<unsigned>(cycle),
                    static_cast<unsigned>(kSlots),
                    static_cast<unsigned>(cycle_sent),
                    static_cast<unsigned long>(t_end_us),
                    static_cast<long>(delta),
                    !rmon_pair ? "UNAVAILABLE"
                               : ((delta == static_cast<int64_t>(cycle_sent))
                                      ? "MATCH" : "MISMATCH"));

        if (cycle_sent != kSlots) {
            // MAC 自己没收下的档位 = 这一档的"是否被转发"没有意义，
            // 判失败并停：读数的前提没了。
            init_printk("r8169: fwd: cycle %u: %u slot(s) rejected by MAC, "
                        "timeline invalid",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(kSlots - cycle_sent));
            (void)p.power_down();
            ok = false;
            break;
        }

        // ── 6. 收尾：PHY 下电 → 停 TX → 复位（让下一轮重新 AN）──
        (void)p.power_down();
        ctl.tx_stop();
        (void)ctl.hw_reset();
    }

    // ── 7. 资源归还 ──
    ctl.tx_release();
    if (rmon.valid()) host.dma_free(rmon);
    close_window(host, d, &w);
    release_ecam(host, &d);

    const uint64_t live_dma = host.live_dma_allocations();
    const uint64_t live_mmio = host.live_mmio_mappings();
    const bool clean = (live_dma == 0) && (live_mmio == 0);
    if (!clean) {
        init_printk("r8169: fwd: leaked resources (live_dma=%lu live_mmio=%lu)",
                    static_cast<unsigned long>(live_dma),
                    static_cast<unsigned long>(live_mmio));
    }

    const bool verdict = ok && clean && fw_ok && (cycles_run == kCycles) &&
                         (total_sent == kCycles * kSlots);

    init_printk("r8169: fwd: verdict %s (cycles=%u/%u slots_sent=%u/%u "
                "rmon_match=%u/%u fw_ok=%u live_dma=%lu live_mmio=%lu)",
                verdict ? "PASS" : "FAIL",
                static_cast<unsigned>(cycles_run),
                static_cast<unsigned>(kCycles),
                static_cast<unsigned>(total_sent),
                static_cast<unsigned>(kCycles * kSlots),
                static_cast<unsigned>(total_matched_rmon),
                static_cast<unsigned>(kCycles),
                fw_ok ? 1u : 0u,
                static_cast<unsigned long>(live_dma),
                static_cast<unsigned long>(live_mmio));

    init_printk("r8169: fwd: peer side (K) is NOT judged here — read "
                "tools/spdb_rx.py output: earliest slot id x %u ms = "
                "earliest forwarded offset after link-up",
                static_cast<unsigned>(kSlotGapMs));

    return verdict;
}

} // namespace r8169
