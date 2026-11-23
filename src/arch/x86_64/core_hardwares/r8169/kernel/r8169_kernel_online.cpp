/**
 * r8169_kernel_online.cpp — 驱动生命周期 `online` / `offline`（M0.2，无中断）
 *
 * 本文件是 kernel 专有层。它**只做编排**：
 *   · 真正的寄存器时序在共享核心（`r8169::bring_up()`）；
 *   · 定位/开窗在 `r8169_kernel_locate.cpp`；
 *   · PHY 固件字节在 `r8169_kernel_fw.cpp`；
 *   · 平台服务在 `r8169_kernel_env.cpp`。
 * 这里不出现第二份 bring-up 顺序（Docs/r8169/interrupt_test_draft.md §12.5）。
 *
 * 为什么对象放静态存储而不是栈
 * --------------------------
 *   `r8169 online` 与 `r8169 offline` 是两条**独立的 kshell 命令**，中间隔着
 *   任意多条别的命令。controller 持有 BAR 映射与 DMA 页，rx_ring 持有 256 个
 *   缓冲描述符，必须活过命令边界。栈对象一下线就没了。
 *
 *   静态存储用 `alignas` + placement new（禁全局 C++ 构造函数）。
 *   `unsigned char[]` 是零初始化，落 .bss，不需要动态初始化器。
 *
 * 回滚纪律
 * -------
 *   `online()` 失败时自己滚回 offline：已构造的对象、已分配的 DMA、已映射的
 *   窗口、被临时打开的 Command.MEM 全部归还，然后才返回错误。调用方拿到非 0
 *   之后**不需要**再调 `offline()` —— 让"失败即已清理"成为唯一语义，
 *   调用方就不会写出两种收尾路径。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"

#include "log/exec_log_slice.h"       /* rebind_sink 的目标类型 */
#include "memory/kpoolmemmgr.h"       /* operator new(size_t, void*)：placement new */

#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_fw.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_locate.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_msix.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_sub.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_dump.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_bring_up.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"

namespace R = r8169::regs;

namespace r8169 {
namespace kernel {

namespace {

// ── 静态存储（零初始化，无 C++ 全局构造函数）────────────────────
alignas(alignof(kernel_platform)) unsigned char g_plat_mem[sizeof(kernel_platform)];
alignas(alignof(controller))      unsigned char g_ctl_mem[sizeof(controller)];
alignas(alignof(rx_ring))         unsigned char g_rx_mem[sizeof(rx_ring)];
alignas(alignof(phy))             unsigned char g_phy_mem[sizeof(phy)];

bool g_plat_ready = false;

// ── 实验旋钮：0xec（early-transmit 阈值）的覆盖值，0 = 用驱动默认 ──
// 为什么放在 kernel 层而不是 controller 里：旋钮要在 online **之前**设置，
// 而 controller 对象是 online 时才构造的。这里的值在构造后立刻灌进 controller。
uint8_t g_maxpkt_override = 0;

inline kernel_platform& plat_at() { return *reinterpret_cast<kernel_platform*>(g_plat_mem); }
inline controller&      ctl_at()  { return *reinterpret_cast<controller*>(g_ctl_mem); }
inline rx_ring&         rx_at()   { return *reinterpret_cast<rx_ring*>(g_rx_mem); }
inline phy&             phy_at()  { return *reinterpret_cast<phy*>(g_phy_mem); }

/// 已经走到哪一步 —— 决定回滚时能安全碰哪些对象。
enum class build_stage : uint8_t {
    none = 0,      ///< 什么都没做
    located = 1,   ///< BAR 已映射，controller/phy/rx 还没构造
    objects = 2,   ///< 三个对象已构造（此时才允许调它们的方法）
};

struct driver_ctx {
    driver_state st = driver_state::offline;
    bool touched = false;       ///< bring_up 是否已 reset / 碰过 PHY
    pcie_cfg::bdf_t bdf{};
    uint16_t pci_cmd_orig = 0;
};

driver_ctx   g_ctx{};
kernel_device g_dev{};
build_stage  g_stage = build_stage::none;

// ── 收尾（回滚与下线共用一条路径）──────────────────────────────
//
// 顺序照 `poll_test` 的关机段，理由写在那边：先停 MAC 再还 DMA；读回必须在
// 任何 release 之前（tx_release 会把 Command 写回固件原值，MEM 一关读全 1）。
void teardown_all(platform& plat)
{
    uint8_t off_chipcmd = 0, off_phystatus = 0;
    uint16_t off_cpluscmd = 0, off_intrmask = 0, off_intrstatus = 0;

    if (g_stage == build_stage::objects) {
        controller& ctl = ctl_at();

        // ⓪ 先停 dump 线程：它持有 TX 环、读 L2 环、等 TX 完成中断。
        //    在拆 msix / 释放环之前必须让它退出（stop 会置标志并收尸）。
        if (dump_active())
            (void)dump_stop(plat);

        // ① 先拆中断管线（含 disarm）：M1b 起 RX 门铃由 ISR 敲，必须先让
        //    "不会再有人敲门"成立，再停 worker。msix_down 内部先写
        //    IntrMask=0、再关 FunctionMask、最后才释放向量——顺序反过来就会
        //    出现"向量已归还、芯片仍发消息"的窗口。
        //    只有真的建过才拆，否则会打一行误导性的 "already down"。
        if (msix_active())
            (void)msix_down(plat);

        // ② 再停 rx_worker：它是 RX 环的唯一读者，环被 release 之后再 drain
        //    就是 UAF。哪怕收尸失败也必须先返回错误（这里没有第二条路可选）。
        if (rx_worker_active())
            (void)rx_worker_stop(plat);

        if (g_ctx.touched) {
            (void)phy_at().power_down();
            ctl.w8(R::ChipCmd, 0);
            (void)ctl.hw_reset();
            ctl.w16(R::IntrMask, 0x0000);
            ctl.w16(R::IntrStatus, 0xFFFF);

            off_chipcmd = ctl.r8(R::ChipCmd);
            off_phystatus = ctl.r8(R::PHYstatus);
            off_cpluscmd = ctl.r16(R::CPlusCmd);
            off_intrmask = ctl.r16(R::IntrMask);
            off_intrstatus = ctl.r16(R::IntrStatus);
        }
        rx_at().release();          // 归还 RX 环/缓冲
        tx_teardown();              // TX token 归 FREE（先于环释放）
        ctl.tx_release();           // 归还 TX 环/帧缓冲（并把 ctor 的 Command 写回）

        phy_at().~phy();
        rx_at().~rx_ring();
        ctl.~controller();
    }

    if (g_stage != build_stage::none) {
        // 解映射在前：kernel_release 会写回 locate 进入时的 Command（含它临时
        // 打开的 MEM 位），随后我们再写一次固件原值 —— 保证"最后写的是原值"。
        kernel_release(plat, &g_dev);
        (void)pcie_cfg::write16(g_ctx.bdf, 0x04, g_ctx.pci_cmd_orig);
    }

    if (g_ctx.touched) {
        plat.log(log_level::info,
                 "offline: chipcmd=0x%02x phystatus=0x%02x cpluscmd=0x%04x "
                 "intrmask=0x%04x intrstatus=0x%04x",
                 (unsigned)off_chipcmd, (unsigned)off_phystatus,
                 (unsigned)off_cpluscmd, (unsigned)off_intrmask,
                 (unsigned)off_intrstatus);
    }

    const kernel_platform::resource_stats& rs = plat_at().resources();
    plat.log(rs.dma_live() == 0 && rs.mmio_live() == 0
                 ? log_level::info : log_level::error,
             "clean: dma_allocs=%lu frees=%lu mmio_maps=%lu unmaps=%lu "
             "(live=%lu/%lu)",
             (unsigned long)rs.dma_allocs, (unsigned long)rs.dma_frees,
             (unsigned long)rs.mmio_maps, (unsigned long)rs.mmio_unmaps,
             (unsigned long)rs.dma_live(), (unsigned long)rs.mmio_live());

    g_ctx = driver_ctx{};
    g_dev = kernel_device{};
    g_stage = build_stage::none;
}

}  // namespace

kernel_platform& active_platform()
{
    if (!g_plat_ready) {
        new (static_cast<void*>(g_plat_mem)) kernel_platform(nullptr);
        g_plat_ready = true;
    }
    return plat_at();
}

// ── 中断源静默（PCI 层）────────────────────────────────────────
void quiet_interrupts(platform& plat, const pcie_cfg::bdf_t& bdf, uint16_t cmd_orig)
{
    if (!pcie_cfg::write16(bdf, 0x04, (uint16_t)(cmd_orig | 0x0400u)))
        plat.log(log_level::warn, "irq: Command write failed (INTx not disabled)");

    const uint16_t status = pcie_cfg::read16(bdf, 0x06);
    unsigned msi = 0, msix = 0, hops = 0;

    if ((status & 0x0010u) != 0) {
        uint8_t cap = (uint8_t)(pcie_cfg::read8(bdf, 0x34) & 0xFCu);
        while (cap >= 0x40u && hops < 48u) {
            const uint8_t id = pcie_cfg::read8(bdf, cap);
            const uint8_t next = (uint8_t)(pcie_cfg::read8(bdf, (uint16_t)(cap + 1)) & 0xFCu);
            ++hops;

            if (id == 0x05u) {                       // MSI
                const uint16_t c = pcie_cfg::read16(bdf, (uint16_t)(cap + 2));
                if ((c & 0x0001u) != 0)
                    (void)pcie_cfg::write16(bdf, (uint16_t)(cap + 2),
                                            (uint16_t)(c & ~0x0001u));
                ++msi;
            } else if (id == 0x11u) {                // MSI-X
                const uint16_t c = pcie_cfg::read16(bdf, (uint16_t)(cap + 2));
                if ((c & 0x8000u) != 0)
                    (void)pcie_cfg::write16(bdf, (uint16_t)(cap + 2),
                                            (uint16_t)(c & ~0x8000u));
                ++msix;
            }

            if (next == 0 || next == cap)
                break;
            cap = next;
        }
    }

    plat.log(log_level::info,
             "irq: INTx disabled; msi_cap=%u msix_cap=%u (cap chain %u hop(s))",
             msi, msix, hops);
}

// ── online ─────────────────────────────────────────────────────
loc_code_t online(const pcie_cfg::bdf_t& bdf, const online_opts& opts)
{
    kernel_platform& plat = active_platform();

    if (g_ctx.st != driver_state::offline) {
        plat.log(log_level::error,
                 "online: already online (state=%u) — run `r8169 offline` first",
                 (unsigned)g_ctx.st);
        return SRC_LOC();
    }
    if (opts.init_interrupts) {
        // 明确失败，不静默降级：静默降级会让调用方以为中断已就绪。
        plat.log(log_level::error,
                 "online: init_interrupts=1 not implemented yet "
                 "(M1: MSI-X + ISR + rx_worker) — nothing was touched");
        return SRC_LOC();
    }

    // ① 身份预检（动手之前；BAR 里的 XID 留到映射之后）
    const uint16_t vendor = pcie_cfg::read16(bdf, 0x00);
    const uint16_t device = pcie_cfg::read16(bdf, 0x02);
    const uint8_t class_base = pcie_cfg::read8(bdf, 0x0B);
    const uint8_t class_sub = pcie_cfg::read8(bdf, 0x0A);
    const uint16_t pci_cmd_orig = pcie_cfg::read16(bdf, 0x04);

    plat.log(log_level::info,
             "online: bdf=%04x:%02x:%02x.%x vendor=%04x device=%04x "
             "class=%02x/%02x cmd=0x%04x",
             (unsigned)bdf.seg, (unsigned)bdf.bus, (unsigned)bdf.dev,
             (unsigned)bdf.func, (unsigned)vendor, (unsigned)device,
             (unsigned)class_base, (unsigned)class_sub, (unsigned)pci_cmd_orig);

    if (vendor != 0x10ECu || device != 0x8168u ||
        class_base != 0x02u || class_sub != 0x00u) {
        plat.log(log_level::error,
                 "online: not a supported RTL8168 ethernet function "
                 "(want 10ec:8168 class 02/00)");
        return SRC_LOC();
    }

    g_ctx.bdf = bdf;
    g_ctx.pci_cmd_orig = pci_cmd_orig;

    // ② 关中断源（任何 DMA 使能之前）
    quiet_interrupts(plat, bdf, pci_cmd_orig);

    // ③ BAR 探测 + 映射
    if (kernel_locate(plat, bdf, &g_dev) != 0) {
        plat.log(log_level::error, "online: locate failed");
        (void)pcie_cfg::write16(bdf, 0x04, pci_cmd_orig);
        g_ctx = driver_ctx{};
        return SRC_LOC();
    }
    g_stage = build_stage::located;

    // ④ 构造三个对象（静态存储；此后才允许调它们的方法）
    controller& ctl = *new (static_cast<void*>(g_ctl_mem))
        controller(plat, g_dev.bar, g_dev.window_bytes, g_dev.config, pci_cmd_orig);
    ctl.set_max_tx_packet_size(g_maxpkt_override);
    rx_ring& rx = *new (static_cast<void*>(g_rx_mem)) rx_ring(plat, ctl);
    phy& p = *new (static_cast<void*>(g_phy_mem)) phy(plat, ctl);
    g_stage = build_stage::objects;

    // ⑤ 芯片身份闸门（映射后、reset 前；与 poll_test 同一个函数）
    if (!bring_up_check(plat, ctl, g_dev.device_id, "online")) {
        teardown_all(plat);
        return SRC_LOC();
    }

    // ⑥ PHY 固件预检（fail-fast：分配 DMA / reset / 碰 PHY 之前）
    phy_fw_blob fw{};
    if (kernel_load_phy_firmware(plat, "/firmware/rtl8168h-2.fw", &fw) != 0 ||
        !fw.valid()) {
        plat.log(log_level::error,
                 "online: PHY firmware missing — refusing to bring up");
        teardown_all(plat);
        return SRC_LOC();
    }
    plat.log(log_level::info, "online: PHY firmware ready (%u bytes)", fw.bytes);

    // ⑦ bring-up 顺序（共享核心，与 poll_test 同一份）
    bring_up_params bp{};
    bp.fw_data = fw.data;
    bp.fw_bytes = fw.bytes;
    bp.rx_cfg = rx_config_by_name("base", 4);
    bp.rx_name = "base";
    bp.link_timeout_ms = 8000;
    bp.tag = "online";
    // kernel 世界走零拷贝：不分配 16 KiB bounce 页，帧缓冲归提交方。
    bp.tx_frame_buffer = false;

    const bring_up_result br = bring_up(plat, ctl, rx, p, bp);
    g_ctx.touched = br.touched;
    if (!br.ok) {
        plat.log(log_level::error, "online: bring_up failed — rolling back");
        teardown_all(plat);
        return SRC_LOC();
    }

    // ⑧ ARM：M0.2 无中断世界 —— 掩码全关、状态清干净。
    //    `rx.start` 与 `tx_start` 都会写这两个寄存器，所以只在这里写一次。
    ctl.w16(R::IntrMask, 0x0000);
    ctl.w16(R::IntrStatus, 0xFFFF);

    // TX 通道：环已由 bring_up→tx_start 编程好，这里只清 kernel 层的
    // token/游标（描述符内容由 tx_submit 逐帧写）。
    tx_reset();

    g_ctx.st = driver_state::online_poll;
    plat.log(log_level::info,
             "online: state=ONLINE_POLL intr=0 link=1 fw=1 "
             "(arm: IntrMask=0x0000 IntrStatus=0xFFFF; tx zero-copy ready)");
    return 0;
}

// ── offline ────────────────────────────────────────────────────
loc_code_t offline()
{
    kernel_platform& plat = active_platform();

    if (g_ctx.st == driver_state::offline) {
        plat.log(log_level::info, "offline: already offline (idempotent, no-op)");
        return 0;
    }

    plat.log(log_level::info, "offline: bdf=%04x:%02x:%02x.%x state=%u → stopping",
             (unsigned)g_ctx.bdf.seg, (unsigned)g_ctx.bdf.bus,
             (unsigned)g_ctx.bdf.dev, (unsigned)g_ctx.bdf.func,
             (unsigned)g_ctx.st);

    // 订阅者必须死在 ring 释放之前：它们还活着时 teardown 会 free 掉 L2/画板，
    // 随后收尸就是 UAF。收尸失败就停在 online 态，把现场留给人工处理。
    if (rx_sub_active()) {
        if (rx_sub_stop(plat) != 0) {
            plat.log(log_level::error,
                     "offline: subscriber reap failed — 保留现场，不继续拆");
            return SRC_LOC();
        }
    }

    teardown_all(plat);            // 内部会把 g_ctx 复位成 offline
    plat.log(log_level::info, "offline: state=OFFLINE");
    return 0;
}

driver_state state() { return g_ctx.st; }

const pcie_cfg::bdf_t* current_bdf()
{
    return (g_ctx.st == driver_state::offline) ? nullptr : &g_ctx.bdf;
}

const kernel_device* online_device()
{
    return (g_ctx.st == driver_state::offline) ? nullptr : &g_dev;
}

rx_ring* online_rx()
{
    if (g_ctx.st == driver_state::offline || g_stage != build_stage::objects)
        return nullptr;
    return &rx_at();
}

controller* online_controller()
{
    // 判据用 `g_stage`，不用 `g_ctx.st`：teardown 过程中状态字可能已经先改，
    // 但对象析构在本函数返回之后才做；这期间 ISR 仍需要一个可用指针。
    if (g_stage != build_stage::objects)
        return nullptr;
    return &ctl_at();
}

uint8_t maxpkt_override()
{
    return g_maxpkt_override;
}

void set_maxpkt_override(uint8_t v)
{
    g_maxpkt_override = v;
}

}  // namespace kernel
}  // namespace r8169
