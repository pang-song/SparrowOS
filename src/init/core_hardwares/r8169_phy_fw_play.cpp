/**
 * r8169_phy_fw_play.cpp — 「从 initramfs 取固件并播放」这一段（init 世界专用）
 *
 * 为什么单独一个 TU（2026-11-04，第二跳收尾时从 tx_hello.cpp 里搬出来）：
 *   这一段原本活在 tx_hello 的匿名 namespace 里。当第二个实验（tx_timeline）
 *   也要"先按厂商路径把 PHY bring-up 起来再发帧"时，只有两条路：抄一份
 *   （通道换算/失败日志各漂一点），或者把它变成一个共享函数。后者是
 *   §7.2 要求的"搬家不改逻辑"，所以本次**只搬**，行为一字不动。
 *
 * 分工：
 *   · r8169_phy_fw.cpp  —— 固件格式与 opcode 解释（零硬件依赖，可宿主机单测）
 *   · 本文件            —— init 世界的那一半：boot.cfg 路径 → initramfs 查找
 *                          → 通道/分页地址换算 → 回调注入 → 结果三态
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

namespace {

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

} // namespace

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

} // namespace r8169
