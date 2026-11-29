/**
 * phy_mdic.cpp — e1000e PHY 的共用 MDIC 传输与最小共用动作（H1）
 *
 * 边界
 * ----
 *   · 这里只有「两个家族一字不差」的那部分：MDIC 握手、BMCR 上电、PHY ID；
 *   · 分页 / 复位 / 自协商属于家族（`family_*.cpp`），本文件不认设备 ID；
 *   · 本文件不写日志——失败点由调用方（`device_v1_phy.cpp::phy_bringup`）记录，
 *     这样日志顺序与「哪一步失败」严格对应。
 *
 * MDIC 判据（Linux `phy.c:129` `e1000e_read_phy_reg_mdic`）
 * ------------------------------------------------------
 *   写 `MDIC` 后轮询 `READY`；成功必须同时满足：
 *     ① READY=1；② ERROR=0；③ 回读的 REG 字段 == 请求的寄存器号。
 *   三条缺一不可。H0 的 `read_phy_report` 已经在用同一套判据，这里只是
 *   把那段代码搬过来（计划 §3 H0 备注：**只搬家不改逻辑**）。
 *
 * 轮询上界
 * --------
 *   Linux 是 `E1000_GEN_POLL_TIMEOUT × 3 × 50 us`（约 150 ms），PCH slow
 *   mode 再乘 3。H1 取 100 ms 的保守上界：足够覆盖 stock QEMU 与 82574，
 *   PCH 的 slow mode 在 H2 的 `prepare` 里再决定是否放宽。
 */
#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // MDIC / STATUS 偏移
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // bits::mdic
#include "arch/x86_64/core_hardwares/e1000e/phy.hpp"        // PHY 寄存器号 / 位
#include "ktime.h"                                          // get_microsecond_stamp / microsecond_polling

namespace e1000e_phy {

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;

/// IEEE 802.3 clause 22 寄存器号（Linux e1000e phy.h：MII_BMCR / MII_PHYSID1/2）。
constexpr uint32_t kMiiBmcr   = 0x00;   // MII_BMCR
constexpr uint32_t kMiiPhysId1 = 0x02;  // MII_PHYSID1
constexpr uint32_t kMiiPhysId2 = 0x03;  // MII_PHYSID2

/// BMCR.PDOWN（Linux mii.h：BMCR_PDOWN）。只清不置（计划 D3）。
constexpr uint16_t kBmcrPdown = 0x0800;

/// MDIC 有界轮询上界（H0 同值，见文件头）。
constexpr uint64_t kMdicTimeoutUs = 100'000;

inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

/**
 * 一次 MDIC 事务的公共骨架（读 / 写只差 OP 位与 data 的来源）。
 * 返回 0 仅当三项判据同时成立；`detail` 记录分解结果。
 */
loc_code_t mdic_transact(phy_ctx& ctx, uint32_t reg, uint16_t value,
                         uint32_t op, mdic_detail* detail)
{
    mdic_detail local{false, false, false, 0};
    mdic_detail* d = (detail != nullptr) ? detail : &local;
    *d = local;

    if (ctx.regs == nullptr || reg > e1000e_abi::phy::addr::MAX_REG_ADDRESS)
        return SRC_LOC();

    const uint32_t cmd = ((static_cast<uint32_t>(value) & 0xFFFFu) |
                          ((reg & e1000e_abi::phy::addr::REG_MASK) << cbits::mdic::REG_SHIFT) |
                          ((static_cast<uint32_t>(ctx.addr) & 0x1Fu) << cbits::mdic::PHY_SHIFT) |
                          op);
    mmio_write32(ctx.regs, regs::MDIC, cmd);
    (void)mmio_read32(ctx.regs, regs::STATUS);   // 把写压到设备再开始轮询

    const uint64_t deadline = ktime::get_microsecond_stamp() + kMdicTimeoutUs;
    uint32_t mdic = 0;
    for (;;) {
        mdic = mmio_read32(ctx.regs, regs::MDIC);
        if ((mdic & cbits::mdic::READY) != 0)
            break;
        if (ktime::get_microsecond_stamp() >= deadline)
            return SRC_LOC();                    // 超时：ready 保持 false
        ktime::microsecond_polling(50);
    }

    d->ready   = true;
    d->error   = (mdic & cbits::mdic::ERROR) != 0;
    d->echo_ok = ((mdic & cbits::mdic::REG_MASK) ==
                  ((reg << cbits::mdic::REG_SHIFT) & cbits::mdic::REG_MASK));
    d->data    = static_cast<uint16_t>(mdic & 0xFFFFu);

    if (!d->ready || d->error || !d->echo_ok)
        return SRC_LOC();
    return 0;
}

} // namespace

loc_code_t mdic_read(phy_ctx& ctx, uint32_t reg, uint16_t* out, mdic_detail* detail)
{
    if (out == nullptr)
        return SRC_LOC();

    mdic_detail local{false, false, false, 0};
    mdic_detail* d = (detail != nullptr) ? detail : &local;
    const loc_code_t rc = mdic_transact(ctx, reg, 0, cbits::mdic::OP_READ, d);
    if (rc != 0)
        return rc;
    *out = d->data;
    return 0;
}

loc_code_t mdic_write(phy_ctx& ctx, uint32_t reg, uint16_t value, mdic_detail* detail)
{
    return mdic_transact(ctx, reg, value, cbits::mdic::OP_WRITE, detail);
}

loc_code_t phy_power_up(phy_ctx& ctx, const family_ops& ops)
{
    if (ops.read_reg == nullptr || ops.write_reg == nullptr)
        return SRC_LOC();

    // Linux `e1000_power_up_phy_copper`（phy.c:2745）：PHY 在掉电/上电周期里
    // 会保留其它设置，所以只清 `PDOWN`，不动别的位（计划 D3：只清不置）。
    uint16_t bmcr = 0;
    if (ops.read_reg(ctx, 0, kMiiBmcr, &bmcr) != 0)
        return SRC_LOC();

    const uint16_t want = static_cast<uint16_t>(bmcr & ~kBmcrPdown);
    if (ops.write_reg(ctx, 0, kMiiBmcr, want) != 0)
        return SRC_LOC();

    uint16_t back = 0;
    if (ops.read_reg(ctx, 0, kMiiBmcr, &back) != 0)
        return SRC_LOC();
    if ((back & kBmcrPdown) != 0)
        return SRC_LOC();                        // 回读仍掉电：不假装成功
    return 0;
}

loc_code_t phy_read_id(phy_ctx& ctx, const family_ops& ops, uint32_t* out_id)
{
    if (out_id == nullptr || ops.read_reg == nullptr)
        return SRC_LOC();

    // Linux `e1000e_get_phy_id`：PHY_ID1 是高 16 位，PHY_ID2 是低 16 位
    // （低 4 位是 revision，原样保留，与 Linux 打印口径一致）。
    uint16_t id1 = 0;
    uint16_t id2 = 0;
    if (ops.read_reg(ctx, 0, kMiiPhysId1, &id1) != 0)
        return SRC_LOC();
    if (ops.read_reg(ctx, 0, kMiiPhysId2, &id2) != 0)
        return SRC_LOC();

    *out_id = (static_cast<uint32_t>(id1) << 16) | id2;
    return 0;
}

bool phy_id_matches(const family_profile& profile, uint32_t id)
{
    // Linux `e1000e_get_phy_id` 的比较口径：低 4 位是 revision，型号判定
    // 忽略它（`PHY_REVISION_MASK = 0xFFFFFFF0`）。82574 表里同时保留了
    // 0xCB0/0xCB1，掩码后都能命中。
    const uint32_t model = id & e1000e_abi::phy::addr::REVISION_MASK;
    for (uint32_t i = 0; i < 3; ++i) {
        if (profile.phy_ids[i] == 0)
            break;
        if ((profile.phy_ids[i] & e1000e_abi::phy::addr::REVISION_MASK) == model)
            return true;
    }
    return false;
}

} // namespace e1000e_phy
