/**
 * init_boot_cfg.cpp — init.elf 侧解析 /boot.cfg（纯文本键值，字符串键）
 *
 * 设计边界：
 *   · 格式与运行期规则只认 Docs/text_config_syntax_draft.md；
 *     键名 / 类型 / 归属只认 boot/boot_cfg.h 的 BOOT_CFG_SCHEMA ——
 *     本文件不登记键表、不定义线格式。
 *   · 只落地 owner 含 INIT 的键：
 *       init.leave_with_log                  → bool
 *       init.leave_with_log.target_partition_uuid → 36 字符 RavenFS volume UUID
 *       init.leave_with_log.dump_full_ram    → bool（sink 之后做全量 RAM dump）
 *       init.leave_with_log.row_hammer_attackt_reasearch → bool（行锤实验总闸）
 *       init.leave_with_log.e1000e_probe     → bool（e1000e 硬件契约探针总闸）
 *       init.leave_with_log.e1000e_tx_hello  → bool（e1000e 第一帧 TX 冒烟）
 *       init.leave_with_log.r8169_probe      → bool（r8169 硬件契约探针总闸）
 *       init.leave_with_log.r8169_reset_experiment → bool（r8169 复位判据实体机实验）
 *       init.leave_with_log.r8169_tx_hello   → bool（r8169 首帧 TX 冒烟，3 轮）
 *       init.leave_with_log.r8169_phy_firmware → text（PHY 固件在 initramfs 内的路径）
 *       init.uart                            → bool（init_printk 的 UART 后端）
 *       init.log.gop                         → bool（init_printk 的 GOP 后端）
 *       panic.dump.target_volume_uuid        → 36 字符（Phase 4 写进 bbs）
 *     kernel 世界的键保持默认、只计 foreign，不算错误。
 *   · 任何损坏（语法/排序/类型）都只丢弃该键或整体回默认，
 *     绝不 init_fatal —— 日志功能坏了不能拖垮启动。
 */
#include "init/util/init_boot_cfg.h"

#include "initramfs/fs_format.h"
#include "init/initramfs_lookup.h"
#include "init/util/printk.h"
#include "util/text_cfg.h"

boot_cfg_t g_init_boot_cfg = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造

namespace {

text_cfg_view  g_cfg_view;
boot_cfg_stat  g_cfg_stat;

void copy_text(char* dst, const text_cfg_entry* e)
{
    uint32_t n = e->val_len;
    if (n > BOOT_CFG_UUID_STR_MAX) n = BOOT_CFG_UUID_STR_MAX;
    for (uint32_t i = 0; i < n; ++i) dst[i] = e->val[i];
    dst[n] = '\0';
}

// 返回 true = 已消费且值合法；false = 类型错/越界（计 invalid）。
bool apply_entry(const text_cfg_entry* e)
{
    bool b = false;

    if (text_cfg_key_is(e, "init.leave_with_log")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.target_partition_uuid")) {
        if (e->val_len > BOOT_CFG_UUID_STR_MAX) return false;
        copy_text(g_init_boot_cfg.leave_with_log_target_uuid, e);
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.dump_full_ram")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_dump_full_ram = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.row_hammer_attackt_reasearch")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_row_hammer = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.e1000e_probe")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_e1000e_probe = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.e1000e_tx_hello")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_e1000e_tx_hello = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_probe")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_probe = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_reset_experiment")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_reset_experiment = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_tx_hello")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_tx_hello = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_clock_ruler")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_clock_ruler = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_tx_timeline")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_tx_timeline = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_fwd_window")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_fwd_window = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_rx_window")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_rx_window = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_rx_reset")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_rx_reset = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_jumbo")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.leave_with_log_r8169_jumbo = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_rx_variant")) {
        // 变体名比 UUID 短，同样走有界拷贝；空值 = "base"。
        if (e->val_len > BOOT_CFG_PATH_STR_MAX) return false;
        for (uint32_t i = 0; i < e->val_len; ++i) {
            g_init_boot_cfg.leave_with_log_r8169_rx_variant[i] = e->val[i];
        }
        g_init_boot_cfg.leave_with_log_r8169_rx_variant[e->val_len] = '\0';
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_phy_firmware")) {
        // 路径比 UUID 长：单独一份有界拷贝（不套 UUID 的 36 字符上限）。
        if (e->val_len > BOOT_CFG_PATH_STR_MAX) return false;
        for (uint32_t i = 0; i < e->val_len; ++i) {
            g_init_boot_cfg.leave_with_log_r8169_phy_fw[i] = e->val[i];
        }
        g_init_boot_cfg.leave_with_log_r8169_phy_fw[e->val_len] = '\0';
        return true;
    }
    if (text_cfg_key_is(e, "init.uart")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.init_log_uart = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.log.gop")) {
        if (!text_cfg_bool01(e, &b)) return false;
        g_init_boot_cfg.init_log_gop = b;
        return true;
    }
    if (text_cfg_key_is(e, "panic.dump.target_volume_uuid")) {
        // init 不消费（panic.elf 用），但 Phase 4 要把它写进 bbs：
        // 文本 → 16 字节的转换只在 bbs 交接点做一次。
        if (e->val_len > BOOT_CFG_UUID_STR_MAX) return false;
        copy_text(g_init_boot_cfg.panic_dump_target_uuid, e);
        return true;
    }

    return false;   // schema 有、apply 没有 = schema/落地漂移（计 invalid）
}

}  // namespace

uint32_t init_boot_cfg_load(const initramfs_header* ramfs_va)
{
    g_init_boot_cfg = BOOT_CFG_DEFAULT;
    g_cfg_stat = {};
    g_cfg_stat.status = (uint8_t)text_cfg_status::empty;

    if (ramfs_va == nullptr) {
        return 0;
    }

    uint64_t cfg_sz = 0;
    const uint64_t cfg_va = initramfs_lookup(ramfs_va, "/boot.cfg", &cfg_sz);
    if (cfg_va == 0 || cfg_sz == 0) {
        // 缺失是正常状态（老镜像 / 只想跑默认值），不报警。
        return 0;
    }

    const text_cfg_report rep = text_cfg_parse(
        reinterpret_cast<const char*>(cfg_va), (uint32_t)cfg_sz,
        &g_cfg_view, /*require_sorted=*/true);
    g_cfg_stat.status   = (uint8_t)rep.status;
    g_cfg_stat.err_line = rep.line;

    if (rep.status == text_cfg_status::ok ||
        rep.status == text_cfg_status::empty) {
        for (uint16_t i = 0; i < g_cfg_view.count; ++i) {
            const text_cfg_entry& ent = g_cfg_view.entries[i];
            const boot_cfg_key_spec* spec = boot_cfg_spec_find(ent.key, ent.key_len);
            if (!spec) {
                ++g_cfg_stat.unknown;
                continue;
            }
            if ((spec->owner & BOOT_CFG_OWNER_INIT) == 0) {
                ++g_cfg_stat.foreign;      // kernel / panic 的键
                continue;
            }
            if (apply_entry(&ent)) ++g_cfg_stat.applied;
            else                   ++g_cfg_stat.invalid;
        }
    }

    // init_printk 的 UART / GOP 后端都是【运行期】开关：配置文件缺省时保持编译期默认，
    // 有键则按值覆盖（init.uart=0 → 不上串口，日志仍落环）。
    init_printk_set_uart(g_init_boot_cfg.init_log_uart);
    init_printk_set_gop(g_init_boot_cfg.init_log_gop);
    init_printk("boot.cfg(init): status=%s applied=%u foreign=%u unknown=%u "
                "invalid=%u line=%u | uart=%u log.gop=%u row_hammer=%u e1000e=%u/%u "
                "r8169=%u/%u/%u/%u/%u/%u rx=%u/%s rxrst=%u jumbo=%u",
                text_cfg_status_name((text_cfg_status)g_cfg_stat.status),
                (unsigned)g_cfg_stat.applied,
                (unsigned)g_cfg_stat.foreign,
                (unsigned)g_cfg_stat.unknown,
                (unsigned)g_cfg_stat.invalid,
                (unsigned)g_cfg_stat.err_line,
                (unsigned)(g_init_boot_cfg.init_log_uart ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.init_log_gop ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_row_hammer ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_e1000e_probe ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_e1000e_tx_hello ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_probe ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_reset_experiment
                               ? 1u
                               : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_tx_hello
                               ? 1u
                               : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_clock_ruler
                               ? 1u
                               : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_tx_timeline
                               ? 1u
                               : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_fwd_window
                               ? 1u
                               : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_rx_window
                               ? 1u
                               : 0u),
                (g_init_boot_cfg.leave_with_log_r8169_rx_variant[0] != '\0')
                    ? g_init_boot_cfg.leave_with_log_r8169_rx_variant
                    : "base",
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_rx_reset
                               ? 1u
                               : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_r8169_jumbo
                               ? 1u
                               : 0u));

    return g_cfg_stat.applied;
}
