// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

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
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_cfg.h"  /* cfg_read16/cfg_write16 */
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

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

bool controller::eri_read(uint32_t addr, uint32_t* out)
{
    if (!usable() || out == nullptr) return false;

    // 读命令：FLAG=0 + type=EXGMAC + mask=1111 + 地址。
    w32(R::ERIAR, (addr & ~D::EriarFlag) | D::EriarMask1111 | D::EriarExgmac);

    // 轮询到 FLAG 置位再取数据。x86 上 UC 的写→读同设备是有序的，
    // 不需要额外的屏障。
    for (uint32_t i = 0; i < kEriPollCount; ++i) {
        if ((r32(R::ERIAR) & D::EriarFlag) != 0) {
            *out = r32(R::ERIDR);
            return true;
        }
        plat_.delay_us(kEriPollIntervalUs);
    }
    return false;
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

loc_code_t controller::tx_setup(bool with_frame_buffer)
{
    if (!usable()) return SRC_LOC();
    if (tx_ring_.valid() || tx_frame_.valid()) {
        // 生命周期契约：先 tx_release 再 setup，不做隐式重分配。
        return SRC_LOC();
    }

    tx_ring_ = plat_.dma_alloc(kTxRingBytes, 4096);
    if (!tx_ring_.valid()) return SRC_LOC();

    if (with_frame_buffer) {
        tx_frame_ = plat_.dma_alloc(kTxFrameBytes, 8);
        if (!tx_frame_.valid()) {
            plat_.dma_free(tx_ring_);
            tx_ring_ = dma_buffer{};
            return SRC_LOC();
        }
    }

    tx_desc_ = static_cast<tx_desc*>(tx_ring_.va);
    for (uint32_t i = 0; i < kTxDescCount; ++i) {
        tx_desc_[i].opts1 = 0;
        tx_desc_[i].opts2 = 0;
        tx_desc_[i].addr = 0;
    }
    tx_cur_ = 0;
    tx_frames_sent_ = 0;

    if (with_frame_buffer) {
        plat_.log(log_level::info,
                  "tx: ring %u desc x 16B @pa=0x%lx (align 4096), frame buf "
                  "0x%lx bytes @pa=0x%lx",
                  static_cast<unsigned>(kTxDescCount),
                  static_cast<unsigned long>(tx_ring_.pa),
                  static_cast<unsigned long>(tx_frame_.bytes),
                  static_cast<unsigned long>(tx_frame_.pa));
    } else {
        // kernel 零拷贝路径：帧缓冲由调用方持有，没有 bounce 页。
        plat_.log(log_level::info,
                  "tx: ring %u desc x 16B @pa=0x%lx (align 4096), no frame buf "
                  "(zero-copy: caller's buffer is the DMA source)",
                  static_cast<unsigned>(kTxDescCount),
                  static_cast<unsigned long>(tx_ring_.pa));
    }
    return 0;
}

loc_code_t controller::tx_start()
{
    if (!usable() || tx_desc_ == nullptr) return SRC_LOC();
    return tx_program(tx_ring_.pa);
}

/**
 * 寄存器编程的**唯一一份**（tx_start 与实验共用）。
 *
 * 顺序照 Linux `rtl_hw_start()`（r8169_main.c:4104-4134）：
 *   解锁 Cfg9346 → MaxTxPacketSize → 锁回 → TSAD(先 high 后 low) +
 *   回读确认 → PCI commit → **ChipCmd=CmdTxEnb** → TxConfig → IntrMask=0 →
 *   W1C 清挂起位。
 *
 * ⚠️ 调用时机由调用方保证（见 r8169_controller.h 与台账 Q7）：
 *   PHY bring-up 之后才调，否则使能位读回正常但引擎不武装。
 */
loc_code_t controller::tx_program(uint64_t ring_pa)
{
    if (!usable()) return SRC_LOC();

    // ① 解锁 93C46 配置窗口（Linux rtl_unlock_config_regs）。
    w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Unlock));

    // ② MaxTxPacketSize(0xec) = early-transmit 阈值（实验旋钮，2026-11-23）。
    //
    // 两轮真机消融的结果（台账 Q8）：
    //   · `0x27`(4992 B) —— Linux 对 8168evl_up 的取值。9K 帧下开火后还要再取
    //     ~4 KB，当时实测大量坏 FCS（接收端 `nic_crc` ≈ 收包数的一半）；
    //   · `0x3f`(NoEarlyTx) —— 要求整帧驻留 FIFO，而帧（线上 9098 B）大于
    //     TX FIFO，实测 **死锁**（描述符永不完成、`data=0`）。
    // 但同晚的"同一二进制复跑 + 纯 Linux 端到端对照"显示坏 FCS 与该位没有
    // 因果关系（同一条链路在 stock Linux 下同样出现），成因判定归
    // real_mechain_test 的报告。因此默认值回到 Linux 的 0x27，旋钮只留给
    // 链路验收通过之后重新扫档 —— 那时它才是单变量。
    //
    // `maxpkt_override_` 由 kshell `r8169 mxpkt` 设置（online 之后生效需重新
    // online）。实验结束后这个旋钮要么固化成一个值、要么整段删除。
    const uint32_t xid = D::xid_from_txconfig(r32(R::TxConfig));
    const bool evl_up = D::is_8168evl_up(xid);
    const uint8_t maxpkt_before = r8(R::MaxTxPacketSize);
    if (evl_up) {
        const uint8_t want = (maxpkt_override_ != 0) ? maxpkt_override_
                                                     : uint8_t(D::EarlyTxThreshold);
        w8(R::MaxTxPacketSize, want);
    }

    // ③ 锁回配置窗口（Linux rtl_lock_config_regs）。
    w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Lock));

    // ④ TX 环基址：Linux 的 magic spell 是**先 high 后 low**。
    w32(R::TxDescStartAddrHigh, high32(ring_pa));
    w32(R::TxDescStartAddrLow, low32(ring_pa));

    // ④a 软件游标必须跟着归零：写 TSAD 等于把 MAC 的取描述符指针
    //     **复位到环首**（0 号描述符），而软件游标是我们自己的状态，芯片
    //     不会来通知它。两者不同步的指纹很干脆：
    //       软件写 idx=24 的 OWN=1 → 敲门铃 → MAC 从 idx=0 看到 OWN=0
    //       → `IntrStatus.TxDescUnavail=1`，帧一个都发不出去。
    //     2026-11-04 W-W3 复跑时真机踩到：cycle 1 正常发出 24 帧，cycle 2
    //     在同一个 controller 对象上重新 hw_reset + tx_program 后，24 档
    //     全被 TxDescUnavail 拒掉（与 Q7 的"没武装"指纹正好相反：那次是
    //     txdescunavail=0、OWN 不清）。顺序上 TSAD 写完就归零，最不容易漏。
    tx_cur_ = 0;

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

    // ⑥ 使能 TX：**只置** CmdTxEnb（read-modify-write）。
    //    历史上这里是整写 `CmdTxEnb`，理由是"RX 环属于第三跳"。W-R3 的
    //    panic 路径要求"复位后既收又发"：若 RX 已经起来（CmdRxEnb=1），
    //    整写会把 RX 停掉。改成置位后，单独跑 TX 时读回仍是 0x04，与
    //    tx_hello 的实测一致（`chipcmd` 0x00->0x04），行为不变。
    w8(R::ChipCmd, static_cast<uint8_t>(r8(R::ChipCmd) | D::CmdTxEnb));

    // ⑦ TxConfig = DMA burst | IFG | auto-fifo（rtl_set_tx_config_registers）。
    const uint32_t txcfg = (D::TX_DMA_BURST << D::TxDMAShift) |
                           (D::InterFrameGap << D::TxInterFrameGapShift) |
                           D::TXCFG_AUTO_FIFO;
    w32(R::TxConfig, txcfg);

    // ⑧ 轮询模型：中断全屏蔽（IntrStatus 仍可读，W1C 不清）。
    w16(R::IntrMask, 0x0000);

    // ⑨ 清掉所有挂起位（W1C = 写 1 清零）。
    //    只做"把上一任留下的挂起位扫干净"，**不是**完成路径的一部分。
    //    历史注释曾把"引擎起不来"归因于 TxDescUnavail 没清 —— 2026-11-04
    //    的 W-C1 实测推翻了它：真机失败时该位一直是 0，真正的原因是使能
    //    置在了 PHY bring-up 之前（台账 Q7）。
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

    // ④ 轮询完成。
    //
    //   **没有恢复分支**：Linux 的 xmit 路径同样没有（rtl8169_start_xmit 只
    //   写描述符 + 门铃）。历史上的"两段式恢复"（W1C 挂起位重敲 / 关开
    //   CmdTxEnb）是在掩盖"使能置早了"这个 bring-up 顺序错误 —— 2026-11-04
    //   的 W-C1 实测把真因钉死在 Q7：`CmdTxEnb` 必须在 PHY bring-up 之后置位。
    //   现在顺序对了，自救只会把下一次同样的错误重新藏起来。
    //   超过 kTxFirstDoorbellUs 仍被 OWN 攥着 → 只**记录**一条诊断，
    //   继续等满预算；不自救、不重敲门铃。
    const uint64_t start = plat_.now_us();
    bool warned_ignored = false;
    for (;;) {
        const uint32_t st = d->opts1;
        const uint16_t intr_now = r16(R::IntrStatus);
        // ① 主判据：TxOK 置起（W1C 清掉，避免影响下一帧）。
        // ② 辅助判据：描述符 OWN 已清（命中即成功）。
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
            if ((intr_now & D::TxOK) != 0) {
                w16(R::IntrStatus, static_cast<uint16_t>(D::TxOK));
            }
            ++tx_frames_sent_;
            tx_cur_ = idx + 1u;
            return 0;
        }

        const uint64_t waited = plat_.now_us() - start;

        if (!warned_ignored && waited >= kTxFirstDoorbellUs) {
            warned_ignored = true;
            // 这组指纹 = "引擎没武装"：OWN 不清 + 无 TxDescUnavail +
            // IntrStatus 只有 LinkChg + chipcmd 的使能位却还在。
            plat_.log(log_level::warn,
                      "tx: frame %u still owned after %u us — doorbell looks "
                      "ignored (intr=0x%04x chipcmd=0x%02x txdescunavail=%u); "
                      "check CmdTxEnb placement vs PHY bring-up (Q7), "
                      "NOT a completion problem",
                      static_cast<unsigned>(idx),
                      static_cast<unsigned>(kTxFirstDoorbellUs),
                      static_cast<unsigned>(intr_now),
                      static_cast<unsigned>(r8(R::ChipCmd)),
                      ((intr_now & D::TxDescUnavail) != 0) ? 1u : 0u);
        }

        if (waited >= timeout_us) {
            plat_.log(log_level::error,
                      "tx: frame %u timed out after %u us "
                      "(opts1=0x%08x intr=0x%04x chipcmd=0x%02x "
                      "mcu=0x%02x txconfig=0x%08x)",
                      static_cast<unsigned>(idx),
                      static_cast<unsigned>(timeout_us),
                      static_cast<unsigned>(st),
                      static_cast<unsigned>(r16(R::IntrStatus)),
                      static_cast<unsigned>(r8(R::ChipCmd)),
                      static_cast<unsigned>(r8(R::MCU)),
                      static_cast<unsigned>(r32(R::TxConfig)));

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
