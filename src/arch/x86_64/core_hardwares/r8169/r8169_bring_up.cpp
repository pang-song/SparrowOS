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
    out.touched = true;
    if (ctl.hw_reset() != 0) {
        plat.log(log_level::error, "%s: first hw_reset failed", tag);
        return out;
    }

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

    out.ok = true;
    return out;
}

}  // namespace r8169
