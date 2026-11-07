/**
 * init_boot_cfg.cpp — init.elf 侧解析 /boot.cfg.blob（boot_cfg_blob v1）
 *
 * 设计边界：
 *   · 线格式 / 校验 / 解析只认 abi/boot_cfg_blob.h + boot_blob_praser；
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
 *   · 任何损坏（校验和 / 语法 / 类型）都只丢弃该键或整体回默认，
 *     绝不 init_fatal —— 日志功能坏了不能拖垮启动。
 */
#include "init/util/init_boot_cfg.h"

#include "abi/boot_cfg_blob.h"
#include "boot_blob_praser.hpp"                 // prase_status（超大文件时记账）
#include "initramfs/fs_format.h"
#include "init/initramfs_lookup.h"
#include "init/kernel_mmu.h"                    // init 世界的 PHYACC_VA
#include "init/page_allocator_v2.h"             // free_ram_explore / pages_set
#include "init/util/printk.h"
#include "util/OS_utils.h"                      // ksystemramcpy / ksetmem_8 / align_up

boot_cfg_t g_init_boot_cfg = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造
uint64_t   g_init_boot_cfg_pa = 0;               // 解包区物理基址（0 = 未提供）
uint32_t   g_init_boot_cfg_size = 0;             // 实际字节数（不是页大小）

namespace {

boot_cfg_stat  g_cfg_stat;

}  // namespace

uint32_t init_boot_cfg_load(const initramfs_header* ramfs_va)
{
    g_init_boot_cfg = BOOT_CFG_DEFAULT;
    g_init_boot_cfg_pa = 0;
    g_init_boot_cfg_size = 0;
    g_cfg_stat = {};
    g_cfg_stat.status = 0;   // blob_praser::prase_status::ok

    if (ramfs_va == nullptr) {
        return 0;
    }

    uint64_t cfg_sz = 0;
    const uint64_t cfg_va =
        initramfs_lookup(ramfs_va, "/boot.cfg.blob", &cfg_sz);
    if (cfg_va == 0 || cfg_sz == 0) {
        // 缺失是正常状态（老镜像 / 只想跑默认值），不报警。
        return 0;
    }

    // 结构上限：先挡明显异常的文件，再按真实 size 分配。
    if (cfg_sz > BOOT_CFG_BLOB_MAX_BYTES) {
        g_cfg_stat.status =
            (uint8_t)blob_praser::prase_status::err_file_size;
        init_printk("boot.cfg: /boot.cfg.blob too large (%lu > %u), "
                    "keep defaults",
                    (unsigned long)cfg_sz, (unsigned)BOOT_CFG_BLOB_MAX_BYTES);
        return 0;
    }

    // ── Phase 2.5 解包：按实际字节数动态分配，作为三端唯一事实源 ──
    // 不在 initramfs 原地读：文件首尾相接，固定上限会越过文件边界。
    const uint64_t npg   = (cfg_sz + 0xFFF) >> 12;
    const uint64_t frame = page_allocator_v2::free_ram_explore(npg, 12);
    if (frame == 0 ||
        page_allocator_v2::pages_set({frame, npg << 12},
                                     page_state_t::panic_property) != 0) {
        init_printk("boot.cfg: unpack alloc failed (size=%lu pages=%lu), "
                    "keep defaults",
                    (unsigned long)cfg_sz, (unsigned long)npg);
        return 0;
    }

    char* const dst = reinterpret_cast<char*>(PHYACC_VA(frame));
    ksystemramcpy(reinterpret_cast<void*>(cfg_va), dst, cfg_sz);
    // 只暴露真实文件长度：末页剩余字节清零，不把上一任页内容带进三端。
    ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(frame + cfg_sz)), 0,
              (npg << 12) - cfg_sz);

    g_init_boot_cfg_pa   = frame;
    g_init_boot_cfg_size = static_cast<uint32_t>(cfg_sz);
    init_printk("boot.cfg: unpack pa=0x%lx size=%lu pages=%lu",
                (unsigned long)frame, (unsigned long)cfg_sz,
                (unsigned long)npg);

    // 解析 + 按 schema 落地：与 kernel / panic 共用同一份实现。
    // 解析源就是解包区，不是 initramfs 原地。
    boot_cfg_apply_blob(reinterpret_cast<const uint8_t*>(dst),
                        g_init_boot_cfg_size, BOOT_CFG_OWNER_INIT,
                        &g_init_boot_cfg, &g_cfg_stat);

    // init_printk 的 UART / GOP 后端都是【运行期】开关：配置文件缺省时保持编译期默认，
    // 有键则按值覆盖（init.uart=0 → 不上串口，日志仍落环）。
    init_printk_set_uart(g_init_boot_cfg.init_log_uart);
    init_printk_set_gop(g_init_boot_cfg.init_log_gop);
    init_printk("boot.cfg(init): status=%s applied=%u foreign=%u unknown=%u "
                "invalid=%u | uart=%u log.gop=%u row_hammer=%u e1000e=%u/%u "
                "r8169=%u/%u/%u/%u/%u/%u rx=%u/%s rxrst=%u jumbo=%u",
                boot_cfg_status_name(g_cfg_stat.status),
                (unsigned)g_cfg_stat.applied,
                (unsigned)g_cfg_stat.foreign,
                (unsigned)g_cfg_stat.unknown,
                (unsigned)g_cfg_stat.invalid,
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
