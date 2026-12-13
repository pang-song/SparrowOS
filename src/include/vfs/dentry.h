#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/dentry.h — 路径缓存对象（0.2.0，M1-1 只做对象存储）
 *
 * dentry 是**缓存**，不是目录真相：目录条目属于后端（tmpfs_dir / RavenFS
 * B+ 树），dentry 可以随时被回收而不改变用户可见事实。
 *
 * 身份键：`(d_sb, d_parent->d_inode->i_ino, d_name)`；根 dentry 没有父键，
 * 不进 dcache 哈希，由 sb/mount 直接钉住（§3.5）。
 *
 * 本包边界：只提供分配 / 引用计数 / 释放。哈希桶插入、LRU、父链 d_subdirs
 * 的挂摘、别名链挂接、dput 的「归零后进 LRU」全部归 M1-2，本文件只把
 * 对应的侵入节点字段摆好。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "vfs/vfs_types.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

/* d_subdirs 的 hooks 类型必须在 dentry_t 定义前可见（模板实参）。 */
struct dentry_alias_hooks;
struct dentry_child_hooks;
struct dentry_hash_hooks;
struct dentry_lru_hooks;
struct dentry_sb_hooks;

struct dentry_t {
    uint64_t  d_hash;        /* [软] VFS 名字哈希（FNV-1a，不是 RavenFS XXH64） */
    uint16_t  d_name_len;    /* [冻] 名字字节数（不含 NUL） */
    uint16_t  d_flags;       /* [软] DCACHE_NEW / DCACHE_NEGATIVE；是否入哈希看
                              *      d_hash_node 链，不另设标志 */
    char*     d_name;        /* [冻] 缓存自己的名字副本（NUL 结尾） */
    struct dentry_t* d_parent;   /* [冻] 强引用：子持有父，保证路径可回溯 */
    struct inode_t*  d_inode;    /* [冻] 正项非空；负项为 null */
    struct superblock_t* d_sb;   /* [冻] 所属 sb（哈希表/回收用） */

    uint32_t  d_count;       /* [冻] 活动引用（path/cwd/mount）；dcache 本身不计 */
    uint32_t  d_mount_count; /* [软] 跨所有 view，以本 dentry 为挂载点的 mount 数 */
    spinlock_cpp_t d_lock;   /* [软] 保护 d_count/d_mount_count/d_flags/d_inode */

    Ktemplats::ListIntrusiveNode d_hash_node;   /* [软] 全局哈希桶链 */
    Ktemplats::ListIntrusiveNode d_lru_node;    /* [软] 全局未使用 LRU */
    Ktemplats::ListIntrusiveNode d_sb_node;     /* [软] sb->s_dentries 拥有链 */
    Ktemplats::ListIntrusiveNode d_child_node;  /* [软] 父的 d_subdirs */
    Ktemplats::ListIntrusiveNode d_alias_node;  /* [软] inode 的别名链 */
    Ktemplats::ListIntrusive<dentry_t, dentry_child_hooks> d_subdirs; /* [软] 子链 */
};

/* ── hooks：一律 offsetof 回投（照 ummu/host.h 的 binding_*_hooks 写法）── */
struct dentry_alias_hooks {
    static Ktemplats::ListIntrusiveNode& node(dentry_t& n) { return n.d_alias_node; }
    static dentry_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<dentry_t*>(
            reinterpret_cast<char*>(&x) - offsetof(dentry_t, d_alias_node));
    }
};
struct dentry_child_hooks {
    static Ktemplats::ListIntrusiveNode& node(dentry_t& n) { return n.d_child_node; }
    static dentry_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<dentry_t*>(
            reinterpret_cast<char*>(&x) - offsetof(dentry_t, d_child_node));
    }
};
struct dentry_hash_hooks {
    static Ktemplats::ListIntrusiveNode& node(dentry_t& n) { return n.d_hash_node; }
    static dentry_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<dentry_t*>(
            reinterpret_cast<char*>(&x) - offsetof(dentry_t, d_hash_node));
    }
};
struct dentry_lru_hooks {
    static Ktemplats::ListIntrusiveNode& node(dentry_t& n) { return n.d_lru_node; }
    static dentry_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<dentry_t*>(
            reinterpret_cast<char*>(&x) - offsetof(dentry_t, d_lru_node));
    }
};
struct dentry_sb_hooks {
    static Ktemplats::ListIntrusiveNode& node(dentry_t& n) { return n.d_sb_node; }
    static dentry_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<dentry_t*>(
            reinterpret_cast<char*>(&x) - offsetof(dentry_t, d_sb_node));
    }
};

/* ── 生命期入口（M1-1）──
 * 分配约定：vfs_dentry_alloc 返回即带 1 个引用（d_count = 1），调用者拥有；
 * 若给了 parent，同时对 parent 取一个强引用。
 *
 * vfs_dentry_get  —— d_count++（持 d_lock）。
 * vfs_dentry_free —— 只释放名字 + 对象存储；前置条件：d_count == 0 且已从
 *                    所有侵入链摘下（哈希/LRU/sb/父/别名）。父引用在此递减；
 *                    父 d_count 归零时**不递归释放**——那属于 M1-2 的 dput
 *                    （归零后先进 LRU，由回收路径统一处理，且必须「先子后父」）。 */
dentry_t* vfs_dentry_alloc(superblock_t* sb, dentry_t* parent,
                           const char* name, uint16_t name_len);
void      vfs_dentry_get(dentry_t* d);
void      vfs_dentry_free(dentry_t* d);
