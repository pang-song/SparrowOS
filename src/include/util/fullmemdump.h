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
 *     `dev_tools/tcg-trace/vmcore-mkcore.py` / `gdb kernel.elf <core>` 直接吃。
 *   · 字段级布局、段白名单、note 语义见
 *     `src/debug/fullmemdump.cpp` 中 `fullmemdump` 的实现注释。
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
#include "abi/sparrowos_vmcore.h"   // SparrowOS_note_struct_t（盘上格式，宿主工具同源）
#include "util/wall_clock.h"        // wall_clock_point_t（秒 + 纳秒，跨子系统同源）

class ravenfs_entity_t;

/// 时间点：宏观 POSIX 秒 + 秒内纳秒偏移。一次回调取一个相干瞬间。
/// 类型本体在 util/wall_clock.h —— dump 只是消费者之一，RavenFS 平台钩子、
/// 以后的 kernel/panic 世界都引同一份，不在这里另造一个同形状的结构体。
using fmd_time_point_t = wall_clock_point_t;

/// 唯一时间入口：一次调用返回一个命名单一瞬间的 {秒, 纳秒}。
/// 平台层自行决定实现（CMOS+TSC 锚定 / EFI GetTime / HPET），本模块不感知。
/// null = 无墙钟：dump_start/end 与 ns 字段写 0。
using fmd_time_fn = void (*)(fmd_time_point_t* out);

/**
 * note desc 类型 = SparrowOS_note_struct_t —— 已升格为 ABI，定义在
 * `abi/sparrowos_vmcore.h`（写入方 init/kernel/panic 与宿主解析工具共用
 * 同一份布局，尺寸 static_assert 在那份头里）。本头只负责 dump 的执行契约
 * （窗口基址 / 时间回调 / 命名），不重复定义盘上结构。
 *
 * 调用方职责：预填 os_note 的静态部分（CPU 拓扑 / GS 复合体基址 / 内核四段），
 * 时间字段与 all_dump_bytes_count 由 fullmemdump 在数据段落盘前后回填。
 */

struct fullmemdump_info_t {
    phymem_segment*   pure_view;    ///< 纯净物理内存视图（Init 后不可变）
    uint64_t          segs_count;   ///< 视图条目数
    const char*       dir_path;     ///< 只接受 NULL/""/"/"（trimmed 无 mkdir）
    char*             name;         ///< 非空 = 指定名（≤40B）；空 = 函数合成
    const char*       name_prefix;  ///< name 为空时的前缀（null/空 → "memdump"）
    /**
     * name 为空时的后缀（含点，null/空 → ".vmcore"）。
     * 只影响自动名；调用方给了 name 就完全不动它。runtime_dump 用 ".core"。
     */
    const char*       name_suffix;
    /**
     * 非空 = 用这个字符串当盐（启动盐），自动名 = `<prefix>_<salt><suffix>`；
     * 撞名时对盐做 Base32 +1（boot_salt_b32_plus）。null/空 → 旧行为（内部
     * xxh64 hex 盐）。panic 转储用它落 `Panic_<salt>.vmcore`。
     */
    const char*       salt_text;
    vaddr_t           phyaddr_access_window_base; ///< PA→VA 基址（三世界各自的主窗口）
    ravenfs_entity_t* fs;           ///< 已挂载卷（借入；函数不析构）
    const void*       notes;        ///< 可选：已拼好的 ELF note 字节流
    uint64_t          notes_bytes;  ///< notes 字节数（0 = 不带调用方 notes）
    fmd_time_fn       time_fn;      ///< 唯一时间入口（null → 时间字段置 0）
    SparrowOS_note_struct_t* os_note; ///< 调用方预填静态部分；时间/字节数由本函数回填

    /* ── 可选出口（null = 保持旧行为）──────────────────────────────
     * 独立线程调用时，平台日志/进度/停止都必须由调用方接管：
     * engine 不再依赖"当前线程恰好能被 klog / 命令切片看见"。
     */
    /// 每行完整日志（已格式化、不含换行）。null → 仍走 rfs::platform_log。
    void (*log_line)(void* ctx, const char* line);
    void* log_ctx;
    /// 数据段写进度的低频心跳（每个 1 MiB 分片一次）。null = 不报告。
    void (*progress)(void* ctx, uint64_t done, uint64_t total);
    void* progress_ctx;
    /// 非 null 时每个 1 MiB 分片前读一次；非 0 → 收尾并返回 -RC_ERR_STATE
    /// （文件已 close+sync，note 未写 = 不算完成；调用方按自己的 stop 旗标判 cancelled）。
    const uint64_t* stop;
};

/// 段筛选 + 总额测量（与 fullmemdump 内部同一判据，给"写盘前空间闸门"用）。
struct fullmemdump_measure_t {
    uint32_t segs;          ///< 实际会写出的 PT_LOAD 数
    uint64_t data_bytes;    ///< Σ 可 dump 段字节（= note.all_dump_bytes_count）
    uint64_t top;           ///< 段表最大物理终点
    uint64_t skipped;       ///< 视图里被跳过（非 RAM / 空段）的条目数
};

/**
 * 只做段筛选与计数，不碰盘、不分配。纯函数，可在任何世界调用。
 * 判据与 fullmemdump() 共用 mem_type_is_dumpable_ram()，不得另立标准。
 */
void fullmemdump_measure(const phymem_segment* view, uint64_t count,
                         fullmemdump_measure_t* out);

int fullmemdump(fullmemdump_info_t* pkt);
