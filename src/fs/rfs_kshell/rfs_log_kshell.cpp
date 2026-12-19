/**
 * rfs_log_kshell.cpp — kshell 日志命令面（M4：status / mount / flush / kglog
 *                        + reset + exit 守卫）
 *
 * 契约：Docs/ravenfs/kernel_rfs_logging_requirements_draft.md 草案 §6 / §7.3。
 *   · `log status` 永远可用，是日志子系统唯一的必答命令；
 *   · `log mount` 只读探测 + 正常挂载，不破坏其他卷 → SAFE，不问确认；
 *   · `log flush` = drain + commit + reopen（§5.3，可继续记录）；
 *   · `kglog [<X:><abs>]` = 全局内核环瞬时转储（§4.2，独立落点）；
 *   · `reset` = drain + commit + 释放租约 + umount，然后抢屏提示并复位，
 *     **绝不回到 kshell**（D13 / KR-09 / §7.3）；
 *   · 不提供 `log umount`：卸载只发生在 `reset` 收尾。
 *
 * 输出字段（稳定、供 CI 断言）：
 *   [INFO] log status: state=%s reason=%s conflict=%s
 *   [INFO] log status: target=%s blob=%s guard=init:%s,panic:%s
 *   [INFO] log status: volume=%c win=%s label=%s uuid=%s hold=%s
 *   [INFO] log status: probe=candidates=%u
 *   [INFO] log status: dir=%s fallback=%u
 *   [INFO] log status: file=%s salt=%s open=%u size=%llu handle=%llu
 *   [INFO] log status: ring=P=%llu C=%llu undrained=%llu records=%llu dropped=%llu pre_ready=%llu
 *   [INFO] log status: detail=%s
 *   [INFO] log mount: ok state=READY letter=%c win=%s uuid=%s dir=%s hold=%s
 *   [INFO] log mount: ok state=READY (already_ready)
 *   [ERROR] log mount: state=%s reason=%s conflict=%s detail=%s
 *   [INFO] log flush: ok state=READY handle=%llu size=%llu
 *   [ERROR] log flush: state=%s reason=%s detail=%s
 *   [INFO] kglog: ok path=%s bytes=%llu records=%llu
 *   [ERROR] kglog: reason=%s detail=%s
 */
#include <cerrno>
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"            // strlen_in_kernel / strncmp_in_kernel
#include "boot_blob_parser.hpp"       // blob_parser::status_name
#include "log/vprintkv2.h"            // klog::vprintkv2（关机横幅组行）
#include "arch/x86_64/core_hardwares/shutdown_x86.h"
#ifdef KERNEL_MODE
#  include "arch/x86_64/core_hardwares/PortDriver.h"   // polling_puts（关机前的串口留痕）
#endif
#include "rfs_log_backend.h"

#include <stdarg.h>

namespace {

using namespace rfs_log;
using namespace rfs_trimmed;

void fmt_text(char* dst, uint32_t cap, const char* fmt, ...)
{
    if (dst == nullptr || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, dst, cap);
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= cap) n = cap - 1;
    dst[n] = '\0';
}

/// dump 线程在跑：任何会写日志卷的显式命令都拒绝（自动 drain 已在后端推迟）。
bool refuse_if_dump_active(exec_log_slice& out, const char* verb)
{
    if (dump_busy_letter() == 0) return false;
    out.print(klog::level::ERROR,
              "%s: dump_running (letter=%c) — 转储期间日志卷零写；"
              "先 `rfs_trimmed dump stop` 或等它结束\n",
              verb, dump_busy_letter());
    return true;
}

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
              blob_parser::status_name(s.cfg.blob_status),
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

void print_flush_result(exec_log_slice& out, const flush_result& r)
{
    if (r.ok) {
        out.print(klog::level::INFO,
                  "log flush: ok state=READY handle=%llu size=%llu\n",
                  (unsigned long long)r.handle,
                  (unsigned long long)r.bytes);
        return;
    }
    out.print(klog::level::ERROR,
              "log flush: state=%s reason=%s detail=%s\n",
              state_name(status().state),
              r.reason[0] != '\0' ? r.reason : "-",
              r.detail[0] != '\0' ? r.detail : "-");
}

int cmd_log(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "log: usage: log <status|mount|flush>\n");
        return 0;
    }

    const token_t& sub = line->tokens[1];
    const uint32_t n = (uint32_t)strlen_in_kernel("status");
    const bool is_status = sub.len == n &&
                           strncmp_in_kernel(sub.str, "status", n) == 0;
    const bool is_mount = sub.len == 5 &&
                          strncmp_in_kernel(sub.str, "mount", 5) == 0;
    const bool is_flush = sub.len == 5 &&
                          strncmp_in_kernel(sub.str, "flush", 5) == 0;

    if (is_status) {
        if (line->token_count != 2) {
            out.print(klog::level::ERROR,
                      "log status: usage: log status\n");
            return 0;
        }
        print_status(out);
        return 0;
    }

    if (is_mount) {
        if (line->token_count != 2) {
            out.print(klog::level::ERROR,
                      "log mount: usage: log mount\n");
            return 0;
        }
        if (refuse_if_dump_active(out, "log mount")) return 0;
        const log_state before = status().state;
        mount_now();
        print_mount_result(out, before);
        return 0;
    }

    if (is_flush) {
        if (line->token_count != 2) {
            out.print(klog::level::ERROR,
                      "log flush: usage: log flush\n");
            return 0;
        }
        if (refuse_if_dump_active(out, "log flush")) return 0;
        print_flush_result(out, flush_now());
        return 0;
    }

    out.print(klog::level::ERROR,
              "log: unknown subcommand (want status|mount|flush)\n");
    return 0;
}

int cmd_kglog(const line_t* line, exec_log_slice& out)
{
    if (line->token_count > 2) {
        out.print(klog::level::ERROR,
                  "kglog: usage: kglog [<X:><abs path>]\n");
        return 0;
    }
    if (refuse_if_dump_active(out, "kglog")) return 0;
    const char* spec = nullptr;
    if (line->token_count == 2) {
        spec = line->tokens[1].str;
    }

    const kglog_result r = kglog_now(spec);
    if (r.ok) {
        out.print(klog::level::INFO,
                  "kglog: ok path=%s bytes=%llu records=%llu\n",
                  r.path,
                  (unsigned long long)r.bytes,
                  (unsigned long long)r.records);
    } else {
        out.print(klog::level::ERROR,
                  "kglog: reason=%s detail=%s\n",
                  r.reason[0] != '\0' ? r.reason : "-",
                  r.detail[0] != '\0' ? r.detail : "-");
    }
    return 0;
}

/**
 * `reset`：日志收尾完成后直接抢屏 + 复位，**不返回 kshell**。
 * 提示同时写串口（无屏 / CI 仍可取证）与 GOP 左上角（操作者在真机上看得到）。
 *
 * 命名（设计方 2026-11-10）：这条命令的终点是 x86 复位（0xCF9 → i8042 0xFE
 * → 三重故障），不是 ACPI 关机 —— 真机与 LpVice 实测都只是复位。旧名
 * `shutdown` 会让人以为它会断电，故改名为 `reset`；日志收尾（drain/commit/
 * umount）不变，仍属本命令的前半段。
 */
int cmd_reset(const line_t* line, exec_log_slice& out)
{
    (void)line;

    if (refuse_if_dump_active(out, "reset")) return 0;
    const shutdown_result r = shutdown_finalize();

    char l_state[192];
    fmt_text(l_state, sizeof(l_state),
             "state=%s drained=%u committed=%u lease=%s unmount=%s",
             state_name(r.state_before),
             (unsigned)r.drained, (unsigned)r.committed,
             r.lease_released ? "released" : "held",
             r.unmounted ? "ok" : "failed");

    char l_file[160];
    fmt_text(l_file, sizeof(l_file), "log=%s bytes=%llu",
             r.file_path[0] != '\0' ? r.file_path : "-",
             (unsigned long long)r.bytes);

    char l_warn[192];
    const bool warn = (r.reason[0] != '\0');
    if (warn) {
        fmt_text(l_warn, sizeof(l_warn), "WARN: reason=%s detail=%s",
                 r.reason, r.detail[0] != '\0' ? r.detail : "-");
    } else {
        fmt_text(l_warn, sizeof(l_warn), "%s", "WARN: none");
    }

    const char* lines[6];
    uint32_t n = 0;
    lines[n++] = "RESET: kshell log finalize";
    lines[n++] = l_state;
    lines[n++] = l_file;
    if (warn) lines[n++] = l_warn;
    lines[n++] = "长按电源键可安全复位；正在尝试 x86 复位...";
    lines[n++] = "reset path: 0xCF9 -> i8042 0xFE -> triple fault";

#ifdef KERNEL_MODE
    for (uint32_t i = 0; i < n; ++i) {
        polling_puts(lines[i], (uint32_t)strlen_in_kernel(lines[i]));
        polling_puts("\r\n", 2);
    }
#endif
    shutdown_x86_banner(lines, n, 2);
    shutdown_x86_reset();          // 永不返回
    __builtin_unreachable();
}

KSH_V2_INT_HANDLER(cmd_log_legacy, cmd_log)
KSH_V2_INT_HANDLER(cmd_kglog_legacy, cmd_kglog)
KSH_V2_INT_HANDLER(cmd_reset_legacy, cmd_reset)

const kshell_v2_cmd_t g_rfs_log_v2_command_table[] = {
    {"log",
     "RavenFS kernel log volume <status|mount|flush>",
     cmd_log_legacy, command_risk_level_t::SAFE, false},
    {"kglog",
     "Dump kernel ring to <X:>/abs (default_kglog_path when omitted)",
     cmd_kglog_legacy, command_risk_level_t::SAFE, false},
    {"reset",
     "Finalize kernel log volume, then reset (never returns to kshell)",
     cmd_reset_legacy, command_risk_level_t::DANGEROUS, true},
};

} // namespace

void register_rfs_log_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_rfs_log_v2_command_table,
        sizeof(g_rfs_log_v2_command_table) /
            sizeof(g_rfs_log_v2_command_table[0]));
}
