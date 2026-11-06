// ════════════════════════════════════════════════════════════════
// boot_cfg.cpp — 启动期 override 配置（kernel.elf 侧加载器）
//
// 职责只剩「拿到文本地址」这一步：
//   panic_v2_bbs()->boot_cfg_pa/size （init Phase 2.5 解包出的唯一事实源）
//   → PHYACC_VA(pa) → boot_cfg_apply_text(KERNEL)。
//
// 解析 / schema / 逐键落地全部在 src/utils/boot_cfg_core.cpp（三端同一份）。
// 不再从 initramfs 资产表取 /boot.cfg：文本在 Phase 2.5 已解包到专属页，
// kernel / panic 与 init 看到的是同一段字节。
//
// 全程无堆、无异常；任何失败只是「保持默认」，绝不 boot_halt。
// 解析本身静默（输出后端尚未上线），统计落 g_boot_cfg_stat，
// 由 boot_cfg_report() 在输出子系统就绪后补打一行。
// ════════════════════════════════════════════════════════════════
#include "boot/boot_cfg.h"

#include "abi/panic_v2.h"                       // panic_bbs_t 字段布局
#include "boot/panic_v2.h"                      // panic_v2_bbs()
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA
#include "log/init_printk.h"                    // boot_cfg_report 的输出
#include "util/text_cfg.h"                      // TEXT_CFG_MAX_BYTES / status

boot_cfg_t    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造
boot_cfg_stat g_boot_cfg_stat = {};

uint32_t boot_cfg_load()
{
    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 幂等：先归默认
    g_boot_cfg_stat = {};
    g_boot_cfg_stat.status = (uint8_t)text_cfg_status::empty;

    const panic_bbs_t* bbs = panic_v2_bbs();
    if (!bbs) return 0;

    const uint64_t cfg_pa = bbs->boot_cfg_pa;
    const uint32_t cfg_sz = bbs->boot_cfg_size;
    if (cfg_pa == 0 || cfg_sz == 0) return 0;          // 未提供 → 默认
    if (cfg_sz > TEXT_CFG_MAX_BYTES) return 0;         // 非法 → 默认

    // 只信 bbs 里的 PA 不够：先确认它完整落在本世界物理窗口覆盖的 RAM 内。
    const uint64_t cfg_end = cfg_pa + cfg_sz;
    if (cfg_end < cfg_pa || cfg_end > bbs->dram_top) return 0;

    // 解析 + 按 schema 落地：与 init / panic 共用同一份实现。
    return boot_cfg_apply_text(
        reinterpret_cast<const char*>(PHYACC_VA(cfg_pa)), cfg_sz,
        BOOT_CFG_OWNER_KERNEL, &g_boot_cfg, &g_boot_cfg_stat);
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
