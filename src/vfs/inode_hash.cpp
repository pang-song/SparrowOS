/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode_hash.cpp — 全局 inode 身份表实现（M1-2 / 0.2.0）
 *
 * 键 = (i_sb, i_ino)，全局单表；sb 只持 s_inodes 拥有链，umount 沿链摘干净。
 * 本表不持引用：i_count / i_nlink 才是 inode 的生命期判据；
 * vfs_inode_put 归零销毁前会先 inode_hash_remove（见 object.cpp）。
 *
 * 锁：g_inode_hash.lock（irq-save）保护全局桶链 + sb->s_inodes + nr_inodes；
 * 与 g_dcache.lock 同级、两者不嵌套；临界区内不分配/不释放内存。
 * 9C-IV：inode_hash_find 在桶锁内用 vfs_inode_try_get 取引用（内部取
 * i_lock 查 I_FREEING），登记锁序 g_inode_hash.lock > i_lock；反向边禁止
 * （try_destroy 先释放 i_lock 才 inode_hash_remove）。
 * 本文件**没有任何 klog 输出**。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new[] 声明（内核由 out_surfaces 提供） */

#include "vfs/vfs.h"

inode_hash_t g_inode_hash{};   /* 常量初始化：指针/计数为零，spinlock UNLOCKED */

namespace {

constexpr uint64_t FNV_OFFSET_BASIS = 2166136261ull;
constexpr uint64_t FNV_PRIME        = 16777619ull;

uint64_t fnv1a_u64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        h ^= static_cast<uint8_t>(v & 0xffu);
        h *= FNV_PRIME;
        v >>= 8;
    }
    return h;
}

/* 选桶：sb 指针 + inode 号。正确性靠 (i_sb, i_ino) 逐字段比较。 */
uint64_t inode_key_hash(superblock_t* sb, uint64_t ino)
{
    uint64_t h = fnv1a_u64(FNV_OFFSET_BASIS,
                           static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sb)));
    return fnv1a_u64(h, ino);
}

uint32_t bucket_index(superblock_t* sb, uint64_t ino)
{
    return static_cast<uint32_t>(inode_key_hash(sb, ino) % g_inode_hash.bucket_count);
}

/* 前置：持 g_inode_hash.lock。两链都摘；返回是否真的摘过桶链。 */
bool remove_locked(inode_t* ino)
{
    const bool was_hashed = ino->i_hash.linked;

    if (was_hashed) {
        const uint32_t idx = bucket_index(ino->i_sb, ino->i_ino);
        if (g_inode_hash.buckets[idx].erase(*ino) && g_inode_hash.nr_inodes > 0) {
            --g_inode_hash.nr_inodes;
        }
    }
    if (ino->i_sb_node.linked && ino->i_sb) {
        ino->i_sb->s_inodes.erase(*ino);
    }
    return was_hashed;
}

} // namespace

/* ════════════════════════════════ init ══════════════════════════════ */

void inode_hash_init(uint32_t bucket_count)
{
    if (g_inode_hash.bucket_count != 0) return;   /* 幂等 */
    if (bucket_count == 0) return;

    /* 初始化在任何并发访问之前，不持锁（纪律：不持锁分配）。 */
    g_inode_hash.buckets =
        new Ktemplats::ListIntrusive<inode_t, inode_hash_hooks>[bucket_count];
    g_inode_hash.bucket_count = bucket_count;
    g_inode_hash.nr_inodes = 0;
}

/* ════════════════════════════════ find ══════════════════════════════ */

inode_t* inode_hash_find(superblock_t* sb, uint64_t ino)
{
    if (!sb || g_inode_hash.bucket_count == 0) return nullptr;

    const uint32_t idx = bucket_index(sb, ino);

    inode_t* hit = nullptr;
    {
        spinlock_interrupt_about_guard g(g_inode_hash.lock);
        for (inode_t* cur = g_inode_hash.buckets[idx].front(); cur;
             cur = g_inode_hash.buckets[idx].next_of(*cur)) {
            if (cur->i_sb != sb) continue;
            if (cur->i_ino != ino) continue;
            hit = cur;
            break;
        }
        /* 命中引用在锁内取：出锁后 inode 可能被并发回收。用 try_get 在
         * i_lock 下复核 I_FREEING（锁序 g_inode_hash.lock > i_lock）；已进入
         * 销毁 gate 的 inode 返回 miss，绝不 0→1 复活。 */
        if (hit && !vfs_inode_try_get(hit)) hit = nullptr;
    }
    return hit;
}

/* ════════════════════════════════ add ═══════════════════════════════ */

void inode_hash_add(inode_t* ino)
{
    if (!ino || !ino->i_sb) return;
    if (g_inode_hash.bucket_count == 0) return;

    const uint32_t idx = bucket_index(ino->i_sb, ino->i_ino);

    spinlock_interrupt_about_guard g(g_inode_hash.lock);

    if (!ino->i_hash.linked) {
        if (g_inode_hash.buckets[idx].push_back(*ino)) ++g_inode_hash.nr_inodes;
    }
    if (!ino->i_sb_node.linked) {
        ino->i_sb->s_inodes.push_back(*ino);
    }
}

/* ═══════════════════════════════ remove ═════════════════════════════ */

bool inode_hash_remove(inode_t* ino)
{
    if (!ino || g_inode_hash.bucket_count == 0) return false;
    spinlock_interrupt_about_guard g(g_inode_hash.lock);
    return remove_locked(ino);
}

/* ═══════════════════════════ inode_hash_drain_sb ════════════════════ */

int inode_hash_drain_sb(superblock_t* sb)
{
    if (!sb || g_inode_hash.bucket_count == 0) return 0;

    int drained = 0;
    {
        spinlock_interrupt_about_guard g(g_inode_hash.lock);
        inode_t* ino = sb->s_inodes.front();
        while (ino) {
            inode_t* next = sb->s_inodes.next_of(*ino);
            remove_locked(ino);
            ++drained;
            ino = next;
        }
    }
    return drained;
}
