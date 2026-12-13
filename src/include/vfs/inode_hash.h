#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode_hash.h — 全局 inode 身份表（0.2.0，M1-2）
 *
 * 全局单表（不随 sb 分桶）：键 = `(i_sb, i_ino)`，先比 sb 指针再比号。
 * sb 只持 `s_inodes` 拥有链，供 umount 时把本 sb 的 inode 从全局表摘干净。
 *
 * 本表**不持引用**：inode 的生命期由 i_count / i_nlink 驱动，
 * `inode_hash_add` 只登记身份，`vfs_inode_put` 归零销毁前会先摘表。
 *
 * 锁（LockDiscipline §3.2 / §五）：`g_inode_hash.lock` 保护全局桶链 +
 * nr_inodes + `sb->s_inodes`；与 `g_dcache.lock` 同级、两者不嵌套。
 * 临界区内只做链操作，不分配/不释放内存。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/vfs_types.h"
#include "vfs/inode.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct inode_hash_t {
    Ktemplats::ListIntrusive<inode_t, inode_hash_hooks>* buckets; /* [软] 全局桶数组 */
    uint32_t bucket_count; /* [软] 建议 64/256 */
    uint32_t nr_inodes;    /* [软] 泄漏测试用 */
    spinlock_cpp_t lock;   /* [软] 保护全局桶链 + sb->s_inodes */
};

extern inode_hash_t g_inode_hash;

/* 幂等：bucket_count 已非 0 时只返回。 */
void inode_hash_init(uint32_t bucket_count);

/* 命中 +1 引用；miss 返回 nullptr。 */
inode_t* inode_hash_find(superblock_t* sb, uint64_t ino);

/* 按 (i_sb, i_ino) 入桶，同时挂 i_sb->s_inodes；已挂则幂等返回。 */
void inode_hash_add(inode_t* ino);

/* 两链都摘；从未挂过返回 false。 */
bool inode_hash_remove(inode_t* ino);

/* 遍历 sb->s_inodes 逐条摘除，返回条数。 */
int inode_hash_drain_sb(superblock_t* sb);
