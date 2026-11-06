#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"

// ════════════════════════════════════════════════════════════════════
// panic_dump — panic.elf 的全量内存转储（DRAM → RavenFS 上的 .vmcore）
//
// 这是 panic.elf 的核心业务：把我能看到的**全部可 dump 物理 DRAM** 写成一份
// 与 QEMU `dump-guest-memory`（paging=false）同构的 ELF core，落在崩溃现场
// 按 bbs UUID 找到并已挂载的 RavenFS 卷根目录上。
//
// 执行体不在本文件：那是 `utils/fullmemdump.cpp`（init 的 boot 期转储、
// panic 的现场转储、以后的 kernel 侧转储共用同一份源码）。本文件只负责
// "把 panic 世界的事实翻译成 fullmemdump 的输入"：
//   · pure_view        ← bbs 页里的纯物理视图（init Phase 4 逐条拷贝）
//   · 窗口基址          ← g_pa_window_vbase（panic 世界唯一 PA→VA 口径）
//   · 卷               ← panic_rfs::entity()（按 UUID 找卷 + 挂载成功）
//   · 墙钟              ← rfs::platform_time_now（RTC 锚点 + TSC/HPET 外推）
//   · note 静态部分     ← bbs：CPU 拓扑 / GS 复合体 / kernel 四段
//
// 前提（缺一不可，缺了就只降级并说清原因，绝不 halt）：
//   0. /boot.cfg 的 `panic.dump` 档位：0 = 不转储（默认）；1 = 全量；
//      >1 预留（schema 目前直接判非法，保持默认 0）。
//   1. 大业务栈在（512 KiB）—— 写路径的 B+tree RMW/片缓冲按大栈设计；
//   2. bbs 交接了纯净物理视图，且物理访问窗覆盖 [0, dram_top)；
//   3. panic_rfs 已挂载目标卷。
//
// 完成语义完全由 fullmemdump 保证：SPARROW note 最后写，note 有效 = 完成；
// 中途失败留下的是"可判定为不完整"的半形文件（phdr 的 p_filesz 对不上），
// 绝不谎报成功。
// ════════════════════════════════════════════════════════════════════

namespace panic_dump {

/// 自动名上限：DENTRY_INLINE_NAME_MAX(40) + NUL。
inline constexpr uint32_t name_cap = 41;

/// 取证面：串口上几行就能看出"为什么没转 / 转到哪 / 转了多少"。
struct report {
    uint8_t  configured;    ///< bbs 交接了非零目标卷 UUID
    uint8_t  attempted;     ///< 真的调用了 fullmemdump
    uint8_t  ok;            ///< fullmemdump 返回 0（note 已落盘 = 完成）
    uint8_t  mode;          ///< /boot.cfg 的 panic.dump 档位（0 = 未开启）
    int32_t  rc;            ///< fullmemdump 返回值（0 / 负 -RC_ERR_*）
    uint32_t segs;          ///< 落盘的 PT_LOAD 段数
    uint32_t reserved1;
    uint64_t data_bytes;    ///< Σ 段字节数（note.all_dump_bytes_count）
    uint64_t top;           ///< 最高段 end（物理地址）
    uint64_t start_s;       ///< 数据段开写前的 POSIX 秒（0 = 无墙钟）
    uint64_t end_s;         ///< 最后一段落盘后的 POSIX 秒
    uint32_t start_ns;      ///< 秒内纳秒
    uint32_t end_ns;
    char     name[name_cap];///< 选中的文件名（fullmemdump 回填，已拷走）
};

/**
 * 执行一次全量转储。
 *
 * @param bbs  bbs 的 panic 世界 VA（调用方已做过自指闭环校验）。只读，
 *             但 fullmemdump 的接口是 `phymem_segment*`，故这里收非 const。
 * @return true = 完整体已落盘（note 写了）；false = 跳过或失败（见 report）。
 */
bool run(panic_bbs_t* bbs);

/// 最近一次 run 的取证面（未调用返回零值结构）。
const report* get();

} // namespace panic_dump
