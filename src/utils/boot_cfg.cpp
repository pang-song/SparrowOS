// ════════════════════════════════════════════════════════════════
// boot_cfg.cpp — 启动期 override 配置（kernel.elf 侧实现）
//
// 线路：g_asset_table["initramfs movable"] → 主窗口重链成 VA →
//       initramfs_lookup("/boot.cfg") → text_cfg_parse(require_sorted) →
//       按 schema 的 owner/type 逐键落地。
//
// 格式见 Docs/text_config_syntax_draft.md；键名/类型/归属只认
// boot/boot_cfg.h 的 BOOT_CFG_SCHEMA（本文件不登记任何键 id）。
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
#include "util/text_cfg.h"                      // 共享文本配置解析器

boot_cfg_t    g_boot_cfg      = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造
boot_cfg_stat g_boot_cfg_stat = {};

namespace {

// 解析视图（约 1.6 KiB）：静态存放，不进深栈。
text_cfg_view g_cfg_view;

// 有界拷贝文本值（UUID 文本）。调用方已保证 val_len <= BOOT_CFG_UUID_STR_MAX。
void copy_text(char* dst, const text_cfg_entry* e)
{
    uint32_t n = e->val_len;
    if (n > BOOT_CFG_UUID_STR_MAX) n = BOOT_CFG_UUID_STR_MAX;
    for (uint32_t i = 0; i < n; ++i) dst[i] = e->val[i];
    dst[n] = '\0';
}

// 单键落地。返回 true = 已消费且值合法；false = 类型错/越界（调用方计 invalid）。
// 只有 owner 含 KERNEL 的键会走到这里（调度在 boot_cfg_load 里）。
bool apply_entry(const text_cfg_entry* e)
{
    bool     b = false;
    uint64_t u = 0;

    // ── 日志文本后端（相互独立；环 ring_log 恒开，不在此列）──
    if (text_cfg_key_is(e, "log.uart")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_boot_cfg.log_uart = b;
        return true;
    }
    if (text_cfg_key_is(e, "log.gop")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_boot_cfg.log_gop = b;
        return true;
    }

    // ── 世界选择 / shell 前端 ──
    if (text_cfg_key_is(e, "ymir.mode")) {
        if (!text_cfg_u64(e, &u) || u > (uint64_t)ymir_mode_t::TEST_WRAITH) return false;
        g_boot_cfg.ymir = (ymir_mode_t)u;
        return true;
    }
    if (text_cfg_key_is(e, "kshell.frontend")) {
        if (!text_cfg_u64(e, &u) || u > 3) return false;   // 0=none 1=screen 2=spdb_net 3=ci_magicbp
        g_boot_cfg.kshell_frontend = (uint8_t)u;
        return true;
    }

    // ── B 段：硬性启动要求 ──
    if (text_cfg_key_is(e, "require.i8042")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_boot_cfg.require_i8042 = b;
        return true;
    }

    // ── panic.elf 冒烟场景 ──
    if (text_cfg_key_is(e, "panic.mvp")) {
        if (!text_cfg_u64(e, &u) || u > 4) return false;
        g_boot_cfg.panic_mvp = (uint8_t)u;
        return true;
    }

    // ── Intel PT 环大小：128 KiB << value，上限 16（8 GiB/核）只挡移位溢出；
    //    「太大」的实际把关是 bring-up 的 FPA 分配 + 75% 水位线。 ──
    if (text_cfg_key_is(e, "pt.ring_shift")) {
        if (!text_cfg_u64(e, &u) || u > 16) return false;
        g_boot_cfg.pt_ring_shift = (uint8_t)u;
        return true;
    }

    return false;   // schema 有、apply 没有 = schema/落地漂移（计 invalid）
}

}  // namespace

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

    const text_cfg_report rep = text_cfg_parse(
        (const char*)fva, (uint32_t)fsz, &g_cfg_view, /*require_sorted=*/true);
    g_boot_cfg_stat.status   = (uint8_t)rep.status;
    g_boot_cfg_stat.err_line = rep.line;

    if (rep.status != text_cfg_status::ok &&
        rep.status != text_cfg_status::empty) {
        return 0;                          // 整份坏 → 默认
    }

    for (uint16_t i = 0; i < g_cfg_view.count; ++i) {
        const text_cfg_entry& ent = g_cfg_view.entries[i];
        const boot_cfg_key_spec* spec = boot_cfg_spec_find(ent.key, ent.key_len);
        if (!spec) {                       // schema 里根本没有：多半是笔误
            ++g_boot_cfg_stat.unknown;
            continue;
        }
        if ((spec->owner & BOOT_CFG_OWNER_KERNEL) == 0) {
            ++g_boot_cfg_stat.foreign;     // init / panic 的键
            continue;
        }
        if (apply_entry(&ent)) ++g_boot_cfg_stat.applied;
        else                   ++g_boot_cfg_stat.invalid;
    }

    return g_boot_cfg_stat.applied;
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
