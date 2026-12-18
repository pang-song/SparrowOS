#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * shell/kshell_cwd.h — kshell 会话级工作目录（draft，见
 *   Docs/SparrowOS_user_call/kshell_vfs_commands_draft.md §4）
 *
 * 会话状态 = 一个真实 path_t（mnt + dentry，各持一份引用），初值 view 根 `/`。
 * 与 process::cwd 同构（K1）：rename 后仍钉住原目录对象，语义与用户态一致。
 *
 * 并发（K2）：kshell 引擎单线程执行命令，g_cwd 只在该线程读写，不加新锁；
 * path_get/path_put 内部走已有 mount/dcache 锁，不引入新锁序。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/path.h"

namespace kshell_cwd {

/* 缓冲区口径：VFS_PATH_MAX(4096) + 结尾 NUL = 4097。 */
inline constexpr uint64_t BUF_MAX = 4096 + 1;

/* 会话初始化：在 vfs_kshell_view_init() 成功之后调用一次；
 * 初始 cwd = view 根 `/`（path_get 持引用）。view 根不可用时保持 invalid，
 * 所有依赖 cwd 的命令返回明确错误，不 panic。幂等（重复调用先 path_put 旧值）。 */
void session_init();

/* 借用当前 cwd 指针（单会话线程；下次 cd/初始化前有效）。
 * 未初始化返回 nullptr。不调用 path_get。 */
const path_t* borrow();

/* 等价 chdir：base = 当前 cwd；path 可为相对/绝对；必须是目录；
 * 成功替换 g_cwd（旧引用 path_put）；失败保持旧 cwd 不变。返回 0 / -errno。 */
int chdir(const char* path);

/* 等价 getcwd：把当前 cwd 写成 NUL 结尾绝对路径。返回 0 / -errno。 */
int get(char* buf, uint64_t size, uint64_t* out_len);

/* 会话收尾/测试复位用（正常 kshell 永不销毁）；幂等。 */
void reset();

}  // namespace kshell_cwd
