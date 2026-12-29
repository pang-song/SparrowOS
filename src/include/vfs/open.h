#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/open.h — 打开 / 建目录 / 删除 / 文件读写助手（0.2.0，M2-3b）
 *
 * 这一层是「VFS 语义层」：负责路径 → 对象 → file 的事务编排、flags 解释、
 * 锁的取放（`s_vfs_lock` 命名空间锁、`i_rwsem` 数据面锁）与 f_pos 推进。
 * 后端（tmpfs）只做目录真相与页数据，不解释 flags、不推进 f_pos（§3.9）。
 *
 * 契约：Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md
 *   §5.2 openat（flags 白名单 / O_EXCL / O_TRUNC / O_DIRECTORY / 尾斜杠 /
 *        目录打开）/ mkdir / unlink / rmdir 语义；
 *   §3.9 读写分层（VFS 取 i_rwsem，fops 不推进 f_pos，f_lock 只做快照/推进）；
 *   §6.2 锁序（s_vfs_lock > i_rwsem > … > dcache）。
 *
 * 边界（0.2.0）：
 *   · **无符号链接**（M5）：`O_NOFOLLOW` 只收进白名单，本层无额外行为；
 *   · **无 rename / link / symlink / getdents**（M4/M5）；
 *   · 只有 `AT_FDCWD` 语义：调用者把 base（cwd 或根）给进来，本层不查进程；
 *   · 不碰用户指针：kbuf 是内核 staging 块，用户拷贝归 syscall 层。
 *
 * 错误码口径：`0 / -errno`（int 或 int64_t）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/path.h"

struct vfs_view_t;
struct file_t;
struct sparrow_stat;
struct sparrow_statfs;

struct vfs_open_opts {
    uint32_t flags;   /* O_* 白名单位 */
    uint32_t mode;    /* 仅 O_CREAT 使用，其余忽略 */
};

/* ── 打开 ──
 * `at.path` 相对 `at.base`；at.base == nullptr 按 view 根（0.2.0 无 cwd）。
 * opts.mode 只在带 O_CREAT 时使用（其余情况忽略，不校验）。
 * 成功：0 且 `*out` 是一个带 1 个引用的 file（调用者负责 `vfs_file_put`）。
 * 失败：负 errno（-EINVAL 参数/路径参数非法、-EOPNOTSUPP flags 白名单位、
 *       -ENOENT 无根/路径不存在、-EISDIR/-ENOTDIR 类型/尾斜杠、
 *       -EEXIST O_CREAT|O_EXCL 已存在、-ELOOP O_NOFOLLOW 命中符号链接、
 *       -ENODEV 未登记设备、-ENOMEM 分配失败及后端 walk/create/truncate 透传），
 *       `*out = nullptr`，dentry 无残留变化；不可重试需修正参数/flags。
 * O_APPEND 只记进 file->f_flags；f_pos 保持 0，append 语义在 `vfs_write` 里兑现。 */
int vfs_open(vfs_view_t* view, const vfs_path_at_t& at,
             const vfs_open_opts& opts, file_t** out);

/* ── 建目录 ──
 * 父目录必须存在且是目录；名字为 "." / ".." → -EINVAL；已存在 → -EEXIST。
 * 成功 0，失败 -errno。（0.2.0 无权限检查：mode 只落在 inode 的权限位里。） */
int vfs_mkdir(vfs_view_t* view, const path_t* base, const char* path,
              uint32_t mode);

/* ── 建设备 / 普通文件节点（M6-3，0.2.0 空桩）──
 * 类型白名单：S_IFREG / S_IFCHR / S_IFBLK；FIFO / SOCK / 目录 / 其他
 * → -EOPNOTSUPP。名字语义同 vfs_mkdir（"." / ".." → -EINVAL、已存在 →
 * -EEXIST、父不存在 → -ENOENT）。rdev 原样落进 inode->i_rdev。
 * 成功 0，失败 -errno。设备节点只建 inode；打开由 open 层拒绝（-ENODEV）。 */
/* 成功 0；失败负 errno（-EINVAL 参数/名字 "."/".."、-EOPNOTSUPP 类型非白名单/
 * 后端无 mknod、-EEXIST 已存在、-ENOENT 父不存在、-ENOMEM/-ENAMETOOLONG 及
 * 后端透传）；失败不创建目录条目/节点；不可重试需修正入参。 */
int vfs_mknod(vfs_view_t* view, const vfs_path_at_t& at,
              uint32_t mode, uint32_t rdev);

/* ── 删名字 ──
 * unlink 对目录 → 后端 -EISDIR；rmdir 对非目录 → -ENOTDIR、非空 → -ENOTEMPTY。
 * 名字为 "." / ".." → -EINVAL。成功后 dentry 立刻 `d_drop`（负项/摘链在本
 * 同一把 s_vfs_lock(write) 内生效，lookup 看不到「指向已删 inode 的幽灵」）。 */
int vfs_unlink(vfs_view_t* view, const path_t* base, const char* path);
int vfs_rmdir (vfs_view_t* view, const path_t* base, const char* path);

/* ── 数据面 ──
 * 语义：REG 的 read 取 `i_rwsem` 共享、write 取独占（跨整次调用）；
 * 非 REG（console 等）跳过 i_rwsem，由 fops 自己串行。
 * f_pos 只在本层推进（fops 只读快照），返回短读写字节数 / -errno。 */
int64_t vfs_read (file_t* f, void* kbuf, uint64_t len);
int64_t vfs_write(file_t* f, const void* kbuf, uint64_t len);

/* ── 定位 ──
 * whence ∈ {SET, CUR, END}；结果 < 0 → -EINVAL；允许越过 EOF（稀疏洞）。
 * 目录也允许 lseek（Linux 行为；0.2.0 的目录 f_pos 只给 getdents 用）。 */
int64_t vfs_lseek(file_t* f, int64_t off, int whence);

/* ── 元数据 ──
 * 只从 inode 组 `sparrow_stat`（布局是 ABI，见 abi/usercall_abi.h）；
 * 一次 i_lock 内拷快照，不睡眠、不分配。st_blocks 按 4K 页计（页数 * 8）。 */
int vfs_fstat(file_t* f, sparrow_stat* out);

/* ── 按路径元数据（0.2.0.2 J4 / §0 D-f）──
 * 路径 → inode → `sparrow_stat`，是 `vfs_fstat` 的路径版；填充逻辑与
 * `vfs_fstat` 共享同一个 `fill_stat`（open.cpp 文件内）。
 *   · `path` 空（nullptr 或 ""）：必须带 `AT_EMPTY_PATH`，否则 -ENOENT；
 *     带则取 `base->dentry->d_inode`（base / dentry / inode 空 → -ENOENT），
 *     即 Linux `newfstatat(AT_FDCWD, "", …, AT_EMPTY_PATH)` 的 cwd 分支。
 *   · `path` 非空：`vfs_path_walk`；带 `AT_SYMLINK_NOFOLLOW` 时不展开最终
 *     符号链接（stat 链接本身），否则跟随；walk 成功后 fill_stat、path_put。
 *   · `AT_NO_AUTOMOUNT` 接受并忽略（0.2 没有自动挂载）；白名单外的位
 *     （如 `AT_REMOVEDIR`）→ -EINVAL。syscall 层已按 D-f 拦一次，这里防御。
 *   · 不取 `s_vfs_lock`（只读、不碰目录真相，与 `vfs_truncate` 同口径）；
 *     `fill_stat` 内部取 `i_lock` 叶锁。
 * 成功 0，失败 -errno。 */
/* 成功 0 并填 *out；失败负 errno（-EINVAL 参数/flags 白名单外/尾斜杠名、
 * -ENOENT 空路径无 AT_EMPTY_PATH 或不存在、-ENOTDIR/-ENAMETOOLONG/-ELOOP/
 * -ENOMEM 及后端透传）；失败不写 *out，无副作用；不可重试需修正路径/flags。 */
int vfs_stat(vfs_view_t* view, const vfs_path_at_t& at,
             uint32_t flags, sparrow_stat* out);

/* ── 按路径设置属主（0.2.1 B3 溶解器最小钩子）──
 * 路径解析**不跟随最终符号链接**（与 unlink 同名语义）；目标必须存在。
 * 在 `s_vfs_lock(write)` 下 walk，取 inode，`i_lock` 内写 i_uid/i_gid；
 * 不新增锁、不改变锁序。成功 0，失败 -errno。供 initramfs 溶解器在
 * vfs_mkdir / vfs_open 之后落 image inode 的非零 uid/gid（当前配置恒 0，
 * 但接口保持完整正确）。 */
int vfs_set_owner(vfs_view_t* view, const vfs_path_at_t& at,
                  uint32_t uid, uint32_t gid);

/* ── 按路径截断（M2-5）──
 * 内部 `vfs_path_walk` 跟随最终对象 → REG 校验 → `i_rwsem`(write) → `i_op->truncate`。
 * 目录 → -EISDIR；非 REG（且非目录）→ -EINVAL；后端无 truncate → -EOPNOTSUPP。
 * 成功 0，失败 -errno。 */
int vfs_truncate(vfs_view_t* view, const path_t* base, const char* path,
                 uint64_t size);

/* ── 按路径启用 swap 窗口（0.2.3 阶段 4，research R7.1）──
 * 解析 path 得到 inode：
 *   · S_IFBLK 节点：取 i_rdev → weak bdev_lookup_inode(rdev) 取共享 bdev inode
 *     （不直接调 tmpfs 节点的 i_op），再调 bdev inode 的 i_op->swapon；
 *     未登记 rdev → -ENODEV；不持任何 VFS/自旋锁调回调（回调可睡眠/kblk）。
 *   · S_IFREG：直接调该 inode 的 i_op->swapon（tmpfs nullptr → -EOPNOTSUPP；
 *     swapfile over RavenFS 留 0.2.6）。
 *   · 其他类型 → -EOPNOTSUPP；flags 非 0 → -EINVAL。
 * 返回：0 成功；负 errno（路径/参数错误、-ENODEV、-EOPNOTSUPP、后端透传）。
 * 不启动自动回收、不写 swapoff 运行期入口。 */
int vfs_swapon(vfs_view_t* view, const vfs_path_at_t& at, uint64_t flags);

/* R7 命名的绝对/相对根路径便利重载（base=nullptr，按 view 根解析）。 */
inline int vfs_swapon(vfs_view_t* view, const char* path, uint64_t flags)
{
    const vfs_path_at_t at{nullptr, path};
    return vfs_swapon(view, at, flags);
}

/* ── 按路径停用 swap 窗口（0.2.3）──
 * 与 vfs_swapon 同构：`s_vfs_lock(shared)` 内 walk 并取 rdev / inode 引用，
 * 锁外调用后端回调（回调可睡眠/做 kblk/FPA）：
 *   · S_IFBLK 节点：取 i_rdev → weak bdev_lookup_inode(rdev) 取共享 bdev
 *     inode，再调其 i_op->swapoff；未登记 rdev → -ENODEV；
 *   · S_IFREG：直接调该 inode 的 i_op->swapoff（tmpfs nullptr →
 *     -EOPNOTSUPP；swapfile over RavenFS 留后续切片）；
 *   · 其他类型 → -EOPNOTSUPP；flags 非 0 → -EINVAL；路径不存在 → -ENOENT。
 * 返回：0 成功；负 errno（路径/参数错误、-ENODEV、-EOPNOTSUPP、后端透传）。
 * 不停止 kswapd。 */
int vfs_swapoff(vfs_view_t* view, const vfs_path_at_t& at, uint64_t flags);

inline int vfs_swapoff(vfs_view_t* view, const char* path, uint64_t flags)
{
    const vfs_path_at_t at{nullptr, path};
    return vfs_swapoff(view, at, flags);
}

/* ── 按路径预分配 / 打洞（M6-1）──
 * 语义（后续 syscall 用 fd 包一层即可）：
 *   · mode 白名单：0、FALLOC_FL_KEEP_SIZE、FALLOC_FL_PUNCH_HOLE|KEEP_SIZE；
 *     其余 → -EOPNOTSUPP；
 *   · len == 0 → -EINVAL；off + len 溢出 → -EFBIG；
 *   · 路径解析**跟随最终符号链接**（同 vfs_truncate）；目录 → -EISDIR；
 *     非 REG（CHR/BLK/…）→ -ENODEV；
 *   · 取 inode 的 i_rwsem(write) 后调 i_op->fallocate；成功 0 / -errno。 */
struct vfs_falloc_spec {
    uint32_t mode;    /* FALLOC_FL_* 白名单 */
    uint64_t off;     /* 起始偏移 */
    uint64_t len;     /* 长度（>0，off+len 无溢出） */
};

/* 成功 0；失败负 errno（-EOPNOTSUPP 坏 mode/后端无 fallocate、-EINVAL len==0、
 * -EFBIG off+len 溢出、-EISDIR 目录、-ENODEV 非 REG、walk/后端透传）；参数
 * 错误优先于路径解析；失败不改 inode/分配状态；不可重试需修正参数。 */
int vfs_fallocate(vfs_view_t* view, const vfs_path_at_t& at,
                  const vfs_falloc_spec& spec);

/* ── fd 版截断 / 预分配（0.2.0.2 J5）──
 * 与路径版共享同一段 inode 校验（truncate_inode / fallocate_inode，open.cpp
 * 文件内）：类型 / 后端能力 / i_rwsem(write) / 参数白名单完全同源。
 *   · f 或 f->f_inode 为空 → -EINVAL；
 *   · vfs_fallocate_at 的参数校验：坏 mode → -EOPNOTSUPP、len==0 →
 *     -EINVAL、off+len 溢出 → -EFBIG（与路径版同口径）。
 * 成功 0，失败 -errno。 */
int vfs_ftruncate(file_t* f, uint64_t size);
int vfs_fallocate_at(file_t* f, uint32_t mode, uint64_t off, uint64_t len);

/* ── 显式偏移读写（0.2.0.2 J5 / §0 D-e / D-g）──
 * 不改 `file_ops`：在栈上 placement-new 一个临时 `file_t` 快照（同 inode /
 * f_op / f_private / f_flags，`f_pos = off`，自带独立 `f_lock`），喂给
 * `vfs_read` / `vfs_write`。真实 file 的 `f_pos` 不出现在调用链上，
 * 快照不持 inode 引用、不参与 `f_count`。
 *   · `pwrite` 的快照清掉 `O_APPEND`：位置只由 off 决定（D-g），不看
 *     `f_pos` / `i_size`；两条写路径各自只有一种位置来源。
 *   · `off > INT64_MAX`（按 int64 为负）→ -EINVAL。
 * 返回短读写字节数 / -errno（与 vfs_read / vfs_write 同口径）。 */
int64_t vfs_pread(file_t* f, void* kbuf, uint64_t len, uint64_t off);
int64_t vfs_pwrite(file_t* f, const void* kbuf, uint64_t len, uint64_t off);

/* ── 按路径 statfs（M6-2）──
 * 路径解析**跟随最终符号链接**；空路径（nullptr 或 ""）按 view 根，忽略 base。
 * 跨挂载时取路径最终所在 mount 的 `mnt_sb`；后端无 statfs → -EOPNOTSUPP；
 * 无 view / 无根 / 路径不存在 → -ENOENT；out 为空 → -EINVAL。
 * 成功返回 0，`*out` 由后端填满（sparrow_statfs 是 ABI 布局）。
 * 后续 syscall 用 path 包一层即可。 */
int vfs_statfs(vfs_view_t* view, const path_t* base, const char* path,
               sparrow_statfs* out);

/* ── fsync（M2-5）──
 * `f_op->fsync` 为空（tmpfs 常态）→ 0；否则透传后端返回值。
 * f 为空 → -EINVAL。 */
int vfs_fsync(file_t* f);

/* ── ioctl（M6-3；0.2.2.5 S3 接通 f_op->ioctl）──
 * vfs_ioctl_kbuf：核心分派，kbuf 是内核 staging（调用方/后端约定长度 len，
 * 输出 out_len）；f 为空 → -EINVAL；无 f_op/ioctl 回调 → -ENOTTY；否则透传
 * f_op->ioctl 的 0/-errno。用户内存拷贝由 syscall 层负责。
 * vfs_ioctl：保留旧签名（tmpfs 旧测试/兼容）；f 空 -EINVAL；无回调 -ENOTTY；
 * 有回调时用 8 B 栈 staging 调分派（arg 非 0 时把 out_len 字节拷到 arg 指向
 * 的内核可写缓冲；不用于用户指针）。 */
struct vfs_ioctl_buf {
    void*     kbuf;    /* 内核 staging 缓冲 */
    uint32_t  len;     /* kbuf 可用字节数 */
    uint32_t* out_len; /* 输出字节数，可 nullptr */
};

/* 成功返回值由后端给出（0 或后端约定非负，*out_len 写实际字节数）；失败负
 * errno（-EINVAL f/buf 空或 kbuf 空/len 0、-ENOTTY 无 f_op/ioctl 回调、后端
 * 透传）；无副作用由后端定义；不可重试需修正参数。 */
int vfs_ioctl_kbuf(file_t* f, uint32_t cmd, const vfs_ioctl_buf* buf);
int vfs_ioctl(file_t* f, uint64_t cmd, uint64_t arg);
