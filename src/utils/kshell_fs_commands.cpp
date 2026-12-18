// ════════════════════════════════════════════════════════════════
// kshell_fs_commands.cpp — kshell VFS 日常命令（跳 A：pwd / cd）
//
// 契约：Docs/SparrowOS_user_call/kshell_vfs_commands_draft.md
//   §4（会话 cwd）、§4.4（cd）、§4.5（pwd）、§7（命令总表，跳 B 扩展点）。
//
// 本 TU 同时是后续 ls/mkdir/rmdir/touch/rm/cat（跳 B）的落点：它们将共用
// 同一张 g_fs_v2_command_table[] 与 register_fs_kshell_v2_commands()。
//
// K6 口径：成功返回 KURD_t{}；参数/运行期失败打印 `cmd: ...` 并返回以
// module_code::VFS / err_domain::FILE_SYSTEM 构造的失败 KURD（沿用 tmpfs_test
// 的构造口径，event/reason 细分待设计方独立编排）。
//
// 并发：命令都在 kshell 引擎单线程执行；会话 cwd 读写走 kshell_cwd 的单线程
// 接口（不加锁）。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "shell/kshell_cwd.h"
#include "shell/kshell_env.h"

#include "abi/usercall_abi.h"    // ENOENT_V / ENAMETOOLONG_V / OS_* 基础 errno
#include "log/exec_log_slice.h"
#include "log/printk.h"

#include "user/uproc.h"          // uproc::errno_name

#include "vfs/path.h"            // VFS_PATH_MAX

namespace {

constexpr uint8_t FS_CMD_LOC = 0x01;

/* KURD_t(result, reason, module_code, mod_loc, event, level, domain) */
KURD_t fs_cmd_fail(uint16_t reason)
{
    return KURD_t(result_code::FAIL, reason, module_code::VFS,
                  FS_CMD_LOC, 0, level_code::ERROR, err_domain::FILE_SYSTEM);
}

/* token → NUL 结尾本地缓冲；长度必须 < cap（即 ≤ cap-1）。 */
bool copy_path_token(const token_t& tk, char* dst, size_t cap)
{
    if (tk.str == nullptr || dst == nullptr || cap == 0) return false;
    if (tk.len >= cap) return false;
    for (size_t i = 0; i < tk.len; ++i) dst[i] = tk.str[i];
    dst[tk.len] = '\0';
    return true;
}

/* ── pwd ─────────────────────────────────────────────────────────
 * 只读打印会话 cwd 的规范绝对路径（一行）。§4.5 */
KURD_t cmd_pwd(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "pwd: usage: pwd\n");
        return fs_cmd_fail(OS_INVALID_PARAMETER);
    }

    if (kshell_cwd::borrow() == nullptr) {
        out.print(klog::level::ERROR,
                  "pwd: no session cwd (kshell view not ready)\n");
        return fs_cmd_fail(ENOENT_V);
    }

    char buf[kshell_cwd::BUF_MAX];
    uint64_t len = 0;
    const int rc = kshell_cwd::get(buf, sizeof(buf), &len);
    if (rc != 0) {
        const uint16_t er = static_cast<uint16_t>(-rc);
        out.print(klog::level::ERROR, "pwd: %s\n", uproc::errno_name(er));
        return fs_cmd_fail(er);
    }

    out.print(klog::level::INFO, "%s\n", buf);
    return KURD_t{};
}

/* ── cd [path] ───────────────────────────────────────────────────
 * 无参取会话环境表 HOME；路径 ≤ VFS_PATH_MAX-1；成功静默；失败保旧 cwd。§4.4 */
KURD_t cmd_cd(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 1 || line->token_count > 2) {
        out.print(klog::level::ERROR, "cd: usage: cd [path]\n");
        return fs_cmd_fail(OS_INVALID_PARAMETER);
    }

    char path[VFS_PATH_MAX];
    if (line->token_count == 1) {
        /* 仅 `cd`：HOME 取自会话环境表；无 HOME 或值为空 → 报错不改 cwd。 */
        const kshell_env::env_table& t = kshell_env::kshell_session_env_table();
        const char* entry = kshell_env::find_entry(t, "HOME", 4);
        if (entry == nullptr) {
            out.print(klog::level::ERROR, "cd: HOME not set\n");
            return fs_cmd_fail(ENOENT_V);
        }
        const size_t value_off = kshell_env::entry_key_len(entry) + 1;
        const char* value = entry + value_off;
        size_t value_len = 0;
        while (value[value_len] != '\0') ++value_len;
        if (value_len == 0) {
            out.print(klog::level::ERROR, "cd: HOME not set\n");
            return fs_cmd_fail(ENOENT_V);
        }
        if (value_len > VFS_PATH_MAX - 1) {
            out.print(klog::level::ERROR, "cd: path too long\n");
            return fs_cmd_fail(ENAMETOOLONG_V);
        }
        for (size_t i = 0; i < value_len; ++i) path[i] = value[i];
        path[value_len] = '\0';
    } else {
        const token_t& tk = line->tokens[1];
        if (tk.len == 0) {
            out.print(klog::level::ERROR, "cd: empty path\n");
            return fs_cmd_fail(OS_INVALID_PARAMETER);
        }
        if (tk.str == nullptr || tk.len > VFS_PATH_MAX - 1) {
            out.print(klog::level::ERROR, "cd: path too long\n");
            return fs_cmd_fail(ENAMETOOLONG_V);
        }
        if (!copy_path_token(tk, path, sizeof(path))) {
            out.print(klog::level::ERROR, "cd: path too long\n");
            return fs_cmd_fail(ENAMETOOLONG_V);
        }
    }

    if (kshell_cwd::borrow() == nullptr) {
        out.print(klog::level::ERROR,
                  "cd: no session cwd (kshell view not ready)\n");
        return fs_cmd_fail(ENOENT_V);
    }

    const int rc = kshell_cwd::chdir(path);
    if (rc != 0) {
        const uint16_t er = static_cast<uint16_t>(-rc);
        out.print(klog::level::ERROR, "cd: %s: %s\n", path, uproc::errno_name(er));
        return fs_cmd_fail(er);
    }

    /* 成功静默（对齐 Linux shell 习惯，便于脚本）。 */
    return KURD_t{};
}

const kshell_v2_cmd_t g_fs_v2_command_table[] = {
    {"pwd", "Print session cwd", cmd_pwd,
     command_risk_level_t::SAFE, false},
    {"cd", "Change session cwd: cd [path] (no arg = $HOME)", cmd_cd,
     command_risk_level_t::SAFE, false},
};

constexpr size_t FS_V2_CMD_COUNT =
    sizeof(g_fs_v2_command_table) / sizeof(g_fs_v2_command_table[0]);

}  // namespace

void register_fs_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_fs_v2_command_table, FS_V2_CMD_COUNT);
}
