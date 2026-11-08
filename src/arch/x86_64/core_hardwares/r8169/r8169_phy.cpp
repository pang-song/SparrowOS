// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

/**
 * r8169_phy.cpp — RTL8168H PHY 正规 bring-up / 下电（第二跳 2d）
 *
 * 契约、通道选择与 Linux 出处见 r8169_phy.h 头注释。实现上只有三条纪律：
 *   ① 只走 GPHY_OCP(0xb8)，不碰 PHYAR；
 *   ② 每次间接访问都必须等 flag 翻转，超时立刻失败（不重试、不猜值）；
 *   ③ 失败点先打人话（含地址/读写值/耗时），再 SRC_LOC()。
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;

namespace r8169 {

namespace {

constexpr uint32_t kOcpFlag = 0x80000000u;
constexpr uint32_t kOcpPollCount = 10;      // Linux: rtl_loop_wait(..., 25, 10)
constexpr uint32_t kOcpPollIntervalUs = 25;
constexpr uint16_t kAdvertise10_100 = 0x0de1;  // 10/100 全双工+半双工+PAUSE+selector
constexpr uint16_t kCtrl1000Both = 0x0300;     // 1000 全双工 + 半双工

} // namespace

phy::phy(platform& plat, controller& ctl)
    : plat_(plat), ctl_(ctl)
{
}

bool phy::usable() const
{
    return ctl_.usable() && ctl_.r32(R::GPHY_OCP) != 0xFFFFFFFFu;
}

bool phy::ocp_write(uint32_t addr, uint16_t val)
{
    const uint32_t cmd = kOcpFlag | ((addr & 0xFFFFu) << 15) | val;
    ctl_.w32(R::GPHY_OCP, cmd);
    for (uint32_t i = 0; i < kOcpPollCount; ++i) {
        if ((ctl_.r32(R::GPHY_OCP) & kOcpFlag) == 0) return true;
        plat_.delay_us(kOcpPollIntervalUs);
    }
    plat_.log(log_level::error,
              "phy: GPHY_OCP write timeout addr=0x%04x val=0x%04x "
              "(gphy_ocp=0x%08x)",
              static_cast<unsigned>(addr), static_cast<unsigned>(val),
              static_cast<unsigned>(ctl_.r32(R::GPHY_OCP)));
    return false;
}

bool phy::ocp_read(uint32_t addr, uint16_t* out)
{
    ctl_.w32(R::GPHY_OCP, (addr & 0xFFFFu) << 15);
    for (uint32_t i = 0; i < kOcpPollCount; ++i) {
        const uint32_t v = ctl_.r32(R::GPHY_OCP);
        if ((v & kOcpFlag) != 0) {
            if (out != nullptr) *out = static_cast<uint16_t>(v & 0xFFFFu);
            return true;
        }
        plat_.delay_us(kOcpPollIntervalUs);
    }
    plat_.log(log_level::error,
              "phy: GPHY_OCP read timeout addr=0x%04x (gphy_ocp=0x%08x)",
              static_cast<unsigned>(addr),
              static_cast<unsigned>(ctl_.r32(R::GPHY_OCP)));
    return false;
}

// MAC OCP：一次 32 位写即完成，读是“再写一次地址、立刻回读”。
// 注意这条通道**没有** flag 等待，也不走 GPHY_OCP(0xb8)。
bool phy::mac_ocp_write(uint32_t reg, uint16_t val)
{
    if ((reg & 0xFFFF0001u) != 0) return false;   // rtl_ocp_reg_failure
    ctl_.w32(R::OCPDR, kOcpFlag | ((reg & 0xFFFFu) << 15) | val);
    return true;
}

bool phy::mac_ocp_read(uint32_t reg, uint16_t* out)
{
    if ((reg & 0xFFFF0001u) != 0) return false;
    ctl_.w32(R::OCPDR, (reg & 0xFFFFu) << 15);
    const uint32_t v = ctl_.r32(R::OCPDR);
    if (out != nullptr) *out = static_cast<uint16_t>(v & 0xFFFFu);
    return true;
}

bool phy::paged_read(uint32_t page, uint32_t reg, uint16_t* out)
{
    if (reg < 0x10u || reg > 0x1Fu) return false;   // 分页访问只覆盖 0x10..0x1f
    return ocp_read((page << 4) | ((reg - 0x10u) * 2u), out);
}

bool phy::paged_write(uint32_t page, uint32_t reg, uint16_t val)
{
    if (reg < 0x10u || reg > 0x1Fu) return false;
    return ocp_write((page << 4) | ((reg - 0x10u) * 2u), val);
}

bool phy::read_status(bool* link, bool* aneg_done, uint16_t* bmsr_raw)
{
    uint16_t bmsr = 0;
    if (!mii_read(MII_BMSR, &bmsr)) return false;
    // BMSR 的 link/自协商位是“读后锁存”的，Linux 也是连读两次取第二次。
    uint16_t again = 0;
    if (!mii_read(MII_BMSR, &again)) return false;
    if (link != nullptr) *link = (again & BMSR_LSTATUS) != 0;
    if (aneg_done != nullptr) *aneg_done = (again & BMSR_ANEGCOMPLETE) != 0;
    if (bmsr_raw != nullptr) *bmsr_raw = again;
    return true;
}

loc_code_t phy::wait_link(uint32_t timeout_ms, uint32_t* waited_ms, bool* up)
{
    if (waited_ms != nullptr) *waited_ms = 0;
    if (up != nullptr) *up = false;
    if (!usable()) return SRC_LOC();

    const uint64_t start = plat_.now_us();
    uint32_t last_log_ms = 0;
    for (;;) {
        bool link = false;
        bool aneg = false;
        uint16_t bmsr = 0;
        if (!read_status(&link, &aneg, &bmsr)) {
            plat_.log(log_level::error, "phy: wait_link: BMSR read failed");
            return SRC_LOC();
        }
        const uint32_t elapsed_ms =
            static_cast<uint32_t>((plat_.now_us() - start) / 1000ull);
        if (link) {
            if (waited_ms != nullptr) *waited_ms = elapsed_ms;
            if (up != nullptr) *up = true;
            plat_.log(log_level::info,
                      "phy: link up after %u ms (bmsr=0x%04x aneg=%u)",
                      static_cast<unsigned>(elapsed_ms),
                      static_cast<unsigned>(bmsr), aneg ? 1u : 0u);
            return 0;
        }
        // 每 ~1 s 打一行进度：真机上链路通常 2~3 s 起，卡死时也要能看出卡多久。
        if (elapsed_ms >= last_log_ms + 1000u) {
            last_log_ms = elapsed_ms;
            plat_.log(log_level::info,
                      "phy: waiting link... %u ms (bmsr=0x%04x aneg=%u)",
                      static_cast<unsigned>(elapsed_ms),
                      static_cast<unsigned>(bmsr), aneg ? 1u : 0u);
        }
        if (elapsed_ms >= timeout_ms) {
            if (waited_ms != nullptr) *waited_ms = elapsed_ms;
            plat_.log(log_level::error,
                      "phy: link did NOT come up within %u ms "
                      "(bmsr=0x%04x aneg=%u) — check cable / peer",
                      static_cast<unsigned>(timeout_ms),
                      static_cast<unsigned>(bmsr), aneg ? 1u : 0u);
            return 0;   // 链路没起不是“调用失败”，由 *up == false 表达
        }
        plat_.delay_us(100000);   // 100 ms 轮询（Linux phylib 的量级）
    }
}

loc_code_t phy::reset_and_autoneg(uint32_t link_timeout_ms,
                                  uint32_t* waited_ms, bool* up)
{
    if (!usable()) return SRC_LOC();

    // ① PHY 软复位：RESET | ANRESTART，并要求清 ISOLATE。
    //    这一步同时清掉 PDOWN —— 上一轮 power_down 之后必须靠它唤醒。
    if (!mii_write(MII_BMCR,
                   static_cast<uint16_t>(BMCR_RESET | BMCR_ANRESTART))) {
        plat_.log(log_level::error, "phy: BMCR reset write failed");
        return SRC_LOC();
    }

    // ② 等 RESET 自清（Linux genphy_soft_reset：50 ms × 12 = 600 ms）。
    uint32_t polls = 0;
    uint16_t bmcr = 0;
    for (;;) {
        if (!mii_read(MII_BMCR, &bmcr)) {
            plat_.log(log_level::error, "phy: BMCR read-back failed");
            return SRC_LOC();
        }
        ++polls;
        if ((bmcr & BMCR_RESET) == 0) break;
        if (polls >= kResetPollCount) {
            plat_.log(log_level::error,
                      "phy: BMCR.RESET did not self-clear within %u x %u ms "
                      "(bmcr=0x%04x)",
                      static_cast<unsigned>(kResetPollCount),
                      static_cast<unsigned>(kResetPollIntervalMs),
                      static_cast<unsigned>(bmcr));
            return SRC_LOC();
        }
        plat_.delay_us(kResetPollIntervalMs * 1000u);
    }
    plat_.log(log_level::info,
              "phy: reset done after %u poll(s) (bmcr=0x%04x)",
              static_cast<unsigned>(polls), static_cast<unsigned>(bmcr));

    // ③ 通告能力：10/100 全双工+半双工+PAUSE，千兆全双工+半双工。
    if (!mii_write(MII_ADVERTISE, kAdvertise10_100) ||
        !mii_write(MII_CTRL1000, kCtrl1000Both)) {
        plat_.log(log_level::error, "phy: advertise write failed");
        return SRC_LOC();
    }

    // ④ 启动自协商：ANENABLE | ANRESTART。
    if (!mii_read(MII_BMCR, &bmcr)) return SRC_LOC();
    if (!mii_write(MII_BMCR,
                   static_cast<uint16_t>((bmcr & ~BMCR_ISOLATE) |
                                         BMCR_ANENABLE | BMCR_ANRESTART))) {
        plat_.log(log_level::error, "phy: ANRESTART write failed");
        return SRC_LOC();
    }
    plat_.log(log_level::info,
              "phy: autoneg restarted (advertise=0x%04x ctrl1000=0x%04x)",
              static_cast<unsigned>(kAdvertise10_100),
              static_cast<unsigned>(kCtrl1000Both));

    // ⑤ 等链路（失败由 *up 表达，不是错误码）。
    return wait_link(link_timeout_ms, waited_ms, up);
}

loc_code_t phy::power_down()
{
    if (!usable()) return SRC_LOC();

    uint16_t bmcr = 0;
    if (!mii_read(MII_BMCR, &bmcr)) {
        plat_.log(log_level::error, "phy: power_down: BMCR read failed");
        return SRC_LOC();
    }
    if (!mii_write(MII_BMCR, static_cast<uint16_t>(bmcr | BMCR_PDOWN))) {
        plat_.log(log_level::error, "phy: power_down: BMCR write failed");
        return SRC_LOC();
    }
    uint16_t back = 0;
    if (mii_read(MII_BMCR, &back) &&
        ((back & BMCR_PDOWN) != 0)) {
        plat_.log(log_level::info,
                  "phy: powered down (bmcr 0x%04x -> 0x%04x)",
                  static_cast<unsigned>(bmcr), static_cast<unsigned>(back));
    } else {
        plat_.log(log_level::warn,
                  "phy: power_down written but readback=0x%04x "
                  "(PDOWN bit not observable)",
                  static_cast<unsigned>(back));
    }
    return 0;
}

} // namespace r8169
