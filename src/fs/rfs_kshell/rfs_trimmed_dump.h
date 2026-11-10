#pragma once
/**
 * rfs_trimmed_dump.h — `rfs_trimmed dump` 的独立转储线程（kernel.elf 世界）
 *
 * 与 r8169 `dump mem` 同一套生命周期骨架（spawn / stats / log / stop / reap）：
 *   · kshell 只负责「空间闸门 + 取租约 + spawn」，随后立即返回；
 *   · fullmemdump 在独立 kthread 里跑，日志进本模块私有文本环（不写日志卷）；
 *   · `dump stats` 读原子进度 + 该卷控制器每 SQ/CQ 计数（丢中断的第一手证据）；
 *   · `dump log` 在命令上下文把私有环吐进 kshell 日志（此时才落日志卷）；
 *   · `dump stop` 置停止旗标，≤2s 内收尸；不收则保留现场；
 *   · 每个 dump 子命令开头都尝试 `dump_reap_if_finished()`（死线程 + 租约一起收）。
 *
 * 卷互斥：dump 期间本卷被 `dump_busy_letter()` 标记，kshell 的其它动词一律
 * `volume_busy` —— `ravenfs_entity_t` 是单线程契约，这不是可选项。
 *
 * 日志卷隔离：目标卷 UUID 命中 `kshell_log.target_uuid` 时拒绝；dump 期间
 * `rfs_log` 的自动 drain 被推迟（`rfs_log_ring_guard/slice_done`），保证日志卷
 * 在整个转储窗口零写。
 */
#include <stdint.h>

namespace rfs_trimmed {

enum class dump_phase : uint32_t {
    idle    = 0,
    spawned = 1,
    running = 2,
    done    = 3,
    failed  = 4,
    stopped = 5,
};

const char* dump_phase_name(dump_phase p);

struct dump_stats_view {
    bool        active;        ///< spawn 过且尚未收尸
    uint64_t    tid;
    dump_phase  phase;
    int         rc;            ///< fullmemdump 的返回码（未完成时 0）
    uint64_t    done_bytes;
    uint64_t    total_bytes;
    uint64_t    segs;
    uint64_t    age_ms;        ///< 距上次进度心跳（或 spawn）的毫秒数
    char        letter;        ///< 0 = 没有
    uint64_t    free_before;   ///< 块
    uint64_t    free_after;    ///< 块（完成/失败后由线程回填）
    char        name[48];

    /// 该卷控制器（spawn 时钉住）的累计计数快照；base = spawn 时基线。
    uint64_t    nvme_submit;
    uint64_t    nvme_processed;
    uint64_t    nvme_irq;
    uint64_t    nvme_submit_base;
    uint64_t    nvme_processed_base;
    uint64_t    nvme_irq_base;
};

struct dump_start_result {
    bool     ok;
    char     reason[112];      ///< 失败原因（含 no_space 的 free/need 文本）
    uint64_t tid;
    uint64_t free_blocks;
    uint64_t need_blocks;
    uint32_t segs;
};

/**
 * 在已挂载的卷上启动整卷转储（kshell 路径）。
 * 顺序：上一轮收尸 → 存活/租约/日志卷检查 → 空间闸门 → 取租约 → 置 busy →
 * spawn。任何失败都在 spawn 前返回，盘上不留文件。
 */
bool dump_start(char letter, dump_start_result* out);

/// 读原子进度。可在任意上下文调用（不碰 FS / 不加锁）。
void dump_stats(dump_stats_view* out);

/**
 * 私有日志环：把自上条读游标以来的行逐条交给 fn（行不含换行）。
 * @param skipped 非空时回填「因环被覆盖而永久丢失」的行数。
 * @return 本次交付的行数。
 */
uint32_t dump_log_drain(void (*fn)(void* ctx, const char* line), void* ctx,
                        uint32_t* skipped);

/// 若线程已是 zombie：release_kthread + 释放租约 + 清 busy。
/// @return true = 本次收尸完成；false = 线程仍在跑 / 本来就没有。
bool dump_reap_if_finished();

/// 置停止旗标并等待 ≤2s；成功收尸返回 true 并释放租约/清 busy。
/// 失败时 reason 写「仍在跑，保留现场」，不释放任何东西。
bool dump_stop(char* reason, uint32_t cap);

bool dump_active();
char dump_letter();

/// kshell 命令层用：日志环读游标复位（只在没有活跃线程时由 start 调用）。
void dump_log_reset();

} // namespace rfs_trimmed
