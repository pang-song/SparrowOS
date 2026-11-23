// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

/**
 * r8169_bring_up.cpp — 共享 bring-up 顺序（纯搬家，语义不变）
 *
 * 搬运来源：`kernel/r8169_kshell_commands.cpp` 里 `poll_test()` 的 ③'..⑩ 段
 * （身份闸门 + DMA 准备 + 两次复位 + PHY + 环启动）。为什么搬：kernel 侧的
 * `online()` 必须复用同一顺序，抄第二份就多一个漂移点 —— 而顺序正是 Q7
 * 事故的成因（`CmdTxEnb` 置早了，门铃被完全忽略）。
 *
 * 搬运纪律：
 *   · 日志文本除前缀改由 `params.tag` 给出外，**一字不改**；
 *   · 判定条件、执行顺序、失败即停的语义完全保持；
 *   · 不新增任何寄存器访问、不新增策略常量。
 * 判据：`poll_test` 实机日志与搬家前逐行一致（同一台机、同一对端）。
 *
 * 唯一例外（2026-11-23，只读取证）：`dump_fifo_params()` 在四个采样点
 * 读 ERI 0xc8/0xe8/0xcc/0xd0 与 TxConfig.bit7 并打一行日志。它**不写
 * 寄存器、不参与判定、不改变顺序**，加它的原因见函数头注释（TX 压测
 * 丢帧/坏帧 → 怀疑 auto-FIFO 参数停在固件残值）。取证结束后要么升级为
 * 正式配置、要么整段删除，不允许长期留在"只读但没人看"的状态。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_bring_up.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace r8169 {

namespace {

// 第一跳只接受 LpVice 上的 RTL8168h/8111h（XID 0x541 / VER_46）。
// 与 kernel 层原来那个同名常量取值一致 —— 搬家时原样带过来。
constexpr uint32_t kAcceptedXid = 0x541u;

/**
 * 只读取证：8168G/H 一代的 ERI FIFO 参数 + `TxConfig.bit7`。
 *
 * 为什么加这个（2026-11-23）：
 *   TX 压测出现丢帧/坏帧，怀疑点之一是**我们置了 `TxConfig.bit7`
 *   (TXCFG_AUTO_FIFO) 却从不写 ERI 0xc8/0xe8/0xcc/0xd0** —— 动态 FIFO
 *   的参数停在固件/复位默认值上。原厂驱动和 Linux 都在置 bit7 的同一处
 *   写这四个地址（参考值见 `r8169_defs.h` 的 `Fifo*Vendor`）。
 *
 * 四个采样点回答两个问题：
 *   1. **原值是多少** —— 与参考值逐位并排打出来，人眼判；
 *   2. **Command.RST 会不会把它们打回默认** —— 复位前/后各采一次。
 *      （8168B 手册只说 RST "reinitializes the FIFOs"，没说 ERI 参数。）
 *
 * 纪律：
 *   · 只读，不写任何寄存器；
 *   · 不参与任何判定，`match=` 只是给人看的对照位，不构成分支；
 *   · ERI 读失败（MAC 未就绪/窗口异常）只降级成一行 warn，绝不让
 *     bring-up 失败 —— 取证不能改变被观测对象的行为。
 */
void dump_fifo_params(platform& plat, controller& ctl, const char* tag,
                      const char* stage)
{
    uint32_t rx = 0, tx = 0, pl = 0, ph = 0;
    const bool ok_rx = ctl.eri_read(D::EriFifoRx, &rx);
    const bool ok_tx = ctl.eri_read(D::EriFifoTx, &tx);
    const bool ok_pl = ctl.eri_read(D::EriFifoPauseLow, &pl);
    const bool ok_ph = ctl.eri_read(D::EriFifoPauseHigh, &ph);
    const uint32_t txcfg = ctl.r32(R::TxConfig);

    if (!ok_rx || !ok_tx || !ok_pl || !ok_ph) {
        plat.log(log_level::warn,
                 "%s: fifo[%s] ERI read timeout (c8=%u e8=%u cc=%u d0=%u of 4) "
                 "txconfig=0x%08x",
                 tag, stage,
                 ok_rx ? 1u : 0u, ok_tx ? 1u : 0u,
                 ok_pl ? 1u : 0u, ok_ph ? 1u : 0u,
                 static_cast<unsigned>(txcfg));
        return;
    }

    const bool match =
        rx == D::FifoRxVendor && tx == D::FifoTxVendor &&
        (pl & 0xffu) == D::FifoPauseLowVendor &&
        (ph & 0xffu) == D::FifoPauseHighVendor;

    plat.log(log_level::info,
             "%s: fifo[%s] txconfig=0x%08x auto_fifo=%u | "
             "c8=0x%08x(hi=0x%04x lo=0x%04x) e8=0x%08x(hi=0x%04x lo=0x%04x) "
             "cc=0x%08x d0=0x%08x | vendor c8=0x%08x e8=0x%08x cc=0x%02x "
             "d0=0x%02x match=%u",
             tag, stage,
             static_cast<unsigned>(txcfg),
             ((txcfg & D::TXCFG_AUTO_FIFO) != 0) ? 1u : 0u,
             static_cast<unsigned>(rx),
             static_cast<unsigned>((rx >> 16) & 0xffffu),
             static_cast<unsigned>(rx & 0xffffu),
             static_cast<unsigned>(tx),
             static_cast<unsigned>((tx >> 16) & 0xffffu),
             static_cast<unsigned>(tx & 0xffffu),
             static_cast<unsigned>(pl),
             static_cast<unsigned>(ph),
             static_cast<unsigned>(D::FifoRxVendor),
             static_cast<unsigned>(D::FifoTxVendor),
             static_cast<unsigned>(D::FifoPauseLowVendor),
             static_cast<unsigned>(D::FifoPauseHighVendor),
             match ? 1u : 0u);
}

}  // namespace

bool bring_up_check(platform& plat, controller& ctl, uint16_t device_id,
                    const char* tag)
{
    const uint32_t txconfig = ctl.r32(R::TxConfig);
    const uint32_t xid = D::xid_from_txconfig(txconfig);
    const bool gmii = D::gmii_from_pci_device(device_id);
    const D::chip_info* chip = D::get_chip_version(xid, gmii);
    const char* chip_name = (chip != nullptr && chip->name != nullptr)
                          ? chip->name : "unknown";

    plat.log(log_level::info,
             "%s: xid=0x%03x chip=%s (txconfig=0x%08x, accepted xid=0x%03x)",
             tag, (unsigned)xid, chip_name, (unsigned)txconfig,
             (unsigned)kAcceptedXid);

    if (xid != kAcceptedXid || chip == nullptr ||
        chip->version != D::RTL_GIGA_MAC_VER_46) {
        plat.log(log_level::error,
                 "%s: unsupported chip (first hop only accepts xid=0x541 "
                 "= RTL8168h/8111h); nothing was reset", tag);
        return false;
    }
    return true;
}

bring_up_result bring_up(platform& plat, controller& ctl, rx_ring& rx, phy& p,
                         const bring_up_params& params)
{
    bring_up_result out{};
    const char* tag = (params.tag != nullptr) ? params.tag : "bring_up";

    // ④ DMA 资源（失败时设备还没被碰过，回滚最便宜）
    if (ctl.bus_master_enable() != 0) {
        plat.log(log_level::error, "%s: bus_master_enable failed", tag);
        return out;
    }
    if (ctl.tx_setup(params.tx_frame_buffer) != 0) {
        plat.log(log_level::error, "%s: tx_setup failed", tag);
        return out;
    }
    if (rx.setup() != 0) {
        plat.log(log_level::error, "%s: rx.setup failed", tag);
        return out;
    }

    // ⑤ 第一次 hw_reset：清掉固件/PXE 可能留下的别人的环
    dump_fifo_params(plat, ctl, tag, "pre-reset");
    out.touched = true;
    if (ctl.hw_reset() != 0) {
        plat.log(log_level::error, "%s: first hw_reset failed", tag);
        return out;
    }
    dump_fifo_params(plat, ctl, tag, "post-reset-1");

    // ⑥ PHY bring-up（固件 → 自协商 → 等链路）
    if (params.fw_data == nullptr || params.fw_bytes == 0) {
        // 调用方本应预检过固件；这里只兜底（poll_test 走不到，online 会走到）。
        plat.log(log_level::error, "%s: PHY firmware playback FAILED", tag);
        return out;
    }
    if (!play_phy_firmware_bytes(plat, p, params.fw_data, params.fw_bytes)) {
        plat.log(log_level::error, "%s: PHY firmware playback FAILED", tag);
        return out;
    }
    out.fw_ok = true;

    // 注意：与搬家前一致——自协商失败**也**打 "phy: fw=ok link=..." 那行，
    // 且若 link 仍为假再打一次 link-down。这两行是现场排查的指纹，不能省。
    bool aneg_ok = true;
    uint32_t waited_ms = 0;
    if (p.reset_and_autoneg(params.link_timeout_ms, &waited_ms, &out.link) != 0) {
        plat.log(log_level::error, "%s: reset_and_autoneg failed", tag);
        aneg_ok = false;
    }
    plat.log(log_level::info,
             "phy: fw=ok link=%u after %u ms (PHYstatus=0x%02x)",
             out.link ? 1u : 0u, waited_ms, (unsigned)ctl.r8(R::PHYstatus));

    if (!out.link) {
        // 链路没起时 MAC 会攥住描述符，继续只会产出假失败（Q7）
        plat.log(log_level::error,
                 "%s: link down — skipping RX/TX (would be false negatives)",
                 tag);
        return out;
    }
    if (!aneg_ok)
        return out;

    // ⑦ 第二次 hw_reset（Q7：使能位必须在 PHY 之后置）
    if (ctl.hw_reset() != 0) {
        plat.log(log_level::error, "%s: second hw_reset failed", tag);
        return out;
    }
    dump_fifo_params(plat, ctl, tag, "post-reset-2");

    // ⑧ RX 启动
    if (params.rx_cfg == nullptr || rx.start(*params.rx_cfg) != 0) {
        plat.log(log_level::error, "%s: rx.start(%s) failed", tag,
                 (params.rx_name != nullptr) ? params.rx_name : "?");
        return out;
    }

    // ⑨ 显式固定 CPlusCmd：清 RxVlan（标签保留在帧内）
    {
        const uint16_t cp_before = ctl.r16(R::CPlusCmd);
        const uint16_t cp_after = (uint16_t)(cp_before & ~(uint16_t)D::RxVlan);
        if (cp_after != cp_before)
            ctl.w16(R::CPlusCmd, cp_after);
        plat.log(log_level::info,
                 "rx: cpluscmd 0x%04x -> 0x%04x (RxVlan cleared)",
                 (unsigned)cp_before, (unsigned)ctl.r16(R::CPlusCmd));
    }

    // ⑩ TX 启动
    if (ctl.tx_start() != 0) {
        plat.log(log_level::error, "%s: tx_start failed", tag);
        return out;
    }
    // bit7 已置；这里再看一次，回答"置了 auto-FIFO 之后参数有没有被硬件补齐"。
    dump_fifo_params(plat, ctl, tag, "post-tx-start");

    out.ok = true;
    return out;
}

}  // namespace r8169
