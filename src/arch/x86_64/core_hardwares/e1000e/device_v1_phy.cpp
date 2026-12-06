/**
 * device_v1_phy.cpp — PHY 段与链路观测（e1000e 设备对象 v1，H1）
 *
 * 从 `device_v1.cpp` 拆出（纯移动，无逻辑变化）。PHY 不再是「完全不碰」，
 * 而是**由家族 profile 驱动的一段固定骨架**（`phy_bringup()`）：
 *   prepare → reset → PHY ID 比对 → power-up → copper_setup → link 观测
 * 家族差异（分页 / 复位时序 / advertise 组合）在 `family_*.cpp` 的
 * `family_ops` 里；本文件不出现任何设备 ID 判断。PHY 段日志走
 * `log_sink_`（kshell 命令输出）或 `klog::printk`（持久环），逐行可 grep。
 * link 状态**只观测**，不是 online 的成败条件。
 *
 * 本文件同时是 `e1000e phy` / `e1000e phyrd` / `e1000e phywr` 在设备对象
 * 侧的底座（只读取证与分页读写）。
 *
 * 生命周期与整体背景见 `device_v1_lifecycle.cpp` 顶部注释；寄存器访问器在
 * `device_v1_mmio.cpp`。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // STATUS 的 LU/SPEED/FD
#include "Scheduler/kthread_abi.h"                       // kthread_sleep_hres（link 轮询，≥1 ms 一律睡）
#include "ktime.h"                                       // get_microsecond_stamp
#include "log/printk.h"                                  // log_line 格式化（vprintkv2）+ 持久环兜底

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace phyacc = e1000e_phy;                          // family_ops / phy_ctx / mdic_*

// H1/H2c：link 观测的有界轮询（真机 autoneg 是秒级，且可能先 10M 再回 1G）。
// H2d：上界 8 s → 20 s。实机证据（2026-11-26 20:27，H2c 镜像）：我们这侧
// 在 ~1.9 s 落 10M，对端 r8169 直到 11 s 后才重新协商到 1G —— 8 s 的等待
// 在 1G 出现之前就退出了，PCH 的 post-link workaround（K1_CLK_REQ 等）
// 从未在 1G 上被应用。20 s 覆盖这段窗口，前端等待是 30 s，够用。
//
// 稳定判据分两种（对端是否支持 1000BASE-T 由 page 0 reg 10 决定）：
//   · 对端支持 1000：只有 speed==1000（full 时还要求 fd）连续 10 次（1 s）
//     才算 stable；10/100 即使稳定也继续等，每次变速仍重新应用 link_up；
//   · 对端确实不支持 1000（读到非 0 且不含 1000 位）：同一 (speed,fd) 连续
//     3 次（300 ms）即 stable；
//   · stat1000 读到 0 或读失败 = **未知**（H2d.1 实机证据 2026-11-26 20:33：
//     10M 时 LPA 位尚未生效，读到 0x0000），继续等、每次 LU=1 重读，
//     期间不判 stable，直到 20 s 上界兜底。
// 超时只记 down/unstable，不是失败（计划 §0.3）。
constexpr uint64_t kLinkPollIntervalUs = 100'000;
constexpr uint64_t kLinkStableTimeoutUs = 20'000'000;
constexpr uint32_t kLinkStableSamples   = 3;
constexpr uint32_t kLinkStable1000Samples = 10;
// link_up 失败后（同一 (speed,fd)）每 1 s 重试一次；随 20 s 上界自然收敛。
constexpr uint64_t kLinkUpRetryUs = 1'000'000;

// MII_STAT1000（reg 10）的 LPA 位（Linux mii.h）：
//   LPA_1000FULL = 0x0800，LPA_1000HALF = 0x0400（0x0400 **不是** full），
//   0x8000 = LPA_1000MSFAIL，0x4000 = LPA_1000MSRES（协商结果，不是能力）。
// 「对端是否支持 1000」= (LPA_1000FULL | LPA_1000HALF) 任一置位。
constexpr uint16_t kStat1000LpaFull = 0x0800;
constexpr uint16_t kStat1000LpaHalf = 0x0400;

/**
 * 对端 1000BASE-T 能力四态。
 *
 * `unknown` 不是「不支持」：MII_STAT1000 的 LPA 位在自协商完成后才有效，
 * 10M 阶段读到 0（实机 2026-11-26 20:33：stat1000=0x0000，而对端 r8169
 * 随后协商到 1G）或读失败都不能据此判定对端没有 1000 能力。未知时继续等，
 * 每次 LU=1 重读，直到看到明确的 1000 位或回退到「读到非 0 且无 1000 位」。
 */
enum class partner_1000_t : uint8_t { unknown, none, half, full };

inline const char* partner_1000_name(partner_1000_t p)
{
    switch (p) {
    case partner_1000_t::full: return "full";
    case partner_1000_t::half: return "half";
    case partner_1000_t::none: return "none";
    default:                   return "unknown";
    }
}

inline partner_1000_t classify_partner_1000(loc_code_t rc, uint16_t stat1000)
{
    if (rc != 0 || stat1000 == 0)
        return partner_1000_t::unknown;
    if ((stat1000 & kStat1000LpaFull) != 0)
        return partner_1000_t::full;
    if ((stat1000 & kStat1000LpaHalf) != 0)
        return partner_1000_t::half;
    return partner_1000_t::none;
}

// ── PHY 访问常量（MDIC 传输本身在 phy_mdic.cpp）────────────────────
//
// IEEE 802.3 clause 22 寄存器号（Linux e1000e phy.h：MII_BMCR / MII_BMSR /
// MII_PHYSID1 / MII_PHYSID2）。page 0 的 MDIO 地址按家族取：82574 = 1，
// I219（PCH HV）= 2（family_profile::page0_addr）；这里是未知家族的缺省值。
constexpr uint16_t kPhyMdioAddr    = 1;
constexpr uint32_t kMiiBmcr        = 0x00;
constexpr uint32_t kMiiBmsr        = 0x01;
constexpr uint32_t kMiiPhysId1     = 0x02;
constexpr uint32_t kMiiPhysId2     = 0x03;
constexpr uint32_t kMiiAdvertise   = 0x04;     // MII_ADVERTISE（只用于回读日志）
constexpr uint32_t kMiiCtrl1000    = 0x09;     // MII_CTRL1000（只用于回读日志）
constexpr uint32_t kMiiStat1000    = 0x0A;     // MII_STAT1000（对端 1000BASE-T 能力）
constexpr uint16_t kBmsrLstatus    = 0x0004;   // BMSR_LSTATUS（Linux mii.h）

}  // namespace

// ════════════════════════════════════════════════════════════════
// 只读取证（H0：`e1000e phy` 的数据来源）
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::read_phy_report(phy_report_t* out)
{
    if (out == nullptr)
        return SRC_LOC();
    __builtin_memset(out, 0, sizeof *out);

    // 已有映射（online 走到的 located 及以上）就直接读：那次映射的 Command
    // 是 MEM|BM，属于对象自己的持久状态，不归本次只读流程改。
    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();               // 失败也恢复 Command
            return SRC_LOC();
        }
    }

    // ── MAC 侧：BAR0 直读，不依赖 PHY 是否可达 ──────────────────
    out->fwsm        = read_reg(regs::FWSM);
    out->extcnf_ctrl = read_reg(regs::EXTCNF_CTRL);
    // H2e：PHY 速率的三个 MAC 侧判据（只读）。FEXTNVM.SW_CONFIG_ICH8M
    // 决定 sw_lcd/oem_bits 是不是空操作；EXTCNF_SIZE 决定 NVM 扩展配置区
    // 有没有内容；PHY_CTRL 是 oem_bits_config 的输入（GBE_DISABLE/LPLU）。
    out->extcnf_size = read_reg(regs::EXTCNF_SIZE);
    out->fextnvm     = read_reg(regs::FEXTNVM);
    out->phy_ctrl    = read_reg(regs::PHY_CTRL);
    out->ctrl        = read_reg(regs::CTRL);
    out->ctrl_ext    = read_reg(regs::CTRL_EXT);
    out->status      = read_reg(regs::STATUS);
    out->kmrnctrlsta = read_reg(regs::KMRNCTRLSTA);
    out->pba         = read_reg(regs::PBA);

    // RAR0：RAL0 是 MAC[0..3]（小端），RAH0 低 16 位是 MAC[4..5]。
    // 真机 I219 的硬件预载值就是线上 src 的权威来源（H3 直接用它）。
    const uint32_t ral = read_reg(regs::RAL(0));
    const uint32_t rah = read_reg(regs::RAH(0));
    out->rar[0] = static_cast<uint8_t>(ral);
    out->rar[1] = static_cast<uint8_t>(ral >> 8);
    out->rar[2] = static_cast<uint8_t>(ral >> 16);
    out->rar[3] = static_cast<uint8_t>(ral >> 24);
    out->rar[4] = static_cast<uint8_t>(rah);
    out->rar[5] = static_cast<uint8_t>(rah >> 8);

    // ── PHY 侧：page 0 的 MDIO 地址来自家族 profile（H2a）────────
    // 82574 是 addr 1；I219（PCH HV）是 addr 2（Linux
    // `e1000_get_phy_addr_for_hv_page`）。这里仍然直接调 `mdic_read`，
    // 保留 ready/error/echo 的逐项诊断（不经 ops.read_reg，避免把
    // 家族错误折叠成一个布尔）。
    // H1：走 phy_mdic.cpp 的共用传输（只置 MDIC 命令寄存器，不选页，
    // page 字段传 page_unknown 也不影响，因为这里直接调 mdic_read）。
    e1000e_phy::phy_ctx mdic_ctx{};
    mdic_ctx.regs = regs_;
    mdic_ctx.addr = (profile_ != nullptr) ? profile_->page0_addr : kPhyMdioAddr;
    mdic_ctx.page = e1000e_phy::page_unknown;

    // `e1000e phy` 的 expect 文案跟家族表走；未知家族保留 H0 的默认值。
    out->expect_id = (profile_ != nullptr && profile_->phy_ids[0] != 0)
                         ? profile_->phy_ids[0]
                         : 0x015400A0u;

    e1000e_phy::mdic_detail d1{};
    e1000e_phy::mdic_detail d2{};
    uint16_t id1 = 0;
    uint16_t id2 = 0;
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiPhysId1, &id1, &d1);
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiPhysId2, &id2, &d2);

    out->mdic_ready   = d1.ready && d2.ready;
    out->mdic_error   = d1.error || d2.error;
    out->mdic_echo_ok = d1.echo_ok && d2.echo_ok;
    // Linux e1000e_get_phy_id：PHY_ID1（reg 2）是高 16 位，PHY_ID2（reg 3）
    // 是低 16 位（低 4 位是 revision，id 里保留原样，和 Linux 打印口径一致）。
    out->phy_id       = (static_cast<uint32_t>(id1) << 16) | id2;
    out->id_ok        = out->mdic_ready && !out->mdic_error && out->mdic_echo_ok;

    // ID 失败也继续读 BMCR/BMSR：读不到就是 0，报告里能看出「PHY 不可达」
    // 而 MAC 侧快照仍然完整（H2 从这里判断是 SMBus/ULP 还是别的）。
    uint16_t bmcr = 0;
    uint16_t bmsr = 0;
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiBmcr, &bmcr, nullptr);
    (void)e1000e_phy::mdic_read(mdic_ctx, kMiiBmsr, &bmsr, nullptr);
    out->bmcr = bmcr;
    out->bmsr = bmsr;

    if (temporary)
        detach_readonly();

    return out->id_ok ? 0 : SRC_LOC();
}

// ════════════════════════════════════════════════════════════════
// PHY 分页读 / 写（H1：`e1000e phyrd` / `e1000e phywr` 的底座）
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::phy_read(uint32_t page, uint32_t reg, uint16_t* out)
{
    if (out == nullptr || profile_ == nullptr || profile_->ops == nullptr ||
        profile_->ops->read_reg == nullptr)
        return SRC_LOC();

    // 与 read_phy_report 同一条临时挂载规则：没有窗口时只置 Command.MEM，
    // 访问完恢复原值（H1 不上真机，但这条承诺从 H0 延续下来）。
    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();
            return SRC_LOC();
        }
    }

    phyacc::phy_ctx ctx{};
    ctx.regs = regs_;
    ctx.addr = kPhyMdioAddr;
    ctx.page = phyacc::page_unknown;   // 页未知 → 第一次访问先写页选择

    const loc_code_t rc = profile_->ops->read_reg(ctx, page, reg, out);

    if (temporary)
        detach_readonly();
    return rc;
}

loc_code_t e1000e_device_v1_t::phy_write(uint32_t page, uint32_t reg, uint16_t value)
{
    if (profile_ == nullptr || profile_->ops == nullptr ||
        profile_->ops->write_reg == nullptr)
        return SRC_LOC();

    const bool temporary = (regs_ == nullptr);
    if (temporary) {
        if (attach_readonly() != 0) {
            detach_readonly();
            return SRC_LOC();
        }
    }

    phyacc::phy_ctx ctx{};
    ctx.regs = regs_;
    ctx.addr = kPhyMdioAddr;
    ctx.page = phyacc::page_unknown;

    const loc_code_t rc = profile_->ops->write_reg(ctx, page, reg, value);

    if (temporary)
        detach_readonly();
    return rc;
}

// ════════════════════════════════════════════════════════════════
// PHY 段（H1：quiesced → phy_ready）
// ════════════════════════════════════════════════════════════════

/**
 * PHY 段日志。格式串只在这里过一次 `vprintkv2`，然后：
 *   · 有 sink（kshell）→ `sink.print(ud, level, "%s", body)`：进命令输出切片，
 *     逐行上串口 —— TCG 没有日志卷也能看到证据；
 *   · 没有 sink → `klog::printk(level, "%s", body)`：落持久环（实机 log flush 用）。
 * 两条路径的正文完全一致，前缀 `[e1000e] ` 由调用点的格式串提供。
 */
void e1000e_device_v1_t::log_line(uint8_t level, const char* fmt, ...)
{
    if (fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    va_end(ap);

    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= static_cast<uint32_t>(sizeof(body)))
        n = static_cast<uint32_t>(sizeof(body)) - 1u;
    body[n] = '\0';

    if (log_sink_.print != nullptr)
        log_sink_.print(log_sink_.ud, level, "%s", body);
    else
        klog::printk(static_cast<klog::level_t>(level), "%s", body);
}

/**
 * 顺序照计划 §3 H1：
 *   prepare → reset → PHY ID 比对 → power-up → copper_setup → link 观测
 * 家族差异全部在 `profile_->ops`；这里没有任何设备 ID 判断。
 * 失败即返回，由 probe() 统一置 `failed`；日志按步一行，能定位到具体步骤。
 */
loc_code_t e1000e_device_v1_t::phy_bringup()
{
    if (regs_ == nullptr || profile_ == nullptr || profile_->ops == nullptr)
        return SRC_LOC();

    const phyacc::family_ops& ops = *profile_->ops;
    if (ops.read_reg == nullptr || ops.write_reg == nullptr ||
        ops.prepare == nullptr || ops.reset == nullptr ||
        ops.copper_setup == nullptr)
        return SRC_LOC();

    phyacc::phy_ctx ctx{};
    ctx.regs = regs_;
    ctx.addr = kPhyMdioAddr;
    ctx.page = phyacc::page_unknown;   // 不继承固件留下的页号

    // ① 家族准备（82574：空。PCH 在 H2 放 gate/ULP/SMBus/LANPHYPC/K1）
    log_line(klog::level::INFO, "[e1000e] phy: prepare begin\n");
    if (ops.prepare(ctx) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: prepare failed\n");
        return SRC_LOC();
    }
    log_line(klog::level::INFO, "[e1000e] phy: prepare ok\n");

    // ② PHY 复位（82574：CTRL.PHY_RST 脉冲 + reset_delay_us）
    log_line(klog::level::INFO, "[e1000e] phy: reset begin\n");
    if (ops.reset(ctx) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: reset failed\n");
        return SRC_LOC();
    }
    log_line(klog::level::INFO, "[e1000e] phy: reset ok\n");

    // ③ PHY ID 必须命中 profile 的型号表：读不到/型号不符都不继续。
    log_line(klog::level::INFO, "[e1000e] phy: id begin\n");
    uint32_t id = 0;
    if (phyacc::phy_read_id(ctx, ops, &id) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: id read failed\n");
        return SRC_LOC();
    }
    phy_id_ = id;
    const bool id_ok = phyacc::phy_id_matches(*profile_, id);
    log_line(id_ok ? klog::level::INFO : klog::level::ERROR,
             "[e1000e] phy: id=0x%08x rev=0x%x (expect %s)\n",
             (unsigned)id, (unsigned)(id & 0xFu), id_ok ? "ok" : "mismatch");
    if (!id_ok)
        return SRC_LOC();

    // ④ 上电：只清 BMCR.PDOWN（计划 D3），回读确认。
    log_line(klog::level::INFO, "[e1000e] phy: power-up begin\n");
    if (phyacc::phy_power_up(ctx, ops) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: power-up failed\n");
        return SRC_LOC();
    }
    uint16_t bmcr = 0;
    (void)ops.read_reg(ctx, 0, kMiiBmcr, &bmcr);
    log_line(klog::level::INFO, "[e1000e] phy: power-up ok bmcr=0x%04x\n",
             (unsigned)bmcr);

    // ⑤ 铜缆物理层 + 自协商（advertise 的寄存器组合归家族实现）。
    log_line(klog::level::INFO, "[e1000e] phy: copper begin\n");
    if (ops.copper_setup(ctx) != 0) {
        log_line(klog::level::ERROR, "[e1000e] phy: copper_setup failed\n");
        return SRC_LOC();
    }
    uint16_t adv = 0;
    uint16_t ctrl1000 = 0;
    if (ops.read_reg(ctx, 0, kMiiAdvertise, &adv) == 0 &&
        ops.read_reg(ctx, 0, kMiiCtrl1000, &ctrl1000) == 0) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: autoneg started advertise=0x%04x ctrl1000=0x%04x\n",
                 (unsigned)adv, (unsigned)ctrl1000);
    } else {
        log_line(klog::level::INFO, "[e1000e] phy: autoneg started\n");
    }

    // ⑥ 链路只观测，**不作为成败**（计划 §0.3）：observe_link 内部做
    // 100 ms × 20 s 的有界轮询，等 autoneg 落定（或超时记 down）。
    observe_link(ctx);

    // ⑦ H4：巨帧家族 workaround（PCH 必做；82574 的 jumbo 是 nullptr）。
    //
    // **位置改了（D0b1 第五轮，2026-11-29）**：原来放在 ⑥ 自协商之前，
    // 理由是「它会短暂关/开 PHY Rx 路径」。对拍 Linux 才发现顺序是反的 ——
    // Linux 在 `e1000_configure()`（`e1000_setup_rctl` 里）调用
    // `e1000_lv_jumbo_workaround_ich8lan(hw, mtu > 1500)`，而
    // `e1000_configure()` 发生在 `e1000e_reset()` 的 `setup_link`（链路已 up）
    // **之后**。它改的是 Kumeran 侧的 `769.16` / `769.23` / `776.20` / `776.23`，
    // 在链路训练之前写这些，可能把 PHY→MAC 这一侧留在训练不完整的状态。
    //
    // 实机证据指向这里：每帧内容完好（dst/src/EtherType 全对）却**比线上
    // 短 2 B**、CRC 全错、巨帧被截到 ~3 KB。这与「PHY→MAC 交付口径差 2 字节」
    // 完全一致，而这四个寄存器正是决定该口径的一组。
    //
    // 失败只告警（Linux 同）。`set_jumbo_phy(false)`（= `online nojumbo`）
    // 可以整块跳过，用来 A/B 它到底有没有副作用。
    if (jumbo_phy_mask_ != 0 && mtu_bytes > 1500 && ops.jumbo != nullptr) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: jumbo begin (mtu=%u max_frame=%u, after link, "
                 "mask=0x%x)\n",
                 (unsigned)mtu_bytes, (unsigned)max_frame_bytes,
                 (unsigned)jumbo_phy_mask_);
        if (ops.jumbo(ctx, jumbo_phy_mask_) != 0)
            log_line(klog::level::WARNING,
                     "[e1000e] phy: jumbo workaround warn\n");
        else
            log_line(klog::level::INFO, "[e1000e] phy: jumbo ok\n");
    } else if (jumbo_phy_mask_ == 0) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: jumbo SKIPPED (默认关；enable 分支在本机硅片上"
                 "会把 RX 弄坏，mtu=%u；需要时用 `e1000e online jumbo`)\n",
                 (unsigned)mtu_bytes);
    }

    phase_ = phase_t::phy_ready;
    return 0;
}

void e1000e_device_v1_t::observe_link(e1000e_phy::phy_ctx& ctx)
{
    link_state_ = link_state_t::unknown;
    link_speed_ = 0;
    link_fd_    = false;

    if (profile_ == nullptr || profile_->ops == nullptr ||
        profile_->ops->read_reg == nullptr)
        return;

    // H2c：真机 autoneg 可能先落 10M，几秒后再回 1G（对端 r8169 日志可见
    // 10M/1G 反复 Down/Up）。只看第一次 up 会把 10M 当成最终结果，并且漏掉
    // PCH 的 post-link workaround。H2d 进一步确认：对端重新协商到 1G 可以
    // 晚到 11 s。这里改成「有界稳定等待」：
    //   · 每 100 ms 采样 BMSR（连读两次）+ STATUS(LU/SPEED/FD)；
    //   · 上界 20 s，跨过 10M→1G 重新协商窗口；
    //   · 每次 up 且 (speed,fd) 与上次应用不同，就调 ops->link_up；
    //   · 对端支持 1000 时，只有 1000（full 还要求 fd）连续 10 次才算
    //     stable；对端确实不支持 1000 时同一 (speed,fd) 连续 3 次即 stable；
    //     对端能力未知（stat1000=0 / 读失败）则一直等；
    //   · 中途 down 继续等，不算失败。link 仍不是 online 的成败条件。
    log_line(klog::level::INFO, "[e1000e] phy: link poll begin\n");
    const phyacc::family_ops& ops = *profile_->ops;
    const uint64_t start_us = ktime::get_microsecond_stamp();
    uint64_t waited_us = 0;

    // 对端 1000BASE-T 能力：page 0 reg 10 的 LPA 位是**对端通告**的镜像
    // （本侧 advertise 在 copper_setup 里已写）。LPA 在自协商完成后才有效，
    // 所以这里只是「开场快照」，每次 LU=1 的采样都会刷新（见循环内）：
    // 读到 0 / 读失败 = unknown（继续等），出现 1000 位 = full/half，
    // 只有读到**非 0 且无 1000 位**才判定对端确实不支持 1000。
    uint16_t stat1000 = 0;
    loc_code_t last_stat1000_rc = ops.read_reg(ctx, 0, kMiiStat1000, &stat1000);
    partner_1000_t partner = classify_partner_1000(last_stat1000_rc, stat1000);
    if (last_stat1000_rc != 0)
        log_line(klog::level::WARNING,
                 "[e1000e] phy: partner 1000 read failed rc=%d "
                 "(stat1000=0x%04x) -> unknown\n",
                 (int)last_stat1000_rc, (unsigned)stat1000);
    log_line(klog::level::INFO,
             "[e1000e] phy: partner 1000=%s (stat1000=0x%04x rc=%d)\n",
             partner_1000_name(partner), (unsigned)stat1000,
             (int)last_stat1000_rc);

    uint16_t bmsr = 0;
    uint32_t status = 0;
    bool up = false;
    bool stable = false;
    uint32_t samples = 0;
    uint32_t observed_speed = 0;
    bool observed_fd = false;

    // 上一次成功「应用 workaround」的 (speed,fd)。down 后清掉，重新 up 时
    // 重新应用（掉链期间硬件可能改过 K1/PLL 相关状态）。
    bool have_applied = false;
    uint32_t applied_speed = 0;
    bool applied_fd = false;
    bool applied_ok = false;        // 该 (speed,fd) 上的 link_up 是否成功
    uint64_t last_link_up_us = 0;   // 上一次调用 link_up 的时刻（重试用）
    uint32_t stable_run = 0;

    for (;;) {
        // BMSR.LSTATUS 是「link 掉过就锁低」的位：连读两次取第二次
        // （Linux 的 read-once-then-check 同形）。读不到就记 unknown，不猜。
        uint16_t bmsr_first = 0;
        uint16_t bmsr_now = 0;
        if (ops.read_reg(ctx, 0, kMiiBmsr, &bmsr_first) != 0 ||
            ops.read_reg(ctx, 0, kMiiBmsr, &bmsr_now) != 0) {
            log_line(klog::level::WARNING,
                     "[e1000e] phy: link state=unknown (bmsr read failed)\n");
            return;
        }
        bmsr = bmsr_now;
        status = read_reg(regs::STATUS);
        ++samples;

        const bool lu = (status & cbits::status::LU) != 0;
        const bool lstatus = (bmsr & kBmsrLstatus) != 0;
        up = lu || lstatus;

        uint32_t speed = 0;
        bool fd = false;
        if (lu) {
            switch (status & cbits::status::SPEED_MASK) {
            case cbits::status::SPEED_1000: speed = 1000; break;
            case cbits::status::SPEED_100:  speed = 100;  break;
            case cbits::status::SPEED_10:   speed = 10;   break;
            default:                        speed = 0;    break;
            }
            fd = (status & cbits::status::FD) != 0;

            // LPA 只在自协商完成后有效：每次 LU=1 都刷新对端 1000 能力。
            // 读失败按 unknown 处理（打一行 WARNING，不静默当 0），但不把
            // 已经确认过的 full/half 降级——一次 MDIC 抖动不算「对端降级」。
            uint16_t stat1000_now = 0;
            const loc_code_t rc_now =
                ops.read_reg(ctx, 0, kMiiStat1000, &stat1000_now);
            const partner_1000_t now_state =
                classify_partner_1000(rc_now, stat1000_now);
            const bool confirmed_1000 =
                (partner == partner_1000_t::full || partner == partner_1000_t::half);
            if (rc_now != 0) {
                if (rc_now != last_stat1000_rc)
                    log_line(klog::level::WARNING,
                             "[e1000e] phy: partner 1000 read failed rc=%d "
                             "(stat1000=0x%04x) -> unknown\n",
                             (int)rc_now, (unsigned)stat1000_now);
                if (!confirmed_1000)
                    partner = partner_1000_t::unknown;
            } else if (now_state == partner_1000_t::full ||
                       now_state == partner_1000_t::half) {
                if (now_state != partner) {
                    partner = now_state;
                    log_line(klog::level::INFO,
                             "[e1000e] phy: partner 1000=%s (stat1000=0x%04x rc=0)\n",
                             partner_1000_name(partner), (unsigned)stat1000_now);
                }
            } else if (now_state == partner_1000_t::none) {
                // 明确读到「非 0 且无 1000 位」才算不支持；已确认过的
                // full/half 不因后来的 0 或异常值被降级。
                if (!confirmed_1000) {
                    if (partner != partner_1000_t::none) {
                        partner = partner_1000_t::none;
                        log_line(klog::level::INFO,
                                 "[e1000e] phy: partner 1000=none (stat1000=0x%04x rc=0)\n",
                                 (unsigned)stat1000_now);
                    }
                }
            } else {
                // stat1000 == 0：LPA 尚未生效，保持/回落到 unknown（继续等）。
                if (!confirmed_1000 && partner != partner_1000_t::unknown) {
                    partner = partner_1000_t::unknown;
                    log_line(klog::level::INFO,
                             "[e1000e] phy: partner 1000=unknown (stat1000=0x0000 rc=0)\n");
                }
            }
            stat1000 = stat1000_now;
            last_stat1000_rc = rc_now;
        }

        if (!up) {
            // 中途 down：继续等；下次 up 重新应用 workaround。
            stable_run = 0;
            have_applied = false;
            applied_ok = false;
        } else if (lu) {
            const uint64_t now_us = ktime::get_microsecond_stamp();
            const bool pair_changed =
                !have_applied || speed != applied_speed || fd != applied_fd;
            // 同一 (speed,fd) 上 link_up 失败过 → 每 1 s 再试一次；上界
            // 20 s 自然收敛，不会无限重试。
            const bool retry_due = !pair_changed && !applied_ok &&
                                   (now_us - last_link_up_us) >= kLinkUpRetryUs;
            if (pair_changed || retry_due) {
                if (ops.link_up != nullptr) {
                    const loc_code_t rc = ops.link_up(ctx, speed, fd);
                    applied_ok = (rc == 0);
                    if (rc != 0)
                        log_line(klog::level::WARNING,
                                 "[e1000e] phy: link-up workaround warn "
                                 "speed=%u fd=%u\n",
                                 (unsigned)speed, fd ? 1u : 0u);
                    else
                        log_line(klog::level::INFO,
                                 "[e1000e] phy: link-up workaround applied "
                                 "speed=%u fd=%u\n",
                                 (unsigned)speed, fd ? 1u : 0u);
                } else {
                    applied_ok = true;   // 家族没有 post-link workaround
                }
                last_link_up_us = now_us;
                if (pair_changed) {
                    applied_speed = speed;
                    applied_fd = fd;
                    have_applied = true;
                    stable_run = 1;
                } else {
                    ++stable_run;
                }
            } else {
                ++stable_run;
            }
        } else {
            // BMSR 报 up 但 MAC 还没给 LU：速度不可信，不计入稳定样本，
            // 也不调 link_up（LU=0 时 speed 只是解码 0）。
            stable_run = 0;
        }

        observed_speed = speed;
        observed_fd = fd;

        waited_us = ktime::get_microsecond_stamp() - start_us;
        const bool prefer_1000 =
            (partner == partner_1000_t::full || partner == partner_1000_t::half);
        const uint32_t need_samples =
            (partner == partner_1000_t::none) ? kLinkStableSamples
                                              : kLinkStable1000Samples;
        if (up && lu && stable_run >= need_samples) {
            if (prefer_1000) {
                // full 要求 fd；只看到 half 的对端不可能与我们协商 full，
                // 这时接受「speed==1000」（本侧只 advertise 1000 full）。
                const bool got_1000 =
                    (speed == 1000) && (fd || partner == partner_1000_t::half);
                if (got_1000) {
                    stable = true;
                    break;
                }
                // 对端支持 1000 而我们还在 10/100：即使同速已经稳定也继续
                // 等（对端可能几秒后才回 1G）。清零样本，1G 出现后重新数。
                stable_run = 0;
            } else if (partner == partner_1000_t::none) {
                stable = true;
                break;
            } else {
                // unknown：LPA 还没生效（或读失败），不判 stable，继续等，
                // 由 20 s 上界兜底。
                stable_run = 0;
            }
        }
        if (waited_us >= kLinkStableTimeoutUs)
            break;

        kthread_sleep_hres(kLinkPollIntervalUs);   // 100 ms：睡眠，不忙等
    }

    link_state_ = up ? link_state_t::up : link_state_t::down;
    link_speed_ = observed_speed;
    link_fd_    = observed_fd;

    const unsigned long waited_ms = (unsigned long)(waited_us / 1000u);
    const char* const partner_tag = partner_1000_name(partner);
    if (link_speed_ == 0) {
        log_line(klog::level::INFO,
                 "[e1000e] phy: link state=%s speed=unknown fd=%u waited_ms=%lu "
                 "partner1000=%s (bmsr=0x%04x status=0x%08x)\n",
                 up ? "up" : "down",
                 link_fd_ ? 1u : 0u, waited_ms, partner_tag,
                 (unsigned)bmsr, (unsigned)status);
    } else {
        log_line(klog::level::INFO,
                 "[e1000e] phy: link state=%s speed=%u fd=%u waited_ms=%lu "
                 "partner1000=%s (bmsr=0x%04x status=0x%08x)\n",
                 up ? "up" : "down",
                 (unsigned)link_speed_, link_fd_ ? 1u : 0u, waited_ms,
                 partner_tag, (unsigned)bmsr, (unsigned)status);
    }
    log_line(klog::level::INFO,
             "[e1000e] link: stable=%s samples=%u waited_ms=%lu partner1000=%s\n",
             stable ? "yes" : "no", (unsigned)samples, waited_ms, partner_tag);
}
