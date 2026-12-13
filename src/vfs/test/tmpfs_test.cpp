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
// 【本包 = M2-4b + M2-5：持久上下文 + 私有 view + 管理命令 + 文件/目录命令】
//   M2-4b：mount / umount / reset / status / fds / leakcheck / help。
//   M2-5：open / close / read / readhex / write / writehex / lseek / fstat /
//          fsync / mkdir / rmdir / unlink / truncate。
//   M4-4：rename / link。
//   M5-1：symlink / readlink。
//   M5-2：getdents（DIRENT marker）。
//   M5-3：chdir / getcwd（cwd 替换 + 路径 hex 输出）。
//
// 【上下文生命周期（tmpfs_test_cmd_draft.md §3.1 / §4.1 / §7）】
//   · `g_tmpfs_test_ctx` 是命名空间作用域的 POD，零初始化、无全局构造函数
//     （宪法 §3.4）；kshell 串行执行，上下文跨多次 `tmpfs_test ...` 持久；
//   · 私有 view 与上下文同生共死：`mount <path>` 首次建 view，`reset`
//     关 fd → 放 cwd → 先卸子挂载再卸根 → `vfs_view_put` → 清零 ctx；
//   · `/` 不自动挂载（§3.1）：第一条命令必须 `mount / <max_pages> <max_inodes>`。
//
// 【输出纪律（tmpfs_test_cmd_draft.md §5.6）】
//   marker 是 SPDB / SCRIPT runner 的唯一接口，单行纯 ASCII：
//     TMPFS_TEST_OK / _STATUS ... / _FDS <n> / _FD_INFO ... / _LEAK ...  → 退出码 0
//     TMPFS_TEST_ERR <正数 errno>           预期内的 VFS 错误 → 退出码 0
//     TMPFS_TEST_HARNESS_ERR <code> [n]     命令/夹具本身失败 → 返回失败 KURD
//   预期错误（EBUSY/ENOENT/...）不污染 kshell 的 failed= 统计；
//   只有参数写错、view 建不出来、reset 卸不干净才返回失败。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"

#include "vfs/vfs.h"
#include "vfs/namespace.h"
#include "vfs/readdir.h"
#include "vfs/cwd.h"
#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"   /* tmpfs_sb_info（leakcheck 读 nr_pages） */
#include "abi/usercall_abi.h"   /* ENOMEM_V（与 VFS 内部同一个 errno 口径） */

namespace {

// ── 测试 fd 表上限（实验值，见 tmpfs_test_cmd_draft.md §4.3）──────────
inline constexpr uint32_t TMPFS_TEST_MAX_FDS = 256;

// 路径缓冲：kshell 单行上限 4096，路径不会比整行更长。
inline constexpr uint32_t TMPFS_TEST_PATH_MAX = 4096;

// harness 失败时写进 KURD 的 in_module_location，仅用于区分出口。
inline constexpr uint8_t LOC_ENTRY  = 1;
inline constexpr uint8_t LOC_MOUNT  = 2;
inline constexpr uint8_t LOC_UMOUNT = 3;
inline constexpr uint8_t LOC_RESET  = 4;
inline constexpr uint8_t LOC_FILE   = 5;   /* 文件/目录命令（M2-5） */

// ── 持久测试上下文（POD，零初始化；不放全局构造函数）──────────────
// 字段与 tmpfs_test_cmd_draft.md §4.1 对齐（本包不需要 root_mnt / cmd_seq：
// 根挂载就是 view->root，命令序号尚未被任何消费者使用，故不引入）。
struct tmpfs_test_ctx {
    vfs_view_t* view;          // 私有 view；nullptr = 未初始化
    path_t      cwd;           // 根 path（持引用）；mount / 时设为根
    file_t*     files[TMPFS_TEST_MAX_FDS]; // 测试 fd 表；下标即 fd；null = 空槽
    uint32_t    nr_open;       // 已占用槽数
    bool        initialized;   // 根是否已显式 mount
    // 泄漏判据基线：最近一次显式 mount **之前**的全局计数快照。
    // kshell_view 的根 inode/dentry 常驻全局 dcache/inode_hash，必须从
    // tmpfs_test 的泄漏判据里扣掉；reset 后仍保留基线，供 post-reset leakcheck。
    // pages 基线是「根 sb 挂载完成时的 nr_pages」（通常 0），见 cmd_mount。
    uint32_t    leak_base_dcache;
    uint32_t    leak_base_inodes;
    uint32_t    leak_base_pages;
    bool        leak_base_valid;
};

static tmpfs_test_ctx g_tmpfs_test_ctx{};   // POD 零初始化，不用全局构造函数

// ── token 工具（token 不保证 NUL 结尾，全部按长度处理）────────────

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

// 把 token 拷成 NUL 结尾的内核字符串（VFS 入口需要 '\0'）。
// 空 token / 超长 → false（路径最长 TMPFS_TEST_PATH_MAX - 1）。
bool token_to_cstr(const token_t& t, char* buf, size_t cap)
{
    if (t.str == nullptr || t.len == 0 || t.len >= cap) return false;
    for (size_t i = 0; i < t.len; ++i) buf[i] = t.str[i];
    buf[t.len] = '\0';
    return true;
}

// 数字参数：十进制 / 0x 十六进制（分词阶段已判定类型）。
// 负号（num_value < 0）与串型 token 一律拒绝——负数转 uint64 会变成天文数字，
// 那属于「溢出」而不是合法输入。
bool token_to_u64(const token_t& t, uint64_t* out)
{
    if (out == nullptr) return false;
    if (t.type != TOKEN_TYPE_NUM_DEC && t.type != TOKEN_TYPE_NUM_HEX) return false;
    if (t.num_value < 0) return false;
    return token_to_uint64(t, out);
}

bool path_is_root(const char* path)
{
    return path != nullptr && path[0] == '/' && path[1] == '\0';
}

// 带符号数字参数（lseek 的 off 允许负值）；只认十进制 / 0x 十六进制。
bool token_to_i64(const token_t& t, int64_t* out)
{
    if (out == nullptr) return false;
    if (t.type != TOKEN_TYPE_NUM_DEC && t.type != TOKEN_TYPE_NUM_HEX) return false;
    *out = t.num_value;
    return true;
}

// mode：八进制。`0755` 与 `755` 都接受（词法层会把 `0755` 当十进制 755，
// 所以这里按**原始字节**重新解析，不信 num_value）。
// 只收八进制数字（拒绝 8/9），长度 ≤ 7（避免 uint32 溢出）。
bool token_to_mode(const token_t& t, uint32_t* out)
{
    if (t.str == nullptr || t.len == 0 || t.len > 7) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < t.len; ++i) {
        const char c = t.str[i];
        if (c < '0' || c > '7') return false;
        v = (v << 3) | static_cast<uint32_t>(c - '0');
    }
    *out = v;
    return true;
}

// fd 参数必须是十进制 uint32 且落在 [0, TMPFS_TEST_MAX_FDS)。
bool token_to_fd(const token_t& t, uint32_t* out)
{
    if (out == nullptr) return false;
    if (t.type != TOKEN_TYPE_NUM_DEC || t.num_value < 0) return false;
    const uint64_t v = static_cast<uint64_t>(t.num_value);
    if (v >= TMPFS_TEST_MAX_FDS) return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 预期内的 syscall 错误：打正数 errno，返回成功（让 runner 继续负向测试）。
void print_errno(exec_log_slice& out, int64_t neg_errno)
{
    out.print(klog::level::INFO, "TMPFS_TEST_ERR %d\n",
              static_cast<int>(-neg_errno));
}

// 取 fd 槽；参数非法 / 槽空统一按 EBADF（不是 harness 错误）。
file_t* fd_slot(exec_log_slice& out, const token_t& t, uint32_t* fd_out)
{
    uint32_t fd = 0;
    if (!token_to_fd(t, &fd) || g_tmpfs_test_ctx.files[fd] == nullptr) {
        out.print(klog::level::INFO, "TMPFS_TEST_ERR %d\n",
                  static_cast<int>(EBADF_V));
        return nullptr;
    }
    *fd_out = fd;
    return g_tmpfs_test_ctx.files[fd];
}

// ── KURD 出口 ─────────────────────────────────────────────────

// harness 失败：命令没跑起来 / 参数错 / 内部错误。返回失败 KURD 会让 kshell
// 把它计入 commands_failed（这正是 HARNESS_ERR 该有的可见度）。
KURD_t kurd_harness_fail(uint8_t loc)
{
    return KURD_t(result_code::FAIL, OS_INVALID_PARAMETER, module_code::VFS,
                  loc, 0, level_code::ERROR, err_domain::FILE_SYSTEM);
}

KURD_t harness_err(exec_log_slice& out, const char* code, uint8_t loc)
{
    out.print(klog::level::INFO, "TMPFS_TEST_HARNESS_ERR %s\n", code);
    return kurd_harness_fail(loc);
}

// 后续 M2-5 的路径类命令统一走这个守卫：私有 view 或根挂载缺席 → no-root。
bool require_root(exec_log_slice& out)
{
    vfs_view_t* view = g_tmpfs_test_ctx.view;
    if (view != nullptr && view->root != nullptr) return true;
    out.print(klog::level::INFO, "TMPFS_TEST_HARNESS_ERR no-root\n");
    return false;
}

// ── status 的 cwd 字节数 ──────────────────────────────────────
// 从 cwd dentry 沿 d_parent 回溯到根（根 dentry 的 d_parent 为 null）。
// 这是**调试字段**，不做跨挂载拼接（M5 的 getcwd 才负责 mnt_mountpoint）；
// 目录内路径 = Σ(name_len + 1)，根自身 = 1（"/"）。
uint32_t cwd_path_bytes()
{
    dentry_t* d = g_tmpfs_test_ctx.cwd.dentry;
    if (d == nullptr) return 0;

    uint32_t bytes = 0;
    uint32_t comps = 0;
    while (d->d_parent != nullptr) {
        bytes += static_cast<uint32_t>(d->d_name_len) + 1u;
        ++comps;
        if (bytes >= TMPFS_TEST_PATH_MAX) return TMPFS_TEST_PATH_MAX;
        d = d->d_parent;
    }
    return comps == 0 ? 1u : bytes;
}

void print_usage(exec_log_slice& out)
{
    out.print(klog::level::INFO,
              "usage: tmpfs_test <command> [args...]\n"
              "  mount <path> <max_pages> <max_inodes>   mount tmpfs (first: mount / ...)\n"
              "  umount <path>                           unmount the mount owning <path>\n"
              "  reset                                   close test fds + unmount + drop view\n"
              "  status                                  print harness state\n"
              "  fds                                     list non-empty test fd slots\n"
              "  leakcheck                               dcache / inode / page / nr_open counters\n"
              "  open <path> <flags> [mode]              open; prints TMPFS_TEST_FD <fd>\n"
              "  close <fd>                              close fd\n"
              "  read <fd> <len> / readhex <fd> <len>    read and print hex data\n"
              "  write <fd> <text>                       write literal token bytes\n"
              "  writehex <fd> <hex>                     write decoded hex bytes\n"
              "  lseek <fd> <off> <whence>               seek; prints new offset\n"
              "  fstat <fd>                              print stat fields\n"
              "  fsync <fd>                              flush (tmpfs: no-op)\n"
              "  ioctl <fd>                              ioctl probe (tmpfs: ENOTTY)\n"
              "  mkdir <path> <mode>                     mkdir (mode octal)\n"
              "  mknod <path> <mode> <rdev>              create REG/CHR/BLK node (mode octal)\n"
              "  rmdir <path> / unlink <path>            remove dir / file\n"
              "  rename <old> <new> [flags]              rename / move (flags 0|1)\n"
              "  link <old> <new>                        hard link (non-dir source)\n"
              "  symlink <target> <linkpath>             create symbolic link\n"
              "  readlink <path>                         read link target hex (no follow)\n"
              "  getdents <fd> [count]                   read dir entries (default 4096)\n"
              "  chdir <path>                            change cwd (must be a directory)\n"
              "  getcwd [size]                           print cwd path hex (no NUL)\n"
              "  truncate <path> <size>                  truncate REG by path\n"
              "  fallocate <path> <mode> <off> <len>     preallocate / punch hole (M6-1)\n"
              "  statfs [path]                          print statfs (default /)\n"
              "  prune [nr]                             reclaim unused dentries (all if no nr)\n");
}

// ══════════════════════════════════════════════════════════════
// 子命令：mount
//   · view == nullptr 时先建私有 view；
//   · vfs_mount_tmpfs(view, path, opts, &mnt)；
//   · path == "/" 成功后 cwd = {view->root, view->root->mnt_root}；
//   · 预期错误（EBUSY/ENOENT/EINVAL/...）→ TMPFS_TEST_ERR + 成功返回；
//   · 内部错误（-ENOMEM）→ HARNESS_ERR + 失败返回。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_mount(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 5) {
        return harness_err(out, "bad-args", LOC_MOUNT);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_MOUNT);
    }

    uint64_t max_pages = 0;
    uint64_t max_inodes = 0;
    if (!token_to_u64(line->tokens[3], &max_pages) ||
        !token_to_u64(line->tokens[4], &max_inodes) ||
        max_pages == 0 || max_inodes == 0) {
        return harness_err(out, "bad-args", LOC_MOUNT);
    }

    /* 泄漏基线：必须在 mount（分配根 inode/dentry）之前取全局快照。
     * 这样 mount/unmount 自己的一进一出也必须回到基线，才允许 leakcheck 判 0。 */
    uint32_t base_dcache = 0;
    uint32_t base_inodes = 0;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);
        base_dcache = g_dcache.nr_entries;
    }
    {
        spinlock_interrupt_about_guard g(g_inode_hash.lock);
        base_inodes = g_inode_hash.nr_inodes;
    }

    if (g_tmpfs_test_ctx.view == nullptr) {
        vfs_view_t* view = vfs_view_create();
        if (view == nullptr) {
            return harness_err(out, "view-create", LOC_MOUNT);
        }
        g_tmpfs_test_ctx.view = view;
    }

    tmpfs_mount_opts_t opts{max_pages, max_inodes};
    vfsmount_t* mnt = nullptr;
    const int rc = vfs_mount_tmpfs(g_tmpfs_test_ctx.view, path, &opts, &mnt);
    if (rc != 0) {
        if (rc == -static_cast<int>(ENOMEM_V)) {
            return harness_err(out, "mount-enomem", LOC_MOUNT);
        }
        out.print(klog::level::INFO, "TMPFS_TEST_ERR %d\n", -rc);
        return KURD_t{};
    }

    if (path_is_root(path)) {
        // 根挂载：cwd 钉在根上（持 mnt + dentry 各一个引用）。
        // reset 必须先 path_put(cwd) 再卸载根，否则 mnt_count 让 umount 报 EBUSY。
        g_tmpfs_test_ctx.cwd.mnt    = g_tmpfs_test_ctx.view->root;
        g_tmpfs_test_ctx.cwd.dentry = g_tmpfs_test_ctx.view->root->mnt_root;
        path_get(g_tmpfs_test_ctx.cwd);
        g_tmpfs_test_ctx.initialized = true;

        /* 只有根挂载开启新会话时才刷新基线；子挂载不洗掉根会话的基线
         * （否则 reset 后根对象的释放会把 delta 压成 0，掩盖根泄漏）。
         * pages 基线取「根 sb 刚挂好时的 nr_pages」：正常是 0（根目录不占数据页），
         * 但读实值而不是写死 0，后端将来给根预置页时判据自动跟着走。 */
        uint32_t base_pages = 0;
        {
            superblock_t* sb = g_tmpfs_test_ctx.view->root->mnt_sb;
            spinlock_interrupt_about_guard g(sb->s_lock);
            base_pages = static_cast<uint32_t>(sb->s_fs_info->nr_pages);
        }
        g_tmpfs_test_ctx.leak_base_dcache = base_dcache;
        g_tmpfs_test_ctx.leak_base_inodes = base_inodes;
        g_tmpfs_test_ctx.leak_base_pages  = base_pages;
        g_tmpfs_test_ctx.leak_base_valid  = true;
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：umount
//   · 路径解析到 mount（跨已有子挂载后 p.mnt 即目标 mount）；
//   · 根挂载还有子挂载 / cwd 仍持引用时 vfs_umount 回 -EBUSY，原样上抛。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_umount(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_UMOUNT);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_UMOUNT);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_UMOUNT);
    }

    path_t p{nullptr, nullptr};
    const int walk_rc = vfs_path_walk(g_tmpfs_test_ctx.view, nullptr, path,
                                      VFS_WALK_DIRECTORY, &p);
    if (walk_rc != 0) {
        out.print(klog::level::INFO, "TMPFS_TEST_ERR %d\n", -walk_rc);
        return KURD_t{};
    }

    // path_put 只减 mnt_count / dput；mount 的生命期归 vfs_umount，
    // 所以先记下裸指针、放掉临时 path，再卸载（避免自己把 mnt_count 留在 2）。
    vfsmount_t* target = p.mnt;
    path_put(p);

    const int rc = vfs_umount(g_tmpfs_test_ctx.view, target);
    if (rc != 0) {
        out.print(klog::level::INFO, "TMPFS_TEST_ERR %d\n", -rc);
        return KURD_t{};
    }

    // 理论上根挂载因 cwd 引用不会卸成功；这里只做状态自洽兜底。
    if (g_tmpfs_test_ctx.view->root == nullptr) {
        g_tmpfs_test_ctx.initialized = false;
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：reset（顺序是硬约束，tmpfs_test_cmd_draft.md §7）
//   1) 遍历 files[0..255]：非空 → vfs_file_put，清槽；nr_open = 0；
//   2) path_put(cwd)   —— 必须在卸载根之前（cwd 持 mnt 引用会让根 EBUSY）；
//   3) view != nullptr：循环先卸所有子挂载（mnt_mountpoint != nullptr），
//      再卸根；任一次失败 → reset-umount <errno> + 保留 ctx（不强行释放）；
//   4) 全部成功 → vfs_view_put(view) → 清零 ctx。
//   reset 幂等：未初始化（连 view 都没有）直接 OK。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_reset(exec_log_slice& out)
{
    // 1) 测试 fd 表：先丢 file 引用，再谈卸挂载（否则打开文件钉着 inode）。
    for (uint32_t i = 0; i < TMPFS_TEST_MAX_FDS; ++i) {
        if (g_tmpfs_test_ctx.files[i] != nullptr) {
            vfs_file_put(g_tmpfs_test_ctx.files[i]);
            g_tmpfs_test_ctx.files[i] = nullptr;
        }
    }
    g_tmpfs_test_ctx.nr_open = 0;

    // 2) cwd：根 path 的 mnt 引用必须先放。
    path_put(g_tmpfs_test_ctx.cwd);

    // 3) 卸挂载：先子后根。
    vfs_view_t* view = g_tmpfs_test_ctx.view;
    if (view != nullptr) {
        // 子挂载数量有上界（view 内 mount 数），循环加一个保守上限防死循环。
        uint32_t guard = 0;
        for (;;) {
            vfsmount_t* child = nullptr;
            {
                spinlock_interrupt_about_guard g(view->lock);
                for (vfsmount_t& m : view->mounts) {
                    if (m.mnt_mountpoint != nullptr) { child = &m; break; }
                }
            }
            if (child == nullptr) break;

            const int rc = vfs_umount(view, child);
            if (rc != 0) {
                out.print(klog::level::INFO,
                          "TMPFS_TEST_HARNESS_ERR reset-umount %d\n", -rc);
                return kurd_harness_fail(LOC_RESET);
            }
            if (++guard > TMPFS_TEST_MAX_FDS) {
                return harness_err(out, "reset-umount-loop", LOC_RESET);
            }
        }

        vfsmount_t* root = view->root;
        if (root != nullptr) {
            const int rc = vfs_umount(view, root);
            if (rc != 0) {
                out.print(klog::level::INFO,
                          "TMPFS_TEST_HARNESS_ERR reset-umount %d\n", -rc);
                return kurd_harness_fail(LOC_RESET);
            }
        }

        // 全部 mount 已摘链（vfs_view_put 的前置条件），现在才允许销毁 view。
        vfs_view_put(view);
    }

    // 4) 清空上下文（保留泄漏基线：post-reset leakcheck 要用 mount 前的快照
    //    判「一进一出是否回到基线」，基线本身不能被 reset 洗掉）。
    //    POD 允许 __builtin_memset（宪法 §3.4.1）。
    const uint32_t base_dcache = g_tmpfs_test_ctx.leak_base_dcache;
    const uint32_t base_inodes = g_tmpfs_test_ctx.leak_base_inodes;
    const uint32_t base_pages  = g_tmpfs_test_ctx.leak_base_pages;
    const bool     base_valid  = g_tmpfs_test_ctx.leak_base_valid;
    __builtin_memset(&g_tmpfs_test_ctx, 0, sizeof g_tmpfs_test_ctx);
    g_tmpfs_test_ctx.leak_base_dcache = base_dcache;
    g_tmpfs_test_ctx.leak_base_inodes = base_inodes;
    g_tmpfs_test_ctx.leak_base_pages  = base_pages;
    g_tmpfs_test_ctx.leak_base_valid  = base_valid;

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：status（未初始化也成功：initialized=0）
// ══════════════════════════════════════════════════════════════
KURD_t cmd_status(const line_t* /*line*/, exec_log_slice& out)
{
    const uint32_t view_id =
        g_tmpfs_test_ctx.view != nullptr ? g_tmpfs_test_ctx.view->view_id : 0;
    out.print(klog::level::INFO,
              "TMPFS_TEST_STATUS initialized=%d view=%u nr_open=%u cwd=%u\n",
              g_tmpfs_test_ctx.initialized ? 1 : 0,
              view_id,
              g_tmpfs_test_ctx.nr_open,
              cwd_path_bytes());
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：fds（未初始化 → TMPFS_TEST_FDS 0 + OK）
// ══════════════════════════════════════════════════════════════
KURD_t cmd_fds(const line_t* /*line*/, exec_log_slice& out)
{
    if (g_tmpfs_test_ctx.view == nullptr) {
        out.print(klog::level::INFO, "TMPFS_TEST_FDS 0\n");
        out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_FDS %u\n", g_tmpfs_test_ctx.nr_open);
    for (uint32_t fd = 0; fd < TMPFS_TEST_MAX_FDS; ++fd) {
        file_t* f = g_tmpfs_test_ctx.files[fd];
        if (f == nullptr) continue;

        // f_pos 归 f_lock；单线程 harness 仍按锁口径取快照，打印放在锁外。
        uint64_t pos = 0;
        {
            spinlock_interrupt_about_guard g(f->f_lock);
            pos = f->f_pos;
        }
        const uint64_t ino = f->f_inode != nullptr ? f->f_inode->i_ino : 0;
        out.print(klog::level::INFO,
                  "TMPFS_TEST_FD_INFO %u %u %llu %u %llu\n",
                  fd,
                  static_cast<unsigned>(f->f_count),
                  static_cast<unsigned long long>(pos),
                  f->f_flags,
                  static_cast<unsigned long long>(ino));
    }
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：leakcheck（不要求已挂根：reset 后正是用全局计数判泄漏）
// ══════════════════════════════════════════════════════════════
KURD_t cmd_leakcheck(const line_t* /*line*/, exec_log_slice& out)
{
    uint32_t dcache_entries = 0;
    uint32_t inode_entries = 0;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);
        dcache_entries = g_dcache.nr_entries;
    }
    {
        spinlock_interrupt_about_guard g(g_inode_hash.lock);
        inode_entries = g_inode_hash.nr_inodes;
    }

    /* 页计数来自当前根 sb（chunk/页泄漏）；没挂根时按 0 计（reset 后正是这样）。 */
    uint32_t pages_current = 0;
    if (g_tmpfs_test_ctx.view != nullptr && g_tmpfs_test_ctx.view->root != nullptr) {
        superblock_t* sb = g_tmpfs_test_ctx.view->root->mnt_sb;
        spinlock_interrupt_about_guard g(sb->s_lock);
        pages_current = static_cast<uint32_t>(sb->s_fs_info->nr_pages);
    }

    /* 判据 = 相对「最近一次 mount 之前」的增量；kshell_view 的常驻根
     * inode/dentry 已在基线里扣掉。从未 mount 过则退回全局计数（构造性用法）。
     * 全局原值另打 TMPFS_TEST_GLOBAL，便于人工核对，不参与 expect_leak_zero。 */
    uint32_t dcache_delta = dcache_entries;
    uint32_t inode_delta  = inode_entries;
    uint32_t pages_delta  = pages_current;
    uint32_t base_dcache  = 0;
    uint32_t base_inodes  = 0;
    uint32_t base_pages   = 0;
    if (g_tmpfs_test_ctx.leak_base_valid) {
        base_dcache = g_tmpfs_test_ctx.leak_base_dcache;
        base_inodes = g_tmpfs_test_ctx.leak_base_inodes;
        base_pages  = g_tmpfs_test_ctx.leak_base_pages;
        dcache_delta = (dcache_entries >= base_dcache)
                           ? dcache_entries - base_dcache : 0;
        inode_delta  = (inode_entries >= base_inodes)
                           ? inode_entries - base_inodes : 0;
        pages_delta  = (pages_current >= base_pages)
                           ? pages_current - base_pages : 0;
    }

    out.print(klog::level::INFO,
              "TMPFS_TEST_LEAK dcache=%u inodes=%u nr_open=%u pages=%u\n",
              dcache_delta, inode_delta, g_tmpfs_test_ctx.nr_open, pages_delta);
    out.print(klog::level::INFO,
              "TMPFS_TEST_GLOBAL dcache=%u inodes=%u base_dcache=%u base_inodes=%u "
              "pages=%u base_pages=%u\n",
              dcache_entries, inode_entries, base_dcache, base_inodes,
              pages_current, base_pages);
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：open / close（M2-5）
//   · fd = files[] 的最小空槽（0..255）；槽满 → TMPFS_TEST_ERR EMFILE；
//   · 成功打 TMPFS_TEST_FD <fd>；预期 VFS 错误打 _ERR 后返回成功；
//   · 参数写错（flags/mode 解析失败）才是 harness 错误。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_open(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4 && line->token_count != 5) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    uint64_t flags64 = 0;
    if (!token_to_u64(line->tokens[3], &flags64) || flags64 > UINT32_MAX) {
        return harness_err(out, "bad-flags", LOC_FILE);
    }

    // mode 只在带 O_CREAT 时被 VFS 使用；缺省 0644（draft §5.3 的调用口径）。
    uint32_t mode = 0644;
    if (line->token_count == 5 && !token_to_mode(line->tokens[4], &mode)) {
        return harness_err(out, "bad-mode", LOC_FILE);
    }

    file_t* f = nullptr;
    const int rc = vfs_open(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd, path,
                            static_cast<uint32_t>(flags64), mode, &f);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    uint32_t fd = TMPFS_TEST_MAX_FDS;
    for (uint32_t i = 0; i < TMPFS_TEST_MAX_FDS; ++i) {
        if (g_tmpfs_test_ctx.files[i] == nullptr) { fd = i; break; }
    }
    if (fd == TMPFS_TEST_MAX_FDS) {
        vfs_file_put(f);
        out.print(klog::level::INFO, "TMPFS_TEST_ERR %d\n",
                  static_cast<int>(EMFILE_V));
        return KURD_t{};
    }

    g_tmpfs_test_ctx.files[fd] = f;
    ++g_tmpfs_test_ctx.nr_open;
    out.print(klog::level::INFO, "TMPFS_TEST_FD %u\n", fd);
    return KURD_t{};
}

KURD_t cmd_close(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    vfs_file_put(f);
    g_tmpfs_test_ctx.files[fd] = nullptr;
    if (g_tmpfs_test_ctx.nr_open > 0) --g_tmpfs_test_ctx.nr_open;

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：read / readhex（都输出 VAL + DATA hex；runner 只认 DATA）
//   len 上限 4096（超限是 harness bad-args，不是 syscall 错误）。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_read(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    uint64_t len = 0;
    if (!token_to_u64(line->tokens[3], &len) || len > 4096) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    if (len == 0) {
        out.print(klog::level::INFO, "TMPFS_TEST_VAL 0\n");
        out.print(klog::level::INFO, "TMPFS_TEST_DATA \n");
        return KURD_t{};
    }

    uint8_t* buf = new uint8_t[len];
    if (buf == nullptr) {
        return harness_err(out, "enomem", LOC_FILE);
    }

    const int64_t n = vfs_read(f, buf, len);
    if (n < 0) {
        delete[] buf;
        print_errno(out, n);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_VAL %llu\n",
              static_cast<unsigned long long>(n));

    const size_t nbytes = static_cast<size_t>(n);
    char* hex = new char[nbytes * 2 + 1];
    if (hex == nullptr) {
        delete[] buf;
        return harness_err(out, "enomem", LOC_FILE);
    }
    static const char kHexDigits[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        hex[i * 2]     = kHexDigits[buf[i] >> 4];
        hex[i * 2 + 1] = kHexDigits[buf[i] & 0x0Fu];
    }
    hex[nbytes * 2] = '\0';

    out.print(klog::level::INFO, "TMPFS_TEST_DATA %s\n", hex);

    delete[] hex;
    delete[] buf;
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：write（token 字面字节，不解析引号）
// ══════════════════════════════════════════════════════════════
KURD_t cmd_write(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    const token_t& text = line->tokens[3];
    if (text.str == nullptr || text.len == 0) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    const int64_t n = vfs_write(f, text.str, text.len);
    if (n < 0) {
        print_errno(out, n);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_VAL %llu\n",
              static_cast<unsigned long long>(n));
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：writehex（六进制解码；奇数长度 / 非法字符 → harness bad-hex）
// ══════════════════════════════════════════════════════════════
KURD_t cmd_writehex(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    const token_t& hex = line->tokens[3];
    if (hex.str == nullptr || hex.len == 0 || (hex.len & 1u) != 0) {
        return harness_err(out, "bad-hex", LOC_FILE);
    }

    const size_t nbytes = hex.len / 2;
    if (nbytes > 4096) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    uint8_t* buf = new uint8_t[nbytes];
    if (buf == nullptr) {
        return harness_err(out, "enomem", LOC_FILE);
    }

    for (size_t i = 0; i < nbytes; ++i) {
        const int hi = hex_nibble(hex.str[i * 2]);
        const int lo = hex_nibble(hex.str[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            delete[] buf;
            return harness_err(out, "bad-hex", LOC_FILE);
        }
        buf[i] = static_cast<uint8_t>((hi << 4) | lo);
    }

    const int64_t n = vfs_write(f, buf, nbytes);
    delete[] buf;
    if (n < 0) {
        print_errno(out, n);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_VAL %llu\n",
              static_cast<unsigned long long>(n));
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：lseek（off 允许负值；whence 0/1/2）
// ══════════════════════════════════════════════════════════════
KURD_t cmd_lseek(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 5) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    int64_t off = 0;
    uint64_t whence64 = 0;
    if (!token_to_i64(line->tokens[3], &off) ||
        !token_to_u64(line->tokens[4], &whence64) ||
        whence64 > INT32_MAX) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    const int64_t npos = vfs_lseek(f, off, static_cast<int>(whence64));
    if (npos < 0) {
        print_errno(out, npos);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_VAL %lld\n",
              static_cast<long long>(npos));
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：fstat / fsync
// ══════════════════════════════════════════════════════════════
KURD_t cmd_fstat(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    sparrow_stat st{};
    const int rc = vfs_fstat(f, &st);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO,
              "TMPFS_TEST_STAT ino=%llu mode=%o nlink=%llu size=%lld "
              "blocks=%lld dev=%llu rdev=%llu\n",
              static_cast<unsigned long long>(st.st_ino),
              static_cast<unsigned>(st.st_mode),
              static_cast<unsigned long long>(st.st_nlink),
              static_cast<long long>(st.st_size),
              static_cast<long long>(st.st_blocks),
              static_cast<unsigned long long>(st.st_dev),
              static_cast<unsigned long long>(st.st_rdev));
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

KURD_t cmd_fsync(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    const int rc = vfs_fsync(f);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：ioctl（M6-3 空桩）
//   · ioctl <fd>（tokens 3）：cmd / arg 固定传 0；
//   · 合法 file 一律 -ENOTTY（25），按预期错误打 TMPFS_TEST_ERR 25；
//   · 坏 fd 由 fd_slot 打 EBADF（9）。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_ioctl(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    const int rc = vfs_ioctl(f, 0, 0);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    /* 0.2.0 不会成功；保留成功分支只为与其它命令同形。 */
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：mkdir / rmdir / unlink / truncate
// ══════════════════════════════════════════════════════════════
KURD_t cmd_mkdir(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    uint32_t mode = 0;
    if (!token_to_mode(line->tokens[3], &mode)) {
        return harness_err(out, "bad-mode", LOC_FILE);
    }

    const int rc = vfs_mkdir(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                             path, mode);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：mknod（M6-3）
//   · mknod <path> <mode> <rdev>（tokens 5）；mode 按八进制原始字节解析
//     （`020644` / `20644` 都行），rdev 十进制 / 0x；
//   · 0.2.0 空桩：只建 REG/CHR/BLK inode（stat / rdev 可见），打开 -ENODEV；
//   · 预期错误（EEXIST 17 / ENOENT 2 / EINVAL 22 / EOPNOTSUPP 95 /
//     ENOSPC 28）→ TMPFS_TEST_ERR 正数 + 成功返回；
//   · 参数写错才是 harness 错误。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_mknod(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 5) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    uint32_t mode = 0;
    if (!token_to_mode(line->tokens[3], &mode)) {
        return harness_err(out, "bad-mode", LOC_FILE);
    }

    uint64_t rdev64 = 0;
    if (!token_to_u64(line->tokens[4], &rdev64) || rdev64 > UINT32_MAX) {
        return harness_err(out, "bad-rdev", LOC_FILE);
    }

    const int rc = vfs_mknod(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                             path, mode, static_cast<uint32_t>(rdev64));
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

KURD_t cmd_rmdir(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    const int rc = vfs_rmdir(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd, path);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

KURD_t cmd_unlink(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    const int rc = vfs_unlink(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd, path);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：rename（M4-3）
//   · 语法 rename <old> <new> [flags]；flags 十进制 / 0x 均可；
//   · 预期错误（ENOENT/EEXIST/EXDEV/EBUSY/ENOTDIR/EISDIR/EINVAL/
//     EOPNOTSUPP/ENOTEMPTY）→ TMPFS_TEST_ERR 正数 + 成功返回；
//   · 参数写错才是 harness 错误。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_rename(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4 && line->token_count != 5) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char old_path[TMPFS_TEST_PATH_MAX];
    char new_path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], old_path, sizeof(old_path)) ||
        !token_to_cstr(line->tokens[3], new_path, sizeof(new_path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    uint64_t flags64 = 0;
    if (line->token_count == 5 &&
        (!token_to_u64(line->tokens[4], &flags64) || flags64 > UINT32_MAX)) {
        return harness_err(out, "bad-flags", LOC_FILE);
    }

    const int rc = vfs_rename(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                              old_path, &g_tmpfs_test_ctx.cwd, new_path,
                              static_cast<uint32_t>(flags64));
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：link（M4-4）
//   · 语法 link <old> <new>（tokens 3），两边相对 ctx.cwd；
//   · 预期错误（EEXIST/EPERM/ENOENT/EMLINK/EXDEV/EINVAL/ENOMEM）
//     → TMPFS_TEST_ERR 正数 + 成功返回；
//   · 参数写错才是 harness 错误。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_link(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char old_path[TMPFS_TEST_PATH_MAX];
    char new_path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], old_path, sizeof(old_path)) ||
        !token_to_cstr(line->tokens[3], new_path, sizeof(new_path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    const int rc = vfs_link(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                            old_path, &g_tmpfs_test_ctx.cwd, new_path);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：symlink / readlink（M5-1）
//   · symlink <target> <linkpath>（tokens 4）：target 是字面 token，
//     不解析转义、不含空格；linkpath 相对 ctx.cwd；
//   · readlink <path>（tokens 3）：不跟随最终符号链接；成功打
//     TMPFS_TEST_DATA <hex>（复用 read/readhex 的 hex 口径），错误打
//     TMPFS_TEST_ERR 正数；
//   · 预期错误（EEXIST/ENOENT/EINVAL/ENAMETOOLONG/EOPNOTSUPP）
//     → TMPFS_TEST_ERR 正数 + 成功返回；参数写错才是 harness 错误。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_symlink(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char target[TMPFS_TEST_PATH_MAX];
    char linkpath[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], target, sizeof(target)) ||
        !token_to_cstr(line->tokens[3], linkpath, sizeof(linkpath))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    const int rc = vfs_symlink(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                               linkpath, target);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

KURD_t cmd_readlink(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    char buf[TMPFS_TEST_PATH_MAX];
    const int n = vfs_readlink(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                               path, buf, sizeof(buf));
    if (n < 0) {
        print_errno(out, n);
        return KURD_t{};
    }

    /* 与 read/readhex 同一 DATA 口径：小写 hex、无分隔、不加 NUL。 */
    const size_t nbytes = static_cast<size_t>(n);
    char* hex = new char[nbytes * 2 + 1];
    if (hex == nullptr) {
        return harness_err(out, "enomem", LOC_FILE);
    }
    static const char kSymHexDigits[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        const uint8_t b = static_cast<uint8_t>(buf[i]);
        hex[i * 2]     = kSymHexDigits[b >> 4];
        hex[i * 2 + 1] = kSymHexDigits[b & 0x0Fu];
    }
    hex[nbytes * 2] = '\0';

    out.print(klog::level::INFO, "TMPFS_TEST_DATA %s\n", hex);
    delete[] hex;
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：getdents（M5-2）
//   · 语法 getdents <fd> [count]；count 是内核 staging 字节数，
//     缺省 4096、上限 8192（超过按 harness bad-args 处理）；
//   · 只有目录 fd 能调；错误 → TMPFS_TEST_ERR 正数 + 成功返回；
//   · 每条目打 TMPFS_TEST_DIRENT <name_hex> <ino> <off> <type>
//     （name_hex 不含 NUL；type 是十进制 DT 值）；
//   · 最后打 TMPFS_TEST_VAL <bytes>（本轮写入 staging 的字节数）。
//     runner 用 DIRENT 序列当主值（`dirent > data > fd > val`）。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_getdents(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3 && line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint32_t fd = 0;
    file_t* f = fd_slot(out, line->tokens[2], &fd);
    if (f == nullptr) return KURD_t{};

    uint64_t count = 4096;
    if (line->token_count == 4 &&
        (!token_to_u64(line->tokens[3], &count) || count > 8192)) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    char* buf = new char[static_cast<size_t>(count)];
    if (buf == nullptr) {
        return harness_err(out, "enomem", LOC_FILE);
    }

    const int n = vfs_getdents(f, buf, static_cast<uint32_t>(count));
    if (n < 0) {
        delete[] buf;
        print_errno(out, n);
        return KURD_t{};
    }

    /* 逐条解析：记录按 d_reclen 连续排布；名字写到第一个 NUL 为止。 */
    const uint32_t hdr = SPARROW_ABI_OFFSETOF(sparrow_linux_dirent64, d_name);
    int off = 0;
    while (off + static_cast<int>(hdr) <= n) {
        const sparrow_linux_dirent64* de =
            reinterpret_cast<const sparrow_linux_dirent64*>(buf + off);
        const uint32_t reclen = de->d_reclen;
        if (reclen == 0 || off + static_cast<int>(reclen) > n) break;

        const uint32_t maxlen = reclen - hdr;
        uint32_t nlen = 0;
        while (nlen < maxlen && de->d_name[nlen] != '\0') ++nlen;

        char* hex = new char[static_cast<size_t>(nlen) * 2u + 1u];
        if (hex == nullptr) {
            delete[] buf;
            return harness_err(out, "enomem", LOC_FILE);
        }
        static const char kDirHexDigits[] = "0123456789abcdef";
        for (uint32_t i = 0; i < nlen; ++i) {
            const uint8_t b = static_cast<uint8_t>(de->d_name[i]);
            hex[i * 2]     = kDirHexDigits[b >> 4];
            hex[i * 2 + 1] = kDirHexDigits[b & 0x0Fu];
        }
        hex[nlen * 2] = '\0';

        out.print(klog::level::INFO, "TMPFS_TEST_DIRENT %s %llu %lld %u\n",
                  hex,
                  static_cast<unsigned long long>(de->d_ino),
                  static_cast<long long>(de->d_off),
                  static_cast<unsigned>(de->d_type));
        delete[] hex;

        off += static_cast<int>(reclen);
    }

    out.print(klog::level::INFO, "TMPFS_TEST_VAL %d\n", n);
    delete[] buf;
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：chdir / getcwd（M5-3）
//   · chdir <path>（tokens 3）：相对路径以 ctx.cwd 为 base；成功后先把旧 cwd
//     path_put 掉，再把新 path 的引用转移进 ctx.cwd（与 process::cwd 同一口径）。
//     终局非目录 → ENOTDIR、不存在 → ENOENT，均走 TMPFS_TEST_ERR；
//   · getcwd [size]（tokens 2/3）：size 缺省 4096、上限 8192。成功先打
//     TMPFS_TEST_DATA <hex>（**去掉结尾 NUL** 的路径字节，"/" → `2f`），
//     再打 TMPFS_TEST_VAL <len>（含 NUL 的字节数，便于诊断）；
//   · 缓冲不足 → vfs_getcwd 回 -ERANGE（runner 用 expect_err 34 认领）。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_chdir(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    path_t newcwd{};
    const int rc = vfs_chdir(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd, path,
                             &newcwd);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    /* 引用转移：先放旧的，再接管新的（ctx.cwd 与 process::cwd 同一纪律）。 */
    path_put(g_tmpfs_test_ctx.cwd);
    g_tmpfs_test_ctx.cwd = newcwd;

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

KURD_t cmd_getcwd(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 2 && line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    uint64_t size = 4096;
    if (line->token_count == 3 &&
        (!token_to_u64(line->tokens[2], &size) || size > 8192)) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    char* buf = new char[static_cast<size_t>(size)];
    if (buf == nullptr) {
        return harness_err(out, "enomem", LOC_FILE);
    }

    uint64_t len = 0;
    const int rc = vfs_getcwd(g_tmpfs_test_ctx.view, g_tmpfs_test_ctx.cwd, buf, size,
                              &len);
    if (rc != 0) {
        delete[] buf;
        print_errno(out, rc);
        return KURD_t{};
    }

    /* vfs_getcwd 成功时 *out_len 含结尾 NUL；DATA 只输出路径字节。
     * 顺手校验不变量：len 必须 ≤ size 且 buf[len-1] 真是 NUL。 */
    if (len == 0 || len > size || buf[len - 1] != '\0') {
        delete[] buf;
        return harness_err(out, "getcwd-invariant", LOC_FILE);
    }
    const size_t nbytes = static_cast<size_t>(len - 1);

    char* hex = new char[nbytes * 2u + 1u];
    if (hex == nullptr) {
        delete[] buf;
        return harness_err(out, "enomem", LOC_FILE);
    }
    static const char kCwdHexDigits[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        const uint8_t b = static_cast<uint8_t>(buf[i]);
        hex[i * 2]     = kCwdHexDigits[b >> 4];
        hex[i * 2 + 1] = kCwdHexDigits[b & 0x0Fu];
    }
    hex[nbytes * 2] = '\0';

    out.print(klog::level::INFO, "TMPFS_TEST_DATA %s\n", hex);
    /* VAL 是含 NUL 的长度：便于人工核对 erange 边界，不参与 DATA 比对。 */
    out.print(klog::level::INFO, "TMPFS_TEST_VAL %llu\n",
              static_cast<unsigned long long>(len));
    delete[] hex;
    delete[] buf;
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：truncate / fallocate（M6-1）
//   · truncate <path> <size>：路径跟随最终符号链接；
//   · fallocate <path> <mode> <off> <len>（tokens 6）：mode/off/len 支持十进制 /
//     0x 十六进制；mode 的合法组合是 0 / 1(KEEP_SIZE) / 3(PUNCH_HOLE|KEEP_SIZE)；
//   · 预期错误（EOPNOTSUPP 95 / EINVAL 22 / EISDIR 21 / ENODEV 19 / EFBIG 27 /
//     ENOSPC 28 / ENOENT 2）→ TMPFS_TEST_ERR 正数 + 成功返回；
//   · 参数写错才是 harness 错误。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_truncate(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    uint64_t size = 0;
    if (!token_to_u64(line->tokens[3], &size)) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    const int rc = vfs_truncate(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                                path, size);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

KURD_t cmd_fallocate(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 6) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    char path[TMPFS_TEST_PATH_MAX];
    if (!token_to_cstr(line->tokens[2], path, sizeof(path))) {
        return harness_err(out, "bad-path", LOC_FILE);
    }

    uint64_t mode64 = 0;
    uint64_t off = 0;
    uint64_t len = 0;
    if (!token_to_u64(line->tokens[3], &mode64) || mode64 > UINT32_MAX ||
        !token_to_u64(line->tokens[4], &off) ||
        !token_to_u64(line->tokens[5], &len)) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    const int rc = vfs_fallocate(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                                 path, static_cast<uint32_t>(mode64), off, len);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：statfs（M6-2）
//   · statfs [path]（tokens 2/3；缺省 path="/"）；
//   · 成功打印类型/容量/文件数/名字上限/标志，供 SPDB 解析成 stat_* 变量；
//   · 预期错误（ENOENT 2 / EOPNOTSUPP 95）→ TMPFS_TEST_ERR 正数 + 成功返回。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_statfs(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 2 && line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }
    if (!require_root(out)) {
        return kurd_harness_fail(LOC_FILE);
    }

    const char* path = "/";
    char path_buf[TMPFS_TEST_PATH_MAX];
    if (line->token_count == 3) {
        if (!token_to_cstr(line->tokens[2], path_buf, sizeof(path_buf))) {
            return harness_err(out, "bad-path", LOC_FILE);
        }
        path = path_buf;
    }

    sparrow_statfs st{};
    const int rc = vfs_statfs(g_tmpfs_test_ctx.view, &g_tmpfs_test_ctx.cwd,
                              path, &st);
    if (rc != 0) {
        print_errno(out, rc);
        return KURD_t{};
    }

    out.print(klog::level::INFO,
              "TMPFS_TEST_STAT type=%lld bsize=%lld blocks=%llu bfree=%llu "
              "bavail=%llu files=%llu ffree=%llu namelen=%lld frsize=%lld "
              "flags=%lld\n",
              static_cast<long long>(st.f_type),
              static_cast<long long>(st.f_bsize),
              static_cast<unsigned long long>(st.f_blocks),
              static_cast<unsigned long long>(st.f_bfree),
              static_cast<unsigned long long>(st.f_bavail),
              static_cast<unsigned long long>(st.f_files),
              static_cast<unsigned long long>(st.f_ffree),
              static_cast<long long>(st.f_namelen),
              static_cast<long long>(st.f_frsize),
              static_cast<long long>(st.f_flags));
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ══════════════════════════════════════════════════════════════
// 子命令：prune（M7-1 dcache 回收）
//   · prune [nr]（tokens 2/3）：无参 → dcache_prune_all()；
//     带 nr → dcache_prune_unused(nr)，nr 超出 uint32 → harness bad-args；
//   · dcache 是全局表、reset 后仍可 prune，故不 require_root；
//   · 成功打 TMPFS_TEST_VAL <removed> + TMPFS_TEST_OK。
// ══════════════════════════════════════════════════════════════
KURD_t cmd_prune(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 2 && line->token_count != 3) {
        return harness_err(out, "bad-args", LOC_FILE);
    }

    int removed = 0;
    if (line->token_count == 2) {
        removed = dcache_prune_all();
    } else {
        uint64_t nr = 0;
        if (!token_to_u64(line->tokens[2], &nr) || nr > UINT32_MAX) {
            return harness_err(out, "bad-args", LOC_FILE);
        }
        removed = dcache_prune_unused(static_cast<uint32_t>(nr));
    }

    out.print(klog::level::INFO, "TMPFS_TEST_VAL %d\n", removed);
    out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
    return KURD_t{};
}

// ── tmpfs_test —— 夹具入口 ───────────────────────────────────
// token_count < 2（无子命令）或 `help` → 打印用法 + TMPFS_TEST_OK；
// 其余按 tokens[1] 分派。
KURD_t cmd_tmpfs_test(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        print_usage(out);
        out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
        return KURD_t{};
    }

    const token_t& sub = line->tokens[1];

    if (token_is_literal(sub, "help")) {
        print_usage(out);
        out.print(klog::level::INFO, "TMPFS_TEST_OK\n");
        return KURD_t{};
    }
    if (token_is_literal(sub, "mount"))    return cmd_mount(line, out);
    if (token_is_literal(sub, "umount"))   return cmd_umount(line, out);
    if (token_is_literal(sub, "reset"))    return cmd_reset(out);
    if (token_is_literal(sub, "status"))   return cmd_status(line, out);
    if (token_is_literal(sub, "fds"))      return cmd_fds(line, out);
    if (token_is_literal(sub, "leakcheck")) return cmd_leakcheck(line, out);

    if (token_is_literal(sub, "open"))     return cmd_open(line, out);
    if (token_is_literal(sub, "close"))    return cmd_close(line, out);
    if (token_is_literal(sub, "read"))     return cmd_read(line, out);
    if (token_is_literal(sub, "readhex"))  return cmd_read(line, out);
    if (token_is_literal(sub, "write"))    return cmd_write(line, out);
    if (token_is_literal(sub, "writehex")) return cmd_writehex(line, out);
    if (token_is_literal(sub, "lseek"))    return cmd_lseek(line, out);
    if (token_is_literal(sub, "fstat"))    return cmd_fstat(line, out);
    if (token_is_literal(sub, "fsync"))    return cmd_fsync(line, out);
    if (token_is_literal(sub, "ioctl"))    return cmd_ioctl(line, out);
    if (token_is_literal(sub, "mkdir"))    return cmd_mkdir(line, out);
    if (token_is_literal(sub, "mknod"))    return cmd_mknod(line, out);
    if (token_is_literal(sub, "rmdir"))    return cmd_rmdir(line, out);
    if (token_is_literal(sub, "unlink"))   return cmd_unlink(line, out);
    if (token_is_literal(sub, "rename"))   return cmd_rename(line, out);
    if (token_is_literal(sub, "link"))     return cmd_link(line, out);
    if (token_is_literal(sub, "symlink"))  return cmd_symlink(line, out);
    if (token_is_literal(sub, "readlink")) return cmd_readlink(line, out);
    if (token_is_literal(sub, "getdents")) return cmd_getdents(line, out);
    if (token_is_literal(sub, "chdir"))    return cmd_chdir(line, out);
    if (token_is_literal(sub, "getcwd"))   return cmd_getcwd(line, out);
    if (token_is_literal(sub, "truncate")) return cmd_truncate(line, out);
    if (token_is_literal(sub, "fallocate")) return cmd_fallocate(line, out);
    if (token_is_literal(sub, "statfs"))   return cmd_statfs(line, out);
    if (token_is_literal(sub, "prune"))    return cmd_prune(line, out);

    return harness_err(out, "unknown-cmd", LOC_ENTRY);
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
