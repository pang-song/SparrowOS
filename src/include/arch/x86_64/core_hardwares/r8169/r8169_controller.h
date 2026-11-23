#pragma once
/**
 * r8169_controller.h — 轮询式 r8169 控制器核心（第二跳，init.elf）
 *
 * 本轮只落地**复位契约**。为什么先复位：
 *   第一跳的实机基线证明固件可能给这颗芯片建过 DMA 环（PXE 开时
 *   TxDescStartAddr/RxDescAddr 非 0）。在别人的环上跑 DMA 不是“不干净”，
 *   是**真会写坏内存**。所以 TX 之前必须先拿到一个确定的“芯片在复位后
 *   从零开始”的契约。
 *
 * 复位时序（2026-11-04 设计方拍板：粒度 100 次 × 100 µs）
 * ------------------------------------------------------
 *   Linux `rtl8169_hw_reset()` 的写法：写 `ChipCmd = CmdReset` → udelay →
 *   `rtl_loop_wait_low(&rtl_chipcmd_cond, 100, 100)`（100 次、每次间隔 100 µs，
 *   等 `ChipCmd.CmdReset` 自清）。本实现照抄这个粒度：
 *     1. `r8(ChipCmd)` 记下复位前值（日志用，不参与判定）；
 *     2. `w8(ChipCmd, CmdReset)` —— 整写，不保留其它位（与 Linux 一致）；
 *     3. `delay_us(100)`；
 *     4. 最多 100 轮：读 `ChipCmd`，bit4 清 → 成功；否则 `delay_us(100)`；
 *     5. 超时 → 打一行“读值/轮数/预算”后 `return SRC_LOC();`，**不重试**。
 *        重试会把“芯片不响应”伪装成“慢”，而慢正是要暴露的现象。
 *
 * 错误模型（沿用设计方 2026-11-04 §8.1 裁定）：
 *   设备专属驱动一律 `loc_code_t` + `SRC_LOC()`，不编排 KURD。
 *   失败点先 `init_printk` 打人话（含读值与期望值），再返回。
 *
 * 平台边界：只碰 `r8169::platform`（时间 + 日志）+ 已映射的寄存器窗口。
 *   不分配 DMA、不碰中断、不碰 PHY 间接访问（第二跳仍然封禁）。
 *
 * 真机取证结论（2026-11-04，独立实验 r8169_reset_experiment；报告在
 * `real_mechain_test/logs/20261104-132504_lpvice_run.md`）
 * --------------------------------------------------------------
 *   1. **复位不清环形基址**：`ChipCmd.CmdReset` 自清后 `TxDescStartAddr` /
 *      `RxDescAddr` 仍是我们写进去的值。所以「复位 → 读回 0」这种自证判据
 *      不成立，TX 前必须**自己写环基址并回读确认**，再置 `CmdTxEnb`。
 *      （第一轮报告里"复位后应回 0"的预期已被这次实验证伪：那两份 0 是
 *      固件根本没初始化，不是复位清出来的。）
 *   2. **MAC 跨复位幸存**（`MAC0/MAC4` 不变）：复位后不需重写站址。但别把
 *      这条推广到所有 8168 变体——实验里仍按 OBS 继续观察。
 *   3. **自清很快**：settle 100 µs 后第一轮就读到复位位为 0。10 ms 预算对
 *      真机是宽的，第三跳的生命周期循环不必加大超时。
 *   4. 无法从日志区分「复位完成得很快」与「写被忽略」。写通道本身已由
 *      环基址哨兵证明有效（同一窗口、不同寄存器）；要更强证据需要另加一个
 *      **已知随复位变化**的寄存器做交叉判据（待设计方定）。
 *
 * 轮询一圈的代价（2026-11-04 clock_ruler 首轮；读数见 real_mechain_test 报告）
 * --------------------------------------------------------------
 *   `send_frame` 的轮询体（读描述符 opts1 + 读 `IntrStatus`）是 **µs 量级一圈**，
 *   且代价几乎全部集中在那一次 UC 的 `IntrStatus` 读上；描述符读（经 PHYACC
 *   视图）在与 MMIO 读重叠时观测不到可分辨的增量。两个后果：
 *     1. 「首次看到某位」的时间是**上界**，误差 ≈ 一圈，即 µs 量级 ——
 *        对 100 ms 量级的现象可忽略，写 W-C1 时按这个口径表述；
 *     2. 不需要为了省时间而减少每圈读次数；真正该省的是别在轮询里加打印。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"  /* dma_buffer / log_level */

namespace r8169 {

class controller {
public:
    /**
     * @param plat  平台服务（时间/日志），必须比 controller 活得久。
     * @param bar   已映射的寄存器窗口起点（UC）。
     * @param bytes 窗口尺寸；必须覆盖 0x00..0xff 才接受。
     * @param pci_cfg 该 function 的 ECAM 窗口（只用于 Command 的 MEM/BM 位）；
     *                只有走 TX 路径才需要，复位/实验可以不给（nullptr）。
     * @param pci_cmd 构造时的 PCI Command 原值（tx_release 会原样写回）。
     */
    controller(platform& plat, volatile uint8_t* bar, uint64_t bytes,
               volatile uint8_t* pci_cfg = nullptr, uint16_t pci_cmd = 0);

    /// 窗口尺寸是否够用（basic space 0x00..0xff）。构造后先查它。
    bool usable() const { return bar_ != nullptr && bytes_ >= 0x100; }

    /**
     * 实验旋钮：`MaxTxPacketSize`(0xec) 的写入值（0 = 用驱动默认）。
     * 必须在 `tx_start()` 之前设置；`online` 会在构造后立即灌入。
     */
    void set_max_tx_packet_size(uint8_t v) { maxpkt_override_ = v; }
    uint8_t max_tx_packet_size() const { return maxpkt_override_; }


    /**
     * 硬复位：`ChipCmd = CmdReset` → 等自清（100 × 100 µs）。
     * 成功 = 复位位在预算内自清。**不做任何重试**。
     * @return 0 = 成功；非 0 = SRC_LOC()（已打日志）。
     */
    loc_code_t hw_reset();

    /// 复位轮询实际用掉的次数（成功时 < 100；超时 = 100）。
    uint32_t reset_polls_used() const { return reset_polls_; }

    /// 复位等待预算（次数 × 间隔），供日志/实验打印。
    static uint32_t reset_poll_budget() { return kResetPollCount; }
    static uint32_t reset_poll_interval_us() { return kResetPollIntervalUs; }

    // ════════════════════════════════════════════════════════════
    // TX 路径（第二跳 2c）：单环、单片段、纯轮询
    //
    // 顺序照 Linux `rtl8169_init_one` / `rtl_hw_start` 的 TX 子集：
    //   bus_master_enable()  ── PCI Command |= MEM|BusMaster（DMA 的前提）
    //   tx_setup()           ── 分配描述符环（1 页 = 256×16B）+ 帧缓冲页
    //   tx_start()           ── 解锁 Cfg9346 → MaxTxPacketSize → 锁回
    //                           → TSAD(high→low) → ChipCmd.CmdTxEnb
    //                           → TxConfig(burst/IFG/auto-fifo)
    //   send_frame()         ── 写描述符 → TxPoll.NPQ 敲门 → 轮询 DescOwn
    //   tx_stop()            ── ChipCmd = 0（先停，再复位）
    //   tx_release()         ── 归还 DMA 页
    //
    // 为什么 `tx_start` 里不置 CmdRxEnb：本轮只验 TX。RX 环属于第三跳，
    // 且未初始化的 RX 环基址即使非 0 也不会 DMA（RxEnb=0）。
    //
    // ⚠️ 调用时机（2026-11-04 W-C1 实测 + Linux 源码对照，见台账 Q7）
    // ------------------------------------------------------------
    //   `CmdTxEnb` 是**请求位**，不是"已就绪"状态位；它必须在 MAC 侧 PHY
    //   bring-up（固件播放 / 自协商）**之后**置位才算数。顺序错了的指纹是：
    //   `ChipCmd` 读回 0x04、`TxDescUnavail=0`、`IntrStatus` 只有 LinkChg，
    //   而描述符 `OWN` 永远不清 —— 门铃被完全忽略，四信号一个都不来。
    //   Linux 的固定顺序：`rtl_hw_reset` 清使能(:2676) → `rtl8169_init_phy`
    //   （含固件，:5037）→ `rtl_hw_start` 末尾才写 `CmdTxEnb|CmdRxEnb`(:4131)。
    //   本驱动已按此顺序落地（daa3fb9）：tx_hello 每轮 phy_fw → 自协商/等链路
    //   → hw_reset → tx_start；`send_frame` 的两段式自救同时删除（Q7 裁定）。
    //
    // MaxTxPacketSize 的 XID 分支（2026-11-04 静态关账，W-I5）

    // ------------------------------------------------------------
    //   `tx_start` 按 `is_8168evl_up(xid)` 决定是否把 MaxTxPacketSize 写成
    //   `EarlySize`(0x27)。Linux 的该谓词是 VER_34..VER_52（不含 39）；
    //   RTL8168h/8111h 在 `r8169_defs.h` 芯片表里是 **VER_46**，落在区间内，
    //   所以这条写入**真的发生**——「MaxTxPacketSize 沿用固件残值、残值够不够
    //   60B/1514B」这一问在本芯片上不成立。
    //   剩下可做的只有「显式写别的值会不会改变完成延迟」，那是 W-C1 之后的
    //   消融项，不是分支判据问题。
    //   核对方式（零上机）：芯片表 + `tx_start` 自己打的那行
    //   `tx: start xid=... evl_up=... maxpkt 0x..->0x..`，真机日志里能直接对。
    // ════════════════════════════════════════════════════════════

    /// TX 描述符（Linux `struct TxDesc`：opts1/opts2/addr = 16B）。
    struct tx_desc {
        volatile uint32_t opts1;
        volatile uint32_t opts2;
        volatile uint64_t addr;
    };
    static_assert(sizeof(tx_desc) == 16, "r8169 TX 描述符必须是 16 字节");

    /// PCI Command |= MEM | BusMaster；失败（无 pci_cfg）→ SRC_LOC()。
    loc_code_t bus_master_enable();

    /// 分配环 + 帧缓冲并清零描述符；失败 → SRC_LOC()（不会留下半套分配）。
    ///
    /// @param with_frame_buffer  false = 只分配描述符环（kernel 零拷贝路径：
    ///        帧缓冲由调用方提供，不需要 16 KiB 的 bounce 页）。此时
    ///        `send_frame()` 不可用（它依赖那块页），提交走 kernel TX 通道。
    loc_code_t tx_setup(bool with_frame_buffer = true);

    /// 编程 TSAD / ChipCmd / TxConfig（见上方顺序）。失败 → SRC_LOC()。
    loc_code_t tx_start();

    /**
     * 同一份寄存器编程，但环基址由调用方给（实验用；驱动走 tx_start）。
     *
     * 为什么公开：`tx_start` 的编程顺序是**唯一契约**，实验（tx_timeline）
     * 自己要分配环、要观测每帧时间线，但绝不该抄第二份顺序 —— 抄一份就多
     * 一个漂移点。2026-11-04 的 Q7 事故正是"顺序"出的问题。
     *
     * ⚠️ 调用时机：必须在 PHY bring-up 之后（见台账 Q7）。
     *
     * ⚠️ 副作用：写 TSAD 会把 MAC 的取描述符指针**复位到环首**，所以本函数
     *   同时把软件游标 `tx_cur_` 归零。不归零的指纹是 `IntrStatus.TxDescUnavail=1`
     *   加 `OWN` 不清（MAC 从 0 号看起，软件却写在第 N 号）。
     */
    loc_code_t tx_program(uint64_t ring_pa);


    /**
     * 发一帧（单片段）。
     *
     * 完成判据：**IntrStatus.TxOK**（MMIO，永远与硬件一致），描述符 OWN 被清
     * 作辅助判据。
     *
     * ⚠️ 2026-11-04 W-C1 实测**推翻了**这里原先的说法（"OWN 写回要 ~100 ms
     * 才可见"）：引擎真正武装之后，`TxOK` 与 OWN 清在**同一圈轮询**内出现
     * （差几十纳秒），四信号序列 2 圈内跑完。当初看到的 100 ms 是
     * **引擎未被武装**的假象（见台账 Q7），不是 DMA 写回慢。
     * 判据仍选 TxOK：它与 Linux 一致、且不依赖 DMA 回写可见性；
     * 但"OWN 很慢"这条曾经的论据作废 —— 别再拿它解释任何现象。
     * 超时/非法参数 → SRC_LOC()，失败点已打日志（含 opts1 / IntrStatus）。
     */
    loc_code_t send_frame(const void* frame, uint32_t len, uint32_t timeout_us);

    /// 停 TX（ChipCmd = 0）。不释放 DMA，可与 tx_release 分开调用。
    void tx_stop();

    /// 释放 tx_setup 分配的 DMA 页并恢复 PCI Command（幂等）。
    void tx_release();

    /// 已成功完成的帧数（DescOwn 被清）。
    uint32_t tx_frames_sent() const { return tx_frames_sent_; }

    /// 环容量（描述符个数）与帧缓冲容量，供日志/断言。
    static uint32_t tx_ring_descriptors() { return kTxDescCount; }
    static uint32_t tx_frame_bytes() { return kTxFrameBytes; }

    /// 环基地址（kernel 零拷贝路径写描述符用）。
    ///
    /// 所有权不变：环仍归 controller，`tx_release()` 归还；kernel 层只是
    /// 在 bring-up 之后借这块 4 KiB 写 opts1/opts2/addr。返回 nullptr =
    /// `tx_setup()` 尚未成功。
    tx_desc* tx_ring_descs() const { return tx_desc_; }

    // ── 寄存器访问（供实验/后续 TX 路径用；宽度按自然宽度）──────────
    uint8_t  r8(uint32_t off) const;
    uint16_t r16(uint32_t off) const;
    uint32_t r32(uint32_t off) const;
    void     w8(uint32_t off, uint8_t v);
    void     w16(uint32_t off, uint16_t v);
    void     w32(uint32_t off, uint32_t v);

    /**
     * 只读一次 ERI（ExGMAC 扩展寄存器空间，**不是** BAR0 直映射）。
     *
     * 时序照 Linux `_rtl_eri_read`：写 `ERIAR = addr | mask1111 | type` →
     * 轮询 `ERIAR.FLAG` 置位（100 × 100 µs）→ 读 `ERIDR`。
     *
     * 边界：
     *   · **只做读**，不提供写入口 —— 0xc8/0xe8 等地址的位语义未公开，
     *     在拿到"原值是多少"的实测证据前不允许写；
     *   · 不改变任何驱动状态，失败只返回 false，不置错误码、不打日志：
     *     调用方决定这是"取证缺一项"还是"设备没响应"。
     *   · 超时预算是固定的 10 ms，与 Linux 同粒度；MAC 未就绪时会走满。
     *
     * @return true = 已读到并写入 *out；false = 窗口不可用 / 预算内 FLAG 未置位。
     */
    bool eri_read(uint32_t addr, uint32_t* out);

private:
    // 复位等待预算：Linux rtl_loop_wait_low(&rtl_chipcmd_cond, 100, 100)。
    // 2026-11-04 设计方拍板：粒度与次数照这个来（100 × 100 µs ≈ 10 ms）。
    static constexpr uint32_t kResetPollCount = 100;
    static constexpr uint32_t kResetPollIntervalUs = 100;
    // Linux 在复位位置位后先 udelay(100) 再进轮询。
    static constexpr uint32_t kResetSettleUs = 100;

    // ERI 读等待预算：Linux `rtl_loop_wait_high(&rtl_eriar_cond, 100, 100)`。
    static constexpr uint32_t kEriPollCount = 100;
    static constexpr uint32_t kEriPollIntervalUs = 100;

    // 首次门铃到“判定芯片卡在 TxDescUnavail”之间的观察窗口。
    // 真机上正常一帧是微秒级；给 2 ms 是为了让“卡住”很快暴露而不是
    // 白白等满整个发送预算。
    static constexpr uint32_t kTxFirstDoorbellUs = 2000;
    // 第二次恢复（关/开 TxEnb）的判定时刻。
    static constexpr uint32_t kTxSecondRecoveryUs = 4000;

    // TX 环：Linux `NUM_TX_DESC = 256`，256 × 16B = 4096 = 整整一页。
    static constexpr uint32_t kTxDescCount = 256;
    static constexpr uint64_t kTxRingBytes = kTxDescCount * 16ull;
    // TX 帧缓冲：2026-11-04 设计方拍板 2048 → 16384，为 9K 巨帧留位。
    //
    // 2048 是"最小帧集"够用时代的尺寸（60B/1514B 都远小于它）。9K 巨帧
    // （MTU 9000 ⇒ 线上 9014 B）装不下，而**描述符的 addr 就是这块缓冲**：
    // 换成一个刚好够的临时缓冲不难，但那等于给巨帧做一条与常规帧不同的
    // 发送路径 —— 两条路径就会有两个漂移点。干脆把唯一那块缓冲抬到 16 KiB，
    // 与 RX 的 16383 B 缓冲同量级（它本来就是照 Linux `SZ_16K - 1` 来的）。
    //
    // 16384 也正好是 `RxMaxSize` 的默认值，两端尺寸语义可以放在一张表里读；
    // 代价是每个 controller 多占 14 KiB DMA（只有一个 controller，可忽略）。
    static constexpr uint64_t kTxFrameBytes = 16384;

    platform& plat_;
    volatile uint8_t* bar_;
    uint64_t bytes_;
    uint32_t reset_polls_ = 0;
    uint8_t  maxpkt_override_ = 0;   ///< 0 = 用默认（见 tx_program ②）

    // PCI 配置空间句柄（只用于 Command 的 MEM/BusMaster 位）。
    volatile uint8_t* pci_cfg_ = nullptr;
    uint16_t pci_cmd_saved_ = 0;
    bool pci_cmd_touched_ = false;

    // TX 资源
    dma_buffer tx_ring_{};
    dma_buffer tx_frame_{};
    tx_desc* tx_desc_ = nullptr;
    uint32_t tx_cur_ = 0;
    uint32_t tx_frames_sent_ = 0;
};

} // namespace r8169
