// ════════════════════════════════════════════════════════════════
// kshell_fs_commands.cpp — kshell VFS 日常命令（跳 A：pwd / cd；跳 B：ls /
//   mkdir / rmdir / touch / rm / cat）
//
// 契约：Docs/SparrowOS_user_call/kshell_vfs_commands_draft.md
//   §4（会话 cwd）、§4.4（cd）、§4.5（pwd）、§7（命令总表）、§8、§9 跳 B。
//
// 本 TU 是全部 8 条 VFS 命令的唯一落点：共用同一张
// g_fs_v2_command_table[] 与 register_fs_kshell_v2_commands()。
//
// 口径（§7.1）：
//   · 所有命令的路径 token 不含空格/Tab（tokenizer 无 quoting），长度
//     ≤ VFS_PATH_MAX-1；相对路径 base = kshell_cwd::borrow()，无会话 cwd
//     时拒绝（不回退到 view 根 `/`）；
//   · 不解析任何选项；写性命令（mkdir/rmdir/touch/rm）WARNING，只读
//     （pwd/cd/ls/cat）SAFE；均 need_confirm=false；
//   · 每个打开的文件在**所有出口** vfs_file_put；解析出的 path_t 必 path_put；
//   · 大缓冲（4 KiB 目录/读缓冲与 d_name 拷贝）走堆分配并每个出口 delete[]，
//     避免压进 kshell_engine 16 KiB 私有栈（本文件只有单个 path[4096] 栈缓冲）。
//
// 错误返回：handler 为成熟负 errno 契约（0 成功 / <0 失败）。参数/运行期
// 失败打印 `cmd: ...: <errno_name>`，并返回对应标准负 errno
// （-EINVAL / -ENAMETOOLONG / -ENOENT / -ENOMEM / -EBUSY 或 VFS 层透传）。
//
// 并发：命令都在 kshell 引擎单线程执行；会话 cwd 读写走 kshell_cwd 的单线程
// 接口（不加锁）。
// ════════════════════════════════════════════════════════════════
#include <cerrno>
#include "shell/kshell_v2.h"
#include "shell/kshell_cwd.h"
#include "shell/kshell_env.h"

#include "abi/usercall_abi.h"    // ENOENT / ENAMETOOLONG / O_* / dirent64 / errno
#include "log/exec_log_slice.h"
#include "log/printk.h"

#include "user/uproc.h"          // uproc::errno_name

#include "vfs/file.h"            // vfs_file_put
#include "vfs/kshell_view.h"     // vfs_kshell_view_borrow
#include "vfs/namei.h"           // vfs_path_walk / VFS_WALK_NOFOLLOW
#include "vfs/namespace.h"       // vfs_readlink
#include "vfs/open.h"            // vfs_open / mkdir / rmdir / unlink / read / vfs_stat
#include "vfs/path.h"            // VFS_PATH_MAX / path_t / path_put
#include "vfs/readdir.h"         // vfs_getdents
#include "vfs/view.h"            // vfs_view_t
#include "vfs/superblock.h"      // superblock_t（s_vfs_lock）
#include "Scheduler/sleep_sync.h" // krwlock_shared_guard

#include "ktime.h"                              // macro_tm
#include "arch/x86_64/core_hardwares/rtc.h"     // epoch_sec_to_macro_tm
#include "log/vprintkv2.h"                      // klog::format_to

namespace {

constexpr uint32_t FS_IO_CHUNK = 4096;
/* 单条 exec_log_slice 记录上限 1024 B；cat 每段最多 511 B（+NUL < 512），
 * 保证长文本行不会被 formatter 截断。 */
constexpr uint32_t FS_CAT_LINE_MAX = 512;

/* kshell 直接调用 vfs_path_walk 时的 sb 选择（与 open_target_sb 同口径：
 * 绝对/无 base 挂 view 根，相对挂 base 的挂载；单 sb 取锁，不嵌套无 ABBA）。 */
superblock_t* fs_walk_sb(vfs_view_t* view, const path_t* base, const char* path)
{
    if (path[0] == '/' || base == nullptr) {
        if (!view->root) return nullptr;
        return view->root->mnt_sb;
    }
    if (!base->mnt) return nullptr;
    return base->mnt->mnt_sb;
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

/* 统一失败出口：打印 `<cmd>: <path>: <errno_name>` 并返回负 errno。 */
int fs_cmd_err(exec_log_slice& out, const char* cmd,
               const char* path, int64_t rc_neg)
{
    const int er = static_cast<int>(-rc_neg);
    out.print(klog::level::ERROR, "%s: %s: %s\n", cmd, path,
              uproc::errno_name(er));
    return rc_neg < 0 ? static_cast<int>(rc_neg) : -EIO;
}

/* per-command 上下文：只放命令标识与会话状态（name/out/view/base）。 */
struct fs_cmd_ctx {
    const char* name;
    exec_log_slice& out;
    vfs_view_t* view;
    const path_t* base;
};

/* 必需单路径命令的参数载体（固定 VFS_PATH_MAX 缓冲）。 */
struct fs_path_arg {
    char path[VFS_PATH_MAX];
};

/* 取 kshell view 与会话 cwd；相对路径在无会话 cwd 时明确拒绝（不回退 `/`）。
 * 成功返回 true；失败时已打印并写 *err_out（负 errno：无 view / 无会话 cwd
 * 均 -ENOENT），不修改全局状态。 */
bool require_view_and_base(fs_cmd_ctx& ctx, const char* path, int* err_out)
{
    ctx.view = vfs_kshell_view_borrow();
    if (ctx.view == nullptr || ctx.view->root == nullptr) {
        ctx.out.print(klog::level::ERROR, "%s: no kshell view\n", ctx.name);
        *err_out = -ENOENT;
        return false;
    }
    ctx.base = kshell_cwd::borrow();
    if (ctx.base == nullptr && path[0] != '/') {
        ctx.out.print(klog::level::ERROR,
                      "%s: no session cwd (kshell view not ready)\n",
                      ctx.name);
        *err_out = -ENOENT;
        return false;
    }
    return true;
}

/* 必需单路径参数命令的公共解析：token_count==2、非空、≤VFS_PATH_MAX-1。
 * 成功返回 true；失败打印 usage/empty/too long 并写 *err_out（负 errno：
 * usage/empty -EINVAL，超长/拷贝失败 -ENAMETOOLONG），失败时 path 缓冲不可用。 */
bool parse_required_path(const line_t* line, const fs_cmd_ctx& ctx,
                         fs_path_arg* out_path, int* err_out)
{
    if (line == nullptr || line->token_count != 2) {
        ctx.out.print(klog::level::ERROR, "%s: usage: %s <path>\n",
                      ctx.name, ctx.name);
        *err_out = -EINVAL;
        return false;
    }
    const token_t& tk = line->tokens[1];
    if (tk.str == nullptr || tk.len == 0) {
        ctx.out.print(klog::level::ERROR, "%s: empty path\n", ctx.name);
        *err_out = -EINVAL;
        return false;
    }
    if (tk.len > VFS_PATH_MAX - 1) {
        ctx.out.print(klog::level::ERROR, "%s: path too long\n", ctx.name);
        *err_out = -ENAMETOOLONG;
        return false;
    }
    if (!copy_path_token(tk, out_path->path, sizeof(out_path->path))) {
        ctx.out.print(klog::level::ERROR, "%s: path too long\n", ctx.name);
        *err_out = -ENAMETOOLONG;
        return false;
    }
    return true;
}

/* ── pwd ─────────────────────────────────────────────────────────
 * 只读打印会话 cwd 的规范绝对路径（一行）。§4.5 */
int cmd_pwd(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "pwd: usage: pwd\n");
        return -EINVAL;
    }

    if (kshell_cwd::borrow() == nullptr) {
        out.print(klog::level::ERROR,
                  "pwd: no session cwd (kshell view not ready)\n");
        return -ENOENT;
    }

    char buf[kshell_cwd::BUF_MAX];
    uint64_t len = 0;
    const int rc = kshell_cwd::get(buf, sizeof(buf), &len);
    if (rc != 0) {
        out.print(klog::level::ERROR, "pwd: %s\n",
                  uproc::errno_name(-rc));
        return rc;
    }

    out.print(klog::level::INFO, "%s\n", buf);
    return 0;
}

/* ── cd [path] ───────────────────────────────────────────────────
 * 无参取会话环境表 HOME；路径 ≤ VFS_PATH_MAX-1；成功静默；失败保旧 cwd。§4.4 */
int cmd_cd(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 1 || line->token_count > 2) {
        out.print(klog::level::ERROR, "cd: usage: cd [path]\n");
        return -EINVAL;
    }

    char path[VFS_PATH_MAX];
    if (line->token_count == 1) {
        /* 仅 `cd`：HOME 取自会话环境表；无 HOME 或值为空 → 报错不改 cwd。 */
        const kshell_env::env_table& t = kshell_env::kshell_session_env_table();
        const char* entry = kshell_env::find_entry(t, "HOME", 4);
        if (entry == nullptr) {
            out.print(klog::level::ERROR, "cd: HOME not set\n");
            return -ENOENT;
        }
        const size_t value_off = kshell_env::entry_key_len(entry) + 1;
        const char* value = entry + value_off;
        size_t value_len = 0;
        while (value[value_len] != '\0') ++value_len;
        if (value_len == 0) {
            out.print(klog::level::ERROR, "cd: HOME not set\n");
            return -ENOENT;
        }
        if (value_len > VFS_PATH_MAX - 1) {
            out.print(klog::level::ERROR, "cd: path too long\n");
            return -ENAMETOOLONG;
        }
        for (size_t i = 0; i < value_len; ++i) path[i] = value[i];
        path[value_len] = '\0';
    } else {
        const token_t& tk = line->tokens[1];
        if (tk.len == 0) {
            out.print(klog::level::ERROR, "cd: empty path\n");
            return -EINVAL;
        }
        if (tk.str == nullptr || tk.len > VFS_PATH_MAX - 1) {
            out.print(klog::level::ERROR, "cd: path too long\n");
            return -ENAMETOOLONG;
        }
        if (!copy_path_token(tk, path, sizeof(path))) {
            out.print(klog::level::ERROR, "cd: path too long\n");
            return -ENAMETOOLONG;
        }
    }

    if (kshell_cwd::borrow() == nullptr) {
        out.print(klog::level::ERROR,
                  "cd: no session cwd (kshell view not ready)\n");
        return -ENOENT;
    }

    const int rc = kshell_cwd::chdir(path);
    if (rc != 0) {
        out.print(klog::level::ERROR, "cd: %s: %s\n", path,
                  uproc::errno_name(-rc));
        return rc;
    }

    /* 成功静默（对齐 Linux shell 习惯，便于脚本）。 */
    return 0;
}

/* ── ls [-a] [-l] [-h] [path] ────────────────────────────────────
 * 选项短选项可合并（-alh / -la ...），`--` 结束选项解析。
 *   -a：显示全部条目（含 `.`、`..` 与 . 开头的隐藏文件）；
 *   -l：长格式（类型+权限、nlink、uid、gid、大小、mtime、名字[→链接目标]）；
 *   -h：与 -l 合用，大小按 K/M/G/T/P/E 易读单位显示。
 * 输出按条目类型着色（SGR 序列进入 exec_log_slice body，SCREEN 解释上色，
 * 0xE9 镜像保留原始字节）；不带 -a 时跳过所有 `.` 开头条目。 */
struct ls_options_t {
    bool all = false;
    bool long_fmt = false;
    bool human = false;
};

const char* ls_color_for_mode(uint32_t mode)
{
    const uint32_t type = mode & S_IFMT;
    if (type == S_IFDIR) return "\x1b[1;34m";                     // 目录：亮蓝
    if (type == S_IFLNK) return "\x1b[1;36m";                     // 软链接：亮青
    if (type == S_IFIFO) return "\x1b[33m";                       // FIFO：黄
    if (type == S_IFSOCK) return "\x1b[35m";                      // socket：品红
    if (type == S_IFCHR || type == S_IFBLK) return "\x1b[1;33m";  // 设备：亮黄
    if (type == S_IFREG && (mode & 0111u) != 0)
        return "\x1b[1;32m";                                      // 可执行：亮绿
    return "";                                                    // 普通文件：级别默认色
}

uint32_t ls_mode_from_dtype(uint8_t dt)
{
    switch (dt) {
        case DT_DIR: return S_IFDIR;
        case DT_LNK: return S_IFLNK;
        case DT_FIFO: return S_IFIFO;
        case DT_SOCK: return S_IFSOCK;
        case DT_CHR: return S_IFCHR;
        case DT_BLK: return S_IFBLK;
        case DT_REG: return S_IFREG;
        default: return S_IFREG;
    }
}

void ls_format_mode(uint32_t mode, char out[11])
{
    char type = '-';
    switch (mode & S_IFMT) {
        case S_IFDIR: type = 'd'; break;
        case S_IFLNK: type = 'l'; break;
        case S_IFIFO: type = 'p'; break;
        case S_IFSOCK: type = 's'; break;
        case S_IFCHR: type = 'c'; break;
        case S_IFBLK: type = 'b'; break;
        default: type = '-'; break;
    }
    out[0] = type;
    const uint32_t bits[9] = {
        S_IRUSR, S_IWUSR, S_IXUSR,
        S_IRGRP, S_IWGRP, S_IXGRP,
        S_IROTH, S_IWOTH, S_IXOTH,
    };
    for (int i = 0; i < 9; ++i)
        out[1 + i] = (mode & bits[i]) != 0 ? "rwx"[i % 3] : '-';
    if ((mode & S_ISUID) != 0)
        out[3] = (mode & S_IXUSR) != 0 ? 's' : 'S';
    if ((mode & S_ISGID) != 0)
        out[6] = (mode & S_IXGRP) != 0 ? 's' : 'S';
    if ((mode & S_ISVTX) != 0)
        out[9] = (mode & S_IXOTH) != 0 ? 't' : 'T';
    out[10] = '\0';
}

void ls_format_size(uint64_t bytes, bool human, char* out, uint32_t cap)
{
    if (!human || bytes < 1024u) {
        klog::format_to(out, cap, "%llu", static_cast<unsigned long long>(bytes));
        return;
    }
    static const char units[] = "KMGTPE";
    uint64_t div = 1024u;
    int ui = 0;
    while (ui < 5 && bytes >= div * 1024u) {
        div *= 1024u;
        ++ui;
    }
    const uint64_t whole = bytes / div;
    const uint64_t rem = bytes % div;
    uint64_t tenth = (rem * 10u + div / 2u) / div;
    if (whole < 10u) {
        uint64_t w = whole;
        if (tenth >= 10u) { ++w; tenth = 0; }
        klog::format_to(out, cap, "%llu.%llu%c",
                        static_cast<unsigned long long>(w),
                        static_cast<unsigned long long>(tenth), units[ui]);
    } else {
        klog::format_to(out, cap, "%llu%c",
                        static_cast<unsigned long long>((bytes + div / 2u) / div),
                        units[ui]);
    }
}

void ls_format_mtime(int64_t sec, char* out, uint32_t cap)
{
    macro_tm tm{};
    epoch_sec_to_macro_tm(sec > 0 ? static_cast<uint64_t>(sec) : 0u, 0, &tm);
    klog::format_to(out, cap, "%04u-%02u-%02u %02u:%02u:%02u",
                    static_cast<unsigned>(tm.year),
                    static_cast<unsigned>(tm.month),
                    static_cast<unsigned>(tm.day),
                    static_cast<unsigned>(tm.hour),
                    static_cast<unsigned>(tm.minute),
                    static_cast<unsigned>(tm.second));
}

struct ls_request {
    ls_options_t opt;
    char path[VFS_PATH_MAX];
};

struct ls_print_ctx {
    vfs_view_t* view;
    const path_t* dirpath;
    exec_log_slice* out;
    ls_options_t opt;
    char link_target[512];
};

/* 选项/路径参数解析（保持原有 usage/非法选项/超长文案与负 errno）。 */
bool ls_parse_request(const line_t* line, ls_request* req,
                      exec_log_slice& out, int* err_out)
{
    if (line == nullptr || line->token_count < 1) {
        out.print(klog::level::ERROR,
                  "ls: usage: ls [-a] [-l] [-h] [path]\n");
        *err_out = -EINVAL;
        return false;
    }

    req->opt = ls_options_t{};
    const token_t* path_tk = nullptr;
    bool end_opts = false;
    for (uint32_t ti = 1; ti < line->token_count; ++ti) {
        const token_t& tk = line->tokens[ti];
        if (tk.str == nullptr || tk.len == 0) continue;

        const bool is_option = !end_opts && tk.len > 1 && tk.str[0] == '-';
        if (is_option) {
            if (tk.len == 2 && tk.str[1] == '-') {
                end_opts = true;
                continue;
            }
            if (tk.str[1] == '-') {
                out.print(klog::level::ERROR, "ls: unsupported option\n");
                *err_out = -EINVAL;
                return false;
            }
            for (uint32_t i = 1; i < tk.len; ++i) {
                const char c = tk.str[i];
                if (c == 'a')      req->opt.all = true;
                else if (c == 'l') req->opt.long_fmt = true;
                else if (c == 'h') req->opt.human = true;
                else {
                    out.print(klog::level::ERROR,
                              "ls: invalid option: -%c\n", c);
                    *err_out = -EINVAL;
                    return false;
                }
            }
            continue;
        }
        if (path_tk != nullptr) {
            out.print(klog::level::ERROR,
                      "ls: usage: ls [-a] [-l] [-h] [path]\n");
            *err_out = -EINVAL;
            return false;
        }
        path_tk = &tk;
    }

    if (path_tk == nullptr) {
        req->path[0] = '.';
        req->path[1] = '\0';
    } else {
        if (path_tk->str == nullptr || path_tk->len == 0) {
            out.print(klog::level::ERROR, "ls: empty path\n");
            *err_out = -EINVAL;
            return false;
        }
        if (path_tk->len > VFS_PATH_MAX - 1 ||
            !copy_path_token(*path_tk, req->path, sizeof(req->path))) {
            out.print(klog::level::ERROR, "ls: path too long\n");
            *err_out = -ENAMETOOLONG;
            return false;
        }
    }
    return true;
}

void ls_emit_long(ls_print_ctx& ctx, const char* name,
                  const sparrow_stat& st)
{
    char perms[11];
    ls_format_mode(st.st_mode, perms);
    char size_str[32];
    const uint64_t size =
        st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0u;
    ls_format_size(size, ctx.opt.human, size_str,
                   static_cast<uint32_t>(sizeof(size_str)));
    char time_str[32];
    ls_format_mtime(st.st_mtim.tv_sec, time_str,
                    static_cast<uint32_t>(sizeof(time_str)));
    bool have_target = false;
    if ((st.st_mode & S_IFMT) == S_IFLNK) {
        const int tl = vfs_readlink(
            ctx.view, {ctx.dirpath, name}, ctx.link_target,
            sizeof(ctx.link_target) - 1u);
        if (tl >= 0) {
            ctx.link_target[tl] = '\0';
            have_target = true;
        }
    }
    if (have_target) {
        ctx.out->print(klog::level::INFO,
                       "%s %u %u %u %s %s %s%s\x1b[0m -> %s\n",
                       perms,
                       static_cast<unsigned>(st.st_nlink),
                       static_cast<unsigned>(st.st_uid),
                       static_cast<unsigned>(st.st_gid),
                       size_str, time_str,
                       ls_color_for_mode(st.st_mode), name, ctx.link_target);
    } else {
        ctx.out->print(klog::level::INFO,
                       "%s %u %u %u %s %s %s%s\x1b[0m\n",
                       perms,
                       static_cast<unsigned>(st.st_nlink),
                       static_cast<unsigned>(st.st_uid),
                       static_cast<unsigned>(st.st_gid),
                       size_str, time_str,
                       ls_color_for_mode(st.st_mode), name);
    }
}

void ls_emit_entry(ls_print_ctx& ctx, const char* name,
                   const sparrow_stat* st, uint32_t fallback_mode)
{
    const bool have_st = (st != nullptr);
    const uint32_t mode = have_st ? st->st_mode : fallback_mode;
    const char* color = ls_color_for_mode(mode);
    if (!ctx.opt.long_fmt) {
        ctx.out->print(klog::level::INFO, "%s%s\x1b[0m\n", color, name);
        return;
    }
    if (!have_st) {
        ctx.out->print(klog::level::INFO,
                       "?????????? ? ? ? ? ? %s%s\x1b[0m\n", color, name);
        return;
    }
    ls_emit_long(ctx, name, *st);
}

/* 单次 getdents 缓冲遍历（reclen 防御、名字拷贝、过滤与输出）。 */
int ls_scan_buffer(ls_print_ctx& ctx, const char* dbuf, int n,
                   char* name_buf)
{
    const uint32_t hdr = static_cast<uint32_t>(
        SPARROW_ABI_OFFSETOF(sparrow_linux_dirent64, d_name));
    int off = 0;
    while (off + static_cast<int>(hdr) <= n) {
        const sparrow_linux_dirent64* de =
            reinterpret_cast<const sparrow_linux_dirent64*>(dbuf + off);
        const uint16_t reclen = de->d_reclen;
        if (reclen == 0 || off + static_cast<int>(reclen) > n) break;
        const uint32_t maxlen = static_cast<uint32_t>(reclen) - hdr;
        uint32_t nlen = 0;
        while (nlen < maxlen && de->d_name[nlen] != '\0') ++nlen;

        if (ctx.opt.all || nlen == 0 || de->d_name[0] != '.') {
            /* d_name 不保证 NUL 结尾：按实数长度拷进 NUL 结尾缓冲。 */
            for (uint32_t i = 0; i < nlen; ++i) name_buf[i] = de->d_name[i];
            name_buf[nlen] = '\0';

            sparrow_stat st{};
            const bool have_st =
                (vfs_stat(ctx.view, {ctx.dirpath, name_buf},
                          AT_SYMLINK_NOFOLLOW, &st) == 0);
            ls_emit_entry(ctx, name_buf, have_st ? &st : nullptr,
                          ls_mode_from_dtype(de->d_type));
        }
        off += static_cast<int>(reclen);
    }
    return 0;
}

int cmd_ls(const line_t* line, exec_log_slice& out)
{
    ls_request req{};
    int reason = 0;
    if (!ls_parse_request(line, &req, out, &reason)) return reason;

    fs_cmd_ctx cmd_ctx{"ls", out, nullptr, nullptr};
    if (!require_view_and_base(cmd_ctx, req.path, &reason)) {
        return reason;
    }
    vfs_view_t* view = cmd_ctx.view;
    const path_t* base = cmd_ctx.base;

    file_t* f = nullptr;
    const int rc = vfs_open(view, {base, req.path},
                            {O_RDONLY | O_DIRECTORY, 0}, &f);
    if (rc != 0) return fs_cmd_err(out, "ls", req.path, rc);

    /* 目录路径解析（供逐项 stat/readlink 作 base；不跟随最终项已无必要，
     * 目标必须是目录，跟随符号链接后使用）。walk 单独持 s_vfs_lock(shared)，
     * 出 guard 后再进批处理循环：循环内 vfs_stat 会自行取 shared，避免对同
     * 一把 sb 锁递归嵌套（krwlock 不支持递归）。 */
    path_t dirpath{nullptr, nullptr};
    int wrc = 0;
    superblock_t* walk_sb = fs_walk_sb(view, base, req.path);
    if (walk_sb == nullptr) {
        wrc = -ENOENT;
    } else {
        krwlock_shared_guard g(walk_sb->s_vfs_lock);
        wrc = vfs_path_walk(view, {base, req.path}, 0, &dirpath);
    }
    if (wrc != 0) {
        vfs_file_put(f);
        return fs_cmd_err(out, "ls", req.path, wrc);
    }

    /* 单次堆分配：前 4096 B 目录项缓冲 + 后 4096 B d_name 拷贝缓冲。
     * 不把两块 4 KiB 压进 kshell 私有栈（§10 栈纪律）。 */
    char* scratch = new char[static_cast<size_t>(FS_IO_CHUNK) * 2u];
    if (scratch == nullptr) {
        path_put(dirpath);
        vfs_file_put(f);
        out.print(klog::level::ERROR, "ls: no memory\n");
        return -ENOMEM;
    }
    char* const dbuf = scratch;
    char* const name = scratch + FS_IO_CHUNK;

    ls_print_ctx ctx{};
    ctx.view = view;
    ctx.dirpath = &dirpath;
    ctx.out = &out;
    ctx.opt = req.opt;

    int fail_ret = 0;
    bool failed = false;
    for (;;) {
        const int n = vfs_getdents(f, dbuf, FS_IO_CHUNK);
        if (n < 0) {
            fail_ret = fs_cmd_err(out, "ls", req.path, n);
            failed = true;
            break;
        }
        if (n == 0) break;
        const int sr = ls_scan_buffer(ctx, dbuf, n, name);
        if (sr < 0) {
            fail_ret = sr;
            failed = true;
            break;
        }
    }

    delete[] scratch;
    path_put(dirpath);
    vfs_file_put(f);
    return failed ? fail_ret : 0;
}

/* ── mkdir <path> ────────────────────────────────────────────────
 * mode 0755，不建父目录、无 -p；成功静默。§7.2 */
int cmd_mkdir(const line_t* line, exec_log_slice& out)
{
    fs_cmd_ctx ctx{"mkdir", out, nullptr, nullptr};
    fs_path_arg pa{};
    int reason = 0;
    if (!parse_required_path(line, ctx, &pa, &reason)) return reason;
    if (!require_view_and_base(ctx, pa.path, &reason)) return reason;

    const int rc = vfs_mkdir(ctx.view, ctx.base, pa.path, 0755);
    if (rc != 0)
        return fs_cmd_err(out, "mkdir", pa.path, rc);
    return 0;
}

/* ── rmdir <path> ────────────────────────────────────────────────
 * 会话 cwd 守卫：先 walk 解析目标（NOFOLLOW，不跟随最终符号链接）并与
 * 当前会话 cwd 比较 mnt+dentry；相等 → EBUSY 拒绝，否则 vfs_rmdir。§7.2 */
int cmd_rmdir(const line_t* line, exec_log_slice& out)
{
    fs_cmd_ctx ctx{"rmdir", out, nullptr, nullptr};
    fs_path_arg pa{};
    int reason = 0;
    if (!parse_required_path(line, ctx, &pa, &reason)) return reason;
    if (!require_view_and_base(ctx, pa.path, &reason)) return reason;

    /* walk 持 s_vfs_lock(shared) 后立即放出：后面的 vfs_rmdir 要取同一 sb 的
     * 写锁，持 shared 再取 unique 会自死锁（krwlock 不支持升级/递归）。 */
    bool is_session_cwd = false;
    int wrc = 0;
    superblock_t* walk_sb = fs_walk_sb(ctx.view, ctx.base, pa.path);
    if (walk_sb == nullptr) {
        wrc = -ENOENT;
    } else {
        krwlock_shared_guard g(walk_sb->s_vfs_lock);
        path_t resolved{nullptr, nullptr};
        wrc = vfs_path_walk(ctx.view, {ctx.base, pa.path},
                            VFS_WALK_NOFOLLOW, &resolved);
        if (wrc == 0) {
            const path_t* cwd = kshell_cwd::borrow();
            is_session_cwd =
                (cwd != nullptr && resolved.mnt == cwd->mnt &&
                 resolved.dentry == cwd->dentry);
            path_put(resolved);
        }
    }
    if (wrc != 0)
        return fs_cmd_err(out, "rmdir", pa.path, wrc);

    if (is_session_cwd) {
        out.print(klog::level::ERROR, "rmdir: %s: %s\n", pa.path,
                  uproc::errno_name(EBUSY));
        return -EBUSY;
    }

    const int rc = vfs_rmdir(ctx.view, ctx.base, pa.path);
    if (rc != 0)
        return fs_cmd_err(out, "rmdir", pa.path, rc);
    return 0;
}

/* ── touch <path> ────────────────────────────────────────────────
 * O_WRONLY|O_CREAT 0644 打开后立即关闭：不截断、不改已有文件 mtime（K5）。§7.2 */
int cmd_touch(const line_t* line, exec_log_slice& out)
{
    fs_cmd_ctx ctx{"touch", out, nullptr, nullptr};
    fs_path_arg pa{};
    int reason = 0;
    if (!parse_required_path(line, ctx, &pa, &reason)) return reason;
    if (!require_view_and_base(ctx, pa.path, &reason)) return reason;

    file_t* f = nullptr;
    const int rc = vfs_open(ctx.view, {ctx.base, pa.path},
                            {O_WRONLY | O_CREAT, 0644}, &f);
    if (rc != 0)
        return fs_cmd_err(out, "touch", pa.path, rc);
    vfs_file_put(f);
    return 0;
}

/* ── rm <path> ───────────────────────────────────────────────────
 * 只删文件/符号链接名字（vfs_unlink）；目录由 VFS 回 EISDIR；无 -r/-f。§7.2 */
int cmd_rm(const line_t* line, exec_log_slice& out)
{
    fs_cmd_ctx ctx{"rm", out, nullptr, nullptr};
    fs_path_arg pa{};
    int reason = 0;
    if (!parse_required_path(line, ctx, &pa, &reason)) return reason;
    if (!require_view_and_base(ctx, pa.path, &reason)) return reason;

    const int rc = vfs_unlink(ctx.view, ctx.base, pa.path);
    if (rc != 0)
        return fs_cmd_err(out, "rm", pa.path, rc);
    return 0;
}

/* ── cat <path> ──────────────────────────────────────────────────
 * O_RDONLY 打开；4 KiB 堆缓冲循环 vfs_read，按换行/≤511 B 段逐段输出文本
 * （文本向；嵌入式 NUL/二进制不保证可读但不越界、不 panic）。§7.2 */
int cmd_cat(const line_t* line, exec_log_slice& out)
{
    fs_cmd_ctx ctx{"cat", out, nullptr, nullptr};
    fs_path_arg pa{};
    int reason = 0;
    if (!parse_required_path(line, ctx, &pa, &reason)) return reason;
    if (!require_view_and_base(ctx, pa.path, &reason)) return reason;

    file_t* f = nullptr;
    const int orc = vfs_open(ctx.view, {ctx.base, pa.path}, {O_RDONLY, 0}, &f);
    if (orc != 0)
        return fs_cmd_err(out, "cat", pa.path, orc);

    /* 4096 B 读窗口 + 1 B NUL 位，堆分配避免压栈。 */
    char* buf = new char[static_cast<size_t>(FS_IO_CHUNK) + 1u];
    if (buf == nullptr) {
        vfs_file_put(f);
        out.print(klog::level::ERROR, "cat: no memory\n");
        return -ENOMEM;
    }

    int fail_ret = 0;
    bool failed = false;
    for (;;) {
        const int64_t n = vfs_read(f, buf, FS_IO_CHUNK);
        if (n < 0) {
            fail_ret = fs_cmd_err(out, "cat", pa.path, n);
            failed = true;
            break;
        }
        if (n == 0) break;

        const uint32_t total = static_cast<uint32_t>(n);
        uint32_t start = 0;
        while (start < total) {
            uint32_t end = start;
            while (end < total && buf[end] != '\n' &&
                   (end - start) < FS_CAT_LINE_MAX - 1u) {
                ++end;
            }
            if (end < total && buf[end] == '\n' &&
                (end - start) < FS_CAT_LINE_MAX - 1u) {
                ++end;   /* 换行随本行一起输出 */
            }
            char saved = '\0';
            if (end < total) saved = buf[end];
            buf[end] = '\0';
            out.print(klog::level::INFO, "%s", buf + start);
            if (end < total) buf[end] = saved;
            start = end;
        }
    }

    delete[] buf;
    vfs_file_put(f);
    return failed ? fail_ret : 0;
}


const kshell_v2_cmd_t g_fs_v2_command_table[] = {
    {"pwd", "Print session cwd", cmd_pwd,
     command_risk_level_t::SAFE, false},
    {"cd", "Change session cwd: cd [path] (no arg = $HOME)", cmd_cd,
     command_risk_level_t::SAFE, false},
    {"ls", "List directory entries: ls [-a] [-l] [-h] [path]", cmd_ls,
     command_risk_level_t::SAFE, false},
    {"mkdir", "Create a directory (0755, no -p): mkdir <path>", cmd_mkdir,
     command_risk_level_t::WARNING, false},
    {"rmdir", "Remove an empty directory (refuses session cwd): rmdir <path>",
     cmd_rmdir, command_risk_level_t::WARNING, false},
    {"touch", "Ensure a file exists (no truncate, no mtime update): touch <path>",
     cmd_touch, command_risk_level_t::WARNING, false},
    {"rm", "Remove a file (not directories): rm <path>", cmd_rm,
     command_risk_level_t::WARNING, false},
    {"cat", "Print file text content: cat <path>", cmd_cat,
     command_risk_level_t::SAFE, false},
};

constexpr size_t FS_V2_CMD_COUNT =
    sizeof(g_fs_v2_command_table) / sizeof(g_fs_v2_command_table[0]);

}  // namespace

void register_fs_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_fs_v2_command_table, FS_V2_CMD_COUNT);
}
