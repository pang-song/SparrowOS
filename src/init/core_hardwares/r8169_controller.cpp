/**
 * r8169_controller.cpp — 复位契约（第二跳 2b）
 *
 * 契约与时序理由见 r8169_controller.h 头注释。这里只做三件事：
 *   ① 窗口可用性检查；
 *   ② `ChipCmd = CmdReset` → 等自清（100 × 100 µs），超时 SRC_LOC 不重试；
 *   ③ 寄存器自然宽度读写（实验与后续 TX 共用，避免各写一份 volatile 强转）。
 *
 * 为什么不在这里做“写假环址 → 复位 → 断言归零”：
 *   设计方 2026-11-04 第二节裁定 —— 那是**独立实体机实验**（
 *   r8169_reset_experiment.cpp）的职责，不是驱动路径的一部分。
 *   驱动只提供可复用的原语与判据；实验负责在真机上把结论打出来。
 */
#include "init/core_hardwares/r8169/r8169_controller.h"

#include "init/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_locate.h"      /* cfg_read16/cfg_write16 */
#include "init/core_hardwares/r8169/r8169_platform.h"
#include "init/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace r8169 {

namespace {

// 提交描述符前保证“帧数据 + 描述符字段”已对设备可见；轮询前保证能看到
// 设备回写的 OWN 位。x86_64 上 cache 一致，不需要 flush/invalidate。
inline void dma_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

inline uint32_t low32(uint64_t v) { return static_cast<uint32_t>(v & 0xFFFFFFFFull); }
inline uint32_t high32(uint64_t v) { return static_cast<uint32_t>(v >> 32); }

// Linux `rtl_is_8168evl_up()`（r8169_main.c:871）：VER_34..VER_52（不含 39）。
// 只用来决定 MaxTxPacketSize 写 EarlySize 还是沿用原值 —— 其它变体的
// bring-up 差异（PHY/固件/卸载）本轮一概不碰。
bool is_8168evl_up(uint32_t xid)
{
    const D::chip_info* c = D::get_chip_version(xid, true);
    if (c == nullptr) return false;
    return c->version >= D::RTL_GIGA_MAC_VER_34 &&
           c->version != D::RTL_GIGA_MAC_VER_39 &&
           c->version <= D::RTL_GIGA_MAC_VER_52;
}

} // namespace

controller::controller(platform& plat, volatile uint8_t* bar, uint64_t bytes,
                       volatile uint8_t* pci_cfg, uint16_t pci_cmd)
    : plat_(plat),
      bar_(bar),
      bytes_(bytes),
      pci_cfg_(pci_cfg),
      pci_cmd_saved_(pci_cmd)
{
}

uint8_t controller::r8(uint32_t off) const
{
    return *reinterpret_cast<volatile uint8_t*>(bar_ + off);
}

uint16_t controller::r16(uint32_t off) const
{
    return *reinterpret_cast<volatile uint16_t*>(bar_ + off);
}

uint32_t controller::r32(uint32_t off) const
{
    return *reinterpret_cast<volatile uint32_t*>(bar_ + off);
}

void controller::w8(uint32_t off, uint8_t v)
{
    *reinterpret_cast<volatile uint8_t*>(bar_ + off) = v;
}

void controller::w16(uint32_t off, uint16_t v)
{
    *reinterpret_cast<volatile uint16_t*>(bar_ + off) = v;
}

void controller::w32(uint32_t off, uint32_t v)
{
    *reinterpret_cast<volatile uint32_t*>(bar_ + off) = v;
}

loc_code_t controller::hw_reset()
{
    if (!usable()) return SRC_LOC();

    const uint8_t cmd_before = r8(R::ChipCmd);

    // ① 置复位位：整写（Linux rtl_w8(tp, ChipCmd, CmdReset)）。
    //    不保留 RxEnb/TxEnb：复位的语义就是“全部停下”。
    w8(R::ChipCmd, static_cast<uint8_t>(D::CmdReset));

    // ② Linux 在置位后先 udelay(100) 再进轮询。
    plat_.delay_us(kResetSettleUs);

    // ③ 等 CmdReset 自清：100 轮 × 100 µs。
    reset_polls_ = 0;
    uint8_t last = 0;
    for (uint32_t i = 0; i < kResetPollCount; ++i) {
        last = r8(R::ChipCmd);
        ++reset_polls_;
        if ((last & D::CmdReset) == 0) {
            plat_.log(log_level::info,
                      "reset: CmdReset self-cleared after %u poll(s) "
                      "(budget %u x %u us) chipcmd=0x%02x (before 0x%02x)",
                      static_cast<unsigned>(reset_polls_),
                      static_cast<unsigned>(kResetPollCount),
                      static_cast<unsigned>(kResetPollIntervalUs),
                      static_cast<unsigned>(last),
                      static_cast<unsigned>(cmd_before));
            return 0;
        }
        plat_.delay_us(kResetPollIntervalUs);
    }

    // ④ 超时不重试：芯片不响应必须暴露成不响应，而不是被“再等等”掩盖。
    plat_.log(log_level::error,
              "reset: CmdReset did NOT clear within %u x %u us "
              "(last ChipCmd=0x%02x, before=0x%02x)",
              static_cast<unsigned>(kResetPollCount),
              static_cast<unsigned>(kResetPollIntervalUs),
              static_cast<unsigned>(last),
              static_cast<unsigned>(cmd_before));
    return SRC_LOC();
}

// ════════════════════════════════════════════════════════════════
// TX 路径（第二跳 2c）
// ════════════════════════════════════════════════════════════════

loc_code_t controller::bus_master_enable()
{
    if (pci_cfg_ == nullptr) return SRC_LOC();

    const uint16_t cmd = cfg_read16(pci_cfg_, 0x04);
    const uint16_t want = static_cast<uint16_t>(cmd | 0x0006u);   // MEM | BM
    if (want != cmd) {
        cfg_write16(pci_cfg_, 0x04, want);
        const uint16_t back = cfg_read16(pci_cfg_, 0x04);
        plat_.log(log_level::info,
                  "tx: pci cmd 0x%04x -> 0x%04x (MEM+BusMaster), readback 0x%04x",
                  static_cast<unsigned>(cmd), static_cast<unsigned>(want),
                  static_cast<unsigned>(back));
        if ((back & 0x0004u) == 0) {
            plat_.log(log_level::error, "tx: BusMaster did not stick — DMA "
                      "cannot work on this configuration");
            return SRC_LOC();
        }
    }
    pci_cmd_touched_ = true;
    return 0;
}

loc_code_t controller::tx_setup()
{
    if (!usable()) return SRC_LOC();
    if (tx_ring_.valid() || tx_frame_.valid()) {
        // 生命周期契约：先 tx_release 再 setup，不做隐式重分配。
        return SRC_LOC();
    }

    tx_ring_ = plat_.dma_alloc(kTxRingBytes, 4096);
    if (!tx_ring_.valid()) return SRC_LOC();

    tx_frame_ = plat_.dma_alloc(kTxFrameBytes, 8);
    if (!tx_frame_.valid()) {
        plat_.dma_free(tx_ring_);
        tx_ring_ = dma_buffer{};
        return SRC_LOC();
    }

    tx_desc_ = static_cast<tx_desc*>(tx_ring_.va);
    for (uint32_t i = 0; i < kTxDescCount; ++i) {
        tx_desc_[i].opts1 = 0;
        tx_desc_[i].opts2 = 0;
        tx_desc_[i].addr = 0;
    }
    tx_cur_ = 0;
    tx_frames_sent_ = 0;

    plat_.log(log_level::info,
              "tx: ring %u desc x 16B @pa=0x%lx (align 4096), frame buf "
              "0x%lx bytes @pa=0x%lx",
              static_cast<unsigned>(kTxDescCount),
              static_cast<unsigned long>(tx_ring_.pa),
              static_cast<unsigned long>(tx_frame_.bytes),
              static_cast<unsigned long>(tx_frame_.pa));
    return 0;
}

loc_code_t controller::tx_start()
{
    if (!usable() || tx_desc_ == nullptr) return SRC_LOC();

    // ① 解锁 93C46 配置窗口（Linux rtl_unlock_config_regs）。
    w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Unlock));

    // ② MaxTxPacketSize：8168evl_up 写 EarlySize（rtl_hw_start_8168），
    //    其它变体保持原值并打一行——不凭猜测改别人的寄存器。
    const uint32_t xid = D::xid_from_txconfig(r32(R::TxConfig));
    const bool evl_up = is_8168evl_up(xid);
    const uint8_t maxpkt_before = r8(R::MaxTxPacketSize);
    if (evl_up) {
        w8(R::MaxTxPacketSize, static_cast<uint8_t>(D::EarlySize));
    }

    // ③ 锁回配置窗口（Linux rtl_lock_config_regs）。
    w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Lock));

    // ④ TX 环基址：Linux 的 magic spell 是**先 high 后 low**。
    const uint64_t ring_pa = tx_ring_.pa;
    w32(R::TxDescStartAddrHigh, high32(ring_pa));
    w32(R::TxDescStartAddrLow, low32(ring_pa));

    // ④b 回读确认基址真的写进去了：写不进去 = 芯片以后从别处取描述符，
    //     现象会伪装成 "TxDescUnavail"，比读回检查难查得多。
    const uint64_t tsad_back =
        static_cast<uint64_t>(r32(R::TxDescStartAddrLow)) |
        (static_cast<uint64_t>(r32(R::TxDescStartAddrHigh)) << 32);
    if (tsad_back != ring_pa) {
        plat_.log(log_level::error,
                  "tx: TSAD write-back mismatch (wrote 0x%lx read 0x%lx)",
                  static_cast<unsigned long>(ring_pa),
                  static_cast<unsigned long>(tsad_back));
        return SRC_LOC();
    }

    // ⑤ PCI commit：读一个寄存器把上面的 MMIO 写推下去（rtl_pci_commit）。
    (void)r8(R::ChipCmd);

    // ⑥ 使能 TX（本轮不置 CmdRxEnb：RX 环属于第三跳）。
    w8(R::ChipCmd, static_cast<uint8_t>(D::CmdTxEnb));

    // ⑦ TxConfig = DMA burst | IFG | auto-fifo（rtl_set_tx_config_registers）。
    const uint32_t txcfg = (D::TX_DMA_BURST << D::TxDMAShift) |
                           (D::InterFrameGap << D::TxInterFrameGapShift) |
                           D::TXCFG_AUTO_FIFO;
    w32(R::TxConfig, txcfg);

    // ⑧ 轮询模型：中断全屏蔽（IntrStatus 仍可读，W1C 不清）。
    w16(R::IntrMask, 0x0000);

    // ⑨ 清掉所有挂起位（W1C = 写 1 清零）。
    //    为什么必须做：上面 ChipCmd.CmdTxEnb 是在**空环**上置起的，芯片此刻
    //    去取描述符会看到 OWN=0，于是置 TxDescUnavail 并把 TX DMA 停下；
    //    真机实测（LpVice 2026-11-04）这个挂起位如果不 W1C 清掉，后续
    //    TxPoll 门铃不会把引擎重新拉起来——现象就是“OWN 永远不清”。
    w16(R::IntrStatus, 0xFFFF);

    plat_.log(log_level::info,
              "tx: start xid=0x%x evl_up=%u maxpkt 0x%02x->0x%02x "
              "tsad=0x%lx txconfig=0x%08x chipcmd=0x%02x",
              static_cast<unsigned>(xid), evl_up ? 1u : 0u,
              static_cast<unsigned>(maxpkt_before),
              static_cast<unsigned>(r8(R::MaxTxPacketSize)),
              static_cast<unsigned long>(ring_pa),
              static_cast<unsigned>(txcfg),
              static_cast<unsigned>(r8(R::ChipCmd)));
    return 0;
}

loc_code_t controller::send_frame(const void* frame, uint32_t len,
                                 uint32_t timeout_us)
{
    if (tx_desc_ == nullptr || !tx_frame_.valid()) return SRC_LOC();
    if (frame == nullptr || len == 0) return SRC_LOC();
    if (len > kTxFrameBytes) {
        plat_.log(log_level::error, "tx: frame too long (%u > %lu)",
                  static_cast<unsigned>(len),
                  static_cast<unsigned long>(kTxFrameBytes));
        return SRC_LOC();
    }

    // ① 帧拷进 DMA 页（不走堆；每帧覆盖同一块，因为上一帧完成才复用）。
    auto* dst = static_cast<volatile uint8_t*>(tx_frame_.va);
    const auto* src = static_cast<const uint8_t*>(frame);
    for (uint32_t i = 0; i < len; ++i) dst[i] = src[i];

    // ② 写描述符：先内容（opts2/addr/长度+分段位），最后才置 DescOwn。
    const uint32_t idx = tx_cur_ % kTxDescCount;
    tx_desc* d = &tx_desc_[idx];
    d->opts2 = 0;                     // 不加 VLAN、不做校验和卸载
    d->addr  = tx_frame_.pa;
    uint32_t opts1 = static_cast<uint32_t>(len) & 0xFFFFu;
    opts1 |= D::FirstFrag | D::LastFrag;
    if (idx == (kTxDescCount - 1u)) opts1 |= D::RingEnd;
    d->opts1 = opts1;

    dma_fence();

    // ③ 交所有权给 NIC，然后按 NPQ 敲门（rtl8169_doorbell）。
    d->opts1 = opts1 | D::DescOwn;
    dma_fence();

    // 完成判据用 IntrStatus.TxOK（MMIO，永远一致），而不是描述符的 OWN
    // ——真机实测：OWN 的写回要 ~100 ms 才在 CPU 视图里可见（双视图诊断
    //   证明硬件其实早就清了），拿它当完成判据会把每帧都判成超时。
    // 先 W1C 清掉上一帧遗留的 TxOK，再敲门铃。
    w16(R::IntrStatus, static_cast<uint16_t>(D::TxOK));
    w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));

    // ④ 轮询 DescOwn 被硬件清掉 = 这一帧 DMA 完成。
    //
    //   两段式恢复（真机 2026-11-04 实测：先置 CmdTxEnb 时环是空的，芯片
    //   取描述符看到 OWN=0 → 置 TxDescUnavail 并把 TX DMA 停下；此后光敲门铃
    //   起不来，必须先把挂起位 W1C 清掉）：
    //     stage 0：首次门铃（已在上一步写过 TxPoll）
    //     stage 1：2 ms 后仍卡住且 TxDescUnavail 挂着 → W1C 清 + 再敲门铃
    //     stage 2：4 ms 后仍卡住 → 关再开 ChipCmd.CmdTxEnb + 再敲门铃
    //   每一步都打日志，哪种动作有效在真机日志里一眼可见。
    const uint64_t start = plat_.now_us();
    uint32_t stage = 0;
    for (;;) {
        const uint32_t st = d->opts1;
        const uint16_t intr_now = r16(R::IntrStatus);
        // ① 主判据：TxOK 置起（W1C 清掉，避免影响下一帧）。
        // ② 辅助判据：描述符 OWN 已清（可见性可能滞后，命中即成功）。
        if ((intr_now & D::TxOK) != 0 || (st & D::DescOwn) == 0) {
            const uint16_t intr = r16(R::IntrStatus);
            if ((intr & D::TxErr) != 0) {
                plat_.log(log_level::error,
                          "tx: frame %u done but IntrStatus.TxErr set "
                          "(opts1=0x%08x intr=0x%04x)",
                          static_cast<unsigned>(idx),
                          static_cast<unsigned>(st),
                          static_cast<unsigned>(intr));
                return SRC_LOC();
            }
            if (stage != 0) {
                plat_.log(log_level::info,
                          "tx: frame %u completed after recovery stage %u",
                          static_cast<unsigned>(idx),
                          static_cast<unsigned>(stage));
            }
            if ((intr_now & D::TxOK) != 0) {
                w16(R::IntrStatus, static_cast<uint16_t>(D::TxOK));
            }
            ++tx_frames_sent_;
            tx_cur_ = idx + 1u;
            return 0;
        }

        const uint64_t now = plat_.now_us();
        const uint64_t waited = now - start;

        if (stage == 0 && waited >= kTxFirstDoorbellUs) {
            stage = 1;
            const uint16_t intr = r16(R::IntrStatus);
            plat_.log(log_level::info,
                      "tx: frame %u: still owned after %u us "
                      "(intr=0x%04x txdescunavail=%u) — recovery A: "
                      "W1C clear + re-ring",
                      static_cast<unsigned>(idx),
                      static_cast<unsigned>(kTxFirstDoorbellUs),
                      static_cast<unsigned>(intr),
                      ((intr & D::TxDescUnavail) != 0) ? 1u : 0u);
            w16(R::IntrStatus, static_cast<uint16_t>(D::TxDescUnavail));
            w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
        } else if (stage == 1 && waited >= kTxSecondRecoveryUs) {
            stage = 2;
            plat_.log(log_level::info,
                      "tx: frame %u: still owned after %u us — recovery B: "
                      "toggle ChipCmd.CmdTxEnb + re-ring "
                      "(chipcmd=0x%02x intr=0x%04x)",
                      static_cast<unsigned>(idx),
                      static_cast<unsigned>(kTxSecondRecoveryUs),
                      static_cast<unsigned>(r8(R::ChipCmd)),
                      static_cast<unsigned>(r16(R::IntrStatus)));
            w8(R::ChipCmd, 0);
            (void)r8(R::ChipCmd);
            w8(R::ChipCmd, static_cast<uint8_t>(D::CmdTxEnb));
            w16(R::IntrStatus, static_cast<uint16_t>(D::TxDescUnavail));
            w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
        }

        if (waited >= timeout_us) {
            plat_.log(log_level::error,
                      "tx: frame %u timed out after %u us "
                      "(opts1=0x%08x intr=0x%04x chipcmd=0x%02x "
                      "mcu=0x%02x txconfig=0x%08x stage=%u)",
                      static_cast<unsigned>(idx),
                      static_cast<unsigned>(timeout_us),
                      static_cast<unsigned>(st),
                      static_cast<unsigned>(r16(R::IntrStatus)),
                      static_cast<unsigned>(r8(R::ChipCmd)),
                      static_cast<unsigned>(r8(R::MCU)),
                      static_cast<unsigned>(r32(R::TxConfig)),
                      static_cast<unsigned>(stage));

            // 诊断（只在失败路径跑）：把**同一个物理页**经平台映射面
            // 重新映射一次（UC），与 PHYACC 窗口的视图比对。两个视图不一致
            // ⇒ 我们读的不是设备写的那份内存（缓存/别名问题）；
            // 一致 ⇒ 设备确实没回写 OWN，问题在“门铃到底有没有被接受”。
            auto* alt = static_cast<volatile uint8_t*>(
                plat_.map_mmio(tx_ring_.pa, kTxRingBytes));
            if (alt != nullptr) {
                const uint32_t a_opts1 =
                    *reinterpret_cast<volatile uint32_t*>(alt + idx * 16u);
                const uint32_t a_opts2 =
                    *reinterpret_cast<volatile uint32_t*>(alt + idx * 16u + 4u);
                const uint64_t a_addr =
                    *reinterpret_cast<volatile uint64_t*>(alt + idx * 16u + 8u);
                plat_.log(log_level::error,
                          "tx: diag desc%u: phyacc opts1=0x%08x | remap "
                          "opts1=0x%08x opts2=0x%08x addr=0x%lx",
                          static_cast<unsigned>(idx),
                          static_cast<unsigned>(d->opts1),
                          static_cast<unsigned>(a_opts1),
                          static_cast<unsigned>(a_opts2),
                          static_cast<unsigned long>(a_addr));
                plat_.unmap_mmio(alt, kTxRingBytes);
            } else {
                plat_.log(log_level::error,
                          "tx: diag: ring re-map failed (pa=0x%lx)",
                          static_cast<unsigned long>(tx_ring_.pa));
            }

            auto* falt = static_cast<volatile uint8_t*>(
                plat_.map_mmio(tx_frame_.pa, kTxFrameBytes));
            if (falt != nullptr) {
                const uint32_t f0 =
                    *reinterpret_cast<volatile uint32_t*>(falt);
                const uint32_t f1 =
                    *reinterpret_cast<volatile uint32_t*>(falt + 4u);
                plat_.log(log_level::error,
                          "tx: diag frame buf via remap: [0..3]=0x%08x "
                          "[4..7]=0x%08x (expect 0xffffffff / src MAC)",
                          static_cast<unsigned>(f0), static_cast<unsigned>(f1));
                plat_.unmap_mmio(falt, kTxFrameBytes);
            }
            return SRC_LOC();
        }
    }
}

void controller::tx_stop()
{
    if (!usable()) return;
    w8(R::ChipCmd, 0);
    (void)r8(R::ChipCmd);             // 提交
}

void controller::tx_release()
{
    if (tx_frame_.valid()) {
        plat_.dma_free(tx_frame_);
        tx_frame_ = dma_buffer{};
    }
    if (tx_ring_.valid()) {
        plat_.dma_free(tx_ring_);
        tx_ring_ = dma_buffer{};
    }
    tx_desc_ = nullptr;
    tx_cur_ = 0;

    if (pci_cfg_ != nullptr && pci_cmd_touched_) {
        cfg_write16(pci_cfg_, 0x04, pci_cmd_saved_);
        pci_cmd_touched_ = false;
    }
}

} // namespace r8169
