/**
 * r8169_tx_hello.cpp — 首帧 TX 冒烟 + 生命周期幂等（第二跳 2c）
 *
 * 流程（每一轮都完整走一遍，共 3 轮）：
 *   定位设备 → 开窗（必要时临时开 Command.MEM）
 *   → bus_master_enable（Command.MEM|BM，DMA 的前提）
 *   → tx_setup（1 页描述符环 + 1 页帧缓冲，全部 dma_alloc）
 *   → tx_start（Cfg9346 解锁 → MaxTxPacketSize → 锁回 → TSAD → CmdTxEnb → TxConfig）
 *   → 组一帧广播 SpDB 帧 → send_frame（等 DescOwn 清）
 *   → tx_stop（ChipCmd=0）→ hw_reset（复位实验证明它**不清**环基址，所以每轮都重写）
 *   → tx_release（归还 DMA 页、恢复 PCI Command）→ 关窗
 *   → 检查 live DMA / live MMIO 是否归零
 *
 * 为什么每轮重新 locate+open_window：让“映射/解除映射”也进入幂等判据。
 * ECAM 的 map_region 不计入资源统计（那属于扫描面），窗口映射才计。
 */
#include "init/core_hardwares/r8169/r8169_tx_hello.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_link.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "init/init_xsdt.h"       /* g_init_xsdt_pbase */
#include "init/kernel_mmu.h"      /* mmu_partition */
#include "init/util/printk.h"     /* init_printk */

namespace R = r8169::regs;

namespace {

constexpr uint8_t  kSpdbEtherTypeHi = 0x88;
constexpr uint8_t  kSpdbEtherTypeLo = 0xB5;
constexpr char     kPayload[] = "Hello,World";
constexpr uint32_t kPayloadLen = sizeof(kPayload) - 1u;   // 不含 NUL
constexpr uint32_t kMacHeaderLen = 14;
// 最小以太网帧长（不含 FCS）。**必须补到 60**：RTL8168 的 MAC 不会替软件
// 补 padding（Linux 栈在 xmit 前把短帧 pad 到 ETH_ZLEN），而 <60 字节的帧
// 会被 MAC 丢掉却仍然报 TxOK —— 真机 2026-11-04 的现象就是"日志成功、
// 线上抓不到"。payload 仍是 "Hello,World"，后面是标准以太网零填充。
constexpr uint32_t kEthZLen = 60;
constexpr uint32_t kPayloadFrameLen = kMacHeaderLen + kPayloadLen;
constexpr uint32_t kFrameLen =
    (kPayloadFrameLen < kEthZLen) ? kEthZLen : kPayloadFrameLen;

// 3 轮：证明 init/stop/release 可重复，而不是只跑得通一次。
constexpr uint32_t kLifecycleCycles = 3;

// 单帧完成的预算。历史上记的是"TxOK 要 ~100 ms"，于是从 100 ms 放到 300 ms。
// ⚠️ 2026-11-04 W-C1 实测：真正武装之后 TxOK 是**微秒级**；那 100 ms 来自
//    引擎未武装的假象（见 Docs/r8169/open_mechanisms_draft.md Q7）。
//    预算仍然保留 300 ms —— 它现在的职责是"卡死时别立刻误判"，不是迁就延迟。
constexpr uint32_t kTxTimeoutUs = 300000;

// PHY 等链路预算：千兆自协商典型 2~3 s，真机实测最长 4.9 s，给 8 s。
constexpr uint32_t kPhyLinkTimeoutMs = 8000;

// 链路起来后**必须先等对端端口稳定**再发帧：本机 PHY 报 AN 完成时，对端
// 还没开始转发，早发的帧会被直接丢掉（"MAC 报 TxOK、线上 0 帧"）。
//
// 这个值原来拍的是 5000 ms，来路是"对端要 ~11 s 才 Up"的旧观察。2026-11-04
// W-W3（`r8169_fwd_window`）实测把它推翻了：链路 up 起每 100 ms 发一档撞门，
// 7 个链路周期里对端开始转发的最晚落点是**本机 link up 之后 0.7 s**
// （机器读数见 real_mechain_test 的 W-W3 报告；分布 0～0.7 s，不是定值）。
// 取约 2× 上界 ⇒ 1500 ms。设计方 2026-11-04 拍板"选 A，激进点 1.5 s"。
//
// ⚠️ 不能缩到 0：落点本身在抖（有 0 ms 也有 0.7 s）。将来 kshell 的常驻
//    hello 帧如果要把这段初始化延迟算进启动预算，就按这个常量算，别各自拍。
//
// 数值定义已抽到 `r8169_link.h`（RX 实验也要用同一个数，不许抄第二份）。
constexpr uint32_t kLinkSettleMs = r8169::kPeerForwardSettleMs;

// 每轮连发多帧、覆盖对端转发窗口（单帧踩空就整轮白跑）。
constexpr uint32_t kFramesPerCycle = 10;
constexpr uint32_t kFrameGapMs = 300;

/**
 * 组帧：dst 广播 + src 本机 MAC + EtherType 0x88B5 + "Hello,World"，
 * 其余补零到 60 字节（最小以太网帧）。
 * @param padded_len 输出实际写入的长度（= kFrameLen，60）
 */
void build_hello_frame(uint8_t* frame, const uint8_t mac[6], uint32_t* padded_len)
{
    // Ethernet II：dst[6] + src[6] + ethertype[2] + payload。
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = kSpdbEtherTypeHi;
    frame[13] = kSpdbEtherTypeLo;
    for (uint32_t i = 0; i < kPayloadLen; ++i) {
        frame[kMacHeaderLen + i] = static_cast<uint8_t>(kPayload[i]);
    }
    for (uint32_t i = kPayloadFrameLen; i < kFrameLen; ++i) frame[i] = 0;
    if (padded_len != nullptr) *padded_len = kFrameLen;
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

bool tx_hello(mmu_partition& mmio_partition)
{
    init_printk("r8169: tx_hello: begin (%u cycles: setup->start->hello->"
                "stop->reset->release)",
                static_cast<unsigned>(kLifecycleCycles));

    init_platform host(mmio_partition);

    // 时基横幅（W-E1）：这一轮的所有超时/延迟读数的可信度前提，只打一行。
    log_timebase_banner(host, "tx_hello");

    // ⚠️ 任何 DMA 之前先关 DMAR（VT-d）。这条是 e1000e_tx_hello 的既定纪律，
    // 本轮漏在 TX 里补上：真机上 DMAR 是**开着的**（日志里 nvme 的
    // "DMAR unit 0/1 ... cleared" 出现在 tx_hello 之后，说明我们发帧时
    // IOMMU 还在做地址翻译，NIC 的 DMA 一律被挡）。失败只记录不阻断：
    // 没有 VT-d 的机器本来就不需要这一步。
    (void)nvme::dmar_disable(host, g_init_xsdt_pbase);

    // 设备定位只做一次：ECAM 映射属于扫描面，不参与驱动面的幂等计数。
    device d{};
    if (!locate(host, g_init_xsdt_pbase, &d)) {
        init_printk("r8169: tx_hello: no Realtek Ethernet (class 02/00) "
                    "on PCIe/ECAM");
        return false;
    }
    if (!d.has_window()) {
        init_printk("r8169: tx_hello: no MMIO register window (I/O-mapped "
                    "only) — cannot drive TX");
        release_ecam(host, &d);
        return false;
    }

    init_printk("r8169: tx_hello: device %02x:%02x.%u window=BAR%d "
                "pa=0x%lx bytes=0x%lx",
                static_cast<unsigned>(d.bus), static_cast<unsigned>(d.dev),
                static_cast<unsigned>(d.fn),
                static_cast<int>(d.window_bar),
                static_cast<unsigned long>(d.window_pa),
                static_cast<unsigned long>(d.window_bytes));

    uint32_t n_cycles_ok = 0;
    uint32_t n_frames_sent = 0;
    bool ok = true;
    bool fw_ok = true;   // 配置了固件却播失败 → 降级，最终判 FAIL

    for (uint32_t cycle = 1; cycle <= kLifecycleCycles; ++cycle) {
        window w{};
        if (!open_window(host, d, &w)) {
            init_printk("r8169: tx_hello: cycle %u/%u: open_window failed",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(kLifecycleCycles));
            ok = false;
            break;
        }

        controller ctl(host, w.bar, w.bytes, d.config, d.cmd);

        // ── 1. DMA 前提：Command.MEM|BusMaster ──
        if (ctl.bus_master_enable() != 0) {
            init_printk("r8169: tx_hello: cycle %u: bus_master_enable failed",
                        static_cast<unsigned>(cycle));
            close_window(host, d, &w);
            ok = false;
            break;
        }

        // ── 2. 环与帧缓冲 ──
        if (ctl.tx_setup() != 0) {
            init_printk("r8169: tx_hello: cycle %u: tx_setup failed",
                        static_cast<unsigned>(cycle));
            ctl.tx_release();
            close_window(host, d, &w);
            ok = false;
            break;
        }

        uint64_t link_up_us = 0;   // W-W3：link up → 首帧的实测延迟（诊断用）

        // ── 3. PHY 正规 bring-up（固件 → 复位 → 通告 → 自协商 → 等链路）──
        //       **必须在 tx_start 之前**：顺序照 Linux（rtl8169_up:5029 →
        //       rtl8169_init_phy:5037 → rtl_reset_work → rtl_hw_start:4104）。
        //       `CmdTxEnb` 是请求位，置在 PHY 之前不会武装引擎（台账 Q7）。
        //       历史教训（2026-11-04）：不做这步时 PHYstatus=0x04 (link=0)，
        //       帧上不了线。
        phy p(host, ctl);
        if (!p.usable()) {
            init_printk("r8169: tx_hello: cycle %u: PHY channel unusable "
                        "(GPHY_OCP not covered by window?)",
                        static_cast<unsigned>(cycle));
            ctl.tx_stop();
            ctl.tx_release();
            close_window(host, d, &w);
            ok = false;
            break;
        }
        // ── 3a. 厂商 PHY 固件（全量正式路径的一部分，Linux 在 hw_phy_config
        //        第一句就播 rtl8168h-2.fw）。缺失只跳过、不失败。
        const int fw_rc = play_phy_firmware(host, p);
        if (fw_rc < 0) {
            // 固件失败不中止：这一轮照样复位/自协商/发帧，好让一次真机
            // 开机同时告诉我们「哪条固件访问挂了」和「链路/TX 还成不成」。
            // 但最终 verdict 会因此判 FAIL（不是"全量正式"路径）。
            fw_ok = false;
            init_printk("r8169: tx_hello: cycle %u: PHY firmware FAILED "
                        "(continuing with degraded PHY bring-up)",
                        static_cast<unsigned>(cycle));
        }

        bool link = false;
        {
            uint32_t link_ms = 0;
            const loc_code_t prc = p.reset_and_autoneg(kPhyLinkTimeoutMs,
                                                       &link_ms, &link);
            if (prc != 0) {
                init_printk("r8169: tx_hello: cycle %u: PHY bring-up failed "
                            "src_loc=0x%lx",
                            static_cast<unsigned>(cycle),
                            static_cast<unsigned long>(prc));
                p.power_down();
                ctl.tx_stop();
                ctl.tx_release();
                close_window(host, d, &w);
                ok = false;
                break;
            }
            link_up_us = host.now_us();
            const uint8_t mac_phys = ctl.r8(R::PHYstatus);
            init_printk("r8169: tx_hello: cycle %u: PHY link=%u after %u ms "
                        "(MAC PHYstatus=0x%02x link=%u speed=%s full=%u)",
                        static_cast<unsigned>(cycle),
                        link ? 1u : 0u, static_cast<unsigned>(link_ms),
                        static_cast<unsigned>(mac_phys),
                        (mac_phys & 0x02u) ? 1u : 0u,
                        (mac_phys & 0x10u) ? "1000"
                            : ((mac_phys & 0x08u) ? "100"
                               : ((mac_phys & 0x04u) ? "10" : "?")),
                        (mac_phys & 0x01u) ? 1u : 0u);
            if (!link) {
                // 链路没起就发帧 = 只能验证"描述符会被收走"，不能验证"真上线"。
                // 设计方口径（2026-11-04）：目标是 PSLaptop 收到帧 → 判失败。
                init_printk("r8169: tx_hello: cycle %u: no link, frame would "
                            "not reach the wire (fail cycle)",
                            static_cast<unsigned>(cycle));
                ok = false;
            }
        }

        // ── 4. 复位一次再编程：每轮都从“确定的复位后状态”起步，
        //        而不是踩着上一轮的残值。复位不清环基址（真机实测），
        //        所以下面 tx_program 里的 TSAD 写入是**必需**的。
        //        顺序照 Linux：PHY 配置 → hw_reset（清使能）→ hw_start。
        if (ctl.hw_reset() != 0) {
            init_printk("r8169: tx_hello: cycle %u: hw_reset failed",
                        static_cast<unsigned>(cycle));
            p.power_down();
            ctl.tx_release();
            close_window(host, d, &w);
            ok = false;
            break;
        }

        // ── 5. 编程 TSAD / ChipCmd.CmdTxEnb / TxConfig（PHY 之后才置使能）──
        if (ctl.tx_start() != 0) {
            init_printk("r8169: tx_hello: cycle %u: tx_start failed",
                        static_cast<unsigned>(cycle));
            p.power_down();
            ctl.tx_stop();
            ctl.tx_release();
            close_window(host, d, &w);
            ok = false;
            break;
        }

        // ── 6. 等对端端口稳定，再连发多帧 ──
        //   settle 的余量按 kLinkSettleMs；这里把"链路 up → 第一帧"的实测值
        //   打出来，将来若真机上又出现"首帧丢失"，一眼能对上是 settle 不够
        //   还是别的原因（对端转发窗口的边界见台账 Q6 / W-W3）。
        if (link) {
            init_printk("r8169: tx_hello: cycle %u: settling %u ms before TX "
                        "(peer port needs time to start forwarding; "
                        "W-W3 实测上界 0.7 s, 见台账 Q6)",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(kLinkSettleMs));
            host.delay_us(static_cast<uint64_t>(kLinkSettleMs) * 1000ull);
        }

        if (link && link_up_us != 0) {
            // 这一行是"启动延迟预算"的原始读数：第三跳/kshell 要把初始化
            // 时间算进去时，直接用这里的数字，别重新拍。
            init_printk("r8169: tx_hello: cycle %u: first frame at %u ms "
                        "after link up (settle %u ms of it)",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>((host.now_us() - link_up_us) / 1000ull),
                        static_cast<unsigned>(kLinkSettleMs));
        }

        uint8_t mac[6];
        mac_from_regs(ctl.r32(R::MAC0), ctl.r32(R::MAC4), mac);

        uint8_t frame[kFrameLen];
        uint32_t frame_len = 0;
        build_hello_frame(frame, mac, &frame_len);

        uint32_t cycle_sent = 0;
        loc_code_t src = 0;
        for (uint32_t f = 0; f < kFramesPerCycle; ++f) {
            src = ctl.send_frame(frame, frame_len, kTxTimeoutUs);
            if (src == 0) {
                ++cycle_sent;
            }
            if (f + 1u < kFramesPerCycle) {
                host.delay_us(static_cast<uint64_t>(kFrameGapMs) * 1000ull);
            }
        }
        n_frames_sent += cycle_sent;
        src = (cycle_sent != 0) ? 0 : src;
        if (src == 0) {
            // 关键日志行（与 e1000e 同一口径，便于跨驱动对账）
            init_printk("r8169: tx_hello: cycle %u: sent %u/%u frames of %uB "
                        "dst=ff:ff:ff:ff:ff:ff "
                        "src=%02x:%02x:%02x:%02x:%02x:%02x ethertype=0x88b5 "
                        "payload=\"%s\" (pad to %uB, gap %u ms)",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(cycle_sent),
                        static_cast<unsigned>(kFramesPerCycle),
                        static_cast<unsigned>(frame_len),
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                        kPayload, static_cast<unsigned>(kEthZLen),
                        static_cast<unsigned>(kFrameGapMs));
        } else {
            init_printk("r8169: tx_hello: cycle %u: send_frame failed "
                        "src_loc=0x%lx",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned long>(src));
            ok = false;
        }

        // ── 7. 收尾：PHY 正规下电 → 停 TX → MAC 复位 → 释放 DMA → 关窗 ──
        //      顺序照 Linux rtl8169_down：phy_stop(PDOWN) 在 MAC 收流/复位之前。
        (void)p.power_down();
        ctl.tx_stop();
        (void)ctl.hw_reset();
        ctl.tx_release();
        close_window(host, d, &w);

        // ── 8. 本轮资源必须归零（DMA 页 + 窗口映射）──
        const uint64_t live_dma  = host.live_dma_allocations();
        const uint64_t live_mmio = host.live_mmio_mappings();
        const bool clean = (live_dma == 0) && (live_mmio == 0);
        if (!clean) {
            init_printk("r8169: tx_hello: cycle %u: leaked resources "
                        "(live dma=%lu mmio=%lu), stop",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned long>(live_dma),
                        static_cast<unsigned long>(live_mmio));
            ok = false;
            break;
        }

        ++n_cycles_ok;
        init_printk("r8169: tx_hello: cycle %u/%u: done sent_ok=%u "
                    "live_dma=0 live_mmio=0",
                    static_cast<unsigned>(cycle),
                    static_cast<unsigned>(kLifecycleCycles),
                    static_cast<unsigned>(n_frames_sent));
    }

    release_ecam(host, &d);

    const bool verdict = ok && fw_ok && (n_cycles_ok == kLifecycleCycles) &&
                         (n_frames_sent >= kLifecycleCycles) &&
                         (host.live_dma_allocations() == 0) &&
                         (host.live_mmio_mappings() == 0);

    init_printk("r8169: tx_hello: verdict %s (%u/%u cycles, %u frames sent "
                "(>=1 per cycle required), fw_ok=%u live_dma=%lu live_mmio=%lu)",
                verdict ? "PASS" : "FAIL",
                static_cast<unsigned>(n_cycles_ok),
                static_cast<unsigned>(kLifecycleCycles),
                static_cast<unsigned>(n_frames_sent),
                fw_ok ? 1u : 0u,
                static_cast<unsigned long>(host.live_dma_allocations()),
                static_cast<unsigned long>(host.live_mmio_mappings()));

    return verdict;
}

} // namespace r8169
