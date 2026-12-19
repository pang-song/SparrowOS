#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/cwd.h — 进程工作目录助手（0.2.0.x，D-1）
 *
 * 两个入口，语义与 Linux chdir(2) / getcwd(2) 对齐（去掉权限检查）：
 *
 *   · vfs_chdir：解析 path（相对 base；base 可为 nullptr = view 根）且必须是
 *     目录。成功时 *out 带引用（mnt+dentry），所有权交给调用者——调用方转成
 *     `process::cwd`（替换旧的并 path_put 旧的）或直接 path_put。
 *   · vfs_getcwd：从 cwd 拼绝对路径（含结尾 NUL）写进 buf。跨子挂载时，到
 *     `mnt->mnt_root` 且 `mnt_mountpoint` 非空就跳到 `mnt_parent` 的挂载点继续。
 *   · vfs_path_to_string：对任意正项 path_t（目录或文件）做同样的反向拼串，
 *     供 kshell `run` 把解析结果归一化为规范绝对路径；vfs_getcwd 是它的薄转发。
 *
 * 本层不取 `process::cwd_lock`：锁只保护 `process::cwd` 的指针替换，路径解析
 * 与串拼接都在锁外（调用方必须先 path_get 一份快照再进来）。
 *
 * 错误码口径：`0 / -errno`（ENOENT/ENOTDIR/ENAMETOOLONG/EINVAL/ELOOP/ERANGE），
 
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/path.h"

struct vfs_view_t;

/* 解析 path（相对 base；base 可为 nullptr = view 根）且必须是目录。
 * 成功：*out 带引用（mnt+dentry），所有权交给调用者（转成 process->cwd 或
 * path_put）。失败：-errno，*out 空。 */
int vfs_chdir(vfs_view_t* view, const path_t* base, const char* path, path_t* out);

/* 路径拼串缓冲描述：data/size 为调用方缓冲与容量，len 为输出。 */
struct vfs_path_buf {
    char*    data;  /* 调用方缓冲 */
    uint64_t size;  /* 输入：容量（字节，含 NUL） */
    uint64_t len;   /* 输出：成功=写入字节数（含 NUL）；-ERANGE=所需字节数 */
};

/* 从 cwd 拼绝对路径（含结尾 NUL）写进 out->data。
 * 成功返回 0，out->len = 写入字节数（含 NUL）；失败负 errno：
 *   -EINVAL view/out 空、out->data 空或内部不变量破裂；
 *   -ENOENT cwd 为空 / 不属于 view；
 *   -ELOOP 父链异常；-ERANGE out->size 不足（out->len 写所需字节数，含 NUL）；
 * 失败副作用仅 out->len（入口先置 0，量长后写所需值），不越界写 data；
 * 不可重试需增大容量/修正 view 或路径。
 * 跨子挂载：到 mnt->mnt_root 且 mnt_mountpoint 非空时跳到 mnt_parent 的挂载点继续。 */
int vfs_getcwd(const vfs_view_t* view, const path_t& cwd,
               vfs_path_buf* out);

/* 把任意 path_t（目录或文件，正项）拼成 view 内规范绝对路径（含结尾 NUL）。
 * 语义/错误码同 vfs_getcwd：0 / -EINVAL / -ENOENT / -ELOOP / -ERANGE；
 * out->size 不足时 out->len 写所需字节数（含 NUL）。调用方保证 path 有引用。 */
int vfs_path_to_string(const vfs_view_t* view, const path_t& p,
                       vfs_path_buf* out);
