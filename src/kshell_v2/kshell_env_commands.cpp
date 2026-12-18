// ════════════════════════════════════════════════════════════════
// kshell_env_commands.cpp — kshell 会话环境表 + env/setenv/unsetenv
//
// 需求来源：Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md
//   §6.3 / §9 跳 2.5 / §10 第 6 条 + §10 末尾补充（256 条、每条 256 B、
//   按 key 字典序升序）。
//
// 结构：
//   · 纯逻辑在 src/include/shell/kshell_env.h（宿主可测）；
//   · 本 TU 持唯一的会话表全局实例（BSS，纯 POD，无 C++ 全局构造）并实现
//     kshell 会话初始化时从 VFS 读 /etc/environment 的加载器；
//   · 三个命令 handler 只做 token 边界检查 + 调纯逻辑，风险级别均 SAFE。
//
// 并发：kshell_v2 只在 kshell_engine 单线程跑命令（会话初始化也在同一
//   线程 ensure_ready → register_builtin_commands 中），本表所有 CRUD 与
//   跳 3 的快照都在该线程完成，故不加锁；注释见 kshell_env.h。
//
// 种子超限策略（施工选择）：缺失/打开失败/读错误 → 空环境 + WARNING；
//   单行格式非法/超长/表满 → 跳过该行、保留已解析的可容纳部分，并在
//   结尾用一条 WARNING 汇总被拒行数（避免大文件刷屏），不阻塞 kshell。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_env.h"

#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "log/printk.h"
#include "vfs/kshell_view.h"     // vfs_kshell_view_borrow
#include "vfs/view.h"            // vfs_view_t（->root）
#include "vfs/open.h"            // vfs_open / vfs_read
#include "vfs/file.h"            // file_t / vfs_file_put
#include "abi/usercall_abi.h"    // O_RDONLY

namespace {

/* 会话表唯一实例：BSS 零初始化，无动态构造。 */
kshell_env::env_table g_session_env;

constexpr const char* kSeedPath = "/etc/environment";

KURD_t env_cmd_fail()
{
    return KURD_t(result_code::FAIL, 0, module_code::INFRA,
                  0x01, 0, level_code::ERROR, err_domain::CORE_MODULE);
}

/* token 非 NUL 结尾（词法器只是原地分词，末尾通常有 NUL，但这里按 len
 * 复制更稳妥）；溢出返回 false。 */
bool copy_token(const token_t& tk, char* dst, size_t cap, size_t* out_len)
{
    if (tk.str == nullptr || dst == nullptr || cap == 0) return false;
    if (tk.len >= cap) return false;
    for (size_t i = 0; i < tk.len; ++i) dst[i] = tk.str[i];
    dst[tk.len] = '\0';
    if (out_len != nullptr) *out_len = tk.len;
    return true;
}

void seed_process_line(uint32_t line_no, const char* line, size_t len,
                       bool overflow, uint32_t* skipped_invalid,
                       uint32_t* skipped_too_long, uint32_t* skipped_full)
{
    if (overflow) {
        ++(*skipped_too_long);
        return;
    }
    (void)line_no;
    const kshell_env::seed_line_result r =
        kshell_env::parse_seed_line(g_session_env, line, len);
    switch (r) {
    case kshell_env::seed_line_result::ignored:
    case kshell_env::seed_line_result::applied:
        break;
    case kshell_env::seed_line_result::rejected_invalid:
        ++(*skipped_invalid);
        break;
    case kshell_env::seed_line_result::rejected_too_long:
        ++(*skipped_too_long);
        break;
    case kshell_env::seed_line_result::rejected_full:
        ++(*skipped_full);
        break;
    }
}

}  // namespace

namespace kshell_env {

const env_table& kshell_session_env_table()
{
    return g_session_env;
}

op_result kshell_session_env_snapshot(envp_snapshot* out)
{
    return snapshot_envp(g_session_env, out);
}

void kshell_session_env_load()
{
    /* 幂等语义：每次加载从空表重建（会话起始只调一次；重复调用不叠加）。 */
    g_session_env.count = 0;

    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr) {
        pr_warn("[kshell] env: kshell_view root unavailable; starting empty\n");
        return;
    }

    file_t* f = nullptr;
    const int oret = vfs_open(view, nullptr, kSeedPath, O_RDONLY, 0, &f);
    if (oret != 0) {
        pr_warn("[kshell] env: open %s failed rc=%d; starting empty\n",
                kSeedPath, oret);
        return;
    }

    /* 流式按行读取：缓冲只保留 ≤255 字节；更长行置 overflow 并丢弃到换行。 */
    char   line[kshell_env::MAX_ENTRY_BYTES];
    size_t line_len = 0;
    bool   overflow = false;
    uint32_t line_no = 0;
    uint32_t skipped_invalid = 0;
    uint32_t skipped_too_long = 0;
    uint32_t skipped_full = 0;
    bool read_failed = false;
    int  read_rc = 0;

    constexpr size_t kReadChunk = 512;
    char buf[kReadChunk];
    for (;;) {
        const int64_t n = vfs_read(f, buf, sizeof(buf));
        if (n < 0) {
            read_failed = true;
            read_rc = static_cast<int>(n);
            break;
        }
        if (n == 0) break;
        for (int64_t i = 0; i < n; ++i) {
            const char ch = buf[i];
            if (ch == '\n') {
                ++line_no;
                seed_process_line(line_no, line, line_len, overflow,
                                  &skipped_invalid, &skipped_too_long,
                                  &skipped_full);
                line_len = 0;
                overflow = false;
                continue;
            }
            if (line_len < kshell_env::MAX_ENTRY_BYTES - 1) {
                line[line_len++] = ch;
            } else {
                overflow = true;
            }
        }
    }
    vfs_file_put(f);

    if (read_failed) {
        /* 读错误按「解析失败」处理：清空表，避免半截种子被当成完整环境。 */
        g_session_env.count = 0;
        pr_warn("[kshell] env: read %s failed rc=%d; starting empty\n",
                kSeedPath, read_rc);
        return;
    }

    /* 末行没有换行符时也要处理。 */
    if (line_len > 0 || overflow) {
        ++line_no;
        seed_process_line(line_no, line, line_len, overflow,
                          &skipped_invalid, &skipped_too_long, &skipped_full);
    }

    if (skipped_invalid != 0 || skipped_too_long != 0 || skipped_full != 0) {
        pr_warn("[kshell] env: %s skipped lines invalid=%u too_long=%u full=%u "
                "(kept=%u/%u)\n",
                kSeedPath,
                static_cast<unsigned>(skipped_invalid),
                static_cast<unsigned>(skipped_too_long),
                static_cast<unsigned>(skipped_full),
                static_cast<unsigned>(g_session_env.count),
                static_cast<unsigned>(kshell_env::MAX_ENTRIES));
    }
    pr_info("[kshell] env: loaded %u/%u entries from %s\n",
            static_cast<unsigned>(g_session_env.count),
            static_cast<unsigned>(kshell_env::MAX_ENTRIES), kSeedPath);
}

}  // namespace kshell_env

/* ════════════════════════════════════════════════════════════════
 * 命令 handler（全部同步，SAFE）
 * ════════════════════════════════════════════════════════════════ */

namespace {

/* env [KEY]：无参数列出全部 KEY=VALUE（已按 key 升序）；带 KEY 精确读单条。 */
KURD_t cmd_env(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr) {
        out.print(klog::level::ERROR, "usage: env [KEY]\n");
        return env_cmd_fail();
    }
    if (line->token_count == 1) {
        for (uint32_t i = 0; i < g_session_env.count; ++i) {
            out.print(klog::level::INFO, "%s\n", g_session_env.entries[i]);
        }
        return KURD_t{};
    }
    if (line->token_count == 2) {
        char key[kshell_env::MAX_ENTRY_BYTES];
        size_t klen = 0;
        if (!copy_token(line->tokens[1], key, sizeof(key), &klen) ||
            !kshell_env::valid_key(key, klen)) {
            out.print(klog::level::ERROR,
                      "env: invalid KEY (non-empty, no '=', <=254 bytes)\n");
            return env_cmd_fail();
        }
        const char* e = kshell_env::find_entry(g_session_env, key, klen);
        if (e == nullptr) {
            out.print(klog::level::ERROR, "env: %s not set\n", key);
            return env_cmd_fail();
        }
        out.print(klog::level::INFO, "%s\n", e);
        return KURD_t{};
    }
    out.print(klog::level::ERROR, "usage: env [KEY]\n");
    return env_cmd_fail();
}

/* setenv KEY=VALUE：新增或替换；满/超长/格式非法拒绝。 */
KURD_t cmd_setenv(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR, "usage: setenv <KEY=VALUE>\n");
        return env_cmd_fail();
    }
    const token_t& tk = line->tokens[1];
    if (tk.len >= kshell_env::MAX_ENTRY_BYTES) {
        out.print(klog::level::ERROR,
                  "setenv: entry too long (max 255 chars + NUL)\n");
        return env_cmd_fail();
    }
    char entry[kshell_env::MAX_ENTRY_BYTES];
    size_t len = 0;
    if (!copy_token(tk, entry, sizeof(entry), &len)) {
        out.print(klog::level::ERROR, "setenv: invalid token\n");
        return env_cmd_fail();
    }

    const kshell_env::op_result r =
        kshell_env::set_entry(g_session_env, entry, len);
    switch (r) {
    case kshell_env::op_result::ok:
        return KURD_t{};
    case kshell_env::op_result::too_long:
        out.print(klog::level::ERROR,
                  "setenv: entry too long (max 255 chars + NUL)\n");
        break;
    case kshell_env::op_result::full:
        out.print(klog::level::ERROR,
                  "setenv: environment table full (%u entries)\n",
                  static_cast<unsigned>(kshell_env::MAX_ENTRIES));
        break;
    case kshell_env::op_result::invalid_format:
    default:
        out.print(klog::level::ERROR,
                  "setenv: expected KEY=VALUE with non-empty KEY\n");
        break;
    }
    return env_cmd_fail();
}

/* unsetenv KEY：按精确 key 删除；不存在报错。 */
KURD_t cmd_unsetenv(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR, "usage: unsetenv <KEY>\n");
        return env_cmd_fail();
    }
    char key[kshell_env::MAX_ENTRY_BYTES];
    size_t klen = 0;
    if (!copy_token(line->tokens[1], key, sizeof(key), &klen) ||
        !kshell_env::valid_key(key, klen)) {
        out.print(klog::level::ERROR,
                  "unsetenv: invalid KEY (non-empty, no '=', <=254 bytes)\n");
        return env_cmd_fail();
    }
    const kshell_env::op_result r =
        kshell_env::unset_entry(g_session_env, key, klen);
    if (r == kshell_env::op_result::not_found) {
        out.print(klog::level::ERROR, "unsetenv: %s not found\n", key);
        return env_cmd_fail();
    }
    if (r != kshell_env::op_result::ok) {
        out.print(klog::level::ERROR, "unsetenv: invalid key\n");
        return env_cmd_fail();
    }
    return KURD_t{};
}

const kshell_v2_cmd_t g_env_v2_command_table[] = {
    {"env", "Show kshell session environment: env [KEY]",
     cmd_env, command_risk_level_t::SAFE, false},
    {"setenv", "Set kshell session env entry: setenv <KEY=VALUE>",
     cmd_setenv, command_risk_level_t::SAFE, false},
    {"unsetenv", "Remove kshell session env entry: unsetenv <KEY>",
     cmd_unsetenv, command_risk_level_t::SAFE, false},
};

constexpr size_t ENV_V2_CMD_COUNT =
    sizeof(g_env_v2_command_table) / sizeof(g_env_v2_command_table[0]);

}  // namespace

void register_env_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_env_v2_command_table, ENV_V2_CMD_COUNT);
}
