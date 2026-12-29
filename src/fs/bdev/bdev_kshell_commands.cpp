/* fs/bdev/bdev_kshell_commands.cpp — kshell `bdevstat` 只读观测命令（S4）
 *
 * 读取 bdev_get_stats() 快照，按键值行打印（稳定格式便于脚本抓取）：
 *   bdevstat registered_devices=<n>
 *   bdevstat dirty_chunks=<n>
 *   bdevstat load_requests=<n>
 *   ...
 * `bdevstat reset` 调 bdev_stats_reset()（只清操作计数，不清设备表/minor）。
 */
#include "abi/base_types.h"
#include <cerrno>
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "shell/kshell_cwd.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "user/uproc.h"
#include "fs/bdev/bdev.h"
#include "ummu/swap.hpp"
#include "ummu/kswapd.h"
#include "vfs/kshell_view.h"
#include "vfs/open.h"
#include "vfs/view.h"

namespace {

bool tok_is(const token_t& t, const char* s)
{
    const size_t n = static_cast<size_t>(strlen_in_kernel(s));
    return t.len == n && strcmp_in_kernel(t.str, s, static_cast<u32>(n)) == 0;
}

bool copy_token_path(const token_t& tk, char* dst, size_t cap)
{
    if (tk.str == nullptr || dst == nullptr || cap == 0) return false;
    if (tk.len == 0 || tk.len >= cap) return false;
    for (size_t i = 0; i < tk.len; ++i) dst[i] = tk.str[i];
    dst[tk.len] = '\0';
    return true;
}

void print_one(exec_log_slice& out, const char* key, u64 v)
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


/* ── swapon / swapstat（0.2.3 阶段 4 最小运行期入口，research R7.5）──
 * swapon 走 VFS vfs_swapon：路径解析 → S_IFBLK 重定向到共享 bdev inode →
 * inode_ops::swapon 做 Linux swap 防呆 → swap_storage_t::swapon 登记
 * gendisk 区间与 global_swap_storages；失败返回负 errno（handler 契约）。
 * swapstat 只读 global 快照，无 active storage 打印 active=0。 */
int cmd_swapon(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: swapon <path>\n");
        return -EINVAL;
    }
    char path[VFS_PATH_MAX];
    if (!copy_token_path(line->tokens[1], path, sizeof(path))) {
        out.print(klog::level::ERROR,
                  "[ERROR] swapon: invalid or too long path\n");
        return -EINVAL;
    }
    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr) {
        out.print(klog::level::ERROR, "swapon: no kshell view\n");
        return -ENOENT;
    }
    const path_t* base = kshell_cwd::borrow();
    const int rc = vfs_swapon(view, {base, path}, 0);
    if (rc != 0) {
        out.print(klog::level::ERROR, "swapon: %s: %s\n", path,
                  uproc::errno_name(-rc));
        return rc;
    }
    /* 阶段 7：启用 swap 后惰性拉起 kswapd（无 swap/无压力时默认 boot 不建
     * 该线程，避免扰动基线启动）；失败只报错不撤销已启用的 storage。 */
    const int krc = kswapd_start();
    if (krc < 0) {
        out.print(klog::level::ERROR,
                  "swapon: %s: enabled but kswapd start failed rc=%d\n",
                  path, krc);
    }
    out.print(klog::level::INFO, "swapon: %s: enabled\n", path);
    return 0;
}

/* 0.2.3 swapoff：走 VFS vfs_swapoff（flags=0）→ 路径解析 → S_IFBLK 重定向到
 * 共享 bdev inode → inode_ops::swapoff 全量换入/停用/释放 storage。
 * 成功输出 "swapoff: <path>: disabled"；失败输出 errno_name 并透传负 errno。
 * 不停止 kswapd（惰性线程无压力时不再唤醒）。 */
int cmd_swapoff(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: swapoff <path>\n");
        return -EINVAL;
    }
    char path[VFS_PATH_MAX];
    if (!copy_token_path(line->tokens[1], path, sizeof(path))) {
        out.print(klog::level::ERROR,
                  "[ERROR] swapoff: invalid or too long path\n");
        return -EINVAL;
    }
    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr) {
        out.print(klog::level::ERROR, "swapoff: no kshell view\n");
        return -ENOENT;
    }
    const path_t* base = kshell_cwd::borrow();
    const int rc = vfs_swapoff(view, {base, path}, 0);
    if (rc != 0) {
        out.print(klog::level::ERROR, "swapoff: %s: %s\n", path,
                  uproc::errno_name(-rc));
        return rc;
    }
    out.print(klog::level::INFO, "swapoff: %s: disabled\n", path);
    return 0;
}

/* 阶段 7：只读对账检查（slot bitmap/free_slots/in_storage_chunks/inflight/
 * io pool + vm_stat SwapTotal/SwapFree/pswpin/pswpout）。SAFE，无参数。 */
int cmd_swapcheck(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "[ERROR] Usage: swapcheck\n");
        return -EINVAL;
    }
    swap_reconcile_result r{};
    const int rc = swap_global_reconcile(&r);
    out.print(klog::level::INFO,
              "swapcheck ok=%u active_storages=%u total_slots=%llu "
              "usable_slots=%llu free_slots_sum=%llu bcb_free_slots_sum=%llu "
              "swapped_chunks=%llu inflight=%llu io_pool_used=%llu "
              "vm_swap_total=%llu vm_swap_free=%llu vm_pswpin=%llu "
              "vm_pswpout=%llu bcb_valid=%u slots_ok=%u counters_ok=%u\n",
              (unsigned)(r.ok ? 1u : 0u), (unsigned)r.active_storages,
              (unsigned long long)r.total_slots,
              (unsigned long long)r.usable_slots,
              (unsigned long long)r.free_slots_sum,
              (unsigned long long)r.bcb_free_slots_sum,
              (unsigned long long)r.swapped_chunks_sum,
              (unsigned long long)r.inflight_sum,
              (unsigned long long)r.io_pool_used_sum,
              (unsigned long long)r.vm_swap_total_pages,
              (unsigned long long)r.vm_swap_free_pages,
              (unsigned long long)r.vm_pswpin_pages,
              (unsigned long long)r.vm_pswpout_pages,
              (unsigned)(r.bcb_valid ? 1u : 0u),
              (unsigned)(r.slots_ok ? 1u : 0u),
              (unsigned)(r.counters_ok ? 1u : 0u));
    return rc;
}

int cmd_swapstat(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "[ERROR] Usage: swapstat\n");
        return -EINVAL;
    }
    swap_storage_status_t st[SWAP_MAX_STORAGES];
    u32 n = 0;
    const int rc = swap_global_status_snapshot(st, SWAP_MAX_STORAGES, &n);
    if (rc != 0) {
        out.print(klog::level::ERROR, "swapstat: snapshot failed rc=%d\n", rc);
        return rc;
    }
    if (n == 0) {
        out.print(klog::level::INFO, "active=0\n");
        return 0;
    }
    for (u32 i = 0; i < n; ++i) {
        out.print(klog::level::INFO,
                  "area_id=%u active=1 total_slots=%llu free_slots=%llu "
                  "swapped_chunks=%llu swap_in_pages=%llu swap_out_pages=%llu\n",
                  (unsigned)st[i].area_id,
                  (unsigned long long)st[i].total_slots,
                  (unsigned long long)st[i].free_slots,
                  (unsigned long long)st[i].swapped_chunks,
                  (unsigned long long)st[i].swap_in_pages,
                  (unsigned long long)st[i].swap_out_pages);
    }
    return 0;
}


const kshell_v2_cmd_t g_bdevstat_v2_command_table[] = {
    {"bdevstat", "Read-only bdev counters <bdevstat [reset]>",
        cmd_bdevstat, command_risk_level_t::SAFE, false},
    {"swapon", "Enable Linux swap partition at VFS path <swapon <path>>",
        cmd_swapon, command_risk_level_t::WARNING, false},
    {"swapoff", "Disable Linux swap partition at VFS path <swapoff <path>>",
        cmd_swapoff, command_risk_level_t::WARNING, false},
    {"swapstat", "Read-only swap storage status <swapstat>",
        cmd_swapstat, command_risk_level_t::SAFE, false},
    {"swapcheck", "Read-only swap/storage/vm_stat reconcile check <swapcheck>",
        cmd_swapcheck, command_risk_level_t::SAFE, false},
};

} // namespace

void register_bdev_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_bdevstat_v2_command_table,
        sizeof(g_bdevstat_v2_command_table) /
            sizeof(g_bdevstat_v2_command_table[0]));
}
