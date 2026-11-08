/**
 * r8169_kernel_fw.cpp — kernel 侧的 PHY 固件定位
 *
 * 数据来源链（见 Docs/r8169/kshell_r8169_command_draft.md §5.1）：
 *   g_asset_table->read("initramfs movable")
 *     → movable_file_entry_t（init 交下来的纯物理描述符）
 *     → base_ppn << 12 → PHYACC_VA → initramfs_header*
 *     → initramfs_lookup(hdr, path, &size)
 *
 * 不做任何拷贝：返回的是 initramfs 映射窗口内的只读指针。initramfs 资产
 * 不 deal（别的消费方也可能要读；dispose 的时机归 basic_init）。
 */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_fw.h"

#include "abi/asset_names.h"
#include "abi/boot.h"                            /* movable_file_entry_t */
#include "boot/asset_table.h"                    /* g_asset_table */
#include "init/initramfs_lookup.h"               /* initramfs_lookup / header */
#include "memory/main_phyaddr_access_window.h"   /* PHYACC_VA */

namespace r8169 {
namespace kernel {

loc_code_t kernel_load_phy_firmware(platform& plat, const char* path,
                                    phy_fw_blob* out)
{
    if (out == nullptr || path == nullptr)
        return SRC_LOC();

    *out = phy_fw_blob{};

    if (g_asset_table == nullptr) {
        plat.log(log_level::error,
                 "fw: asset table not ready (initramfs unavailable)");
        return SRC_LOC();
    }

    const asset_table_entry* e = g_asset_table->read(asset_names::initramfs);
    if (e == nullptr || e->data == nullptr ||
        e->desc_size != sizeof(movable_file_entry_t)) {
        plat.log(log_level::error,
                 "fw: initramfs asset missing or malformed (desc_size=%u)",
                 e == nullptr ? 0u : (unsigned)e->desc_size);
        return SRC_LOC();
    }

    // 自拷描述符：asset_table 的指针只在 read 与 deal 之间有效，deal 后悬垂。
    const movable_file_entry_t file = *static_cast<const movable_file_entry_t*>(e->data);
    if (file.base_ppn == 0 || file.size == 0) {
        plat.log(log_level::error,
                 "fw: initramfs descriptor empty (ppn=%lu size=%lu)",
                 (unsigned long)file.base_ppn, (unsigned long)file.size);
        return SRC_LOC();
    }

    const auto* hdr = reinterpret_cast<const initramfs_header*>(
        static_cast<uintptr_t>(PHYACC_VA(file.base_ppn << 12)));

    uint64_t size = 0;
    const uint64_t va = initramfs_lookup(hdr, path, &size);
    if (va == 0 || size == 0) {
        plat.log(log_level::error,
                 "fw: %s not found in initramfs (entry_size=%lu)",
                 path, (unsigned long)size);
        return SRC_LOC();
    }
    if (size > 0xFFFFFFFFull) {
        plat.log(log_level::error, "fw: %s too large (%lu bytes)", path,
                 (unsigned long)size);
        return SRC_LOC();
    }

    out->data = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(va));
    out->bytes = static_cast<uint32_t>(size);
    return 0;
}

}  // namespace kernel
}  // namespace r8169
