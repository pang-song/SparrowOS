/**
 * panic_dump.cpp — 把 panic 世界的事实翻译成 fullmemdump 的输入
 *
 * 执行体（ELF 布局 / 段白名单 / note 落盘顺序 / 1 MiB 分片）全在
 * `src/debug/fullmemdump.cpp`，本文件**不重复任何一条**。这里只做四件事：
 *
 *   ⓪ 闸门零：/boot.cfg 的 `panic.dump` 档位（0 = 不转储；1 = 全量）。
 *      这是"要不要转"的总闸；后面的闸门都只回答"能不能转"。
 *   ① 闸门：大栈 / 纯物理视图 / 物理访问窗 / 已挂载卷，四样缺一样就记原因
 *      返回 false —— panic 的串口/屏幕出口必须先活着，转储是"能转就转"。
 *   ② note 静态部分：从 bbs 搬 CPU 拓扑、发起核 x2APIC ID、GS 复合体基址、
 *      kernel 四段与镜像身份。
 *   ③ 组装 fullmemdump_info_t（窗口基址 = g_pa_window_vbase，时间 =
 *      rfs::platform_time_now —— panic 世界唯一的墙钟，与 RFS 元数据同源）。
 *   ④ 把结果摊成 report，供 main 打一行判决。
 *
 * 为什么写路径能跑：panic_rfs 的挂载已经证明 SB/几何/位图/inode 数据面/root
 * inode 全通；`ravenfs_entity_t::open/pwrite/close/sync` 与 init 是同一份
 * 实现（rfs 核心 TU 逐字共用），pwrite 的 DMA scratch 走 panic_pmem 的
 * 物理连续页，1 MiB 分片在 scratch 内部再按设备能力切。
 *
 * 失败语义：fullmemdump 的 note 最后写 —— note 有效 = 完成。中途失败留下
 * 半形文件（phdr 的 p_filesz 与文件尺寸对不上），外部工具有判据，绝不谎报。
 */
#include "panic/panic_dump.h"

#include "util/fullmemdump.h"              // 执行体（init/panic 共用）
#include "abi/boot_salt.h"                 // boot_salt_is_usable（v12 启动盐）
#include "init/ravenfs/rfs_platform.h"     // rfs::platform_time_now（墙钟）
#include "panic/panic_boot_cfg.h"          // 目标卷 UUID（从 /boot.cfg 文本解析）
#include "panic/panic_printk.h"
#include "panic/panic_rfs.h"               // entity()：已挂载的卷
#include "panic/panic_stack.h"             // big_active()：写路径的栈前提

#include <stddef.h>

// bbs 物理访问窗基址（panic.elf 的唯一口径，main.cpp 定义）。
extern vaddr_t g_pa_window_vbase;

namespace {

panic_dump::report g_report = {};

/// 从 bbs 里取纯物理视图（init Phase 4 逐条拷贝进 bbs 页）。
inline const phymem_segment* pure_view_of(panic_bbs_t* bbs)
{
    return reinterpret_cast<const phymem_segment*>(
        reinterpret_cast<const uint8_t*>(bbs) + bbs->phymem_segments_off);
}

/// 文件名拷进 report（fullmemdump 的自动名落在它自己的静态缓冲里）。
void copy_name(char dst[panic_dump::name_cap], const char* src)
{
    if (dst == nullptr || src == nullptr) return;
    uint32_t i = 0;
    for (; i + 1 < panic_dump::name_cap && src[i] != '\0'; ++i) dst[i] = src[i];
    dst[i] = '\0';
}

} // namespace

namespace panic_dump {

bool run(panic_bbs_t* bbs)
{
    g_report = report{};

    if (bbs == nullptr) {
        panic_log::printk("panic_dump: off (no bbs)\n");
        return false;
    }
    uint8_t target_uuid[16];
    g_report.configured = panic_boot_cfg_target_uuid(target_uuid) ? 1u : 0u;

    // ── 闸门零：/boot.cfg 的 panic.dump 总闸（默认 0 = 不转储）──
    //   >1 是预留档位：schema 目前把它判非法、保持默认 0，所以正常到不了这里；
    //   仍在此显式挡住，防止将来 schema 放宽后忘了定义新档位就误跑全量。
    const uint8_t mode = panic_boot_cfg_dump_mode();
    g_report.mode = mode;
    if (mode == 0) {
        panic_log::printk("panic_dump: off (panic.dump=0)\n");
        return false;
    }
    if (mode != 1) {
        panic_log::printk("panic_dump: off (panic.dump=%u unsupported)\n",
                          (unsigned)mode);
        return false;
    }

    // ── 闸门一：大业务栈 ──
    //   RavenFS 的写路径（extent RMW、8 KiB 片缓冲、B+tree 节点）是按大栈
    //   设计的；起始小栈 16 KiB 只在 stage1 装得下环境准备。没有大栈就显式
    //   跳过，不赌"也许这次不深"。
    if (!panic_stack_big_active()) {
        panic_log::printk("panic_dump: off (no big stack for the write path)\n");
        return false;
    }

    // ── 闸门二：纯净物理视图 + 物理访问窗 ──
    if (bbs->phymem_segments_count == 0 || bbs->phymem_segments_off == 0) {
        panic_log::printk("panic_dump: off (bbs has no pure memory view)\n");
        return false;
    }
    if ((bbs->mem_view_flags & PANIC_MEM_VIEW_LOW_WINDOW) == 0 ||
        bbs->panic_img_paddr_access_window.vbase() == 0) {
        panic_log::printk("panic_dump: off (pa window not handed over)\n");
        return false;
    }

    // ── 闸门三：已挂载的目标卷 ──
    ravenfs_entity_t* fs = panic_rfs::entity();
    if (fs == nullptr) {
        panic_log::printk("panic_dump: off (no mounted ravenfs volume)\n");
        return false;
    }

    // ── note 静态部分（时间/字节数由 fullmemdump 回填）──
    //   kernel_4_sges 的下标就是 SPARROWOS_KSEG_*（见 abi/panic_v2.h 字段注释）。
    SparrowOS_note_struct_t note{};
    note.logical_processor_count = bbs->logical_processor_count;
    // whistle_blowser 是"发动 panic 的那颗核"：kernel 赢家在交接前写入
    // query_x2apicid()；0 = 未填/未知。这里原样交接，不猜。
    note.executor_x2apic_id      = bbs->whistle_blowser_x2apic_id;
    note.GS_complex_base         = bbs->GS_complex_base;
    for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i)
        note.kintervals[i] = bbs->kernel_4_sges[i];
    // v2：镜像身份原样搬（init Phase 4 从 phase_3a 资产抄进 bbs，这里不重算）。
    // 全零 = 未知；note 里会表现为 kernel_identity_is_usable() 为假。
    note.kernel_id = bbs->kernel_id;

    // 前日志时代的"身份存在性"证据：panic 世界里 kshell/前端都没了，串口这行
    // 是唯一能证明 note 里确实带了 build_id 的活体记录（转储本身另行取证）。
    {
        char hex[2 * KERNEL_BUILD_ID_MAX + 1];
        static const char k_digits[] = "0123456789abcdef";
        const uint32_t n = (note.kernel_id.build_id_len > KERNEL_BUILD_ID_MAX)
                               ? KERNEL_BUILD_ID_MAX
                               : note.kernel_id.build_id_len;
        for (uint32_t i = 0; i < n; ++i) {
            hex[2 * i]     = k_digits[(note.kernel_id.build_id[i] >> 4) & 0xF];
            hex[2 * i + 1] = k_digits[note.kernel_id.build_id[i] & 0xF];
        }
        hex[2 * n] = '\0';
        panic_log::printk("panic_dump: note v2 identity build_id=%s segs=%u/4 "
                          "image_bytes=0x%lx usable=%s\n",
                          (n != 0) ? hex : "(none)",
                          (unsigned)__builtin_popcount(note.kernel_id.seg_hash_mask),
                          (unsigned long)note.kernel_id.image_bytes,
                          kernel_identity_is_usable(&note.kernel_id) ? "yes" : "NO");
    }

    fullmemdump_info_t pkt{};
    pkt.pure_view   = const_cast<phymem_segment*>(pure_view_of(bbs));
    pkt.segs_count  = bbs->phymem_segments_count;
    pkt.dir_path    = "/";                       // trimmed 只有根目录
    pkt.name        = nullptr;                   // 自动名：Panic_<salt>.vmcore
    pkt.name_prefix = "Panic";                   // 5 + 1 + 20 + 7 = 33B（≤40）
    pkt.salt_text   = boot_salt_is_usable(&bbs->boot_salt) ? bbs->boot_salt.text
                                                           : nullptr;
    pkt.phyaddr_access_window_base = g_pa_window_vbase;
    pkt.fs          = fs;
    pkt.notes       = nullptr;                   // panic 没有 CPU 寄存器快照
    pkt.notes_bytes = 0;
    pkt.time_fn     = &rfs::platform_time_now;   // panic 世界唯一墙钟
    pkt.os_note     = &note;

    panic_log::printk("panic_dump: begin segs=%u top=0x%lx vbase=0x%lx "
                      "cpus=%u apic=%u gs=0x%lx\n",
                      (unsigned)bbs->phymem_segments_count,
                      (unsigned long)bbs->dram_top,
                      (unsigned long)g_pa_window_vbase,
                      (unsigned)note.logical_processor_count,
                      (unsigned)note.executor_x2apic_id,
                      (unsigned long)note.GS_complex_base);

    g_report.attempted = 1;
    const int rc = fullmemdump(&pkt);

    g_report.rc         = rc;
    g_report.ok         = (rc == 0) ? 1u : 0u;
    g_report.data_bytes = note.all_dump_bytes_count;
    g_report.start_s    = note.dump_start_posix_s;
    g_report.start_ns   = note.start_dump_ns;
    g_report.end_ns     = note.end_dump_ns;
    g_report.end_s      = note.dump_end_posix_s;
    copy_name(g_report.name, pkt.name);

    // 段数/top 直接从 bbs 视图按 fullmemdump 的同一判据数一遍（只读、廉价）：
    // fullmemdump 不回填这两个值。判据共用 memory_base.h 的同一个函数。
    {
        const phymem_segment* view = pkt.pure_view;
        for (uint64_t i = 0; i < pkt.segs_count; ++i) {
            const phymem_segment& s = view[i];
            if (!mem_type_is_dumpable_ram(s.type) || s.size == 0) continue;
            ++g_report.segs;
            const uint64_t end = s.start + s.size;
            if (end > g_report.top) g_report.top = end;
        }
    }

    panic_log::printk("panic_dump: rc=%d name=%s bytes=%lu segs=%u top=0x%lx "
                      "start_s=%lu end_s=%lu\n",
                      rc, (g_report.name[0] != '\0') ? g_report.name : "(none)",
                      (unsigned long)g_report.data_bytes,
                      (unsigned)g_report.segs,
                      (unsigned long)g_report.top,
                      (unsigned long)g_report.start_s,
                      (unsigned long)g_report.end_s);
    return rc == 0;
}

const report* get()
{
    return &g_report;
}

} // namespace panic_dump
