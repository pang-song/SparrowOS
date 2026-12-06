/**
 * device_v1_phy.cpp — PHY 段：GPHY_OCP 访问 / 厂商固件播放 / 复位 /
 * 自协商 / 链路观测（r8169 设备对象 v1）
 *
 * 为什么单独一个 TU
 * ----------------
 *   PHY 是「链路能不能起」的唯一来源；链路没起时 MAC 会攥住 TX 描述符，
 *   继续开 TX 只会产出假失败（Q7）。把 PHY 段独立出来后，`online()` 的
 *   顺序读起来就是一句话：静默 → PHY → 再静默 → TX → 中断。
 *
 * 三条硬件纪律（真机已证，不是风格）
 * --------------------------------
 *   1. 8168H 的 PHY **只走 GPHY_OCP(0xb8)**，不碰老 8169 的 PHYAR(0x60)。
 *   2. 每次 GPHY OCP 访问都必须等 FLAG 翻转；超时立刻失败（10 × 25 µs），
 *      不重试、不猜值。
 *   3. 固件里的通道只能由 `PHY_MDIO_CHG` 显式切换；不能靠 page 值猜
 *      （真机首跑翻车：把合法的 MAC 写入当非法拒掉）。
 *
 * 执行上下文
 * ----------
 *   `phy_bringup()` 要求线程上下文且允许睡眠：自协商/链路等待是 100 ms
 *   量级的 `kthread_sleep_hres`，不是忙等。panic 路径不能复用本文件。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"

#include "Scheduler/kthread_abi.h"                    // kthread_sleep_hres
#include "ktime.h"                                    // microsecond_polling
#include "log/printk.h"                               // klog::level

namespace {

namespace regs = r8169_abi::regs;
namespace rbits = r8169_abi::bits;
namespace phyabi = r8169_abi::phy;
namespace fwabi = r8169_abi::fw;

// 链路稳定窗口（v1 剪枝：只在 online 等一次，之后整个生命周期不再判链路）。
// 物理事实：本端 PHY 报 link up ≠ 线上已可收——对端驱动在链路建立后还要
// 重编程 RX（秒级窗口）。实机复跑实测：本端 link-up 到对端 RX 就绪差 ≈2.5 s，
// 期间发出的 L2 裸帧全部丢失（无重传兜底）。3000 ms 覆盖该窗口。
constexpr uint32_t kLinkSettleMs = 3000u;
// 稳定性等待总预算：窗口内反复翻链路时，超过预算即判 online 失败，
// 不带半稳链路进 tx_ready。
constexpr uint32_t kLinkStableBudgetMs = 10000u;
// 稳定性轮询间隔（与 phy_wait_link 同量级）
constexpr uint32_t kStablePollMs = 100u;

// GPHY_OCP 访问预算（Linux rtl_loop_wait 的量级）
constexpr uint32_t kOcpPollCount      = 10;
constexpr uint32_t kOcpPollIntervalUs = 25;

// ERI / EPHY 窗口预算（照 Linux：ERI 100×100 µs，EPHY 10×10 µs + 10 µs 尾延迟）
constexpr uint32_t kEriPollCount       = 100;
constexpr uint32_t kEriPollIntervalUs  = 100;
constexpr uint32_t kEphyPollCount      = 10;
constexpr uint32_t kEphyPollIntervalUs = 10;

// 固件头布局（r8169_firmware.hpp 的 packed fw_info）
constexpr uint32_t kFwInfoBytes = 45;
constexpr uint32_t kOffMagic   = 0;
constexpr uint32_t kOffStart   = 36;
constexpr uint32_t kOffLen     = 40;
constexpr uint32_t kActionBytes = 4;

// 标准 MII 页（page 选择器写 0 时回到它）
constexpr uint32_t kStdPage = 0xa40;

// 自协商通告
constexpr uint16_t kAdvertise = static_cast<uint16_t>(
    phyabi::ADVERTISE_ALL | phyabi::ADVERTISE_CSMA |
    phyabi::ADVERTISE_PAUSE_CAP | phyabi::ADVERTISE_PAUSE_ASYM);
constexpr uint16_t kCtrl1000 = static_cast<uint16_t>(
    phyabi::ADVERTISE_1000FULL | phyabi::ADVERTISE_1000HALF);

inline uint32_t rd_le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// GPHY_OCP / MAC OCP / MII
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::phy_ocp_usable() const
{
    if (regs_ == nullptr)
        return false;
    return read_reg(regs::GPHY_OCP) != 0xFFFFFFFFu;
}

bool r8169_device_v1_t::gphy_ocp_write(uint32_t addr, uint16_t val)
{
    if (regs_ == nullptr)
        return false;

    // 写：FLAG=1 | addr<<15 | data；硬件完成后自清 FLAG。
    write_reg(regs::GPHY_OCP,
              rbits::OCPAR_FLAG | ((addr & 0xFFFFu) << 15) | val);
    for (uint32_t i = 0; i < kOcpPollCount; ++i) {
        if ((read_reg(regs::GPHY_OCP) & rbits::OCPAR_FLAG) == 0)
            return true;
        ktime::microsecond_polling(kOcpPollIntervalUs);
    }
    log_line(klog::level::ERROR,
             "phy: GPHY_OCP write timeout addr=0x%04x val=0x%04x (ocp=0x%08x)",
             static_cast<unsigned>(addr), static_cast<unsigned>(val),
             static_cast<unsigned>(read_reg(regs::GPHY_OCP)));
    return false;
}

bool r8169_device_v1_t::gphy_ocp_read(uint32_t addr, uint16_t* out)
{
    if (regs_ == nullptr || out == nullptr)
        return false;

    // 读：先写 addr<<15（FLAG=0），硬件完成后置 FLAG，数据在低 16 位。
    write_reg(regs::GPHY_OCP, (addr & 0xFFFFu) << 15);
    for (uint32_t i = 0; i < kOcpPollCount; ++i) {
        const uint32_t v = read_reg(regs::GPHY_OCP);
        if ((v & rbits::OCPAR_FLAG) != 0) {
            *out = static_cast<uint16_t>(v & 0xFFFFu);
            return true;
        }
        ktime::microsecond_polling(kOcpPollIntervalUs);
    }
    log_line(klog::level::ERROR,
             "phy: GPHY_OCP read timeout addr=0x%04x (ocp=0x%08x)",
             static_cast<unsigned>(addr),
             static_cast<unsigned>(read_reg(regs::GPHY_OCP)));
    return false;
}

bool r8169_device_v1_t::mac_ocp_write(uint32_t reg, uint16_t val)
{
    if (regs_ == nullptr || (reg & 0xFFFF0001u) != 0)
        return false;
    // MAC OCP：单次写完成，无 FLAG 轮询。
    write_reg(regs::OCPDR,
              rbits::OCPDR_WRITE_CMD | ((reg & 0xFFFFu) << 15) | val);
    return true;
}

bool r8169_device_v1_t::mac_ocp_read(uint32_t reg, uint16_t* out)
{
    if (regs_ == nullptr || out == nullptr || (reg & 0xFFFF0001u) != 0)
        return false;
    write_reg(regs::OCPDR, (reg & 0xFFFFu) << 15);
    *out = static_cast<uint16_t>(read_reg(regs::OCPDR) & 0xFFFFu);
    return true;
}

bool r8169_device_v1_t::mac_ocp_modify(uint32_t reg, uint16_t mask, uint16_t set)
{
    uint16_t v = 0;
    if (!mac_ocp_read(reg, &v))
        return false;
    return mac_ocp_write(reg, static_cast<uint16_t>((v & ~mask) | set));
}

// ── 分页 PHY 读-改-写 / 内部参数窗口 ─────────────────────────────
// Linux `phy_modify_paged` 与 `r8168g_phy_param` 的等价物。两者都落在
// GPHY_OCP 的 16 位地址空间里，不需要维护“当前页”状态：本驱动一律传
// 完整页地址（`paged_phy_addr(page, reg)`），页选择寄存器只由固件播放器
// 当作内部状态吸收。

bool r8169_device_v1_t::gphy_modify_paged(uint32_t page, uint32_t reg,
                                          uint16_t mask, uint16_t set)
{
    const uint32_t addr = phyabi::paged_phy_addr(page, reg);
    uint16_t v = 0;
    if (!gphy_ocp_read(addr, &v))
        return false;
    return gphy_ocp_write(addr, static_cast<uint16_t>((v & ~mask) | set));
}

/**
 * Linux `r8168g_phy_param(parm, mask, val)`：
 *   phy_select_page(0x0a43); __phy_write(0x13, parm);
 *   __phy_modify(0x14, mask, val); phy_restore_page();
 *
 * 即“先往页 0x0a43 的 0x13 写内部参数地址，再对 0x14 做读-改-写”。
 * 固件播放器走的是同一个窗口（只是它用绝对地址），所以顺序上必须
 * 在固件之后执行 —— 否则会被固件里的写入覆盖。
 */
bool r8169_device_v1_t::gphy_param(uint16_t parm, uint16_t mask, uint16_t set)
{
    constexpr uint32_t kPage = 0x0a43u;
    if (!gphy_ocp_write(phyabi::paged_phy_addr(kPage, 0x13u), parm))
        return false;
    return gphy_modify_paged(kPage, 0x14u, mask, set);
}

/**
 * Linux `rtl8168h_2_get_adc_bias_ioffset()`（r8169_main.c:2516）：
 *   mac_ocp_write(0xdd02, 0x807d); data1 = mac_ocp_read(0xdd02);
 *   data2 = mac_ocp_read(0xdd00);
 *   ioffset = ((data2 >> 1) & 0x7ff8) | (data2 & 0x0007);
 *   if (data1 & BIT(7)) ioffset |= BIT(15);
 *
 * 单位与物理含义未公开；照抄参考驱动的位拼法即可，不做“解释”。
 */
bool r8169_device_v1_t::adc_bias_ioffset(uint16_t* out)
{
    if (out == nullptr)
        return false;
    if (!mac_ocp_write(0xdd02u, 0x807du))
        return false;
    uint16_t data1 = 0;
    uint16_t data2 = 0;
    if (!mac_ocp_read(0xdd02u, &data1))
        return false;
    if (!mac_ocp_read(0xdd00u, &data2))
        return false;

    uint16_t ioffset = static_cast<uint16_t>(((data2 >> 1) & 0x7ff8u) |
                                             (data2 & 0x0007u));
    if ((data1 & (1u << 7)) != 0)
        ioffset = static_cast<uint16_t>(ioffset | (1u << 15));
    *out = ioffset;
    return true;
}

/**
 * Linux `rtl8168h_2_hw_phy_config()` 在 `r8169_apply_firmware()` 之后的
 * **9 条**代码级补丁（VER_46/VER_48 共用）。逐条对应、不合并：
 *
 *   ① r8168g_phy_param(0x808a, 0x003f, 0x000a)   CHIN EST 参数（信道估计）
 *   ② r8168g_phy_param(0x0811, 0, 0x0800)        开 R-tune / PGA-retune
 *   ③ phy_modify_paged(0x0a42, 0x16, 0, BIT(1))  R-tune 配套
 *   ④ phy_modify_paged(0x0a44, 0x11, 0, BIT(11)) 使能 GPHY 10M
 *   ⑤ adc_bias_ioffset() → phy_write_paged(0x0bcf, 0x16)   ADC bias 校准
 *   ⑥ rlen → phy_write_paged(0x0bcd, 0x17)       TX LPF 拐点频率
 *   ⑦ phy_modify_paged(0x0a44, 0x11, BIT(7), 0)  关 PHY PFM 模式
 *   ⑧ phy_modify_paged(0x0a43, 0x10, BIT(0), 0)  关 10M PLL off
 *   ⑨ phy_modify_paged(0x0a43, 0x10, BIT(2), 0)  关 ALDPS（链路断开省电）
 *   ⑩ rtl8168g_config_eee_phy()                  关 EEE
 *
 * 固件 blob 本身只写内部参数 a000..a01a / b820.. 等地址（0x13/0x14 窗口），
 * 不含上述任何一条 —— 2026-12-02 解码 `rtl8168h-2.fw`（976 B / 211 action）
 * 逐条核对过，所以这 9 条是纯粹的缺口，不是与固件重复。
 *
 * 失败策略：①②③④⑥⑦⑧⑨⑩ 是参考驱动的必备写入，失败即中止 bring-up；
 * ⑤ 依赖 MAC OCP 标定值，读不到时跳过并留 WARNING（不写垃圾值）。
 */
loc_code_t r8169_device_v1_t::phy_config_8168h_tail()
{
    // ① CHIN EST 参数更新
    if (!gphy_param(0x808au, 0x003fu, 0x000au)) {
        log_line(klog::level::ERROR, "phy: 0x808a CHIN EST write failed");
        return SRC_LOC();
    }

    // ② 开 R-tune & PGA-retune
    if (!gphy_param(0x0811u, 0x0000u, 0x0800u)) {
        log_line(klog::level::ERROR, "phy: 0x0811 R-tune enable failed");
        return SRC_LOC();
    }

    // ③ R-tune 配套
    if (!gphy_modify_paged(0x0a42u, 0x16u, 0x0000u, 0x0002u)) {
        log_line(klog::level::ERROR, "phy: 0x0a42/0x16 R-tune pair failed");
        return SRC_LOC();
    }

    // ④ 使能 GPHY 10M
    if (!gphy_modify_paged(0x0a44u, 0x11u, 0x0000u,
                           static_cast<uint16_t>(1u << 11))) {
        log_line(klog::level::ERROR, "phy: 0x0a44/0x11 10M enable failed");
        return SRC_LOC();
    }

    // ⑤ ADC bias 校准（先读 MAC OCP 的标定值，再写 PHY）
    {
        uint16_t ioffset = 0xFFFFu;
        if (adc_bias_ioffset(&ioffset) && ioffset != 0xFFFFu) {
            if (!gphy_ocp_write(phyabi::paged_phy_addr(0x0bcfu, 0x16u),
                                ioffset)) {
                log_line(klog::level::ERROR,
                         "phy: 0x0bcf/0x16 adc bias write failed (0x%04x)",
                         static_cast<unsigned>(ioffset));
                return SRC_LOC();
            }
            log_line(klog::level::INFO,
                     "phy: adc bias ioffset=0x%04x",
                     static_cast<unsigned>(ioffset));
        } else {
            log_line(klog::level::WARNING,
                     "phy: adc bias readback failed (mac ocp 0xdd02/0xdd00); "
                     "skip 0x0bcf/0x16");
        }
    }

    // ⑥ rlen（TX LPF 拐点频率）：由 0x0bcd/0x16 低 4 位算，写 0x0bcd/0x17
    {
        uint16_t rd = 0;
        if (!gphy_ocp_read(phyabi::paged_phy_addr(0x0bcd, 0x16), &rd)) {
            log_line(klog::level::ERROR, "phy: rlen source read failed");
            return SRC_LOC();
        }
        const uint16_t nib = static_cast<uint16_t>(rd & 0x000fu);
        const uint16_t rlen = (nib > 3u) ? static_cast<uint16_t>(nib - 3u) : 0u;
        const uint16_t packed = static_cast<uint16_t>(
            rlen | static_cast<uint16_t>(rlen << 4) |
            static_cast<uint16_t>(rlen << 8) |
            static_cast<uint16_t>(rlen << 12));
        if (!gphy_ocp_write(phyabi::paged_phy_addr(0x0bcd, 0x17), packed)) {
            log_line(klog::level::ERROR, "phy: rlen write failed");
            return SRC_LOC();
        }
        log_line(klog::level::INFO,
                 "phy: rlen=0x%04x (low nibble 0x%x of 0x0bcd/0x16)",
                 static_cast<unsigned>(packed), static_cast<unsigned>(nib));
    }

    // ⑦ 关 PHY PFM 模式（电源）
    if (!gphy_modify_paged(0x0a44u, 0x11u, static_cast<uint16_t>(1u << 7), 0u)) {
        log_line(klog::level::ERROR, "phy: 0x0a44/0x11 PFM disable failed");
        return SRC_LOC();
    }

    // ⑧ 关 10M PLL off（电源）
    if (!gphy_modify_paged(0x0a43u, 0x10u, static_cast<uint16_t>(1u << 0), 0u)) {
        log_line(klog::level::ERROR, "phy: 0x0a43/0x10 10M PLL failed");
        return SRC_LOC();
    }

    // ⑨ ALDPS（链路断开省电，rtl8168g_disable_aldps）
    if (!gphy_modify_paged(0x0a43u, 0x10u, static_cast<uint16_t>(1u << 2), 0u)) {
        log_line(klog::level::ERROR, "phy: 0x0a43/0x10 ALDPS disable failed");
        return SRC_LOC();
    }

    // ⑩ 关 EEE（rtl8168g_config_eee_phy：页 0x0a43 reg 0x11 清 bit4）
    if (!gphy_modify_paged(0x0a43u, 0x11u, static_cast<uint16_t>(1u << 4), 0u)) {
        log_line(klog::level::ERROR, "phy: 0x0a43/0x11 EEE disable failed");
        return SRC_LOC();
    }

    log_line(klog::level::INFO,
             "phy: 8168h_2 config tail applied (9 params + eee)");
    return 0;
}

// ── ERI（ExGMAC 扩展空间）────────────────────────────────────────
// Linux `_rtl_eri_write/_rtl_eri_read` 的等价物。写：ERIDR 先落值，再写
// ERIAR（含 WRITE 命令 + byte-enable mask + 地址），硬件完成后自清 FLAG。
// 读：ERIAR 只写地址（READ 命令 + 全 mask），完成后 FLAG 置位，数据在 ERIDR。

bool r8169_device_v1_t::eri_write(uint32_t addr, uint32_t mask, uint32_t val)
{
    if (regs_ == nullptr || (addr & 3u) != 0 || mask == 0)
        return false;

    write_reg(regs::ERIDR, val);
    write_reg(regs::ERIAR,
              rbits::ERIAR_WRITE_CMD | rbits::ERIAR_EXGMAC | mask | addr);
    for (uint32_t i = 0; i < kEriPollCount; ++i) {
        if ((read_reg(regs::ERIAR) & rbits::ERIAR_FLAG) == 0)
            return true;
        ktime::microsecond_polling(kEriPollIntervalUs);
    }
    log_line(klog::level::ERROR,
             "eri: write timeout addr=0x%x mask=0x%x val=0x%08x",
             static_cast<unsigned>(addr), static_cast<unsigned>(mask),
             static_cast<unsigned>(val));
    return false;
}

bool r8169_device_v1_t::eri_read(uint32_t addr, uint32_t* out)
{
    if (regs_ == nullptr || out == nullptr || (addr & 3u) != 0)
        return false;

    write_reg(regs::ERIAR,
              rbits::ERIAR_READ_CMD | rbits::ERIAR_EXGMAC |
              rbits::ERIAR_MASK_1111 | addr);
    for (uint32_t i = 0; i < kEriPollCount; ++i) {
        if ((read_reg(regs::ERIAR) & rbits::ERIAR_FLAG) != 0) {
            *out = read_reg(regs::ERIDR);
            return true;
        }
        ktime::microsecond_polling(kEriPollIntervalUs);
    }
    log_line(klog::level::ERROR, "eri: read timeout addr=0x%x",
             static_cast<unsigned>(addr));
    return false;
}

bool r8169_device_v1_t::eri_modify(uint32_t addr, uint32_t set, uint32_t clear)
{
    uint32_t v = 0;
    if (!eri_read(addr, &v))
        return false;
    return eri_write(addr, rbits::ERIAR_MASK_1111,
                     (v & ~clear) | set);
}

// ── EPHY（MAC 侧内嵌 PHY，EPHYAR 窗口）────────────────────────────
// Linux `rtl_ephy_write`：写 FLAG 置位、完成后硬件自清；写完固定 udelay(10)。
// 读：只写地址，等 FLAG 置位后取低 16 位。

bool r8169_device_v1_t::ephy_read(uint32_t reg, uint16_t* out)
{
    if (regs_ == nullptr || out == nullptr || reg > 0x1fu)
        return false;

    write_reg(regs::EPHYAR,
              (reg & rbits::EPHYAR_REG_MASK) << rbits::EPHYAR_REG_SHIFT);
    for (uint32_t i = 0; i < kEphyPollCount; ++i) {
        const uint32_t v = read_reg(regs::EPHYAR);
        if ((v & rbits::EPHYAR_FLAG) != 0) {
            *out = static_cast<uint16_t>(v & rbits::EPHYAR_DATA_MASK);
            return true;
        }
        ktime::microsecond_polling(kEphyPollIntervalUs);
    }
    log_line(klog::level::ERROR, "ephy: read timeout reg=0x%x",
             static_cast<unsigned>(reg));
    return false;
}

bool r8169_device_v1_t::ephy_write(uint32_t reg, uint16_t val)
{
    if (regs_ == nullptr || reg > 0x1fu)
        return false;

    write_reg(regs::EPHYAR,
              rbits::EPHYAR_WRITE_CMD |
              (static_cast<uint32_t>(val) & rbits::EPHYAR_DATA_MASK) |
              ((reg & rbits::EPHYAR_REG_MASK) << rbits::EPHYAR_REG_SHIFT));
    for (uint32_t i = 0; i < kEphyPollCount; ++i) {
        if ((read_reg(regs::EPHYAR) & rbits::EPHYAR_FLAG) == 0) {
            ktime::microsecond_polling(10);   // Linux 的 udelay(10)
            return true;
        }
        ktime::microsecond_polling(kEphyPollIntervalUs);
    }
    log_line(klog::level::ERROR, "ephy: write timeout reg=0x%x val=0x%04x",
             static_cast<unsigned>(reg), static_cast<unsigned>(val));
    return false;
}

bool r8169_device_v1_t::mii_read(uint32_t reg, uint16_t* out)
{
    if (reg > 0x1fu)
        return false;
    return gphy_ocp_read(phyabi::std_mii_addr(reg), out);
}

bool r8169_device_v1_t::mii_write(uint32_t reg, uint16_t val)
{
    if (reg > 0x1fu)
        return false;
    return gphy_ocp_write(phyabi::std_mii_addr(reg), val);
}

// ════════════════════════════════════════════════════════════════
// 厂商固件播放
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::play_firmware(const r8169_blob_desc& fw)
{
    if (!fw.valid())
        return false;

    const uint8_t* data = fw.data;
    const uint32_t bytes = fw.bytes;

    // ① 头：本工程只认 magic==0 的带头形态（与 Linux 一致）。
    if (bytes < kFwInfoBytes || rd_le32(data + kOffMagic) != 0)
        return false;

    uint8_t sum = 0;
    for (uint32_t i = 0; i < bytes; ++i)
        sum = static_cast<uint8_t>(sum + data[i]);
    if (sum != 0)
        return false;

    const uint32_t start = rd_le32(data + kOffStart);
    const uint32_t count = rd_le32(data + kOffLen);
    if (!fwabi::header_range_ok(bytes, start, count))
        return false;

    const uint8_t* code = data + start;

    // ② 先整体验一遍 opcode，宁可在开局拒绝，也不要播到一半才发现跳转越界。
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t a = rd_le32(code + i * kActionBytes);
        const uint32_t d = fwabi::action_data(a);
        const uint32_t regno = fwabi::action_regno(a);
        switch (static_cast<fwabi::opcode>(fwabi::action_opcode(a))) {
        case fwabi::opcode::PHY_READ:
        case fwabi::opcode::PHY_DATA_OR:
        case fwabi::opcode::PHY_DATA_AND:
        case fwabi::opcode::PHY_CLEAR_READCOUNT:
        case fwabi::opcode::PHY_WRITE:
        case fwabi::opcode::PHY_WRITE_PREVIOUS:
        case fwabi::opcode::PHY_DELAY_MS:
            break;
        case fwabi::opcode::PHY_MDIO_CHG:
            if (d > 1)
                return false;
            break;
        case fwabi::opcode::PHY_BJMPN:
            if (regno > i)
                return false;
            break;
        case fwabi::opcode::PHY_READCOUNT_EQ_SKIP:
            if (i + 2 >= count)
                return false;
            break;
        case fwabi::opcode::PHY_COMP_EQ_SKIPN:
        case fwabi::opcode::PHY_COMP_NEQ_SKIPN:
        case fwabi::opcode::PHY_SKIPN:
            if (i + 1 + regno >= count)
                return false;
            break;
        default:
            return false;
        }
    }

    // ③ 播放。page/channel 是唯一的状态；0x1f 的写被吸收成页状态。
    uint32_t page = kStdPage;
    uint32_t channel = 0;
    uint32_t predata = 0;
    uint32_t read_count = 0;

    auto wr = [&](uint32_t regno, uint16_t val) -> bool {
        if (regno == phyabi::MII_PAGE_SELECT) {
            if (channel == 0)
                page = (val == 0) ? kStdPage : val;
            else
                page = val;
            return true;
        }
        if (channel == 1)
            return mac_ocp_write((page << 4) + regno, val);
        if (page == kStdPage) {
            if (regno > 0x1fu)
                return false;
            return gphy_ocp_write(phyabi::std_mii_addr(regno), val);
        }
        if (regno < 0x10u || regno > 0x1fu)
            return false;
        return gphy_ocp_write(phyabi::paged_phy_addr(page, regno), val);
    };

    auto rd = [&](uint32_t regno, uint16_t* out) -> bool {
        if (out == nullptr)
            return false;
        if (regno == phyabi::MII_PAGE_SELECT) {
            if (channel == 0) {
                *out = static_cast<uint16_t>(page == kStdPage ? 0u : page);
                return true;
            }
        }
        if (channel == 1)
            return mac_ocp_read((page << 4) + regno, out);
        if (page == kStdPage) {
            if (regno > 0x1fu)
                return false;
            return gphy_ocp_read(phyabi::std_mii_addr(regno), out);
        }
        if (regno < 0x10u || regno > 0x1fu)
            return false;
        return gphy_ocp_read(phyabi::paged_phy_addr(page, regno), out);
    };

    for (uint32_t index = 0; index < count; ++index) {
        const uint32_t a = rd_le32(code + index * kActionBytes);
        const uint32_t d = fwabi::action_data(a);
        const uint32_t regno = fwabi::action_regno(a);

        switch (static_cast<fwabi::opcode>(fwabi::action_opcode(a))) {
        case fwabi::opcode::PHY_READ: {
            uint16_t v = 0;
            if (!rd(regno, &v))
                return false;
            predata = v;
            ++read_count;
            break;
        }
        case fwabi::opcode::PHY_DATA_OR:
            predata |= d;
            break;
        case fwabi::opcode::PHY_DATA_AND:
            predata &= d;
            break;
        case fwabi::opcode::PHY_BJMPN:
            if (regno > index)
                return false;
            index -= regno + 1;
            break;
        case fwabi::opcode::PHY_MDIO_CHG:
            if (d > 1)
                return false;
            channel = d;
            break;
        case fwabi::opcode::PHY_CLEAR_READCOUNT:
            read_count = 0;
            break;
        case fwabi::opcode::PHY_WRITE:
            if (!wr(regno, static_cast<uint16_t>(d)))
                return false;
            break;
        case fwabi::opcode::PHY_READCOUNT_EQ_SKIP:
            if (read_count == d) {
                if (index + 1 >= count)
                    return false;
                ++index;
            }
            break;
        case fwabi::opcode::PHY_COMP_EQ_SKIPN:
            if (predata == d) {
                if (regno > count - index - 1)
                    return false;
                index += regno;
            }
            break;
        case fwabi::opcode::PHY_COMP_NEQ_SKIPN:
            if (predata != d) {
                if (regno > count - index - 1)
                    return false;
                index += regno;
            }
            break;
        case fwabi::opcode::PHY_WRITE_PREVIOUS:
            if (!wr(regno, static_cast<uint16_t>(predata)))
                return false;
            break;
        case fwabi::opcode::PHY_SKIPN:
            if (regno > count - index - 1)
                return false;
            index += regno;
            break;
        case fwabi::opcode::PHY_DELAY_MS:
            if (d != 0)
                kthread_sleep_hres(static_cast<uint64_t>(d) * 1000ull);
            break;
        default:
            return false;
        }
    }
    return true;
}

// ════════════════════════════════════════════════════════════════
// 复位 / 自协商 / 链路
// ════════════════════════════════════════════════════════════════

bool r8169_device_v1_t::phy_read_status(bool* link, bool* aneg_done,
                                        uint16_t* bmsr_raw)
{
    uint16_t first = 0;
    if (!mii_read(phyabi::MII_BMSR, &first))
        return false;
    // BMSR 的 link/aneg 位是读后锁存的，Linux 也连读两次取第二次。
    uint16_t again = 0;
    if (!mii_read(phyabi::MII_BMSR, &again))
        return false;
    if (link != nullptr)
        *link = (again & phyabi::BMSR_LSTATUS) != 0;
    if (aneg_done != nullptr)
        *aneg_done = (again & phyabi::BMSR_ANEGCOMPLETE) != 0;
    if (bmsr_raw != nullptr)
        *bmsr_raw = again;
    return true;
}

loc_code_t r8169_device_v1_t::phy_wait_link(uint32_t timeout_ms,
                                            uint32_t* waited_ms, bool* up)
{
    if (waited_ms != nullptr)
        *waited_ms = 0;
    if (up != nullptr)
        *up = false;
    if (regs_ == nullptr)
        return SRC_LOC();

    const uint64_t start = ktime::get_microsecond_stamp();
    uint32_t last_log_ms = 0;
    for (;;) {
        bool link = false;
        bool aneg = false;
        uint16_t bmsr = 0;
        if (!phy_read_status(&link, &aneg, &bmsr)) {
            log_line(klog::level::ERROR, "phy: wait_link: BMSR read failed");
            return SRC_LOC();
        }

        const uint32_t elapsed_ms = static_cast<uint32_t>(
            (ktime::get_microsecond_stamp() - start) / 1000ull);
        if (link) {
            if (waited_ms != nullptr)
                *waited_ms = elapsed_ms;
            if (up != nullptr)
                *up = true;
            log_line(klog::level::INFO,
                     "phy: link up after %u ms (bmsr=0x%04x aneg=%u)",
                     static_cast<unsigned>(elapsed_ms),
                     static_cast<unsigned>(bmsr), aneg ? 1u : 0u);
            return 0;
        }
        if (elapsed_ms >= last_log_ms + 1000u) {
            last_log_ms = elapsed_ms;
            log_line(klog::level::INFO,
                     "phy: waiting link... %u ms (bmsr=0x%04x aneg=%u)",
                     static_cast<unsigned>(elapsed_ms),
                     static_cast<unsigned>(bmsr), aneg ? 1u : 0u);
        }
        if (elapsed_ms >= timeout_ms) {
            if (waited_ms != nullptr)
                *waited_ms = elapsed_ms;
            log_line(klog::level::ERROR,
                     "phy: link did NOT come up within %u ms "
                     "(bmsr=0x%04x aneg=%u) — check cable / peer",
                     static_cast<unsigned>(timeout_ms),
                     static_cast<unsigned>(bmsr), aneg ? 1u : 0u);
            return 0;   // 链路没起由 *up 表达，不是调用失败
        }
        kthread_sleep_hres(100000u);   // 100 ms
    }
}

/**
 * 链路连续稳定窗口（v1 剪枝的唯一落点，只在 online 里调用）。
 *
 * 为什么需要它（实机复跑，见 `Docs/r8169/tx_link_stability_draft.md`）：
 *   `phy_wait_link()` 的判据是**本端 PHY** 的 BMSR link 位；对端驱动在链路
 *   建立后还要重新 open/configure（重编程 RX、调 C-state 等），那个窗口里
 *   线上收到的帧直接丢。L2 裸帧没有重传兜底，所以发送侧必须等。
 *
 * 判据：link 位（且 autoneg 完成）**连续 `settle_ms` 不翻转**才算稳；
 * 中途任一帧读到 down 就清零计时重来。总耗时超过 `budget_ms` 判失败。
 *
 * 与 Linux 的对应：phylib 以 `PHY_STATE_TIME = HZ`（1 s）轮询、只在翻转时
 * `phy_link_up()`；它没有「等对端」语义（丢包靠 TCP 重传吸收）。我们把这个
 * 偶然缓冲换成显式窗口。
 */
loc_code_t r8169_device_v1_t::phy_wait_link_stable(uint32_t settle_ms,
                                                   uint32_t budget_ms,
                                                   uint32_t* waited_ms)
{
    if (waited_ms != nullptr)
        *waited_ms = 0;
    if (regs_ == nullptr || settle_ms == 0u)
        return SRC_LOC();

    const uint64_t start = ktime::get_microsecond_stamp();
    uint64_t stable_since = 0;      // 本次连续 up 的起点；0 = 当前不在 up
    uint32_t last_log_ms = 0;

    for (;;) {
        bool link = false;
        bool aneg = false;
        uint16_t bmsr = 0;
        if (!phy_read_status(&link, &aneg, &bmsr)) {
            log_line(klog::level::ERROR, "phy: settle: BMSR read failed");
            return SRC_LOC();
        }

        const uint64_t now = ktime::get_microsecond_stamp();
        const uint32_t elapsed_ms = static_cast<uint32_t>((now - start) / 1000ull);

        if (link && aneg) {
            if (stable_since == 0) {
                stable_since = now;
                log_line(klog::level::INFO,
                         "phy: link up, settling %u ms (bmsr=0x%04x)",
                         static_cast<unsigned>(settle_ms),
                         static_cast<unsigned>(bmsr));
            } else {
                const uint32_t stable_ms = static_cast<uint32_t>(
                    (now - stable_since) / 1000ull);
                if (stable_ms >= settle_ms) {
                    if (waited_ms != nullptr)
                        *waited_ms = elapsed_ms;
                    log_line(klog::level::INFO,
                             "phy: link stable after %u ms "
                             "(settle=%u ms, bmsr=0x%04x)",
                             static_cast<unsigned>(elapsed_ms),
                             static_cast<unsigned>(settle_ms),
                             static_cast<unsigned>(bmsr));
                    return 0;
                }
            }
        } else if (stable_since != 0) {
            // 窗口内又翻了：清零重来。这是「本端也不稳」，与对端慢不同，
            // 必须留下证据。
            log_line(klog::level::WARNING,
                     "phy: link dropped during settle "
                     "(bmsr=0x%04x link=%u aneg=%u) — restart window",
                     static_cast<unsigned>(bmsr), link ? 1u : 0u,
                     aneg ? 1u : 0u);
            stable_since = 0;
        }

        if (elapsed_ms >= last_log_ms + 1000u) {
            last_log_ms = elapsed_ms;
            log_line(klog::level::INFO,
                     "phy: settling... %u ms (bmsr=0x%04x link=%u aneg=%u)",
                     static_cast<unsigned>(elapsed_ms),
                     static_cast<unsigned>(bmsr), link ? 1u : 0u,
                     aneg ? 1u : 0u);
        }

        if (elapsed_ms >= budget_ms) {
            log_line(klog::level::ERROR,
                     "phy: link did not stay up %u ms within %u ms "
                     "(bmsr=0x%04x) — online fails",
                     static_cast<unsigned>(settle_ms),
                     static_cast<unsigned>(budget_ms),
                     static_cast<unsigned>(bmsr));
            return SRC_LOC();
        }

        kthread_sleep_hres(static_cast<uint64_t>(kStablePollMs) * 1000ull);
    }
}

loc_code_t r8169_device_v1_t::phy_reset_and_autoneg(uint32_t link_timeout_ms,
                                                    uint32_t* waited_ms,
                                                    bool* up)
{
    if (regs_ == nullptr)
        return SRC_LOC();

    // ① 软复位 + 重启自协商；同时清 ISOLATE / PDOWN。
    if (!mii_write(phyabi::MII_BMCR,
                   static_cast<uint16_t>(phyabi::BMCR_RESET |
                                         phyabi::BMCR_ANRESTART))) {
        log_line(klog::level::ERROR, "phy: BMCR reset write failed");
        return SRC_LOC();
    }

    // ② 等 RESET 自清（12 × 50 ms）。
    uint32_t polls = 0;
    uint16_t bmcr = 0;
    for (;;) {
        if (!mii_read(phyabi::MII_BMCR, &bmcr)) {
            log_line(klog::level::ERROR, "phy: BMCR read-back failed");
            return SRC_LOC();
        }
        ++polls;
        if ((bmcr & phyabi::BMCR_RESET) == 0)
            break;
        if (polls >= phyabi::soft_reset_poll_count) {
            log_line(klog::level::ERROR,
                     "phy: BMCR.RESET did not self-clear in %u x %u ms "
                     "(bmcr=0x%04x)",
                     static_cast<unsigned>(phyabi::soft_reset_poll_count),
                     static_cast<unsigned>(phyabi::soft_reset_poll_interval_ms),
                     static_cast<unsigned>(bmcr));
            return SRC_LOC();
        }
        kthread_sleep_hres(static_cast<uint64_t>(
            phyabi::soft_reset_poll_interval_ms) * 1000ull);
    }
    log_line(klog::level::INFO,
             "phy: reset done after %u poll(s) (bmcr=0x%04x)",
             static_cast<unsigned>(polls), static_cast<unsigned>(bmcr));

    // ③ 通告 10/100/1000 + PAUSE。
    if (!mii_write(phyabi::MII_ADVERTISE, kAdvertise) ||
        !mii_write(phyabi::MII_CTRL1000, kCtrl1000)) {
        log_line(klog::level::ERROR, "phy: advertise write failed");
        return SRC_LOC();
    }

    // ④ 重启自协商。
    if (!mii_read(phyabi::MII_BMCR, &bmcr))
        return SRC_LOC();
    if (!mii_write(phyabi::MII_BMCR,
                   static_cast<uint16_t>((bmcr & ~phyabi::BMCR_ISOLATE) |
                                         phyabi::BMCR_ANENABLE |
                                         phyabi::BMCR_ANRESTART))) {
        log_line(klog::level::ERROR, "phy: ANRESTART write failed");
        return SRC_LOC();
    }
    log_line(klog::level::INFO,
             "phy: autoneg restarted (advertise=0x%04x ctrl1000=0x%04x)",
             static_cast<unsigned>(kAdvertise),
             static_cast<unsigned>(kCtrl1000));

    return phy_wait_link(link_timeout_ms, waited_ms, up);
}

void r8169_device_v1_t::observe_link_state()
{
    const uint8_t st = read_reg8(regs::PHYstatus);
    const bool link = (st & rbits::LinkStatus) != 0;
    link_state_ = link ? link_state_t::up : link_state_t::down;
    link_full_duplex_ = (st & rbits::FullDup) != 0;

    uint32_t mbps = 0;
    if ((st & rbits::_1000bpsF) != 0)
        mbps = 1000;
    else if ((st & rbits::_100bps) != 0)
        mbps = 100;
    else if ((st & rbits::_10bps) != 0)
        mbps = 10;
    link_speed_mbps_ = mbps;

    stats_.link_up = link;
    stats_.link_speed_mbps = mbps;
    stats_.link_full_duplex = link_full_duplex_;

    log_line(klog::level::INFO,
             "phy: PHYstatus=0x%02x link=%u speed=%u fd=%u",
             static_cast<unsigned>(st), link ? 1u : 0u,
             static_cast<unsigned>(mbps),
             link_full_duplex_ ? 1u : 0u);
}

// ════════════════════════════════════════════════════════════════
// phy_bringup — quiesced → phy_ready
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::phy_bringup(const r8169_blob_desc* fw)
{
    if (regs_ == nullptr)
        return SRC_LOC();
    if (fw == nullptr || !fw->valid()) {
        log_line(klog::level::ERROR, "phy: no firmware blob");
        return SRC_LOC();
    }
    if (!phy_ocp_usable()) {
        log_line(klog::level::ERROR,
                 "phy: GPHY_OCP window unusable (0x%08x)",
                 static_cast<unsigned>(read_reg(regs::GPHY_OCP)));
        return SRC_LOC();
    }

    if (!play_firmware(*fw)) {
        log_line(klog::level::ERROR, "phy: firmware playback failed");
        return SRC_LOC();
    }
    stats_.phy_fw_ok = true;
    log_line(klog::level::INFO, "phy: firmware playback ok (%u bytes, %s)",
             static_cast<unsigned>(fw->bytes),
             (fw_name_ != nullptr) ? fw_name_ : "(unnamed)");

    // B6′：Linux `rtl8168h_2_hw_phy_config` 在固件之后的 9 条 PHY 补丁
    // （含关 EEE）。固件播放不含这些，见 `phy_config_8168h_tail()` 头注。
    if (phy_config_8168h_tail() != 0) {
        log_line(klog::level::ERROR, "phy: 8168h_2 config tail failed");
        return SRC_LOC();
    }

    uint32_t waited_ms = 0;
    bool up = false;
    // 8000 ms 与老 r8169 的实机预算一致；链路通常 2~3 s 内起。
    if (phy_reset_and_autoneg(8000u, &waited_ms, &up) != 0)
        return SRC_LOC();

    stats_.link_waited_ms = waited_ms;
    observe_link_state();

    if (!up) {
        log_line(klog::level::ERROR,
                 "phy: link down — online fails (MAC would hold TX descriptors)");
        return SRC_LOC();
    }

    // B6″（2026-12-02）：本端 link-up 只是 PHY 视角。对端驱动在链路建立后
    // 还要重编程 RX（秒级窗口），此窗口内发出的帧全丢且无重传。v1 剪枝：
    // online 一次等稳，之后整个生命周期不再判链路。
    uint32_t settle_waited_ms = 0;
    if (phy_wait_link_stable(kLinkSettleMs, kLinkStableBudgetMs,
                             &settle_waited_ms) != 0) {
        log_line(klog::level::ERROR,
                 "phy: link unstable — online fails (not entering tx_ready)");
        return SRC_LOC();
    }
    stats_.link_settle_ms = settle_waited_ms;

    phase_ = phase_t::phy_ready;
    return 0;
}
