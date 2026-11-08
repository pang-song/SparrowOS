#pragma once
/**
 * r8169_phy.h — RTL8168H 的 PHY 正规初始化 / 正规下电（第二跳 2d）
 *
 * 为什么必须做 PHY（2026-11-04 真机取证）：
 *   三次 hello 帧实验里描述符一直“不完成”，最后靠双视图诊断才发现 OWN 其实
 *   被清了、TxOK 也置了——只是晚了 ~100 ms。根因是同一次启动里
 *   `PHYstatus=0x04`（link=0）：**固件没 bring-up PHY，我们也没做**，
 *   链路未起时 MAC 把描述符攥住不放。目标（设计方口径）是 PSLaptop 真收到
 *   帧，所以 PHY 必须正规做，不能绕过。
 *
 * 访问通道（关键，别照抄老 8169 的配方）
 * ------------------------------------
 *   8168H（XID 0x541 / VER_46）的 PHY 访问走 **GPHY_OCP（BAR0+0xb8）**，
 *   不走 PHYAR(0x60)（Linux `rtl_writephy()` 对 VER_40..LAST 分发给
 *   `r8168g_mdio_write()`，见 r8169_main.c:1369-1398）。寄存器布局：
 *     bit31      : flag。写命令：软件置 1，硬件完成后清 0；
 *                  读命令：软件清 0，硬件完成后置 1。
 *     bit[30:15] : OCP 地址（16 位）
 *     bit[15:0]  : 数据
 *   轮询粒度照 Linux `rtl_loop_wait_low/high(&rtl_ocp_gphy_cond, 25, 10)`
 *   = 最多 10 次、每次间隔 25 µs（r8169_main.c:1116-1139）。
 *
 *   地址换算：
 *     标准 MII 寄存器 → 0xa400 + 2*reg        （OCP_STD_PHY_BASE = 0xa400）
 *     分页 PHY 寄存器 → (page << 4) | ((reg - 0x10) * 2)
 *   两者都出自 Linux `r8168g_mdio_write/read`（r8169_main.c:1249-1274）。
 *
 * 正规 bring-up（本文件 reset_and_autoneg）
 * ----------------------------------------
 *   1. BMCR = RESET | ANRESTART（顺带清 PDOWN/ISOLATE）；
 *   2. 轮询 RESET 自清（Linux genphy_soft_reset: 50ms × 12 = 600ms）；
 *   3. 写通告：ADVERTISE=0x0de1（10/100 全双工+半双工+PAUSE）、
 *      CTRL1000=0x0300（1000 全双工+半双工）；
 *   4. BMCR |= ANENABLE | ANRESTART；
 *   5. 轮询 BMSR.LSTATUS（千兆自协商典型 2~3 s，预算由调用方给）。
 *
 * 正规下电（power_down）
 * ----------------------
 *   BMCR |= PDOWN（Linux genphy_suspend 就这一条，phy_device.c:2789-2793）。
 *   顺序上 Linux 先 phy_stop(→PDOWN) 再 MAC 收流/复位，本驱动照做。
 *
 * 尚未覆盖（留给后续）：
 *   · 厂商 trim 固件（rtl8168h-2.fw）——由 r8169_phy_fw 播放，见调用方；
 *   · ERI/MAC-OCP 侧调优（0x5f0/0xc0/0xb8/0xdc、OCP 0xe056…）：链路不依赖，
 *     但“全量正式”要求下应逐步补齐，逐条需要真机验证。
 */
#include <stdint.h>

#include "abi/src_loc.h"

namespace r8169 {

class controller;
class platform;

class phy {
public:
    phy(platform& plat, controller& ctl);

    /// GPHY_OCP 通道可用性（窗口必须覆盖 0xb8+4）。
    bool usable() const;

    // ── 访问原语（地址已是 OCP 地址）───────────────────────────
    bool ocp_read(uint32_t addr, uint16_t* out);
    bool ocp_write(uint32_t addr, uint16_t val);

    // ── 标准 MII（0x00..0x1f）─────────────────────────────────
    bool mii_read(uint32_t reg, uint16_t* out) { return ocp_read(mii_addr(reg), out); }
    bool mii_write(uint32_t reg, uint16_t val) { return ocp_write(mii_addr(reg), val); }

    // ── MAC OCP 通道（OCPDR 0xb0，用于厂商固件里的 MAC 段）────────
    //   与 GPHY 通道是**两套寄存器**：OCPDR 单次写即完成，无 flag 轮询
    //   （Linux __r8168_mac_ocp_write/read，r8169_main.c:1141-1166）。
    bool mac_ocp_read(uint32_t reg, uint16_t* out);
    bool mac_ocp_write(uint32_t reg, uint16_t val);

    // ── 分页 PHY（reg 取 0x10..0x1f）──────────────────────────
    bool paged_read(uint32_t page, uint32_t reg, uint16_t* out);
    bool paged_write(uint32_t page, uint32_t reg, uint16_t val);

    /**
     * 正规 bring-up：PHY 软复位 → 写通告 → 重启自协商 → 等链路。
     * @param link_timeout_ms 等链路的预算（建议 3500~4000；千兆自协商 2~3 s）
     * @param waited_ms  输出：等链路实际耗时（未起 = 用满预算）
     * @param up         输出：结束时链路是否 up
     * @return 0 = 复位/通告/自协商启动都成功（链路是否 up 看 *up）；
     *         非 0 = SRC_LOC()，失败点已打日志。
     */
    loc_code_t reset_and_autoneg(uint32_t link_timeout_ms,
                                 uint32_t* waited_ms, bool* up);

    /// 只轮询链路（BMSR.LSTATUS，读两次消抖）。
    loc_code_t wait_link(uint32_t timeout_ms, uint32_t* waited_ms, bool* up);

    /// 读一次链路状态：link / aneg_done / bmsr 原值（日志用）。
    bool read_status(bool* link, bool* aneg_done, uint16_t* bmsr_raw);

    /// 正规下电：BMCR |= PDOWN。失败 → SRC_LOC()。
    loc_code_t power_down();

    // 常量（与 Linux 同名同值）
    static constexpr uint32_t MII_BMCR = 0x00;
    static constexpr uint32_t MII_BMSR = 0x01;
    static constexpr uint32_t MII_ADVERTISE = 0x04;
    static constexpr uint32_t MII_CTRL1000 = 0x09;
    static constexpr uint16_t BMCR_RESET = 0x8000;
    static constexpr uint16_t BMCR_ANENABLE = 0x1000;
    static constexpr uint16_t BMCR_PDOWN = 0x0800;
    static constexpr uint16_t BMCR_ISOLATE = 0x0400;
    static constexpr uint16_t BMCR_ANRESTART = 0x0200;
    static constexpr uint16_t BMSR_LSTATUS = 0x0004;
    static constexpr uint16_t BMSR_ANEGCOMPLETE = 0x0020;
    static constexpr uint32_t OCP_STD_PHY_BASE = 0xa400;

    /// 复位自清预算：50 ms × 12（Linux genphy_soft_reset）。
    static constexpr uint32_t kResetPollCount = 12;
    static constexpr uint32_t kResetPollIntervalMs = 50;

private:
    static constexpr uint32_t mii_addr(uint32_t reg)
    {
        return OCP_STD_PHY_BASE + reg * 2u;
    }

    platform& plat_;
    controller& ctl_;
};

} // namespace r8169
