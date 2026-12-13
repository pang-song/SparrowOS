// ════════════════════════════════════════════════════════════════
// panic_boot_cfg.cpp — panic.elf 的 /boot.cfg.blob 视图入口
//
// bbs v10 只交「解包区 PA + 实际字节数」；校验/解析走 boot_blob_praser.cpp
// （与 init / kernel 同一份）。去中心化后（见 Docs/boot_cfg_decentralize_draft.md）
// 本文件只做两件事：
//   ① 校验 bbs 里的 PA/size 是否落在 panic 物理访问窗内 → 构造并发布只读视图；
//   ② 暴露访问器：目标卷 UUID、`panic.dump` 档位、`panic.finish` 终局
//      （现场从视图取）。
// 具体旋钮由访问器现场取；不再有统一落地结构。
// 全程无堆、无输出、无异常；失败只回默认，不 halt。
// ════════════════════════════════════════════════════════════════
#include "panic/panic_boot_cfg.h"

#include "abi/boot_cfg_blob.h"   // BOOT_CFG_BLOB_MAX_BYTES
#include "boot/boot_cfg_view.h"  // knob_int（去中心化取值）
#include "boot_blob_praser.hpp"  // blob_praser（去中心化只读视图）
#include "util/uuid.h"

#include <new>                   // placement new

namespace {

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

    // 构造常驻只读视图（构造在这个单线程 boot 点，趟雷 #PF 落在这里）。
    // 先做 file_bytes 越界检查，避免构造期越界读。
    if (g_cfg_view == nullptr) {
        const auto* hdr = reinterpret_cast<const boot_cfg_blob_header*>(blob);
        if (hdr->file_bytes >= sizeof(boot_cfg_blob_header) &&
            hdr->file_bytes <= sz) {
            int rc = 0;
            g_cfg_view = new (g_cfg_store) blob_praser(hdr, &rc);
        }
    }

    return (g_cfg_view != nullptr && g_cfg_view->ok()) ? 1u : 0u;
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

panic_finish_t panic_boot_cfg_finish()
{
    // 现场取 panic.finish（HALT / RESET，ASCII 大小写不敏感由 knob_token 负责）。
    // 未命中 / 非法 / 视图不可用 → 保持 HALT（与旧版「dump 完永久停机」一致）。
    static const char* const allowed[] = { "HALT", "RESET" };
    uint32_t idx = 0;
    if (!knob_token(panic_boot_cfg_view(), "panic.finish", allowed, 2, &idx))
        return panic_finish_t::HALT;
    return (panic_finish_t)(uint8_t)idx;
}
