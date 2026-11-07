/**
 * rfs_log_kshell.cpp — kshell `log` 命令（M3：status / mount）。
 *
 * 契约：Docs/ravenfs/kernel_rfs_logging_requirements_draft.md 草案 §6。
 *   · `log status` 永远可用，是日志子系统唯一的必答命令；
 *   · `log mount` 只读探测 + 正常挂载，不破坏其他卷 → SAFE，不问确认；
 *   · 不提供 `log umount`（D13）：卸载只发生在 `shutdown` 收尾。
 *
 * 输出字段（稳定、供 CI 断言）：
 *   [INFO] log status: state=%s reason=%s conflict=%s
 *   [INFO] log status: target=%s blob=%s guard=init:%s,panic:%s
 *   [INFO] log status: volume=%c win=%s label=%s uuid=%s hold=%s
 *   [INFO] log status: probe=candidates=%u
 *   [INFO] log status: dir=%s fallback=%u
 *   [INFO] log status: file=%s salt=%s open=%u size=%llu handle=%llu     ← M3
 *   [INFO] log status: ring=P=%llu C=%llu undrained=%llu records=%llu dropped=%llu pre_ready=%llu
 *   [INFO] log status: detail=%s
 *   [INFO] log mount: ok state=READY letter=%c win=%s uuid=%s dir=%s hold=%s
 *   [INFO] log mount: ok state=READY (already_ready)
 *   [ERROR] log mount: state=%s reason=%s conflict=%s detail=%s
 */
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"            // strlen_in_kernel / strncmp_in_kernel
#include "boot_blob_praser.hpp"       // blob_praser::status_name
#include "rfs_log_backend.h"

namespace {

using namespace rfs_log;
using namespace rfs_trimmed;

void print_status(exec_log_slice& out)
{
    const status_view& s = status();

    out.print(klog::level::INFO,
              "log status: state=%s reason=%s conflict=%s\n",
              state_name(s.state),
              s.reason[0] != '\0' ? s.reason : "-",
              s.conflict[0] != '\0' ? s.conflict : "-");

    out.print(klog::level::INFO,
              "log status: target=%s blob=%s guard=init:%s,panic:%s\n",
              s.cfg.target == cfg_key::ok ? s.cfg.target_text : "-",
              blob_praser::status_name(s.cfg.blob_status),
              cfg_key_name(s.cfg.init), cfg_key_name(s.cfg.panic));

    if (s.letter != 0) {
        out.print(klog::level::INFO,
                  "log status: volume=%c win=%s label=%s uuid=%s hold=%s\n",
                  s.letter, s.win_name, s.label, s.uuid,
                  hold_owner_name(s.hold));
    }
    if (s.cfg.target == cfg_key::ok) {
        out.print(klog::level::INFO,
                  "log status: probe=candidates=%u\n",
                  (unsigned)s.candidates);
    }
    if (s.dir[0] != '\0') {
        out.print(klog::level::INFO,
                  "log status: dir=%s fallback=%u\n",
                  s.dir, (unsigned)s.dir_fallback);
    }
    // M3：文件与环游标。salt 只在真正走到"开文件"这一步后才有值。
    if (s.salt[0] != '\0' || s.file_open) {
        out.print(klog::level::INFO,
                  "log status: file=%s salt=%s open=%u size=%llu handle=%llu\n",
                  s.file_path[0] != '\0' ? s.file_path : "-",
                  s.salt[0] != '\0' ? s.salt : "-",
                  (unsigned)s.file_open,
                  (unsigned long long)s.file_size,
                  (unsigned long long)s.handle);
    }
    if (s.ring_attached) {
        out.print(klog::level::INFO,
                  "log status: ring=P=%llu C=%llu undrained=%llu records=%llu "
                  "dropped=%llu pre_ready=%llu\n",
                  (unsigned long long)s.p_mileage,
                  (unsigned long long)s.c_mileage,
                  (unsigned long long)s.undrained_bytes,
                  (unsigned long long)s.records_written,
                  (unsigned long long)s.records_dropped,
                  (unsigned long long)s.records_before_ready);
    }
    if (s.detail[0] != '\0') {
        out.print(klog::level::INFO, "log status: detail=%s\n", s.detail);
    }
}

void print_mount_result(exec_log_slice& out, log_state before)
{
    const status_view& s = status();
    if (s.state == log_state::ready) {
        if (before == log_state::ready) {
            out.print(klog::level::INFO,
                      "log mount: ok state=READY (already_ready)\n");
            return;
        }
        out.print(klog::level::INFO,
                  "log mount: ok state=READY letter=%c win=%s uuid=%s "
                  "dir=%s hold=%s\n",
                  s.letter, s.win_name, s.uuid, s.dir,
                  hold_owner_name(s.hold));
        return;
    }

    out.print(klog::level::ERROR,
              "log mount: state=%s reason=%s conflict=%s detail=%s\n",
              state_name(s.state),
              s.reason[0] != '\0' ? s.reason : "-",
              s.conflict[0] != '\0' ? s.conflict : "-",
              s.detail[0] != '\0' ? s.detail : "-");
}

KURD_t cmd_log(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "log: usage: log <status|mount>\n");
        return KURD_t{};
    }

    const token_t& sub = line->tokens[1];
    const uint32_t n = (uint32_t)strlen_in_kernel("status");
    const bool is_status = sub.len == n &&
                           strncmp_in_kernel(sub.str, "status", n) == 0;
    const bool is_mount = sub.len == 5 &&
                          strncmp_in_kernel(sub.str, "mount", 5) == 0;

    if (is_status) {
        if (line->token_count != 2) {
            out.print(klog::level::ERROR,
                      "log status: usage: log status\n");
            return KURD_t{};
        }
        print_status(out);
        return KURD_t{};
    }

    if (is_mount) {
        if (line->token_count != 2) {
            out.print(klog::level::ERROR,
                      "log mount: usage: log mount\n");
            return KURD_t{};
        }
        const log_state before = status().state;
        mount_now();
        print_mount_result(out, before);
        return KURD_t{};
    }

    out.print(klog::level::ERROR,
              "log: unknown subcommand (want status|mount)\n");
    return KURD_t{};
}

const kshell_v2_cmd_t g_rfs_log_v2_command_table[] = {
    {"log",
     "RavenFS kernel log volume <status|mount>",
     cmd_log, command_risk_level_t::SAFE, false},
};

} // namespace

void register_rfs_log_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_rfs_log_v2_command_table,
        sizeof(g_rfs_log_v2_command_table) /
            sizeof(g_rfs_log_v2_command_table[0]));
}
