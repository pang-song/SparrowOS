// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

/**
 * r8169_phy_fw_play_core.cpp — 固件播放的共享半边（kernel / init 同一份）
 *
 * 分工：
 *   · r8169_phy_fw.cpp（播放器本体）—— 格式校验 + opcode 解释，零硬件依赖；
 *   · 本文件 —— 把 opcode 的 (channel, page, reg) 翻成 phy 的 OCP/MII 访问，
 *     并调 run_phy_firmware；
 *   · 两个世界的薄层 —— init: boot.cfg 路径 + initramfs；
 *     kernel: 资产表 + initramfs（见 r8169_kernel_fw.cpp）。
 *
 * 为什么把回调搬到这里：通道/分页换算是**契约**（真机首跑翻车过一次：
 * 靠 page 值猜通道会把合法的 MAC 写入当非法拒掉）。init 与 kernel 各抄一份
 * 就是两个漂移点；搬成共享函数后只有这一处会算地址。
 *
 * 地址换算照 Linux r8168g_mdio_* / r8168_mac_mcu_*：
 *   · channel 0 + page 0xa40 → 标准 MII：addr = 0xa400 + reg*2
 *   · channel 0 + 其它 page   → 分页：    addr = (page<<4) | ((reg-0x10)*2)
 *   · channel 1               → MAC OCP：  addr = (page<<4) + reg（走 OCPDR）
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace {

constexpr uint32_t kStdPhyPage = 0xa40;

struct fw_ctx {
    phy*      p = nullptr;
    platform* host = nullptr;
    uint32_t  channel = 0;      // 0 = GPHY，1 = MAC MCU
    bool      fail_logged = false;
};

void fw_log_fail(fw_ctx* c, const char* dir, uint32_t page, uint32_t reg,
                 uint32_t val)
{
    if (c->fail_logged) return;
    c->fail_logged = true;
    c->host->log(log_level::error,
                 "phy_fw: first failed %s ch=%u page=0x%x reg=0x%x val=0x%x",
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
    c->host->delay_us(static_cast<uint64_t>(ms) * 1000ull);
}

void fw_channel_cb(void* ctx, uint32_t channel)
{
    static_cast<fw_ctx*>(ctx)->channel = channel;
}

}  // namespace

bool play_phy_firmware_bytes(platform& plat, phy& p,
                             const uint8_t* data, uint32_t bytes)
{
    if (data == nullptr || bytes == 0) {
        plat.log(log_level::error, "phy_fw: empty firmware blob");
        return false;
    }
    if (!p.usable()) {
        plat.log(log_level::error, "phy_fw: PHY channel unusable");
        return false;
    }

    fw_ctx c{};
    c.p = &p;
    c.host = &plat;

    phy_fw_ops ops{};
    ops.write = &fw_write_cb;
    ops.read = &fw_read_cb;
    ops.delay_ms = &fw_delay_cb;
    ops.channel_chg = &fw_channel_cb;

    return run_phy_firmware(data, bytes, ops, &c);
}

}  // namespace r8169
