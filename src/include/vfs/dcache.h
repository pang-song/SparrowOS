#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/dcache.h — 全局 dentry 缓存（0.2.0，M1-2）
 *
 * dcache 是**全局单表**（不随 sb / view 复制），键 = `(d_sb,
 * d_parent->d_inode->i_ino, d_name)`；sb 只持 `s_dentries` 这条**拥有链**，
 * 供 umount 时把本 sb 的 dentry 从全局表里摘干净（§3.5 语义 8）。
 *
 * 根 dentry（`d_parent == nullptr`）没有父键，**不入哈希桶**，只挂
 * `sb->s_dentries`，由 sb/mount 钉住（§3.5 语义 1）。
 *
 * 哈希只选桶，正确性靠键比较：名字哈希是 VFS 自己的 FNV-1a
 * （16777619 / 2166136261），**不是** RavenFS 盘上的 XXH64。
 *
 * 状态：是否入哈希只看 `d_hash_node.linked`，不另设标志（§3.5）。
 *
 * 锁（LockDiscipline §3.2 / §五）：
 *   · `g_dcache.lock` 保护全局桶链 + LRU + nr_entries + `sb->s_dentries`；
 *   · `d_lock` 保护 d_count/d_flags/d_inode；锁序 `dcache->lock > d_lock`；
 *   · **反向禁止**：dput 归零后必须先放 `d_lock` 再拿 `dcache->lock`；
 *   · 临界区内只做链操作，不分配/不释放内存（先摘链、出锁后 free）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/vfs_types.h"
#include "vfs/dentry.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct dcache_t {
    Ktemplats::ListIntrusive<dentry_t, dentry_hash_hooks>* buckets; /* [软] 全局桶数组 */
    uint32_t bucket_count;  /* [软] 纯索引形态，可换 */
    uint32_t nr_entries;    /* [软] 当前在哈希里的 dentry 数（泄漏测试用；根不计） */
    Ktemplats::ListIntrusive<dentry_t, dentry_lru_hooks> lru; /* [软] 全局未使用链 */
    spinlock_cpp_t lock;    /* [软] 保护桶 + LRU + 计数 + sb->s_dentries */
};

extern dcache_t g_dcache;

/* 幂等：bucket_count 已非 0 时只返回（首次调用在并发开始之前）。 */
void dcache_init(uint32_t bucket_count);

/* 命中 +1 引用（d_count++）；miss 返回 nullptr。
 * parent 必须有 d_inode（否则没有父键，按 miss 处理）；根下查子项即可。 */
dentry_t* d_lookup(superblock_t* sb, dentry_t* parent,
                   const char* name, uint16_t name_len);

/* 实例化并入缓存：ino 可为 nullptr（负项）。
 *
 * 同键唯一性：在 g_dcache.lock 内按 (d_sb, d_parent->d_inode->i_ino,
 * d_name) 复查；若已有同键 dentry（canonical），不发布 d，返回 canonical，
 * 并为调用者额外取一个 dentry 引用（调用方用完 dput(canonical)）。
 * 所有权：调用方交进来的 ino 引用始终被 d_add 消费——无冲突时转交 d/alias；
 * 冲突时若 canonical 是负项且 ino 非空则原地转正（ino 所有权转给 canonical），
 * 否则在锁外 vfs_inode_put(ino) 释放。冲突时 d 仍保持未入链状态，调用方
 * 仍需 dput(d)。无冲突返回 d（调用方原有引用不变）。
 * 已挂（d_hash_node / d_sb_node 任一 linked）→ 直接返回 d，不重复挂。 */
dentry_t* d_add(dentry_t* d, inode_t* ino);

/* 兜底清理：按 (sb, parent->d_inode->i_ino, name) 摘掉同键的其余 dentry
 * （keep 可为 nullptr/指定保留项），用于 unlink/rmdir 成功后清理历史重复项。
 * 只读/摘链在 g_dcache.lock 内完成，dput/vfs_inode_put 在锁外；不改正常唯一键。 */
void dcache_drop_duplicates(superblock_t* sb, dentry_t* parent,
                            const char* name, uint16_t name_len,
                            dentry_t* keep);

/* 负项 / NEW → 正项（M2-3b）：置 d_inode=ino，清 DCACHE_NEGATIVE|DCACHE_NEW，
 * 未挂别名链时补挂 ino->i_dentry_aliases。**接管 ino 的那一个引用**（与
 * d_add 同口径：不再额外 vfs_inode_get，d_drop / dput 时释放）。
 *
 * 只做「状态 + 别名」，不动哈希桶与父链：
 *   · 「已入哈希的负项」原地变正项，身份键不变（这是 O_CREAT 命中负项的路径，
 *     入桶由 walk 里那次 d_add(cand, nullptr) 完成）；
 *   · 「NEW 候选」只差一条别名边——调用者若要发布，仍须自己 d_add 一次
 *     （d_add 的别名 push 对已 linked 的节点返回 false，不会双挂）。 */
void d_instantiate(dentry_t* d, inode_t* ino);

/* 从全局表摘干净（桶 / s_dentries / 父 d_subdirs / inode 别名链 / LRU），
 * 丢 d_inode 引用，置 DCACHE_NEW；对象本身不释放。 */
void d_drop(dentry_t* d);

void dget(dentry_t* d);   /* d_lock 内 d_count++ */

/* 引用归零：
 *   · 已入哈希 → 进 LRU（对象保留，可被回收）；
 *   · 未入哈希 → 摘完链后 vfs_dentry_free（父引用在 free 内走 dput）。 */
void dput(dentry_t* d);

/* 摘掉本 sb 全部 dentry（先收集再摘，锁外 free），返回实际摘掉条数。
 * 要求此时无活动引用（d_count == 0）；有引用的跳过并继续。 */
int dcache_drain_sb(superblock_t* sb);

/* ── 缓存回收（M7-1）──
 * 从 LRU 摘最多 nr 个 d_count==0 的 dentry：摘哈希桶 / s_dentries / 父
 * d_subdirs / inode 别名 / LRU，锁外 vfs_inode_put + vfs_dentry_free。
 * 返回实际摘掉条数。根 dentry（无父、被 sb 钉住）不会进 LRU，天然不摘。
 * 调用者不持 g_dcache.lock。
 *
 * 父链「先子后父」：free 子会 dput(parent)，父归零后进 LRU，由下一轮处理；
 * 因此单次调用可能看不到刚进 LRU 的父，重复调用 / prune_all 才会收敛。 */
int dcache_prune_unused(uint32_t nr);

/* 反复调用 dcache_prune_unused，直到某一轮摘掉 0 条（LRU 空或剩余全被引用）。
 * 返回累计摘掉条数；每轮 0 即停，不会无限循环。 */
int dcache_prune_all(void);

/* ── rename 的缓存迁移（M4-3）──
 * 把**已入哈希的正项** dentry 迁到新父 / 新名字：摘旧桶 → 摘 LRU / 旧父
 * d_subdirs → 换 name/parent → 重算 `(d_sb, 新父 ino, 新名)` 哈希 → 重插桶
 * 与新父 d_subdirs。`nr_entries` 先减后加，保持不变。
 *
 * 前置：d 已入哈希、`d->d_parent != nullptr`、`new_parent->d_inode != nullptr`；
 * dcache 已初始化。不满足 → -EINVAL（仍不改任何链）。
 *
 * `new_name` 必须是调用者 `new char[len+1]` 分配、NUL 结尾；**成功时本函数
 * 接管所有权**（成为 d->d_name，旧名字在锁外 delete[]）。失败时不接管、
 * 不释放——调用者自行 `delete[]`。
 *
 * 锁序：只在 `g_dcache.lock` 内改桶 / LRU / 父链 / d_hash / d_parent / d_name；
 * 不嵌套 `d_lock`。旧父 → 新父的引用转移：进锁前 `vfs_dentry_get(new_parent)`，
 * 出锁后 `dput(old_parent)`（同父也成对，净变化为 0）。
 * 不分配、不释放 dentry / inode。 */
int d_move(dentry_t* d, dentry_t* new_parent, char* new_name, uint16_t new_len);
