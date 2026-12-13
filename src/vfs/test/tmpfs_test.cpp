// ════════════════════════════════════════════════════════════════
// tmpfs_test.cpp —— `tmpfs_test` kshell 命令（VFS/tmpfs 隔离测试夹具）
//
// 【定位】测试夹具，不是生产 fd 表，也不是 VFS 契约。
//   · 它自己持有一个私有 vfs_view_t，在私有 view 里把 tmpfs 挂成自己的 `/`，
//     用预分配的 file_t*[256] 当下标即 fd 的测试表；
//   · 不碰 kshell 的根视图，不依赖进程 fd 表，不暴露给用户程序。
//   详见 Docs/SparrowOS_user_call/tmpfs_test_cmd_draft.md。
//
// 【0.2.0 只做内核层】syscall 接线与用户态 `vfstest` 推到 0.2.0.1 / 0.2.1，
//   本命令只证明 VFS + file_ops + tmpfs 后端 + view 隔离的机制正确性。
//
// 【当前状态 = M0-3 空壳】
//   只注册命令名与 help 文本；除 `help`（及无参数）外的任何子命令都输出
//   `TMPFS_TEST_HARNESS_ERR not-implemented`。真实子命令（mount/reset/status/
//   fds/leakcheck 与 open/close/read/write/lseek/fstat）在 M2 实现。
//
// 【输出纪律（tmpfs_test_cmd_draft.md §5.6）】
//   marker 是 SPDB runner 的唯一接口，单行纯 ASCII：
//     TMPFS_TEST_OK / _FD <n> / _VAL <n> / _DATA <hex> / _DIRENT ... /
//     TMPFS_TEST_STAT <key=value ...> / TMPFS_TEST_ERR <errno>  → 退出码 0
//     TMPFS_TEST_HARNESS_ERR <code> <msg>                      → 非 0
//   本空壳阶段故意让 not-implemented 走 marker 文本 + `KURD_t{}` 成功：
//   这是**夹具未实现**而不是 kshell 命令失败，若返回失败会把 kshell 的
//   failed= 统计污染成噪声，也让脚本前端把「还没做」误判成「做坏了」。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"

namespace {

// token 与字面量比较：token 不保证 NUL 结尾（指向 raw_buffer 内片段），
// 故按长度 + 逐字节比，不引入字符串库。
bool token_is_literal(const token_t& t, const char* s)
{
    size_t n = 0;
    while (s[n] != '\0') ++n;
    if (t.str == nullptr || t.len != n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (t.str[i] != s[i]) return false;
    }
    return true;
}

void print_usage(exec_log_slice& out)
{
    out.print(klog::level::INFO,
              "usage: tmpfs_test <command> [args...]\n"
              "  mount / <max_pages> <max_inodes>   mount a private tmpfs root\n"
              "  reset | status | fds | leakcheck   harness state\n"
              "  open/close/read/write/lseek/fstat  file ops (0.2.0 M2)\n");
}

// ── tmpfs_test —— 夹具入口 ───────────────────────────────────
// 当前只认 `help`（或无参数 = 打印用法）；其余子命令一律 not-implemented。
KURD_t cmd_tmpfs_test(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        print_usage(out);
        return KURD_t{};
    }
    if (token_is_literal(line->tokens[1], "help")) {
        print_usage(out);
        return KURD_t{};
    }

    // M2 之前所有子命令都还没落地：用 marker 文本报告，交给 runner 判定。
    out.print(klog::level::INFO, "TMPFS_TEST_HARNESS_ERR not-implemented\n");
    return KURD_t{};
}

} // namespace

// ── 注册 ──────────────────────────────────────────────────────
static const kshell_v2_cmd_t g_vfs_v2_command_table[] = {
    {"tmpfs_test", "VFS tmpfs isolated test harness",
        cmd_tmpfs_test, command_risk_level_t::SAFE, false},
};

static constexpr size_t VFS_V2_CMD_COUNT =
    sizeof(g_vfs_v2_command_table) / sizeof(g_vfs_v2_command_table[0]);

void register_vfs_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_vfs_v2_command_table, VFS_V2_CMD_COUNT);
}
