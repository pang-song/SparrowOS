/**
 * r8169_controller.cpp — 复位契约（第二跳 2b）
 *
 * 契约与时序理由见 r8169_controller.h 头注释。这里只做三件事：
 *   ① 窗口可用性检查；
 *   ② `ChipCmd = CmdReset` → 等自清（100 × 100 µs），超时 SRC_LOC 不重试；
 *   ③ 寄存器自然宽度读写（实验与后续 TX 共用，避免各写一份 volatile 强转）。
 *
 * 为什么不在这里做“写假环址 → 复位 → 断言归零”：
 *   设计方 2026-11-04 第二节裁定 —— 那是**独立实体机实验**（
 *   r8169_reset_experiment.cpp）的职责，不是驱动路径的一部分。
 *   驱动只提供可复用的原语与判据；实验负责在真机上把结论打出来。
 */
#include "init/core_hardwares/r8169/r8169_controller.h"

#include "init/core_hardwares/r8169/r8169_defs.h"
#include "init/core_hardwares/r8169/r8169_platform.h"
#include "init/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace r8169 {

controller::controller(platform& plat, volatile uint8_t* bar, uint64_t bytes)
    : plat_(plat), bar_(bar), bytes_(bytes)
{
}

uint8_t controller::r8(uint32_t off) const
{
    return *reinterpret_cast<volatile uint8_t*>(bar_ + off);
}

uint16_t controller::r16(uint32_t off) const
{
    return *reinterpret_cast<volatile uint16_t*>(bar_ + off);
}

uint32_t controller::r32(uint32_t off) const
{
    return *reinterpret_cast<volatile uint32_t*>(bar_ + off);
}

void controller::w8(uint32_t off, uint8_t v)
{
    *reinterpret_cast<volatile uint8_t*>(bar_ + off) = v;
}

void controller::w16(uint32_t off, uint16_t v)
{
    *reinterpret_cast<volatile uint16_t*>(bar_ + off) = v;
}

void controller::w32(uint32_t off, uint32_t v)
{
    *reinterpret_cast<volatile uint32_t*>(bar_ + off) = v;
}

loc_code_t controller::hw_reset()
{
    if (!usable()) return SRC_LOC();

    const uint8_t cmd_before = r8(R::ChipCmd);

    // ① 置复位位：整写（Linux rtl_w8(tp, ChipCmd, CmdReset)）。
    //    不保留 RxEnb/TxEnb：复位的语义就是“全部停下”。
    w8(R::ChipCmd, static_cast<uint8_t>(D::CmdReset));

    // ② Linux 在置位后先 udelay(100) 再进轮询。
    plat_.delay_us(kResetSettleUs);

    // ③ 等 CmdReset 自清：100 轮 × 100 µs。
    reset_polls_ = 0;
    uint8_t last = 0;
    for (uint32_t i = 0; i < kResetPollCount; ++i) {
        last = r8(R::ChipCmd);
        ++reset_polls_;
        if ((last & D::CmdReset) == 0) {
            plat_.log(log_level::info,
                      "reset: CmdReset self-cleared after %u poll(s) "
                      "(budget %u x %u us) chipcmd=0x%02x (before 0x%02x)",
                      static_cast<unsigned>(reset_polls_),
                      static_cast<unsigned>(kResetPollCount),
                      static_cast<unsigned>(kResetPollIntervalUs),
                      static_cast<unsigned>(last),
                      static_cast<unsigned>(cmd_before));
            return 0;
        }
        plat_.delay_us(kResetPollIntervalUs);
    }

    // ④ 超时不重试：芯片不响应必须暴露成不响应，而不是被“再等等”掩盖。
    plat_.log(log_level::error,
              "reset: CmdReset did NOT clear within %u x %u us "
              "(last ChipCmd=0x%02x, before=0x%02x)",
              static_cast<unsigned>(kResetPollCount),
              static_cast<unsigned>(kResetPollIntervalUs),
              static_cast<unsigned>(last),
              static_cast<unsigned>(cmd_before));
    return SRC_LOC();
}

} // namespace r8169
