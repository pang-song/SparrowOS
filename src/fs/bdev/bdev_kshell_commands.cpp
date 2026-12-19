/* fs/bdev/bdev_kshell_commands.cpp — kshell `bdevstat` 只读观测命令（S4）
 *
 * 读取 bdev_get_stats() 快照，按键值行打印（稳定格式便于脚本抓取）：
 *   bdevstat registered_devices=<n>
 *   bdevstat dirty_chunks=<n>
 *   bdevstat load_requests=<n>
 *   ...
 * `bdevstat reset` 调 bdev_stats_reset()（只清操作计数，不清设备表/minor）。
 */
#include <cerrno>
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "fs/bdev/bdev.h"

namespace {

bool tok_is(const token_t& t, const char* s)
{
    const size_t n = static_cast<size_t>(strlen_in_kernel(s));
    return t.len == n && strcmp_in_kernel(t.str, s, static_cast<uint32_t>(n)) == 0;
}

void print_one(exec_log_slice& out, const char* key, uint64_t v)
{
    out.print(klog::level::INFO, "bdevstat %s=%llu\n", key,
              static_cast<unsigned long long>(v));
}

void bdevstat_print(exec_log_slice& out)
{
    bdev_stats_t st{};
    bdev_get_stats(&st);
    print_one(out, "registered_devices", st.registered_devices);
    print_one(out, "dirty_chunks", st.dirty_chunks);
    print_one(out, "load_requests", st.load_requests);
    print_one(out, "cache_hits", st.cache_hits);
    print_one(out, "cache_misses", st.cache_misses);
    print_one(out, "readpage_requests", st.readpage_requests);
    print_one(out, "readpage_failures", st.readpage_failures);
    print_one(out, "writeback_attempts", st.writeback_attempts);
    print_one(out, "writeback_pages", st.writeback_pages);
    print_one(out, "writeback_bytes", st.writeback_bytes);
    print_one(out, "writeback_failures", st.writeback_failures);
    print_one(out, "fsync_calls", st.fsync_calls);
    print_one(out, "release_calls", st.release_calls);
    print_one(out, "msync_calls", st.msync_calls);
    print_one(out, "evict_attempts", st.evict_attempts);
    print_one(out, "evict_failures", st.evict_failures);
}

int cmd_bdevstat(const line_t* line, exec_log_slice& out)
{
    if (line->token_count >= 2) {
        if (tok_is(line->tokens[1], "reset")) {
            bdev_stats_reset();
            out.print(klog::level::INFO, "bdevstat reset=ok\n");
            return 0;
        }
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: bdevstat [reset]\n");
        return 0;
    }
    bdevstat_print(out);
    return 0;
}

KSH_V2_INT_HANDLER(cmd_bdevstat_legacy, cmd_bdevstat)

const kshell_v2_cmd_t g_bdevstat_v2_command_table[] = {
    {"bdevstat", "Read-only bdev counters <bdevstat [reset]>",
        cmd_bdevstat_legacy, command_risk_level_t::SAFE, false},
};

} // namespace

void register_bdev_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_bdevstat_v2_command_table,
        sizeof(g_bdevstat_v2_command_table) /
            sizeof(g_bdevstat_v2_command_table[0]));
}
