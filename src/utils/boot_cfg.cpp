// ════════════════════════════════════════════════════════════════
// boot_cfg.cpp — kernel.elf 侧的 /boot.cfg.blob 视图构造入口
//
// 职责只剩「拿到 blob 地址 → 构造并发布一份已校验只读视图」：
//   panic_v2_bbs()->boot_cfg_pa/size （init Phase 2.5 解包出的唯一事实源）
//   → PHYACC_VA(pa) → placement new blob_praser → 发布 g_cfg_view。
//
// 校验 / 解析全部在 boot_blob_praser.cpp（三端同一份）。消费点取值走
// boot/boot_cfg_view.h 的 knob_*。集中式 boot_cfg_t / schema / report 已拆除
// （见 Docs/boot_cfg_decentralize_draft.md）。
//
// 构造点在单线程 boot 段（exec_env_prepare，远早于 AP bring-up），发布写在
// 构造语句之后 —— 之后多核只读共享，无需锁（见 boot_blob_praser.hpp 并发契约）。
// 全程无堆、无异常；任何失败只是「视图为空」，消费点回默认，绝不 boot_halt。
// ════════════════════════════════════════════════════════════════
#include "boot/boot_cfg.h"

#include "abi/boot_cfg_blob.h"                  // BOOT_CFG_BLOB_MAX_BYTES
#include "abi/panic_v2.h"                       // panic_bbs_t 字段布局
#include "boot/panic_v2.h"                      // panic_v2_bbs()
#include "boot_blob_praser.hpp"                 // blob_praser（去中心化只读视图）
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA

#include <new>                                  // placement new

namespace {

// 已校验只读视图的对象存储（.bss 生内存；宪法 §3.4 禁全局 C++ 构造函数）。
alignas(blob_praser) uint8_t g_cfg_store[sizeof(blob_praser)];
const blob_praser*          g_cfg_view = nullptr;   // 唯一发布点：boot_cfg_load

}  // namespace

const blob_praser* boot_cfg_view()
{
    return g_cfg_view;
}

uint32_t boot_cfg_load()
{
    const panic_bbs_t* bbs = panic_v2_bbs();
    if (!bbs) return 0;

    const uint64_t cfg_pa = bbs->boot_cfg_pa;
    const uint32_t cfg_sz = bbs->boot_cfg_size;
    if (cfg_pa == 0 || cfg_sz == 0) return 0;          // 未提供 → 无视图
    if (cfg_sz > BOOT_CFG_BLOB_MAX_BYTES) return 0;    // 非法 → 无视图

    // 只信 bbs 里的 PA 不够：先确认它完整落在本世界物理窗口覆盖的 RAM 内。
    const uint64_t cfg_end = cfg_pa + cfg_sz;
    if (cfg_end < cfg_pa || cfg_end > bbs->dram_top) return 0;

    const uint8_t* const blob =
        reinterpret_cast<const uint8_t*>(PHYACC_VA(cfg_pa));
    const auto*   const hdr =
        reinterpret_cast<const boot_cfg_blob_header*>(blob);

    // 先做 file_bytes 越界检查：否则构造期的「整文件趟雷」会越界读。
    if (hdr->file_bytes < sizeof(boot_cfg_blob_header) ||
        hdr->file_bytes > cfg_sz)
        return 0;

    // 幂等：视图只在首次成功路径上构造（同一段 PA，字节不变）。
    if (g_cfg_view == nullptr) {
        int rc = 0;
        g_cfg_view = new (g_cfg_store) blob_praser(hdr, &rc);
    }
    return (g_cfg_view != nullptr && g_cfg_view->ok()) ? 1u : 0u;
}
