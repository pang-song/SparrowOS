/**
 * family_pch_nvm.cpp — I219（PCH，`pch_spt` 及以后）的 NVM 字读（R0.5）
 *
 * 为什么需要这一段：`e1000_sw_lcd_config_ich8lan()`（ich8lan.c:2240）在
 * **每次 PHY 复位后**要从 NVM 的扩展配置区读出一组 `(value, addr)` 对，
 * 逐条写回 PHY。该函数头注写明原因：PCH 的 NVM 配置在掉电/复位后不会自动
 * 重载，必须由 SW 手工补。没有「能读 NVM」这一层，那段就无法落地。
 *
 * 契约来源（Linux 7.3.5，逐段对拍，只搬不改语义）：
 *   · `e1000_init_nvm_params_ich8lan()`       ich8lan.c:678  → flash_base_addr /
 *     flash_bank_size 的来源（SPT+ 走 `STRAP`，不是 `GFPREG`）
 *   · `e1000_valid_nvm_bank_detect_ich8lan()` ich8lan.c:3302 → SPT+ 分支
 *   · `e1000_read_nvm_spt()`                   ich8lan.c:3409 → 字对拆装
 *   · `e1000_read_flash_dword_ich8lan()`       ich8lan.c:3680
 *   · `e1000_read_flash_data32_ich8lan()`      ich8lan.c:3790 → **只有 32 位访问**
 *   · `e1000_flash_cycle_init_ich8lan()` / `e1000_flash_cycle_ich8lan()`
 *   · `e1000_acquire_nvm_ich8lan()` / release  ich8lan.c:1858 → PCH 上是空操作
 *
 * SPT+ 与老 ICH 的三处硬差异（抄错就永远读不出来）：
 *   ① `GFPREG` 没有了，NVM 大小取自 `STRAP` 的 `NVMS` 字段（bits 5:1）；
 *   ② flash 寄存器在 **GbE 内存空间**（`BAR0 + 0xE000`），只能 32 位访问；
 *   ③ `HSFCTL`（控制）是 `HSFSTS` 那个 32 位寄存器的**高 16 位**：
 *      读 `er32(HSFSTS) >> 16`，写 `er32(HSFSTS) = ctl << 16`。
 *
 * 边界：本文件只读，不写 flash、不碰 PHY。判定用返回值 + 调用方日志；
 * 这里不打印（与 `phy_mdic.cpp` 同一条纪律：失败点由调用方记）。
 */

#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp"

#include "abi/src_loc.h"                                   // SRC_LOC / loc_code_t
#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"         // STRAP
#include "arch/x86_64/core_hardwares/e1000e/nvm.hpp"         // ich / ich_flash
#include "ktime.h"                                           // get_microsecond_stamp

namespace e1000e_phy {

namespace {

namespace nvmich = e1000e_abi::nvm::ich;
namespace ich8   = e1000e_abi::regs::ich8;
namespace flash  = e1000e_abi::nvm::ich_flash;

// ── HSFSTS / HSFCTL 位（defines.h union ich8_hws_flash_status / _ctrl）──
// 状态在 32 位寄存器的低 16 位：
constexpr uint32_t kHsfstsDone       = 0x00000001u;  // bit0 FLCDONE
constexpr uint32_t kHsfstsError      = 0x00000002u;  // bit1 FLCERR
constexpr uint32_t kHsfstsInProgress = 0x00000020u;  // bit5 FLCINPROG
// 控制在同一个寄存器的高 16 位：
constexpr uint32_t kHsfctlGo         = 0x00000001u;  // bit0  FLCGO
constexpr uint32_t kHsfctlCycleShift = 1;            // bits2:1 FLCYCLE
constexpr uint32_t kHsfctlCycleMask  = 0x00000006u;
constexpr uint32_t kHsfctlBcShift    = 8;            // bits9:8 FLDBCOUNT
constexpr uint32_t kHsfctlBcMask     = 0x00000300u;

/// 一次 flash cycle 的有界上界。Linux 是
/// `ICH_FLASH_READ_COMMAND_TIMEOUT = 10'000'000` 次 `udelay(1)`（≈10 s），
/// 这里按「真机一次读是微秒级」收紧到 50 ms：正常路径不触发，异常路径不挂死。
constexpr uint64_t kCycleTimeoutUs = 50'000;

/// `ICH_FLASH_CYCLE_REPEAT_COUNT`：FLCERR 时整段重试次数（Linux 是 10）。
constexpr uint32_t kCycleRepeat = 10;

inline uint32_t rd32(volatile uint8_t* base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(base + off);
}

inline void wr32(volatile uint8_t* base, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + off) = value;
}

/// `hw->nvm.flash_bank_size`（**字**数）：SPT+ 由 `STRAP.NVMS` 推出来。
/// Linux：`nvm_size = ((STRAP >> 1) & 0x1F + 1) * 4096` 字节；
/// 再切两半（双 bank），再除以 2 得字数。
uint32_t flash_bank_size_words(volatile uint8_t* regs_ptr)
{
    const uint32_t strap = rd32(regs_ptr, ich8::STRAP);
    const uint32_t nvm_bytes =
        (((strap >> 1) & 0x1Fu) + 1u) * nvmich::SIZE_MULTIPLIER;
    return nvm_bytes / 2u / 2u;
}

/// `e1000_flash_cycle_init_ich8lan()`：让控制器可以接受新 cycle。
loc_code_t flash_cycle_init(volatile uint8_t* f)
{
    uint32_t hsfsts = rd32(f, flash::HSFSTS);
    if ((hsfsts & kHsfstsInProgress) == 0) {
        // 没有 cycle 在跑：直接置 FDONE（Linux 用它当「上一次完成」的标记）。
        hsfsts |= kHsfstsDone;
        wr32(f, flash::HSFSTS, hsfsts & 0xFFFFu);
        return 0;
    }

    // 有 cycle 在跑：有界等它结束，再置 FDONE。
    const uint64_t deadline = ktime::get_microsecond_stamp() + kCycleTimeoutUs;
    for (;;) {
        hsfsts = rd32(f, flash::HSFSTS);
        if ((hsfsts & kHsfstsInProgress) == 0)
            break;
        if (ktime::get_microsecond_stamp() >= deadline)
            return SRC_LOC();                    // 控制器忙，换 attempt 也没用
        ktime::microsecond_polling(1);
    }
    hsfsts |= kHsfstsDone;
    wr32(f, flash::HSFSTS, hsfsts & 0xFFFFu);
    return 0;
}

/// `e1000_flash_cycle_ich8lan()`：置 FLCGO 并等 FDONE。
loc_code_t flash_cycle_go(volatile uint8_t* f)
{
    uint32_t hsfctl = rd32(f, flash::HSFSTS) >> 16;   // SPT+：控制在高 16 位
    hsfctl |= kHsfctlGo;
    wr32(f, flash::HSFSTS, hsfctl << 16);

    const uint64_t deadline = ktime::get_microsecond_stamp() + kCycleTimeoutUs;
    for (;;) {
        const uint32_t hsfsts = rd32(f, flash::HSFSTS) & 0xFFFFu;
        if ((hsfsts & kHsfstsDone) != 0)
            return ((hsfsts & kHsfstsError) != 0) ? SRC_LOC() : 0;
        if (ktime::get_microsecond_stamp() >= deadline)
            return SRC_LOC();                    // 超时：cycle 没完成
        ktime::microsecond_polling(1);
    }
}

/// `e1000_read_flash_data32_ich8lan()`：按**字节偏移**读一个 dword。
loc_code_t read_flash_dword(volatile uint8_t* f, uint32_t byte_off, uint32_t* out)
{
    if (out == nullptr || byte_off > flash::LINEAR_ADDR_MASK)
        return SRC_LOC();

    // SPT+：flash_base_addr = 0（flash 区域在 GbE 内存空间，不再有 GFPREG 基址）。
    const uint32_t linear = byte_off & flash::LINEAR_ADDR_MASK;

    for (uint32_t attempt = 0; attempt <= kCycleRepeat; ++attempt) {
        ktime::microsecond_polling(1);

        if (flash_cycle_init(f) != 0)
            return SRC_LOC();

        // 字节数 4 → FLDBCOUNT = 3；cycle = READ。
        uint32_t ctl = rd32(f, flash::HSFSTS) >> 16;
        ctl &= ~(kHsfctlCycleMask | kHsfctlBcMask);
        ctl |= (3u << kHsfctlBcShift);
        ctl |= ((uint32_t)flash::CYCLE_READ << kHsfctlCycleShift);
        wr32(f, flash::HSFSTS, ctl << 16);

        wr32(f, flash::FADDR, linear);

        if (flash_cycle_go(f) == 0) {
            *out = rd32(f, flash::FDATA0);
            return 0;
        }

        // 失败：只有 FLCERR 值得重试；FDONE 都没等到就直接放弃。
        const uint32_t hsfsts = rd32(f, flash::HSFSTS) & 0xFFFFu;
        if ((hsfsts & kHsfstsError) == 0)
            return SRC_LOC();
    }
    return SRC_LOC();
}

/// `e1000_read_flash_dword_ich8lan()`：入参是**字**偏移。
loc_code_t read_flash_dword_at_word(volatile uint8_t* f, uint32_t word_off,
                                    uint32_t* out)
{
    return read_flash_dword(f, word_off << 1, out);
}

/// `e1000_valid_nvm_bank_detect_ich8lan()` 的 SPT+ 分支。
/// 读 word 0x13 的那个 dword，取 bits15:8 当签名字节，`&0xC0 == 0x80` 即有效。
loc_code_t valid_bank_detect(volatile uint8_t* f, volatile uint8_t* regs_ptr,
                             uint16_t* out_bank)
{
    if (out_bank == nullptr)
        return SRC_LOC();
    *out_bank = 0;                                  // 读失败按 bank 0（Linux 同）

    uint32_t dword = 0;
    if (read_flash_dword_at_word(f, nvmich::SIG_WORD, &dword) != 0)
        return SRC_LOC();
    if ((((dword >> 8) & 0xFFu) & nvmich::VALID_SIG_MASK) == nvmich::SIG_VALUE)
        return 0;                                   // bank 0 有效

    const uint32_t bank_size = flash_bank_size_words(regs_ptr);
    if (read_flash_dword_at_word(f, nvmich::SIG_WORD + bank_size, &dword) != 0)
        return SRC_LOC();
    if ((((dword >> 8) & 0xFFu) & nvmich::VALID_SIG_MASK) == nvmich::SIG_VALUE) {
        *out_bank = 1;
        return 0;
    }
    return SRC_LOC();                               // 两个都无效
}

}  // namespace

loc_code_t pch_nvm_read_words(volatile uint8_t* regs_ptr, uint16_t word_off,
                              uint16_t count, uint16_t* out)
{
    if (regs_ptr == nullptr || out == nullptr || count == 0)
        return SRC_LOC();
    if (static_cast<uint32_t>(word_off) + static_cast<uint32_t>(count) > 0xFFFFu)
        return SRC_LOC();                           // 字地址越界（NVM 只有 16 位字地址）

    volatile uint8_t* f = regs_ptr + flash::FLASH_BASE_ADDR;

    uint16_t bank = 0;
    (void)valid_bank_detect(f, regs_ptr, &bank);     // 失败按 bank 0（Linux 只 e_dbg）
    const uint32_t act = (bank != 0 ? flash_bank_size_words(regs_ptr) : 0u)
                         + static_cast<uint32_t>(word_off);

    // `e1000_read_nvm_spt()` 的字对拆装：一次 flash 读给一个 dword（两字），
    // 奇数尾项也要落在正确的半区（Linux 用「回退到偶字地址再按奇偶取半」）。
    for (uint32_t i = 0; i < count; i += 2) {
        uint32_t dword = 0;
        if (count - i == 1) {
            const uint32_t rel = act + i;
            const uint32_t aligned = rel - (rel % 2u);
            if (read_flash_dword_at_word(f, aligned, &dword) != 0)
                return SRC_LOC();
            out[i] = (rel % 2u == 0) ? static_cast<uint16_t>(dword & 0xFFFFu)
                                     : static_cast<uint16_t>(dword >> 16);
        } else {
            if (read_flash_dword_at_word(f, act + i, &dword) != 0)
                return SRC_LOC();
            out[i]     = static_cast<uint16_t>(dword & 0xFFFFu);
            out[i + 1] = static_cast<uint16_t>(dword >> 16);
        }
    }
    return 0;
}

}  // namespace e1000e_phy
