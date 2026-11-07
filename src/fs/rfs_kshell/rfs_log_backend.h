#pragma once
/**
 * rfs_log_backend.h — kshell 日志卷后端（M2：状态机 + 卷租约，暂不接环）
 *
 * 契约：Docs/ravenfs/kernel_rfs_logging_requirements_draft.md §2 / §7.1（v7.3），
 *       Docs/ravenfs/kshell_rfs_trimmed_commands_draft.md v2.2（机制面 D13–D15）。
 *
 * 分层（D15）：
 *   · 机制 —— rfs_trimmed 的 `mount_volume_by_uuid()` / `volume_hold()` /
 *     `umount_letter()`，本层不复制设备 / GPT / SB 枚举（KR-23）；
 *   · 策略 —— 本层决定"何时读配置、何时守卫、何时挂载、取租约、退卷根"。
 *
 * 配置读取（D16）：新键 `kshell_log.target_uuid` 不登记 BOOT_CFG_SCHEMA，
 * 直接对 `/boot.cfg.blob` 调 `find_by_key()` / `get_uuid()`；守卫的三条 UUID
 * 全部按同一方式取值、按 16 字节比较（§2.7）。
 *
 * 本阶段（M2）不做的事：不开日志文件、不碰环、不 drain。`READY` 仅表示
 * "卷已挂载 + 目录就绪 + 卷租约已取"。文件 / `<salt>` / P-C 游标属 M3。
 */
#include <stdint.h>

#include "rfs_trimmed_state.h"

namespace rfs_log {

/// 日志卷状态机（草案 §2.2 的唯一真值表；名字与 `log status` 输出一致）。
enum class log_state : uint8_t {
    disabled = 0,              ///< 键缺失 / 空 / 非法 / blob 校验失败
    no_device,                 ///< 没有设备携带目标 UUID（含无控制器 / offline）
    refused_shared_volume,     ///< 目标 UUID == init 或 panic 目标（终态）
    mount_failed,              ///< 设备存在但 strict mount / 租约失败
    ready,                     ///< 挂载 + 目录就绪 + 卷租约已取
    io_error,                  ///< 预留：M3 起运行期写失败进入此态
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
};

const char* state_name(log_state s);
const char* cfg_key_name(cfg_key k);

/**
 * 启动自动探测一次（D10）：读配置 → 三 UUID 守卫 → 按 UUID 挂载 → 目录 →
 * 卷租约。幂等；失败只落状态 + 一行屏幕提示，不阻塞 kshell。
 * 这是 kshell 主循环在画 "ready" 标记前的唯一调用点。
 */
void boot_probe();

/**
 * `log mount` 的显式重试。READY 幂等；REFUSED_SHARED_VOLUME / DISABLED 直接
 * 返回（配置在本 boot 内不可变，重试只会重复撞闸）；其余失败态重新走探测。
 * 结果一律通过 status() 读取（调用方据此打印）。
 */
void mount_now();

/// 只读状态快照（`log status` 永远可用）。
const status_view& status();

} // namespace rfs_log

/// 供 kshell_v2 主循环调用的 C++ 链接名（避免让 utils 层包含 FS 头）。
void rfs_log_boot_probe();
