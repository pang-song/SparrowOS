// ════════════════════════════════════════════════════════════════
// kshell_cwd.cpp — kshell 会话级工作目录（跳 A）
//
// 契约：Docs/SparrowOS_user_call/kshell_vfs_commands_draft.md §4。
//   · 会话 cwd 用真实 path_t（K1），初值 = kshell view 根 `/`；
//   · 单线程会话状态，不加锁（K2）；path_get/path_put 走既有锁；
//   · chdir：vfs_chdir 全程锁外解析，成功后换出旧 path 再 path_put（§4.3）。
//
// 全局状态是纯 POD（path_t 两指针）静态零初始化，无 C++ 全局构造函数。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include <cerrno>
#include "shell/kshell_cwd.h"

#include "abi/usercall_abi.h"   // EINVAL / ENOENT
#include "vfs/cwd.h"            // vfs_chdir / vfs_path_to_string
#include "vfs/kshell_view.h"    // vfs_kshell_view_borrow
#include "vfs/view.h"           // vfs_view_t（->root）
#include "vfs/mount.h"          // vfsmount_t（->mnt_root）

namespace {

path_t g_cwd = {nullptr, nullptr};

inline int cwd_err(i64 code) { return -static_cast<int>(code); }

}  // namespace

namespace kshell_cwd {

void session_init()
{
    /* 幂等：重复调用先把旧引用还回去（空 path 的 path_put 是空操作）。 */
    path_put(g_cwd);

    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr || view->root->mnt_root == nullptr) {
        /* view 根不可用：保持 invalid，命令侧按「无会话 cwd」报错，不 panic。 */
        return;
    }

    g_cwd.mnt    = view->root;
    g_cwd.dentry = view->root->mnt_root;
    path_get(g_cwd);
}

const path_t* borrow()
{
    if (g_cwd.mnt == nullptr || g_cwd.dentry == nullptr) return nullptr;
    return &g_cwd;
}

int chdir(const char* path)
{
    if (path == nullptr) return cwd_err(EINVAL);

    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr) return cwd_err(ENOENT);
    if (g_cwd.mnt == nullptr || g_cwd.dentry == nullptr) return cwd_err(ENOENT);

    /* 锁外解析：base = 当前会话 cwd；成功时 newcwd 自带引用。 */
    path_t newcwd{};
    const int rc = vfs_chdir(view, &g_cwd, path, &newcwd);
    if (rc != 0) {
        /* vfs_chdir 失败时已把 newcwd 清空；旧 g_cwd 原样保留。 */
        return rc;
    }

    /* 先换出旧的，再在锁外 path_put，避免任何嵌套新锁序（§4.3）。 */
    path_t old = g_cwd;
    g_cwd = newcwd;
    path_put(old);
    return 0;
}

int get(char* buf, u64 size, u64* out_len)
{
    if (out_len != nullptr) *out_len = 0;

    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr) return cwd_err(ENOENT);
    if (g_cwd.mnt == nullptr || g_cwd.dentry == nullptr) return cwd_err(ENOENT);

    vfs_path_buf b{buf, size, 0};
    const int rc = vfs_path_to_string(view, g_cwd, &b);
    if (out_len != nullptr) *out_len = b.len;
    return rc;
}

void reset()
{
    path_put(g_cwd);
}

}  // namespace kshell_cwd
