// ════════════════════════════════════════════════════════════════
// boot_cfg.cpp — 启动期 override 配置（kernel.elf 侧加载器）
//
// 职责只剩「找到文本」这一步：
//   g_asset_table["initramfs movable"] → 主窗口重链成 VA →
//   initramfs_lookup("/boot.cfg") → boot_cfg_apply_text(KERNEL)。
//
// 解析 / schema / 逐键落地全部在 src/utils/boot_cfg_core.cpp（三端同一份）。
// 格式见 Docs/text_config_syntax_draft.md；键表见 boot/boot_cfg.h 的
// BOOT_CFG_SCHEMA（本文件不登记任何键 id，也没有 apply 分支）。
//
// 全程无堆、无异常；任何失败只是「保持默认」，绝不 boot_halt。
// 解析本身静默（输出后端尚未上线），统计落 g_boot_cfg_stat，
// 由 boot_cfg_report() 在输出子系统就绪后补打一行。
// ════════════════════════════════════════════════════════════════
#include "boot/boot_cfg.h"

#include "abi/asset_names.h"                    // asset_names::initramfs
#include "boot/asset_table.h"                   // g_asset_table / asset_table_entry
#include "abi/boot.h"                           // movable_file_entry_t
#include "initramfs/fs_format.h"                // initramfs_header
#include "init/initramfs_lookup.h"              // initramfs_lookup
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA
#include "log/init_printk.h"                    // boot_cfg_report 的输出
#include "util/text_cfg.h"                      // text_cfg_status（共享 core 的返回口径）

boot_cfg_t    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造
boot_cfg_stat g_boot_cfg_stat = {};

uint32_t boot_cfg_load()
{
    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 幂等：先归默认
    g_boot_cfg_stat = {};
    g_boot_cfg_stat.status = (uint8_t)text_cfg_status::empty;

    if (!g_asset_table) return 0;

    const asset_table_entry* e = g_asset_table->read(asset_names::initramfs);
    if (!e) return 0;

    // initramfs = movable（纯物理描述符）→ 经主窗口重链成 VA。
    // 依赖 PhyAddrAccessor::Init 已完成（见调用点 exec_env_prepare 的注释）。
    const movable_file_entry_t mf = *(const movable_file_entry_t*)e->data;
    if (!mf.base_ppn || !mf.size) return 0;
    const initramfs_header* rh =
        (const initramfs_header*)PHYACC_VA(mf.base_ppn << 12);

    uint64_t fsz = 0;
    uint64_t fva = initramfs_lookup(rh, "/boot.cfg", &fsz);
    if (!fva || fsz == 0) return 0;       // 无文件 → 默认

    // 解析 + 按 schema 落地：与 init / panic 共用同一份实现。
    return boot_cfg_apply_text((const char*)fva, (uint32_t)fsz,
                               BOOT_CFG_OWNER_KERNEL,
                               &g_boot_cfg, &g_boot_cfg_stat);
}

void boot_cfg_report()
{
    init_printk("boot.cfg: status=%s applied=%u foreign=%u unknown=%u "
                "invalid=%u line=%u\n",
                text_cfg_status_name((text_cfg_status)g_boot_cfg_stat.status),
                (unsigned)g_boot_cfg_stat.applied,
                (unsigned)g_boot_cfg_stat.foreign,
                (unsigned)g_boot_cfg_stat.unknown,
                (unsigned)g_boot_cfg_stat.invalid,
                (unsigned)g_boot_cfg_stat.err_line);
}
