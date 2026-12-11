#pragma once
/**
 * rfs_log_backend.h — kshell 日志卷后端（M3：状态机 + 卷租约 + 文本落盘）
 *
 * 契约：Docs/ravenfs/kernel_rfs_logging_requirements_draft.md §2 / §4.1 / §5 / §7.1
 *       （v7.4），Docs/ravenfs/kshell_rfs_trimmed_commands_draft.md v2.2
 *       （机制面 D13–D15）。
 *
 * 分层（D15）：
 *   · 机制 —— rfs_trimmed 的 `mount_volume_by_uuid()` / `volume_hold()` /
 *     `umount_letter()` / 句柄表，本层不复制设备 / GPT / SB 枚举（KR-23）；
 *   · 策略 —— 本层决定"何时读配置、何时守卫、何时挂载、取租约、开日志文件、
 *     何时 drain"。
 *
 * 配置读取（D16 / 去中心化）：`kshell_log.target_uuid` 不登记任何中心 schema，
 * 直接对共享只读视图（boot_cfg_view()）调 `find_by_key()` / `get_uuid()`；
 * 守卫的三条 UUID 全部按同一方式取值、按 16 字节比较（§2.7）。
 *
 * M2 → M3 → M4 的分界：
 *   · M2（已落地）：状态机、卷租约、`log status` / `log mount`。
 *   · M3（已落地）：boot 内唯一的 `kshell_log_<salt>.txt`、句柄钉、原始环
 *     P/C 游标、文本 drain。文件内容全部是可读文本（§4.1/KR-06）。
 *   · M4（本文件）：`log flush`（drain + commit + reopen）、`reset`
 *     （drain + commit + 释放句柄钉 / 卷租约 + umount）、`exit` 租约守卫、
 *     `kglog` 瞬时原始转储 + 全局 `default_kglog_path`（§4.2 / §5.3 / §7.3）。
 *
 * 环的所有权在 kshell 侧：`kshell_v2` 在进入命令循环前调用
 * `rfs_log_attach_ring()` 把会话持久环交给本层；本层只读 soul / buff，
 * 不拥有环、不生产记录。生产侧在每条记录入环前调用
 * `rfs_log_ring_guard()` 让本层有机会先 drain（KR-07 无疏漏）。
 *
 * 落盘 / 提交的分界：drain 只 pwrite 数据块，不提交 inode。commit 走
 * §5.3 的顺序 `sync → close → sync → (reopen)`；`close()` 是 inode 的
 * 唯一提交点，所以 flush 会更换句柄号（卷租约不变）。
 */
#include <stdint.h>

#include "rfs_trimmed_state.h"

class DmesgRingBuffer_v2;

namespace rfs_log {

/// 日志卷状态机（草案 §2.2 的唯一真值表；名字与 `log status` 输出一致）。
enum class log_state : uint8_t {
    disabled = 0,              ///< 键缺失 / 空 / 非法 / blob 校验失败
    no_device,                 ///< 没有设备携带目标 UUID（含无控制器 / offline）
    refused_shared_volume,     ///< 目标 UUID == init 或 panic 目标（终态）
    mount_failed,              ///< 设备存在但 strict mount / 租约 / 文件打开失败
    ready,                     ///< 挂载 + 目录就绪 + 卷租约 + 日志文件已打开
    io_error,                  ///< 运行期 drain / pwrite / commit 失败（终态）
};

/// 单个配置键的取值状态（§2.7 第 2 条：absent / invalid / ok 必须可区分）。
enum class cfg_key : uint8_t {
    absent = 0,
    invalid,
    ok,
};

struct config_view {
    int     blob_status;   ///< blob_praser::prase_status 原值，0 = ok
    cfg_key target;        ///< kshell_log.target_uuid
    cfg_key init;          ///< init.leave_with_log.target_partition_uuid
    cfg_key panic;         ///< panic.dump.target_volume_uuid
    char    target_text[37]; ///< 规范文本；target != ok 时为空串
};

struct status_view {
    log_state   state;
    config_view cfg;
    char        conflict[8];   ///< "" / "init" / "panic" / "both"
    char        reason[48];    ///< 具名原因（state != READY 时非空）
    char        detail[128];   ///< 可选细节

    char        letter;        ///< READY 时的盘符
    char        win_name[32];
    char        label[49];
    char        uuid[37];     ///< 实际 SB UUID（第二道闸复查过的值）
    char        dir[64];       ///< 日志目录（失败退卷根时为 "/"）
    bool        dir_fallback;
    rfs_trimmed::hold_owner hold;  ///< READY 时 = kshell_log
    uint32_t    candidates;    ///< 按 UUID 扫描过的候选窗口数
    bool        probed;        ///< 是否已执行过自动探测

    // ── M3：日志文件 / 环游标（`log status` 的可观测面）────────────────
    bool        ring_attached;      ///< kshell 已把会话持久环交给本层
    bool        file_open;          ///< 日志文件句柄已打开且钉住
    char        salt[24];           ///< 本 boot 的 salt（hex，不含 0x）
    char        file_path[96];      ///< 卷内绝对路径；未打开时为空
    uint64_t    file_size;          ///< 文件当前逻辑大小（字节）
    uint64_t    handle;             ///< 钉住的句柄号；0 = 无
    uint64_t    p_mileage;          ///< 环生产里程（soul.accumulate_mileage）
    uint64_t    c_mileage;          ///< 环消费里程（下一条未落盘记录起点）
    uint64_t    undrained_bytes;    ///< P − C（含对齐余量）
    uint64_t    records_written;    ///< 已渲染落盘的记录条数
    uint64_t    records_dropped;    ///< 因 IO_ERROR / 单条过大拒绝入环的条数
    uint64_t    records_before_ready; ///< READY 之前只进环未落盘的记录条数
};

const char* state_name(log_state s);
const char* cfg_key_name(cfg_key k);

/**
 * 把 kshell 的会话持久环交给日志层（只读）。必须在 `boot_probe()` 之前调用；
 * 重复调用是幂等的（同一个环）。传 nullptr 表示脱离（M4 关机收尾用）。
 */
void attach_ring(DmesgRingBuffer_v2* ring);

/**
 * 启动自动探测一次（D10）：读配置 → 三 UUID 守卫 → 按 UUID 挂载 → 目录 →
 * 卷租约 → 日志文件。幂等；失败只落状态 + 一行屏幕提示，不阻塞 kshell。
 * 这是 kshell 主循环在画 "ready" 标记前的唯一调用点。
 */
void boot_probe();

/**
 * `log mount` 的显式重试。READY / IO_ERROR 幂等（IO_ERROR 是终态，不自动
 * 复活）；REFUSED_SHARED_VOLUME / DISABLED 直接返回（配置在本 boot 内不可变）；
 * 其余失败态重新走探测。结果一律通过 status() 读取。
 */
void mount_now();

/// 只读状态快照（`log status` 永远可用）；调用时刷新 P/C/文件大小等运行期字段。
const status_view& status();

/**
 * 配置里的两个目标卷 UUID（16 字节；调用时确保 boot cfg 已加载）。
 * 返回 false = 键 absent / invalid / 全零 —— 与 §2.7 的 cfg_key 判定同一口径。
 * 用途：`rfs_trimmed dump` 在启动前做「目标卷 != 日志卷」的硬隔离。
 */
bool target_uuid(uint8_t out[16]);
bool panic_target_uuid(uint8_t out[16]);

// ════════════════════════════════════════════════════════════════════
// M4：提交 / 关机 / kglog
// ════════════════════════════════════════════════════════════════════

struct flush_result {
    bool     ok;
    char     reason[40];    ///< ok=false 时非空（not_ready / io_error / commit_*）
    char     detail[64];
    uint64_t bytes;         ///< 提交后的文件大小
    uint64_t handle;        ///< reopen 后的新句柄（close 会换号）
};

struct shutdown_result {
    log_state state_before;
    bool      drained;
    bool      committed;
    bool      lease_released;
    bool      unmounted;
    char      reason[40];    ///< 任一步失败时的首个具名 reason
    char      detail[96];
    uint64_t  bytes;         ///< 关机前文件大小
    char      uuid[37];
    char      file_path[96];
};

struct kglog_result {
    bool     ok;
    char     reason[40];
    char     detail[96];
    char     path[96];      ///< 回显实际写入路径（含盘符前缀）
    uint64_t bytes;         ///< 88B 头 + 环有效前缀
    uint64_t records;
};

/**
 * `log flush`（KR-08 / §5.3）：drain → sync → close（提交 inode）→ sync →
 * reopen + lseek(end)。只有 READY 允许；其它状态只报错、不改状态机。
 */
flush_result flush_now();

/**
 * panic 路径专用（2026-12-07 实机事故后补）：把 kshell 环 drain + commit 到
 * kernel 日志卷，让卷上的 `kshell_log_*.txt` 在 panic 之后仍有最后一段文本。
 *
 * 守卫：日志必须 READY、没有转储在跑、**且没有任何核正在日志路径里**
 * （`g_log_path_busy == 0`）——panic 现场绝不为了文本去抢锁，宁可返回 false。
 * 返回 true 时 `*out_bytes` = 提交后的文件大小。由 panic_v2 在停核之后调用一次。
 */
extern "C" bool rfs_log_panic_flush_best_effort(uint64_t* out_bytes);

/**
 * `reset` 的日志收尾（KR-09 / §7.3）：drain（READY）→ commit（close，
 * 不 reopen）→ 释放句柄钉 → 释放卷租约 → umount。非 READY 时跳过 drain，
 * 但**仍释放已持有的租约 / 句柄并卸载**（否则 exit 守卫会永久锁死）。
 * 成功后状态归 DISABLED（本 boot 内唯一出口）。
 */
shutdown_result shutdown_finalize();

/**
 * `kglog [<X:><abs>]`（KR-11 / §4.2）：把全局内核环（`kernel_ring()`）按
 * `[88B header][环有效前缀]` 瞬时写入目标文件。
 *   · 一致性：`snapshot_valid()` 在 `kernel_ring()->lock` 内拷贝，锁外落盘；
 *     写者继续写环不会撕裂本次输出（设计方 2026-11-26）。
 *   · spec 为空 = 用 `default_kglog_path`（未就绪时该指针为空 → 报错）；
 *   · 命令自己 `open → truncate(0) → pwrite → close`，不取租约、不钉句柄、
 *     不参与 P/C；`close()` 即 inode 提交点。
 */
kglog_result kglog_now(const char* spec);

/// `default_kglog_path`：READY 时指向静态缓冲 `<letter>:/sparrowOS_logs/kglog.bin`，
/// 其余状态为 nullptr（无参 kglog 不猜落点）。指向静态存储，无全局构造。
extern char* default_kglog_path;

/**
 * `exit` 守卫（KR-22）：日志卷仍持租约时返回盘符，否则返回 0。
 * kshell 主循环看到非 0 → 拒绝退出并提示 `reset`。
 */
int lease_letter();

} // namespace rfs_log

// ── 供 kshell_v2 主循环 / 环生产端调用的链接名 ─────────────────────────
// 故意用自由函数：utils 层不包含 FS 头（与 rfs_log_boot_probe 同一口径）。

void rfs_log_attach_ring(DmesgRingBuffer_v2* ring);
void rfs_log_boot_probe();

/**
 * 生产一条记录之前的容量闸（KR-07）。返回 1 = 可以写环，0 = 本记录被拒。
 *   · 未 attach / 非 READY：允许写环（不落盘，计数 records_before_ready）；
 *   · READY：`P−C+span > buffSize` 时先同步 drain；drain 失败 → IO_ERROR 并拒写；
 *   · IO_ERROR：拒写并计数（"停止落盘、不覆盖未落盘数据"）。
 * 必须在 `record_add` / `putsk` 之前调用。
 */
int rfs_log_ring_guard(uint32_t body_len);

/// 一条命令的输出切片全部入环之后调用：P2 定为"每条命令结束 drain 一次"。
void rfs_log_ring_slice_done();

/// `exit` 守卫（供给 kshell_v2 主循环，utils 层不包含 FS 头）：
/// 返回日志卷盘符（'A'..'Z'），无租约 / 已 shutdown 返回 0。
int rfs_log_lease_letter();
