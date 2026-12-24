/* ────────────────────────────────────────────────────────────────────────
 * vfs/dcache.cpp — 全局 dentry 缓存实现（M1-2 / 0.2.0）
 *
 * 只做「挂链 / 摘链 / 查桶」：d_lookup / d_add / d_drop / dget / dput /
 * dcache_drain_sb。对象存储与引用计数的底层在 object.cpp（vfs_dentry_*），
 * 本文件负责把侵入节点（哈希桶 / LRU / sb 拥有链 / 父 d_subdirs / inode 别名）
 * 摆对位置。
 *
 * 三条不变量（§3.5）：
 *   1. 键 = (d_sb, d_parent->d_inode->i_ino, d_name)；哈希只选桶，命中靠比较；
 *   2. 根 dentry（d_parent == nullptr）不入哈希，只挂 sb->s_dentries；
 *   3. 锁序 dcache->lock > d_lock，禁止反向；临界区内不分配/不释放内存。
 *
 * 分配器：`new T[n]` 走全局 operator new[]（内核 = kpoolmemmgr，宿主 = libstdc++）。
 * 本文件**没有任何 klog 输出**。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include <new>   /* ::operator new[] 声明（内核由 out_surfaces 提供） */

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"   /* EINVAL */

/* wheels.asm 提供的 GPR-only memcmp（宿主测试链接到 libc 同名符号）。 */
extern "C" int memcmp(const void* a, const void* b, size_t n);

dcache_t g_dcache{};   /* 常量初始化：指针/计数为零，spinlock 状态 UNLOCKED */

namespace {

/* ── FNV-1a：VFS 自己的名字哈希，**不是** RavenFS 盘上 XXH64 ── */
constexpr uint64_t FNV_OFFSET_BASIS = 2166136261ull;
constexpr uint64_t FNV_PRIME        = 16777619ull;

uint64_t fnv1a_bytes(uint64_t h, const char* p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        h ^= static_cast<uint8_t>(p[i]);
        h *= FNV_PRIME;
    }
    return h;
}

uint64_t fnv1a_u64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        h ^= static_cast<uint8_t>(v & 0xffu);
        h *= FNV_PRIME;
        v >>= 8;
    }
    return h;
}

/* 选桶用的整键哈希：名字 FNV-1a 再掺入父 inode 号与 sb 指针。
 * 只是索引；正确性永远靠下面的 d_lookup 逐字段比较。 */
uint64_t dcache_key_hash(superblock_t* sb, uint64_t parent_ino,
                         const char* name, uint16_t name_len)
{
    uint64_t h = fnv1a_bytes(FNV_OFFSET_BASIS, name, name_len);
    h = fnv1a_u64(h, parent_ino);
    h = fnv1a_u64(h, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sb)));
    return h;
}

/* 同键比较（调用方持 g_dcache.lock）：sb + 父 inode 号 + 名字长度 + 字节。 */
bool dcache_key_match_locked(dentry_t* cur, superblock_t* sb,
                             uint64_t parent_ino, const char* name,
                             uint16_t name_len) noexcept
{
    if (cur == nullptr) return false;
    if (cur->d_sb != sb) return false;
    if (cur->d_parent == nullptr || cur->d_parent->d_inode == nullptr)
        return false;
    if (cur->d_parent->d_inode->i_ino != parent_ino) return false;
    if (cur->d_name_len != name_len) return false;
    if (cur->d_name == nullptr || name == nullptr) return false;
    return memcmp(cur->d_name, name, name_len) == 0;
}

/* 在桶内找同键 dentry（调用方持 g_dcache.lock；exclude 用于跳过自身）。 */
dentry_t* dcache_find_key_locked(superblock_t* sb, uint64_t parent_ino,
                                 const char* name, uint16_t name_len,
                                 dentry_t* exclude) noexcept
{
    if (sb == nullptr || name == nullptr || name_len == 0 ||
        g_dcache.bucket_count == 0)
        return nullptr;
    const uint32_t idx = static_cast<uint32_t>(
        dcache_key_hash(sb, parent_ino, name, name_len) %
        g_dcache.bucket_count);
    for (dentry_t* cur = g_dcache.buckets[idx].front(); cur;
         cur = g_dcache.buckets[idx].next_of(*cur)) {
        if (cur == exclude) continue;
        if (dcache_key_match_locked(cur, sb, parent_ino, name, name_len))
            return cur;
    }
    return nullptr;
}

/* 把所有侵入链摘干净（哈希桶 / s_dentries / 父 d_subdirs / inode 别名 / LRU），
 * 清 d_inode 并置 DCACHE_NEW；返回被摘下的 inode（调用者在锁外 vfs_inode_put）。
 *
 * 前置：持 g_dcache.lock；d 的 d_count 已是 0（或调用方明确要丢弃）。
 * 全用 linked 位判，未挂的链自然跳过（幂等）。
 *
 * 别名摘除在同一个 g_dcache.lock 临界区、并持 d_lock 时完成：d_inode 与
 * d_alias_node.linked 状态一致，绝不把已摘 inode/dentry 留在别名链上。 */
inode_t* dcache_unlink_all_locked(dentry_t* d)
{
    if (d->d_hash_node.linked && g_dcache.bucket_count != 0) {
        const uint32_t idx = static_cast<uint32_t>(d->d_hash % g_dcache.bucket_count);
        if (g_dcache.buckets[idx].erase(*d) && g_dcache.nr_entries > 0) {
            --g_dcache.nr_entries;
        }
    }

    if (d->d_sb_node.linked && d->d_sb) {
        d->d_sb->s_dentries.erase(*d);
    }

    if (d->d_child_node.linked && d->d_parent) {
        d->d_parent->d_subdirs.erase(*d);
    }

    /* d_inode / d_flags 归 d_lock 保护；此处已是内层，可嵌套取。
     * 先摘 inode 别名边再清 d_inode，确保不会留下指向已摘 inode 的脏节点。 */
    inode_t* ino = nullptr;
    {
        spinlock_interrupt_about_guard g(d->d_lock);
        ino = d->d_inode;
        if (d->d_alias_node.linked && ino) {
            ino->i_dentry_aliases.erase(*d);
        }
        d->d_inode = nullptr;
        d->d_flags = static_cast<uint16_t>(DCACHE_NEW);
    }

    if (d->d_lru_node.linked) {
        g_dcache.lru.erase(*d);
    }

    return ino;
}

} // namespace

/* ════════════════════════════════ init ══════════════════════════════ */

void dcache_init(uint32_t bucket_count)
{
    if (g_dcache.bucket_count != 0) return;   /* 幂等：重复调用只返回 */
    if (bucket_count == 0) return;

    /* 初始化发生在任何并发访问之前，故不持锁（纪律：不持 dcache->lock 分配）。 */
    g_dcache.buckets = new Ktemplats::ListIntrusive<dentry_t, dentry_hash_hooks>[bucket_count];
    g_dcache.bucket_count = bucket_count;
    g_dcache.nr_entries = 0;
}

/* ════════════════════════════════ lookup ════════════════════════════ */

dentry_t* d_lookup(superblock_t* sb, dentry_t* parent,
                   const char* name, uint16_t name_len)
{
    if (!sb || !parent || !name || name_len == 0) return nullptr;
    if (g_dcache.bucket_count == 0) return nullptr;

    /* 父没有 inode 就没有父键：这种 dentry 不入哈希，自然也查不到。 */
    inode_t* parent_ino = parent->d_inode;
    if (!parent_ino) return nullptr;

    dentry_t* hit = nullptr;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);
        hit = dcache_find_key_locked(sb, parent_ino->i_ino, name, name_len,
                                     nullptr);
        /* 命中引用在锁内取：出锁后 inode/dentry 都可能被并发回收。 */
        if (hit) {
            spinlock_interrupt_about_guard dg(hit->d_lock);
            ++hit->d_count;
        }
    }
    return hit;
}

/* ═════════════════════════════════ d_add ════════════════════════════ */

dentry_t* d_add(dentry_t* d, inode_t* ino)
{
    if (!d) return nullptr;

    /* 已挂过：不重复挂（d_hash_node / d_sb_node 任一位可判）。 */
    if (d->d_hash_node.linked || d->d_sb_node.linked) return d;
    if (g_dcache.bucket_count == 0) return d;   /* dcache 未初始化：不发布 */

    const bool root = (d->d_parent == nullptr);
    uint64_t hash = 0;
    if (!root) {
        /* 父键缺失 ⇒ 无法形成身份键；不挂桶（也即不发布）。 */
        if (!d->d_parent->d_inode) return d;
        hash = dcache_key_hash(d->d_sb, d->d_parent->d_inode->i_ino,
                               d->d_name, d->d_name_len);
    }

    dentry_t* canonical = d;
    inode_t* release_ino = nullptr;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);

        /* 同键唯一性复查（与发布同一次 g_dcache.lock 临界区，避免两段非原子）。 */
        dentry_t* ex = nullptr;
        if (!root) {
            ex = dcache_find_key_locked(d->d_sb, d->d_parent->d_inode->i_ino,
                                        d->d_name, d->d_name_len, d);
        }
        if (ex != nullptr) {
            canonical = ex;
            if (ex->d_lru_node.linked) g_dcache.lru.erase(*ex);
            bool ex_positive = false;
            {
                spinlock_interrupt_about_guard dg(ex->d_lock);
                ex_positive = (ex->d_inode != nullptr);
                /* 返回给调用者的引用（与 normal publish 语义对齐）。 */
                ++ex->d_count;
                if (!ex_positive && ino != nullptr) {
                    ex->d_inode = ino;
                    ex->d_flags = static_cast<uint16_t>(
                        ex->d_flags &
                        static_cast<uint16_t>(~(DCACHE_NEGATIVE | DCACHE_NEW)));
                }
            }
            if (!ex_positive && ino != nullptr) {
                /* 负项原地转正：ino 所有权转给 canonical（与 d 一样挂别名）。 */
                ino->i_dentry_aliases.push_back(*ex);
            } else if (ino != nullptr) {
                /* canonical 已是正项/负项与 got 冲突：保留 canonical，
                 * 释放本次新拿到的 ino 引用（锁外 put）。 */
                release_ino = ino;
            }
        } else {
            /* 无冲突：状态位与发布在同一次 g_dcache.lock 内完成，lookup
             * 不会看到半发布状态。 */
            {
                spinlock_interrupt_about_guard dg(d->d_lock);
                d->d_inode = ino;
                if (ino) {
                    d->d_flags = static_cast<uint16_t>(
                        d->d_flags &
                        static_cast<uint16_t>(~(DCACHE_NEGATIVE | DCACHE_NEW)));
                } else {
                    d->d_flags = static_cast<uint16_t>(
                        (d->d_flags | DCACHE_NEGATIVE) &
                        static_cast<uint16_t>(~DCACHE_NEW));
                }
            }
            d->d_hash = hash;
            if (!root) {
                const uint32_t idx =
                    static_cast<uint32_t>(hash % g_dcache.bucket_count);
                if (g_dcache.buckets[idx].push_back(*d)) ++g_dcache.nr_entries;
            }
            if (d->d_sb) d->d_sb->s_dentries.push_back(*d);
            if (d->d_parent) d->d_parent->d_subdirs.push_back(*d);
            /* ino 所有权已由调用者交进来，这里只挂别名（不额外取引用）。 */
            if (ino) ino->i_dentry_aliases.push_back(*d);
        }
    }

    if (release_ino) vfs_inode_put(release_ino);
    return canonical;
}

/* ════════════════════════════ d_instantiate ══════════════════════════ */

void d_instantiate(dentry_t* d, inode_t* ino)
{
    if (!d || !ino) return;

    dentry_t* drop_dup = nullptr;
    inode_t* drop_ino = nullptr;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);

        /* fail-safe 唯一性：若历史/异常状态已经存在同键其它 dentry，
         * 摘掉重复项（dget 保活后锁外 dput），只保留当前实例化的 d。 */
        if (d->d_sb && d->d_parent && d->d_parent->d_inode &&
            d->d_name != nullptr && d->d_name_len != 0 &&
            g_dcache.bucket_count != 0) {
            dentry_t* dup = dcache_find_key_locked(
                d->d_sb, d->d_parent->d_inode->i_ino, d->d_name,
                d->d_name_len, d);
            if (dup != nullptr) {
                drop_dup = dup;
                {
                    spinlock_interrupt_about_guard dg(dup->d_lock);
                    ++dup->d_count;
                }
                drop_ino = dcache_unlink_all_locked(dup);
            }
        }

        if (d->d_lru_node.linked) g_dcache.lru.erase(*d);

        /* 状态位、d_inode、别名边同一次 g_dcache.lock + d_lock 内改：
         * 并发 lookup 只会看到「负项」或「正项」，不会看到半实例化状态。 */
        {
            spinlock_interrupt_about_guard dg(d->d_lock);
            d->d_inode = ino;
            d->d_flags = static_cast<uint16_t>(
                d->d_flags & static_cast<uint16_t>(~(DCACHE_NEGATIVE | DCACHE_NEW)));
        }
        if (!d->d_alias_node.linked)
            ino->i_dentry_aliases.push_back(*d);
    }

    if (drop_ino) vfs_inode_put(drop_ino);
    if (drop_dup) dput(drop_dup);
}

/* ═════════════════════════════════ d_drop ═══════════════════════════ */

void d_drop(dentry_t* d)
{
    if (!d) return;

    inode_t* ino = nullptr;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);
        ino = dcache_unlink_all_locked(d);   /* 顺带置 DCACHE_NEW、清 NEGATIVE */
    }
    /* 丢 inode 引用在锁外：put 归零会走 destroy_inode（析构 + 释放存储）。 */
    if (ino) vfs_inode_put(ino);
}

/* 兜底清理同键重复项（unlink/rmdir 成功后调用；正常唯一性修复后为 no-op）。 */
void dcache_drop_duplicates(superblock_t* sb, dentry_t* parent,
                            const char* name, uint16_t name_len,
                            dentry_t* keep)
{
    if (!sb || !parent || !name || name_len == 0) return;
    if (g_dcache.bucket_count == 0) return;
    inode_t* pino = parent->d_inode;
    if (!pino) return;
    const uint64_t parent_ino = pino->i_ino;

    for (uint32_t round = 0; round < 64; ++round) {
        dentry_t* dup = nullptr;
        {
            spinlock_interrupt_about_guard g(g_dcache.lock);
            dup = dcache_find_key_locked(sb, parent_ino, name, name_len, keep);
            if (dup != nullptr) {
                spinlock_interrupt_about_guard dg(dup->d_lock);
                ++dup->d_count;   /* 锁外 d_drop/dput 期间保活 */
            }
        }
        if (dup == nullptr) break;
        d_drop(dup);
        dput(dup);
    }
}

/* ═════════════════════════════ dget / dput ══════════════════════════ */

void dget(dentry_t* d)
{
    if (!d) return;
    spinlock_interrupt_about_guard g(d->d_lock);
    ++d->d_count;
}

void dput(dentry_t* d)
{
    if (!d) return;

    bool zero = false;
    {
        spinlock_interrupt_about_guard g(d->d_lock);
        if (d->d_count == 0) return;   /* 防下溢：无引用可放 */
        --d->d_count;
        zero = (d->d_count == 0);
    }
    if (!zero) return;

    /* 归零后必须先放 d_lock 再拿 dcache->lock（禁止 d_lock → dcache->lock）。 */
    bool    hashed = false;
    inode_t* ino   = nullptr;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);
        /* 复核 d_count 仍为 0：放下 d_lock 到拿到 dcache->lock 之间，
         * d_lookup 可能已重新取走引用（d_count 0→1）。此时绝不能把它
         * 当零引用入 LRU/摘链。锁序 g_dcache.lock > d_lock。 */
        bool still_zero = false;
        {
            spinlock_interrupt_about_guard dg(d->d_lock);
            still_zero = (d->d_count == 0);
        }
        if (!still_zero) return;
        if (d->d_hash_node.linked) {
            /* 已入哈希：留在缓存里，进 LRU 等回收；对象不释放。 */
            if (!d->d_lru_node.linked) g_dcache.lru.push_back(*d);
            hashed = true;
        } else {
            /* 未入哈希（NEW / 已 d_drop）：先摘完剩余链，再在锁外释放。 */
            ino = dcache_unlink_all_locked(d);
        }
    }
    if (hashed) return;

    if (ino) vfs_inode_put(ino);
    vfs_dentry_free(d);   /* 父引用在 free 内走 dput(parent) */
}

/* ════════════════════════════════ d_move ══════════════════════════════ */

int d_move(dentry_t* d, dentry_t* new_parent, char* new_name, uint16_t new_len)
{
    if (!d || !new_parent || !new_name || new_len == 0) return -static_cast<int>(EINVAL);
    if (d == new_parent) return -static_cast<int>(EINVAL);

    /* 前置检查放在进锁前：失败路径不改任何链，名字仍归调用者。 */
    if (g_dcache.bucket_count == 0) return -static_cast<int>(EINVAL);
    if (!d->d_sb || !d->d_hash_node.linked || d->d_parent == nullptr) return -static_cast<int>(EINVAL);
    if (new_parent->d_inode == nullptr) return -static_cast<int>(EINVAL);

    dentry_t* old_parent = d->d_parent;

    /* 父引用转移：先取新父（同父也成对，出锁后再放旧父）。 */
    vfs_dentry_get(new_parent);

    char*    old_name = nullptr;
    dentry_t* drop_dup = nullptr;
    inode_t*  drop_ino = nullptr;
    {
        spinlock_interrupt_about_guard g(g_dcache.lock);

        /* 1) 摘旧桶与 LRU。 */
        const uint32_t old_idx = static_cast<uint32_t>(d->d_hash % g_dcache.bucket_count);
        if (d->d_hash_node.linked && g_dcache.buckets[old_idx].erase(*d)) {
            if (g_dcache.nr_entries > 0) --g_dcache.nr_entries;
        }
        if (d->d_lru_node.linked) g_dcache.lru.erase(*d);

        /* 2) 摘旧父 d_subdirs（弱链；不摘的话新父下会同时出现两条边）。 */
        if (d->d_child_node.linked && old_parent) {
            old_parent->d_subdirs.erase(*d);
        }

        /* 3) 换名字 / 父并重算哈希。名字旧副本在锁外释放。 */
        old_name      = d->d_name;
        d->d_name     = new_name;
        d->d_name_len = new_len;
        d->d_parent   = new_parent;

        const uint64_t hash = dcache_key_hash(
            d->d_sb, new_parent->d_inode->i_ino, new_name, new_len);
        d->d_hash = hash;

        /* 4) 唯一性 fail-safe：若目标键仍有残余同键 dentry（异常状态），
         * 先摘除重复项再插入 d；正常 rename 流程目标已 d_drop，不会命中。 */
        drop_dup = dcache_find_key_locked(
            d->d_sb, new_parent->d_inode->i_ino, new_name, new_len, d);
        if (drop_dup != nullptr) {
            {
                spinlock_interrupt_about_guard dg(drop_dup->d_lock);
                ++drop_dup->d_count;
            }
            drop_ino = dcache_unlink_all_locked(drop_dup);
        }

        /* 5) 重插桶与新父 d_subdirs；此时新键唯一。 */
        const uint32_t new_idx = static_cast<uint32_t>(hash % g_dcache.bucket_count);
        if (g_dcache.buckets[new_idx].push_back(*d)) ++g_dcache.nr_entries;
        /* s_dentries 仍归同一个 sb（rename 已过 EXDEV 检查），不动；只迁移
         * 父链 d_subdirs。 */
        new_parent->d_subdirs.push_back(*d);
    }

    delete[] old_name;
    if (drop_ino) vfs_inode_put(drop_ino);
    if (drop_dup) dput(drop_dup);
    dput(old_parent);   /* 与进锁前的 vfs_dentry_get(new_parent) 成对 */
    return 0;
}

/* ═══════════════════════════ dcache_drain_sb ════════════════════════ */

int dcache_drain_sb(superblock_t* sb)
{
    if (!sb) return 0;

    int drained = 0;

    /* 分批：锁内只摘链（无分配），锁外 put/free；每批最多 32 条。
     * 有活动引用的 dentry 跳过——不摘、不释放，留给持有者 dput。 */
    for (;;) {
        dentry_t* batch[32];
        inode_t*  ino_batch[32];
        uint32_t  n = 0;

        {
            spinlock_interrupt_about_guard g(g_dcache.lock);
            dentry_t* d = sb->s_dentries.front();
            while (d && n < 32u) {
                /* 先记 next：下面 unlink 会把 d 从这条链摘掉。 */
                dentry_t* next = sb->s_dentries.next_of(*d);

                bool busy;
                {
                    spinlock_interrupt_about_guard dg(d->d_lock);
                    busy = (d->d_count != 0);
                }
                if (busy) { d = next; continue; }

                ino_batch[n] = dcache_unlink_all_locked(d);
                batch[n] = d;
                ++n;
                d = next;
            }
        }

        if (n == 0) break;   /* 本轮无可摘：要么空链，要么剩余全被引用 */

        for (uint32_t i = 0; i < n; ++i) {
            if (ino_batch[i]) vfs_inode_put(ino_batch[i]);
            vfs_dentry_free(batch[i]);
            ++drained;
        }
    }

    return drained;
}

/* ════════════════════════════ dcache prune（M7-1）════════════════════ */

int dcache_prune_unused(uint32_t nr)
{
    if (nr == 0) return 0;

    int removed = 0;

    /* 循环「锁内取 LRU 头 → 复核引用 → 摘链」，释放留在锁外。
     * 每轮只摘一条：vfs_dentry_free 会 dput(parent)，父可能因此进 LRU，
     * 必须等下一轮再取——不能在持锁时 free，也不能一次抓一批的裸指针。 */
    for (;;) {
        if (static_cast<uint32_t>(removed) >= nr) break;

        dentry_t* d       = nullptr;
        inode_t*  ino     = nullptr;
        bool      skip    = false;

        {
            spinlock_interrupt_about_guard g(g_dcache.lock);

            d = g_dcache.lru.front();
            if (d == nullptr) break;   /* LRU 空 */

            /* 复核：d_count 归 d_lock 保护；进 LRU 时已归零，但 dget /
             * d_lookup 可能把它重新取走。 */
            {
                spinlock_interrupt_about_guard dg(d->d_lock);
                if (d->d_count != 0) skip = true;
            }

            if (skip) {
                /* 理论不该出现（非零引用不进 LRU）。为防死循环：从 LRU 摘掉
                 * 后跳过，不释放、不计数；它将来归零时 dput 会重新入 LRU。 */
                g_dcache.lru.erase(*d);
            } else {
                /* 摘桶 / s_dentries / 父链 / 别名链 / LRU，并清 d_inode。 */
                ino = dcache_unlink_all_locked(d);
            }
        }

        if (skip) continue;

        /* 锁外：先丢 inode 引用（可能触发 destroy_inode），再释放 dentry
         * （free 内 dput(parent) 可能把父推入 LRU，留给下一轮）。 */
        if (ino) vfs_inode_put(ino);
        vfs_dentry_free(d);
        ++removed;
    }

    return removed;
}

int dcache_prune_all(void)
{
    int total = 0;

    /* 分批收敛「先子后父」：每轮最多 32 条，free 出的父引用下一轮才可见。
     * 某轮摘 0 条 = LRU 空或剩余全被引用，立即停（不会无限循环）。 */
    for (;;) {
        const int n = dcache_prune_unused(32);
        if (n == 0) break;
        total += n;
    }

    return total;
}
