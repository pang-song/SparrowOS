/**
 * r8169_phy_fw_play.cpp — 「从 initramfs 取固件并播放」这一段（init 世界专用）
 *
 * 分工：
 *   · r8169_phy_fw.cpp        —— 固件格式与 opcode 解释（零硬件依赖）
 *   · r8169_phy_fw_play_core.cpp —— 通道/分页地址换算 + 注入回调（kernel/init 共用）
 *   · 本文件                  —— init 世界的那一半：boot.cfg 路径 → initramfs 查找
 *
 * 返回三态（调用方必须区分"没配置"与"配了但失败"）：
 *    1 = 播过且成功；0 = 没配置/没找到（跳过，不是错误）；-1 = 播了但失败
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"

#include "init/core_hardwares/r8169/r8169_init_env.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "init/initramfs_lookup.h"       /* g_initramfs_pa / initramfs_lookup */
#include "init/kernel_mmu.h"             /* PHYACC_VA */
#include "init/util/init_boot_cfg.h"     /* PHY 固件路径键 */
#include "init/util/printk.h"            /* init_printk */

namespace r8169 {

int play_phy_firmware(init_platform& host, phy& p)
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

    const bool ok = play_phy_firmware_bytes(
        host, p,
        reinterpret_cast<const uint8_t*>(uintptr_t(va)),
        static_cast<uint32_t>(sz));
    init_printk("r8169: phy_fw: %s", ok ? "done" : "FAILED (see phy: lines)");
    return ok ? 1 : -1;
}

} // namespace r8169
