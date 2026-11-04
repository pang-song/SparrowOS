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

#include "init/core_hardwares/r8169/r8169_controller.h"
#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "init/core_hardwares/r8169/r8169_experiment_log.h"
#include "init/core_hardwares/r8169/r8169_locate.h"
#include "init/core_hardwares/r8169/r8169_phy.h"
#include "init/core_hardwares/r8169/r8169_phy_fw.h"
#include "init/core_hardwares/r8169/r8169_platform.h"
#include "init/initramfs_lookup.h"   /* g_initramfs_pa / initramfs_lookup */
#include "init/util/init_boot_cfg.h" /* PHY 固件路径键 */
#include "init/core_hardwares/r8169/r8169_regs.h"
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

// 单帧完成的预算。真机实测：帧其实立刻上线（PSLaptop 抓得到），但
// IntrStatus.TxOK 要 ~100 ms 才置起 —— 100 ms 预算正好卡在边界，于是每帧
// 都记成 timeout。给 300 ms 让完成判据与事实一致（超时仍能暴露真卡死）。
constexpr uint32_t kTxTimeoutUs = 300000;

// PHY 等链路预算：千兆自协商典型 2~3 s，真机实测最长 4.9 s，给 8 s。
constexpr uint32_t kPhyLinkTimeoutMs = 8000;

// 链路起来后**必须先等对端端口稳定**再发帧（2026-11-04 真机教训）：
//   本机 PHY 报 AN 完成（~4.9 s）时，交换机侧 dmesg 显示端口要到 ~11 s 才
//   Up 并开始转发；我们原来在 AN 完成瞬间就发，帧全被交换机丢掉 ——
//   现象就是"MAC 报 TxOK、线上 0 帧"。
constexpr uint32_t kLinkSettleMs = 5000;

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


// ── 厂商固件回调（地址换算照 Linux r8168g_mdio_* / r8168_mac_mcu_*）──
// 通道由固件的 PHY_MDIO_CHG 显式给出（channel 0 = GPHY 分页，1 = MAC MCU）：
//   · channel 0 + page 0xa40 → 标准 MII：addr = 0xa400 + reg*2
//   · channel 0 + 其它 page   → 分页：    addr = (page<<4) | ((reg-0x10)*2)
//   · channel 1               → MAC OCP：  addr = (page<<4) + reg（走 OCPDR）
// 靠 page 值猜通道在真机首跑就翻车了（page=0xf80 是合法的 MAC 页）。
constexpr uint32_t kStdPhyPage = 0xa40;

struct fw_ctx {
    r8169::phy* p = nullptr;
    r8169::init_platform* host = nullptr;
    uint32_t channel = 0;      // 0 = GPHY，1 = MAC MCU
    bool fail_logged = false;
};

void fw_log_fail(fw_ctx* c, const char* dir, uint32_t page, uint32_t reg,
                 uint32_t val)
{
    if (c->fail_logged) return;
    c->fail_logged = true;
    init_printk("r8169: phy_fw: first failed %s ch=%u page=0x%x reg=0x%x "
                "val=0x%x",
                dir, static_cast<unsigned>(c->channel),
                static_cast<unsigned>(page), static_cast<unsigned>(reg),
                static_cast<unsigned>(val));
}

bool fw_write_cb(void* ctx, uint32_t page, uint32_t reg, uint16_t val)
{
    auto* c = static_cast<fw_ctx*>(ctx);
    bool ok = false;
    if (c->channel == 1) {
        ok = c->p->mac_ocp_write((page << 4) + reg, val);
    } else if (page == kStdPhyPage) {
        ok = (reg <= 0x1f) && c->p->ocp_write(0xa400u + reg * 2u, val);
    } else if (reg >= 0x10 && reg <= 0x1f) {
        ok = c->p->ocp_write((page << 4) | ((reg - 0x10u) * 2u), val);
    }
    if (!ok) fw_log_fail(c, "write", page, reg, val);
    return ok;
}

bool fw_read_cb(void* ctx, uint32_t page, uint32_t reg, uint16_t* out)
{
    auto* c = static_cast<fw_ctx*>(ctx);
    bool ok = false;
    if (c->channel == 1) {
        ok = c->p->mac_ocp_read((page << 4) + reg, out);
    } else if (page == kStdPhyPage) {
        ok = (reg <= 0x1f) && c->p->ocp_read(0xa400u + reg * 2u, out);
    } else if (reg >= 0x10 && reg <= 0x1f) {
        ok = c->p->ocp_read((page << 4) | ((reg - 0x10u) * 2u), out);
    }
    if (!ok) fw_log_fail(c, "read", page, reg, 0);
    return ok;
}

void fw_delay_cb(void* ctx, uint32_t ms)
{
    auto* c = static_cast<fw_ctx*>(ctx);
    if (c->host != nullptr) {
        c->host->delay_us(static_cast<uint64_t>(ms) * 1000ull);
    }
}

void fw_channel_cb(void* ctx, uint32_t channel)
{
    static_cast<fw_ctx*>(ctx)->channel = channel;
}

// 从 initramfs 按 boot.cfg 给的路径取固件并播放。返回：
//   1 = 播过且成功；0 = 没配置/没找到（跳过，不是错误）；-1 = 播了但失败
int play_phy_firmware(r8169::init_platform& host, r8169::phy& p)
{
    const char* path = g_init_boot_cfg.leave_with_log_r8169_phy_fw;
    if (path[0] == '\0') return 0;
    if (g_initramfs_pa == 0) return 0;

    const auto* rh = reinterpret_cast<const initramfs_header*>(
        uintptr_t(PHYACC_VA(g_initramfs_pa)));
    uint64_t sz = 0;
    const uint64_t va = initramfs_lookup(rh, path, &sz);
    if (va == 0 || sz == 0) {
        init_printk("r8169: phy_fw: %s not found in initramfs (%lu bytes "
                    "initramfs base=0x%lx)",
                    path, (unsigned long)sz,
                    (unsigned long)g_initramfs_pa);
        return 0;
    }

    init_printk("r8169: phy_fw: playing %s (%lu bytes from initramfs)",
                path, (unsigned long)sz);

    // 一个 ctx 结构体同时承载 phy / platform / 当前通道（模块只透传一个指针）。
    fw_ctx c{};
    c.p = &p;
    c.host = &host;
    r8169::phy_fw_ops ops{};
    ops.write = &fw_write_cb;
    ops.read = &fw_read_cb;
    ops.delay_ms = &fw_delay_cb;
    ops.channel_chg = &fw_channel_cb;
    const bool ok = r8169::run_phy_firmware(
        reinterpret_cast<const uint8_t*>(uintptr_t(va)),
        static_cast<uint32_t>(sz), ops, &c);
    init_printk("r8169: phy_fw: %s", ok ? "done" : "FAILED (see phy: lines)");
    return ok ? 1 : -1;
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

        // ── 3. 复位一次再编程：每轮都从“确定的复位后状态”起步，
        //        而不是踩着上一轮的残值。复位不清环基址（真机实测），
        //        所以下面 tx_start 里的 TSAD 写入是**必需**的。
        if (ctl.hw_reset() != 0) {
            init_printk("r8169: tx_hello: cycle %u: hw_reset failed",
                        static_cast<unsigned>(cycle));
            ctl.tx_release();
            close_window(host, d, &w);
            ok = false;
            break;
        }

        // ── 4. 编程 TSAD/ChipCmd/TxConfig ──
        if (ctl.tx_start() != 0) {
            init_printk("r8169: tx_hello: cycle %u: tx_start failed",
                        static_cast<unsigned>(cycle));
            ctl.tx_stop();
            ctl.tx_release();
            close_window(host, d, &w);
            ok = false;
            break;
        }

        // ── 4b. PHY 正规 bring-up（复位 → 通告 → 自协商 → 等链路）──
        //       真机教训（2026-11-04）：不做这步时 PHYstatus=0x04 (link=0)，
        //       MAC 把描述符攥 ~100 ms 才收工，帧也上不了线。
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
        // ── 4a. 厂商 PHY 固件（全量正式路径的一部分，Linux 在 hw_phy_config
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

        // ── 5. 等对端端口稳定，再连发多帧 ──
        if (link) {
            init_printk("r8169: tx_hello: cycle %u: settling %u ms before TX "
                        "(peer port needs time to start forwarding)",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(kLinkSettleMs));
            host.delay_us(static_cast<uint64_t>(kLinkSettleMs) * 1000ull);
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

        // ── 6. 收尾：PHY 正规下电 → 停 TX → MAC 复位 → 释放 DMA → 关窗 ──
        //      顺序照 Linux rtl8169_down：phy_stop(PDOWN) 在 MAC 收流/复位之前。
        (void)p.power_down();
        ctl.tx_stop();
        (void)ctl.hw_reset();
        ctl.tx_release();
        close_window(host, d, &w);

        // ── 7. 本轮资源必须归零（DMA 页 + 窗口映射）──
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
