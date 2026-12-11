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
 *       init.uart                            → bool（init_printk 的 UART 后端）
 *       init.log.gop                         → bool（init_printk 的 GOP 后端）
 *     panic.dump.target_volume_uuid 不归 init：init 只把解包区 PA/size 交给
 *     bbs，panic.elf 自己从同一段 blob 读（见 panic/panic_boot_cfg.cpp）。
 *     kernel 世界的键保持默认、只计 foreign，不算错误。
 *   · 任何损坏（校验和 / 语法 / 类型）都只丢弃该键或整体回默认，
 *     绝不 init_fatal —— 日志功能坏了不能拖垮启动。
 */
#include "init/util/init_boot_cfg.h"

#include "abi/boot_cfg_blob.h"
#include "boot/boot_cfg_view.h"                 // knob_bool（去中心化取值助手）
#include "boot_blob_praser.hpp"                 // prase_status / blob_praser（只读视图）
#include "initramfs/fs_format.h"
#include "init/initramfs_lookup.h"
#include "init/kernel_mmu.h"                    // init 世界的 PHYACC_VA
#include "init/page_allocator_v2.h"             // free_ram_explore / pages_set
#include "init/util/printk.h"
#include "util/OS_utils.h"                      // memmove / ksetmem_8 / align_up

#include <new>                                  // placement new

boot_cfg_t g_init_boot_cfg = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造
uint64_t   g_init_boot_cfg_pa = 0;               // 解包区物理基址（0 = 未提供）
uint32_t   g_init_boot_cfg_size = 0;             // 实际字节数（不是页大小）

namespace {

boot_cfg_stat  g_cfg_stat;

// 已校验只读视图的对象存储（.bss 生内存；宪法 §3.4 禁全局 C++ 构造函数）。
// 构造在单线程解包点、发布在构造之后——见 boot_blob_praser.hpp 并发契约。
alignas(blob_praser) uint8_t g_cfg_store[sizeof(blob_praser)];
const blob_praser*          g_cfg_view = nullptr;

}  // namespace

const blob_praser* init_boot_cfg_view()
{
    return g_cfg_view;
}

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
    memmove(dst, reinterpret_cast<void*>(cfg_va), cfg_sz);
    // 只暴露真实文件长度：末页剩余字节清零，不把上一任页内容带进三端。
    ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(frame + cfg_sz)), 0,
              (npg << 12) - cfg_sz);

    g_init_boot_cfg_pa   = frame;
    g_init_boot_cfg_size = static_cast<uint32_t>(cfg_sz);
    init_printk("boot.cfg: unpack pa=0x%lx size=%lu pages=%lu",
                (unsigned long)frame, (unsigned long)cfg_sz,
                (unsigned long)npg);

    // 段②：构造常驻只读视图，供后续去中心化消费点现场查询。
    // 构造落在这个单线程解包点，构造期「整文件趟雷 #PF」就在这里发生。
    // 先做 file_bytes 越界检查，避免构造期越界读。
    if (g_cfg_view == nullptr) {
        const auto* hdr = reinterpret_cast<const boot_cfg_blob_header*>(dst);
        if (hdr->file_bytes >= sizeof(boot_cfg_blob_header) &&
            hdr->file_bytes <= g_init_boot_cfg_size) {
            int rc = 0;
            g_cfg_view = new (g_cfg_store) blob_praser(hdr, &rc);
        }
    }

    // 解析 + 按 schema 落地：与 kernel / panic 共用同一份实现。
    // 解析源就是解包区，不是 initramfs 原地。
    boot_cfg_apply_blob(reinterpret_cast<const uint8_t*>(dst),
                        g_init_boot_cfg_size, BOOT_CFG_OWNER_INIT,
                        &g_init_boot_cfg, &g_cfg_stat);

    // init_printk 的 UART / GOP 后端都是【运行期】开关：有键则按值覆盖，
    // 无键则保持 printk 模块自己的编译期初值（INIT_LOG_UART / INIT_LOG_GOP）。
    // 因此只在 knob_bool 命中时才 set，不能用"先读默认再无条件 set"——
    // 那样会把编译期初值冲掉（旧 g_init_boot_cfg.init_log_uart 的 baked 默认
    // 恒为 true，与 INIT_LOG_UART 可能不一致）。
    bool uart_on = false;
    if (knob_bool(g_cfg_view, "init.uart", &uart_on))
        init_printk_set_uart(uart_on);
    bool gop_on = false;
    if (knob_bool(g_cfg_view, "init.log.gop", &gop_on))
        init_printk_set_gop(gop_on);
    init_printk("boot.cfg(init): status=%s applied=%u foreign=%u unknown=%u "
                "invalid=%u | uart=%u log.gop=%u row_hammer=%u",
                boot_cfg_status_name(g_cfg_stat.status),
                (unsigned)g_cfg_stat.applied,
                (unsigned)g_cfg_stat.foreign,
                (unsigned)g_cfg_stat.unknown,
                (unsigned)g_cfg_stat.invalid,
                (unsigned)(g_init_boot_cfg.init_log_uart ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.init_log_gop ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_row_hammer ? 1u : 0u));

    return g_cfg_stat.applied;
}
