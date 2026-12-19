#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/tmpfs_dir.h — tmpfs 目录真相：树 + 链双索引（0.2.0，M2-1）
 *
 * 这是 tmpfs 的**目录真相**，不是 dcache（§2 / §4.4）：
 *   · `by_name`（红黑树，按名字）—— lookup / 增删 / 改名；
 *   · `by_off`（创建序侵入链）—— getdents64 的稳定遍历次序；
 *   · `d_off` 目录内单调、不复用；`.` 固定 1、`..` 固定 2，真实条目从 3 起。
 *
 * 名字上限由 `sb->s_max_name_len` 决定（tmpfs 255 / RavenFS 552），本结构只
 * 用 `uint16_t` 承载长度，不写死 255。
 *
 * `.` / `..` 不在目录真相里存条目：它们在 M5-2 的 getdents 里按 d_off=1/2
 * 合成（`.` 取本 inode，`..` 取 `parent_ino`）。
 *
 * 锁：M2-1 无锁（单线程 bring-up）；M2-3 起由 `sb->s_vfs_lock` 串行化。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "lib/Ktemplats.h"
#include "vfs/vfs_types.h"   /* inode_t 前向声明 */

/* 一条目录条目。名字副本 + 目标 inode 引用都归条目自己；删除时一并释放。 */
struct tmpfs_dirent_t {
    uint64_t  d_off;         /* [软] 目录内稳定 cookie（getdents 用） */
    inode_t*  target;        /* [冻] 目标 inode；条目持有其一个引用 */
    uint16_t  name_len;      /* [冻] 字节数（不含 NUL）；0 非法 */
    char*     name;          /* [冻] 后端拥有的 NUL 结尾副本 */
    Ktemplats::RBIntrusiveNode   by_name;  /* [软] 名字树节点 */
    Ktemplats::ListIntrusiveNode by_off;   /* [软] 创建序链节点 */
};

/* 名字比较：先按公共前缀 memcmp，再按长度（短者在前）。
 * 返回 <0 / 0 / >0，供 RBTreeIntrusive 的键比较用。 */
int tmpfs_dirent_name_cmp(const tmpfs_dirent_t& a, const tmpfs_dirent_t& b);

/* by_name 节点的 offsetof 回投（照 vfs/dentry.h 的同款写法）。 */
struct tmpfs_dirent_name_hooks {
    static Ktemplats::RBIntrusiveNode& node(tmpfs_dirent_t& n) { return n.by_name; }
    static tmpfs_dirent_t& owner(Ktemplats::RBIntrusiveNode& x) {
        return *reinterpret_cast<tmpfs_dirent_t*>(
            reinterpret_cast<char*>(&x) - offsetof(tmpfs_dirent_t, by_name));
    }
};

struct tmpfs_dirent_off_hooks {
    static Ktemplats::ListIntrusiveNode& node(tmpfs_dirent_t& n) { return n.by_off; }
    static tmpfs_dirent_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<tmpfs_dirent_t*>(
            reinterpret_cast<char*>(&x) - offsetof(tmpfs_dirent_t, by_off));
    }
};

/* 一个目录 inode 的全部条目索引（挂在 tmpfs_inode_t 的 union 里）。 */
struct tmpfs_dir_t {
    Ktemplats::RBTreeIntrusive<tmpfs_dirent_t, tmpfs_dirent_name_hooks,
                               tmpfs_dirent_name_cmp> by_name;
    Ktemplats::ListIntrusive<tmpfs_dirent_t, tmpfs_dirent_off_hooks> by_off;
    uint64_t  next_off;      /* [软] 下一个 d_off；从 3 起 */
    uint32_t  nr_entries;    /* [软] 当前条目数（= dir inode 的 i_size） */

    /* `..` 的 d_ino（M5-2 getdents 合成用）。根目录 = 自己。
     * 维护点只有三处：init_dir（= i_ino）、mkdir（= 父 i_ino）、
     * rename 跨父移动目录（= 新父 i_ino）；同目录改名 / 替换目标 / 删除不动。 */
    uint64_t  parent_ino;
};

/* ── 目录操作（dir 必须是 DIR inode；错误返回 0 / -errno）──
 *
 * tmpfs_dir_find：只查名字树，返回裸指针（**不取引用**）。
 *   name_len == 0 / > sb->s_max_name_len / dir 不是目录 → nullptr。
 *
 * tmpfs_dir_add：名字已存在 → -EEXIST；空名/超长 → -EINVAL / -ENAMETOOLONG。
 *   成功：条目持 target 一个引用，d_off = next_off++，dir->i_size = nr_entries。
 *   失败回滚（释放已分配的名字/条目，不动 next_off）。
 *
 * tmpfs_dir_del：摘两链、放 target 引用、释放名字与条目，
 *   dir->i_size = --nr_entries。条目本来就摘了 → -ENOENT。 */
tmpfs_dirent_t* tmpfs_dir_find(inode_t* dir, const char* name, uint16_t name_len);
int tmpfs_dir_add(inode_t* dir, inode_t* target, const char* name,
                  uint16_t name_len, tmpfs_dirent_t** out);
int tmpfs_dir_del(inode_t* dir, tmpfs_dirent_t* de);

/* ── rename 用的三段式（M4-3）──
 *
 * 跨目录改名必须「先分配、后改真相」：prepare 可能 -ENOMEM，此时任何目录
 * 条目都还没动；commit 在名字已检查后只做链操作，不分配。
 *
 * tmpfs_dir_prepare：预分配一条目录条目（名字副本 + target 引用），不插入
 *   任何索引。成功 *out 带名字所有权与 target 的一个引用；失败 *out=nullptr。
 *
 * tmpfs_dir_commit：把 prepare 的条目插入 dir 的 by_name / by_off；成功
 *   d_off = next_off++、nr_entries++、dir->i_size 更新。失败（名字已存在 /
 *   非法 / 条目已在索引里）不插入，调用者随后 discard。
 *
 * tmpfs_dir_discard：释放 prepare 的条目（放 target 引用、释放名字与条目）。
 *
 * tmpfs_dir_rename_take：同目录原位改名。erase by_name → 换名字（**接管**
 *   new_name 所有权）→ insert；d_off / by_off 位置保持不动。失败（新名字已
 *   存在 / 节点不在树里）不改变树，new_name 仍归调用者。 */
int  tmpfs_dir_prepare(inode_t* target, const char* name, uint16_t name_len,
                       tmpfs_dirent_t** out);
int  tmpfs_dir_commit(inode_t* dir, tmpfs_dirent_t* de);
void tmpfs_dir_discard(tmpfs_dirent_t* de);
int  tmpfs_dir_rename_take(inode_t* dir, tmpfs_dirent_t* de,
                           char* new_name, uint16_t new_len);

/* 销毁目录 inode 前清空条目：逐条摘两链、放目标 inode 引用、释放名字与节点。
 * 删除单个条目有 unlink/rmdir 路径；这里只用于「目录 inode 本身要销毁」的
 * 收尾（umount / 整目录回收），保证 tmpfs_dirent 不随 inode 一起泄漏。 */
void tmpfs_dir_destroy_all(inode_t* dir);

/* ── getdents64 后端（M5-2）──
 *
 * 把 `file->f_pos` 之后（不含）的目录条目填进内核 staging 块 `kbuf`：
 *   · 合成 `.`（d_off=1, d_ino=dir->i_ino, DT_DIR）与 `..`（d_off=2,
 *     d_ino=dir 的 parent_ino, DT_DIR）；
 *   · 真实条目按 `by_off` 创建序，取第一个 `d_off > f_pos` 起逐条填；
 *   · d_type = target->i_mode >> 12，d_name 带 NUL，d_reclen 8 字节对齐。
 *
 * 返回写入字节数（≥ 0）/ -errno：
 *   · 非 DIR → -ENOTDIR；kbuf 空 → -EINVAL；
 *   · 一条都放不下 → -EINVAL；已写部分后下一项放不下 → 返回已写字节。
 *
 * 不推进 `f_pos`（归 `vfs_getdents`）；不打印、不取 s_vfs_lock（VFS 事务层持有）。 */
int tmpfs_getdents(inode_t* dir, file_t* file, void* kbuf, uint32_t cap);
