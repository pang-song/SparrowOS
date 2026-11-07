// ════════════════════════════════════════════════════════════════
// panic_boot_cfg.cpp — panic.elf 的 /boot.cfg.blob 读取入口
//
// bbs v10 只交「解包区 PA + 实际字节数」；校验/解析/落地全部走
// boot_blob_praser.cpp + src/utils/boot_cfg_core.cpp（与 init / kernel 同一份）。
// 本文件只做四件事：
//   ① 校验 bbs 里的 PA/size 是否落在 panic 物理访问窗内；
//   ② 调 boot_cfg_apply_blob(owner = PANIC)；
//   ③ 把 `panic.dump.target_volume_uuid` 文本交给 util/uuid 解析；
//   ④ 暴露 `panic.dump` 转储档位（0 = 不转储 / 1 = 全量），供 panic_dump 闸门。
// 全程无堆、无输出、无异常；失败只回默认，不 halt。
// ════════════════════════════════════════════════════════════════
#include "panic/panic_boot_cfg.h"

#include "abi/boot_cfg_blob.h"   // BOOT_CFG_BLOB_MAX_BYTES
#include "util/uuid.h"

boot_cfg_t g_panic_boot_cfg = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造

namespace {

boot_cfg_stat g_stat;

}  // namespace

uint32_t panic_boot_cfg_load(const panic_bbs_t* bbs, uint64_t vbase)
{
    g_panic_boot_cfg = BOOT_CFG_DEFAULT;
    g_stat = {};
    g_stat.status = 0;   // blob_praser::prase_status::ok

    if (bbs == nullptr) return 0;

    // 窗没铺好 / 没交接 = 不可读；按未配置处理。
    if ((bbs->mem_view_flags & PANIC_MEM_VIEW_LOW_WINDOW) == 0) return 0;
    if (bbs->panic_img_paddr_access_window.vbase() == 0) return 0;

    const uint64_t pa = bbs->boot_cfg_pa;
    const uint32_t sz = bbs->boot_cfg_size;
    if (pa == 0 || sz == 0) return 0;
    if (sz > BOOT_CFG_BLOB_MAX_BYTES) return 0;

    const vm_interval& win = bbs->panic_img_paddr_access_window;
    if (!win.paddr_belong(pa)) return 0;
    const uint64_t end = pa + sz;
    if (end < pa || !win.paddr_belong(end - 1)) return 0;

    return boot_cfg_apply_blob(
        reinterpret_cast<const uint8_t*>(vbase + pa), sz,
        BOOT_CFG_OWNER_PANIC, &g_panic_boot_cfg, &g_stat);
}

const boot_cfg_stat* panic_boot_cfg_stat()
{
    return &g_stat;
}

bool panic_boot_cfg_target_uuid(uint8_t out[16])
{
    if (out == nullptr) return false;
    if (g_panic_boot_cfg.panic_dump_target_uuid[0] == '\0') return false;
    return uuid::parse_text(g_panic_boot_cfg.panic_dump_target_uuid, out);
}

uint8_t panic_boot_cfg_dump_mode()
{
    return g_panic_boot_cfg.panic_dump_mode;
}
