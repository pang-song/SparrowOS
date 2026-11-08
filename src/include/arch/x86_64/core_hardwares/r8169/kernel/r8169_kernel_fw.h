#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_fw.h — kernel 侧取 PHY 厂商固件（initramfs 资产）
 *
 * init 世界的半边在 `src/init/core_hardwares/r8169_phy_fw_play.cpp`
 * （boot.cfg 路径 + g_initramfs_pa）；kernel 世界没有 g_initramfs_pa，
 * 走资产表里 init 交下来的 `initramfs movable`（movable_file_entry_t），
 * 再经 PHYACC_VA 取窗口地址、用同一个 initramfs_lookup 按路径查找。
 *
 * 本模块只**定位字节**，不播放、不分配：播放走
 * play_phy_firmware_bytes()（kernel/init 共享）。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

struct phy_fw_blob {
    const uint8_t* data = nullptr;
    uint32_t       bytes = 0;

    bool valid() const { return data != nullptr && bytes != 0; }
};

/**
 * 从资产表的 initramfs 里按路径取一份固件。
 *
 * 失败（资产表未就绪 / 没有 initramfs 资产 / 路径不存在 / 尺寸非法）返回
 * SRC_LOC()，已通过 plat.log 打原因；`out` 保持空。
 * 不 deal 资产（initramfs 可能还要被别的消费方读）；返回的指针在本次
 * 命令生命周期内有效。
 */
loc_code_t kernel_load_phy_firmware(platform& plat, const char* path,
                                    phy_fw_blob* out);

}  // namespace kernel
}  // namespace r8169
