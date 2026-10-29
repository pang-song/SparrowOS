#pragma once
/**
 * fullmemdump.h — 整机物理 DRAM → 与 QEMU `.vmcore` 同构的 ELF core
 *
 * 定位：
 *   · 三世界通用（init.elf / kernel.elf / panic.elf）：PA→VA 一律
 *     `phyaddr_access_window_base + pa`，由调用方给本世界的主窗口基址；
 *     本模块不引用 PHYACC_VA / g_phy_window_vbase，也不假设任何世界。
 *   · 产物是标准 ELF64 CORE（非 paging 语义）：每个可读 RAM 段一个 PT_LOAD，
 *     p_vaddr = p_paddr = 物理基址，p_offset 连续；下游
 *     `Tools/tcg-trace/vmcore-mkcore.py` / `gdb kernel.elf <core>` 直接吃。
 *   · 字段级布局、段白名单、note 语义见
 *     `src/init/util/leave_with_log_sink.cpp` 中 `fullmemdump` 的实现注释。
 *
 * 唯一入口：
 *   `int fullmemdump(fullmemdump_info_t*)`
 *   返回 0 = 已完整落盘（SPARROW note 最后写 = 完成印章）；负值 = -RC_ERR_*。
 *
 * 调用方前提 / 注意：
 *   · 保证 [0, pure_view 里最大 end) 都在 `phyaddr_access_window_base` 对应的
 *     主窗口内（三个世界的主窗口都是 [0,dram_top)），本函数不做窗口边界检查；
 *   · `notes` 必须是**已经拼好的 ELF note 字节序列**（每段按 4B 对齐），本函数
 *     只做拼接与长度对齐，不校验内容；
 *   · `time_fn` 是本模块唯一的时间入口（宏观 POSIX 秒 + 秒内纳秒，一次调用
 *     取一个相干瞬间）；null = 该世界没有墙钟，时间字段置 0；
 *   · `os_note` 由调用方预填静态部分（CPU 拓扑 / GS 复合体基址 / 内核四段），
 *     时间字段与 all_dump_bytes_count 由 fullmemdump 回填；
 *   · `name == nullptr` 时自动名 = `<name_prefix>_<salt-hex>.vmcore`（前缀默认
 *     "memdump"；hex 宽度按 40B 内联名上限动态取，本项目的
 *     "sparrowOS_full_mem" → 14 hex → 正好 40B）；名字写在模块静态缓冲，
 *     `pkt->name` 回填的是该缓冲指针；需要跨调用保存请自行复制。
 *
 * ── 为什么 note 里没有哈希 / 不校验内容 ─────────────────────────────
 *   dump 要把 DRAM 写进文件系统，写路径本身就在那块 DRAM 里跑（NVMe 的
 *   SQ/CQ、PRP 缓冲、驱动栈帧全部位于被 dump 的内存中）——自举污染是必然的，
 *   不存在"未被篡改的快照"。对移动靶算哈希除了自我安慰没有意义。note 的职责
 *   是**辅助外部解析最小找到根**：内核四段落哪、GS 复合体在哪、dump 的时间
 *   窗口、CPU 拓扑。完整性靠流程而不是摘要：note 最后写，有效 note = 完成；
 *   截断由 phdr 的 p_filesz vs 文件尺寸直接判定。
 */
#include <stdint.h>
#include "memory/memory_base.h"

class ravenfs_entity_t;

/// 时间点：宏观 POSIX 秒 + 秒内纳秒偏移。一次回调取一个相干瞬间。
/// 两字段同源（同一平台时钟），拆开存只为让外部工具直接读，不必做位运算。
struct fmd_time_point_t {
    uint64_t posix_s;     ///< 宏观：POSIX epoch 秒（RTC 锚定）
    uint32_t nanoseconds; ///< 微观：秒内纳秒偏移 [0, 1e9)
};

/// 唯一时间入口：一次调用返回一个命名单一瞬间的 {秒, 纳秒}。
/// 平台层自行决定实现（CMOS+TSC 锚定 / EFI GetTime / HPET），本模块不感知。
/// null = 无墙钟：dump_start/end 与 ns 字段写 0。
using fmd_time_fn = void (*)(fmd_time_point_t* out);

/**
 * SPARROW note 的 desc（盘上 176B）——不是完整性凭证，是"找根导航图"。
 *
 * 外部用户态工具直接引 `memory/memory_base.h` 解析：kintervals 就是
 * vm_interval（含 pgaccess 位域），盘上格式 = 该头布局，两端同编译器同头。
 * 顺序固定：[0]=kernel.elf .text [1]=.data [2]=.rodata [3]=.bss。
 *
 * 完成语义（替代旧 flags）：note 在全部段数据落盘之后才写，note 有效 =
 * dump 完成；中途掉电时 note 区是零（写前清零），dump_end 自然为 0。
 */
struct SparrowOS_note_struct_t {
    uint64_t dump_start_posix_s;    ///< t0：POSIX 秒（数据段开写前）
    uint32_t start_dump_ns;         ///< t0：秒内纳秒
    uint32_t end_dump_ns;           ///< t1：秒内纳秒（最后一段落盘后）
    uint64_t dump_end_posix_s;      ///< t1：POSIX 秒
    uint64_t all_dump_bytes_count;  ///< Σ PT_LOAD p_filesz（与 phdr 对账）
    uint32_t logical_processor_count;
    uint32_t executor_x2apic_id;    ///< 执行本次 dump 的处理器
    phyaddr_t GS_complex_base;      ///< GS 复合体物理基址（per-CPU panic 上下文入口）
    vm_interval kintervals[4];      ///< 内核四段物理安置（顺序见上）
};
static_assert(sizeof(vm_interval) == 32,
              "vm_interval 必须 32B（与 bootinfo_vm_interval_t 镜像同尺寸）");
static_assert(sizeof(SparrowOS_note_struct_t) == 176,
              "SparrowOS_note_struct_t 盘上布局变化需同步宿主解析工具");

struct fullmemdump_info_t {
    phymem_segment*   pure_view;    ///< 纯净物理内存视图（Init 后不可变）
    uint64_t          segs_count;   ///< 视图条目数
    const char*       dir_path;     ///< 只接受 NULL/""/"/"（trimmed 无 mkdir）
    char*             name;         ///< 非空 = 指定名（≤40B）；空 = 函数合成
    const char*       name_prefix;  ///< name 为空时的前缀（null/空 → "memdump"）
    vaddr_t           phyaddr_access_window_base; ///< PA→VA 基址（三世界各自的主窗口）
    ravenfs_entity_t* fs;           ///< 已挂载卷（借入；函数不析构）
    const void*       notes;        ///< 可选：已拼好的 ELF note 字节流
    uint64_t          notes_bytes;  ///< notes 字节数（0 = 不带调用方 notes）
    fmd_time_fn       time_fn;      ///< 唯一时间入口（null → 时间字段置 0）
    SparrowOS_note_struct_t* os_note; ///< 调用方预填静态部分；时间/字节数由本函数回填
};

int fullmemdump(fullmemdump_info_t* pkt);
