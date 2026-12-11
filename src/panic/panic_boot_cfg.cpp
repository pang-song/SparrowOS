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
#include "boot/boot_cfg_view.h"  // knob_int（去中心化取值）
#include "boot_blob_praser.hpp"  // blob_praser（去中心化只读视图）
#include "util/uuid.h"

#include <new>                   // placement new

boot_cfg_t g_panic_boot_cfg = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造

namespace {

boot_cfg_stat g_stat;

// 已校验只读视图的对象存储（.bss 生内存；宪法 §3.4 禁全局 C++ 构造函数）。
// 构造在单线程 boot 点、发布在构造之后——见 boot_blob_praser.hpp 并发契约。
alignas(blob_praser) uint8_t g_cfg_store[sizeof(blob_praser)];
const blob_praser*          g_cfg_view = nullptr;

}  // namespace

const blob_praser* panic_boot_cfg_view()
{
    return g_cfg_view;
}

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

    const uint8_t* const blob = reinterpret_cast<const uint8_t*>(vbase + pa);

    // 段②：构造常驻只读视图（构造在这个单线程 boot 点，趟雷 #PF 落在这里）。
    // 先做 file_bytes 越界检查，避免构造期越界读。
    if (g_cfg_view == nullptr) {
        const auto* hdr = reinterpret_cast<const boot_cfg_blob_header*>(blob);
        if (hdr->file_bytes >= sizeof(boot_cfg_blob_header) &&
            hdr->file_bytes <= sz) {
            int rc = 0;
            g_cfg_view = new (g_cfg_store) blob_praser(hdr, &rc);
        }
    }

    return boot_cfg_apply_blob(
        blob, sz, BOOT_CFG_OWNER_PANIC, &g_panic_boot_cfg, &g_stat);
}

const boot_cfg_stat* panic_boot_cfg_stat()
{
    return &g_stat;
}

bool panic_boot_cfg_target_uuid(uint8_t out[16])
{
    if (out == nullptr) return false;

    // 现场取 panic.dump.target_volume_uuid（TEXT，36 字符）→ 有界拷进本地缓冲，
    // 再交给 uuid::parse_text（它要 NUL 串，blob 里的 value 不是 NUL 结尾）。
    const blob_praser* const cfg = panic_boot_cfg_view();
    const char* v = nullptr;
    uint32_t    n = 0;
    if (cfg == nullptr ||
        !cfg->find("panic.dump.target_volume_uuid", &v, &n) || n == 0)
        return false;
    if (n > BOOT_CFG_UUID_STR_MAX) return false;

    char text[BOOT_CFG_UUID_STR_MAX + 1];
    for (uint32_t i = 0; i < n; ++i) text[i] = v[i];
    text[n] = '\0';
    return uuid::parse_text(text, out);
}

uint8_t panic_boot_cfg_dump_mode()
{
    // 现场取 panic.dump：0 = 不转储（默认），1 = 全量；>1 视为非法、保持默认。
    int mode = 0;
    (void)knob_int(panic_boot_cfg_view(), "panic.dump", 0, 1, &mode);
    return (uint8_t)mode;
}
