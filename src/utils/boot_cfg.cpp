// ════════════════════════════════════════════════════════════════
// boot_cfg.cpp — 启动期 override 配置（kernel.elf 侧加载器）
//
// 职责只剩「拿到 blob 地址」这一步：
//   panic_v2_bbs()->boot_cfg_pa/size （init Phase 2.5 解包出的唯一事实源）
//   → PHYACC_VA(pa) → boot_cfg_apply_blob(KERNEL)。
//
// 校验 / 解析 / schema / 逐键落地全部在 src/utils/boot_cfg_core.cpp
// 与 boot_blob_praser.cpp（三端同一份）。
// 不再从 initramfs 资产表取 /boot.cfg.blob：blob 在 Phase 2.5 已解包到
// 专属页，kernel / panic 与 init 看到的是同一段字节。
//
// 全程无堆、无异常；任何失败只是「保持默认」，绝不 boot_halt。
// 解析本身静默（输出后端尚未上线），统计落 g_boot_cfg_stat，
// 由 boot_cfg_report() 在输出子系统就绪后补打一行。
// ════════════════════════════════════════════════════════════════
#include "boot/boot_cfg.h"

#include "abi/boot_cfg_blob.h"                  // BOOT_CFG_BLOB_MAX_BYTES
#include "abi/panic_v2.h"                       // panic_bbs_t 字段布局
#include "boot/panic_v2.h"                      // panic_v2_bbs()
#include "boot_blob_praser.hpp"                 // blob_praser（去中心化只读视图）
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA
#include "log/init_printk.h"                    // boot_cfg_report 的输出

#include <new>                                  // placement new

boot_cfg_t    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造
boot_cfg_stat g_boot_cfg_stat = {};

namespace {

// 已校验只读视图的对象存储（.bss 生内存；宪法 §3.4 禁全局 C++ 构造函数）。
// 「构造在单线程 boot 点、发布在构造之后」——见 boot_blob_praser.hpp 并发契约。
alignas(blob_praser) uint8_t g_cfg_store[sizeof(blob_praser)];
const blob_praser*          g_cfg_view = nullptr;   // 唯一发布点：boot_cfg_load

}  // namespace

const blob_praser* boot_cfg_view()
{
    return g_cfg_view;
}

uint32_t boot_cfg_load()
{
    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 幂等：先归默认
    g_boot_cfg_stat = {};
    g_boot_cfg_stat.status = 0;           // blob_praser::prase_status::ok

    const panic_bbs_t* bbs = panic_v2_bbs();
    if (!bbs) return 0;

    const uint64_t cfg_pa = bbs->boot_cfg_pa;
    const uint32_t cfg_sz = bbs->boot_cfg_size;
    if (cfg_pa == 0 || cfg_sz == 0) return 0;          // 未提供 → 默认
    if (cfg_sz > BOOT_CFG_BLOB_MAX_BYTES) return 0;    // 非法 → 默认

    // 只信 bbs 里的 PA 不够：先确认它完整落在本世界物理窗口覆盖的 RAM 内。
    const uint64_t cfg_end = cfg_pa + cfg_sz;
    if (cfg_end < cfg_pa || cfg_end > bbs->dram_top) return 0;

    const uint8_t* const blob =
        reinterpret_cast<const uint8_t*>(PHYACC_VA(cfg_pa));

    // 段②：构造一份常驻只读视图，供后续去中心化消费点现场查询。
    // 先做与 apply_blob 同口径的 file_bytes 越界检查——否则构造期的
    // 「整文件趟雷」会越界读。失败则视图保持 nullptr（消费点各自回默认）。
    if (g_cfg_view == nullptr) {
        const auto* hdr = reinterpret_cast<const boot_cfg_blob_header*>(blob);
        if (hdr->file_bytes >= sizeof(boot_cfg_blob_header) &&
            hdr->file_bytes <= cfg_sz) {
            int rc = 0;
            g_cfg_view = new (g_cfg_store) blob_praser(hdr, &rc);
        }
    }

    // 旧路径照跑：解析 + 按 schema 落地（段②临时双解析，schema 链路在段④拆除）。
    return boot_cfg_apply_blob(blob, cfg_sz, BOOT_CFG_OWNER_KERNEL,
                               &g_boot_cfg, &g_boot_cfg_stat);
}

void boot_cfg_report()
{
    init_printk("boot.cfg: status=%s applied=%u foreign=%u unknown=%u "
                "invalid=%u\n",
                boot_cfg_status_name(g_boot_cfg_stat.status),
                (unsigned)g_boot_cfg_stat.applied,
                (unsigned)g_boot_cfg_stat.foreign,
                (unsigned)g_boot_cfg_stat.unknown,
                (unsigned)g_boot_cfg_stat.invalid);
}
