/* ────────────────────────────────────────────────────────────────────────
 * fs/bdev/bdev_registry.cpp — 全局 bdev 表 / dev_t / 伪 bdevfs sb / 生命周期
 *
 * 0.2.2.5 S2 最小口径（Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md
 * §0.1 D0-4/D0-5、§2.1/§2.1.1、§3.3）：
 *   · 全局 bdev 表 = ListIntrusive<bdev_entry_t, bdev_list_hooks> 侵入链；
 *     entry 堆分配后地址固定，内嵌整盘 kblk::block_device whole 值窗口；
 *   · 全局导出 gendisk 链 = ListIntrusive<kblk::gendisk, gendisk_export_hooks>，
 *     节点在 gendisk 基类 disk_link；bdev_register 成功时入链、unregister 摘链；
 *   · dev_t Linux 32-bit new_encode_dev 编码，major 固定 BDEV_MAJOR=259，
 *     minor 注册时原子单调分配并冻结进 entry（只增不回收）；
 *   · 伪 bdevfs sb 提供 alloc_inode/destroy_inode/statfs 与稳定 s_dev（不挂 view）；
 *   · 锁：g_bdev_table_lock 为 IF=0 短叶锁，保护表链 + 导出链 + sb 发布指针；
 *     临界区只做链/指针/原子引用操作，不调 kblk、不分配、不取 host.lock/i_lock
 *     （唯一例外 bdev_lookup_inode 在锁内做 vfs_inode_get 的原子 +1，不取锁）。
 *
 * 模块：VFS 侧独立 OBJECT 库 Bdev_module（见 src/fs/bdev/CMakeLists.txt）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "bdev_internal.h"

#include <new>     /* ::operator new / ::operator delete */
#include <stdint.h>

#include "abi/usercall_abi.h"   /* EINVAL/ENODEV/ENOSYS/EBUSY/EINVAL/O_TRUNC/S_IFBLK */
#include "ummu/content_tree.h"  /* content_host_tree / pages.for_each */
#include "ummu/chunk.h"         /* ummu::chunk_flags::kDirty */
#include "util/lock.h"          /* spinlock_interrupt_about_guard */
#include "vfs/inode_hash.h"     /* inode_hash_add */
#include "vfs/superblock.h"     /* vfs_sb_alloc / vfs_sb_free / vfs_sb_dev_alloc */
#include "vfs/vfs.h"            /* inode_t / file_t / vfs_file_alloc */
#include "Scheduler/sleep_sync.h" /* krwlock 完整类型（file/vfs header 可能已含） */

/* ── 全局表锁（外部链接：bdev_ops.cpp 读写 entry 的 swap_storage/
 * swapoff_busy 时使用同一把锁；声明见 fs/bdev/bdev.h）。常量初始化：
 * spinlock constexpr UNLOCKED。 ── */
spinlock_cpp_t g_bdev_table_lock{};

namespace {

inline constexpr uint64_t BDEVFS_MAGIC = 0x62646576ull; /* "bdev" */
inline constexpr uint32_t BDEVFS_MAX_NAME_LEN = 255u;

/* ── 全局表（常量初始化：指针/计数清零）── */
Ktemplats::ListIntrusive<bdev_entry_t, bdev_list_hooks> g_bdev_list{};
kblk::exported_disk_list_t g_exported_disks{};

/* bdevfs 伪 sb：发布用原子 acquire/release，避免热点读锁。 */
superblock_t* g_bdevfs_sb = nullptr;

/* minor 单调分配器：0.2.2.5 只增不回收。 */
uint32_t g_bdev_minor_next = 0;

/* ── 观测计数器（原子 relaxed 读写；无锁）── */
struct bdev_counters_t {
    uint64_t load_requests = 0;
    uint64_t cache_hits = 0;
    uint64_t cache_misses = 0;
    uint64_t readpage_requests = 0;
    uint64_t readpage_failures = 0;
    uint64_t writeback_attempts = 0;
    uint64_t writeback_pages = 0;
    uint64_t writeback_bytes = 0;
    uint64_t writeback_failures = 0;
    uint64_t fsync_calls = 0;
    uint64_t release_calls = 0;
    uint64_t msync_calls = 0;
    uint64_t evict_attempts = 0;
    uint64_t evict_failures = 0;
};
bdev_counters_t g_bdev_counters{};

inline void counter_inc(uint64_t& c)
{
    __atomic_add_fetch(&c, 1ull, __ATOMIC_RELAXED);
}
inline void counter_add(uint64_t& c, uint64_t v)
{
    __atomic_add_fetch(&c, v, __ATOMIC_RELAXED);
}
inline uint64_t counter_load(const uint64_t& c)
{
    return __atomic_load_n(&c, __ATOMIC_RELAXED);
}

/* ── 伪 bdevfs sb 能力表 ── */
inode_t* bdevfs_alloc_inode(superblock_t* sb)
{
    (void)sb;
    bdev_inode_t* bi = new bdev_inode_t{};
    if (bi == nullptr) return nullptr;
    return &bi->inode;
}

void bdevfs_destroy_inode(inode_t* ino)
{
    if (ino == nullptr) return;
    bdev_inode_t* bi = bdev_i(ino);
    bdev_entry_t* e = bi->entry;

    /* 先回收页缓存（干净页帧 + chunk 记录），再 unpin 控制器；两者都不得
     * 持 host.lock/表锁外再来一次回调（调用方 try_destroy 已放 i_lock/host.lock）。 */
    bdev_inode_free_pages(ino);

    if (e != nullptr) {
        if (e->pinned) {
            if (e->pin_ops.unpin != nullptr) e->pin_ops.unpin(e->pin_ops.ctx);
            e->pinned = false;
        }
        if (e->bdev_inode == ino) e->bdev_inode = nullptr;
    }
    delete bi;
}

int bdevfs_statfs(superblock_t* sb, sparrow_statfs* out)
{
    if (sb == nullptr || out == nullptr) return -static_cast<int>(EINVAL);
    __builtin_memset(out, 0, sizeof *out);

    uint64_t nr = 0;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) ++nr;
    }

    out->f_type    = static_cast<int64_t>(sb->s_magic);
    out->f_bsize   = 4096;
    out->f_frsize  = 4096;
    out->f_blocks  = nr;
    out->f_bfree   = 0;
    out->f_bavail  = 0;
    out->f_files   = nr;
    out->f_ffree   = 0;
    out->f_fsid.val[0] = static_cast<int32_t>(static_cast<uint32_t>(sb->s_dev));
    out->f_fsid.val[1] =
        static_cast<int32_t>(static_cast<uint32_t>(sb->s_dev >> 32));
    out->f_namelen = static_cast<int64_t>(sb->s_max_name_len);
    out->f_flags   = static_cast<int64_t>(sb->s_flags);
    return 0;
}

void bdevfs_put_super(superblock_t* sb)
{
    /* 伪 sb 无后端私有信息；保留 hook 形状供 vfs_sb_free 走统一路径。 */
    if (sb != nullptr) sb->s_fs_info = nullptr;
}

const super_ops g_bdevfs_super_ops = {
    bdevfs_alloc_inode,
    bdevfs_destroy_inode,
    bdevfs_statfs,
    bdevfs_put_super,
};

superblock_t* bdevfs_ensure_sb()
{
    superblock_t* cur = __atomic_load_n(&g_bdevfs_sb, __ATOMIC_ACQUIRE);
    if (cur != nullptr) return cur;

    superblock_t* sb = vfs_sb_alloc(&g_bdevfs_super_ops, BDEVFS_MAGIC,
                                    BDEVFS_MAX_NAME_LEN);
    if (sb == nullptr) return nullptr;
    sb->s_dev = vfs_sb_dev_alloc();   /* 稳定 st_dev 来源（不挂载也发号） */

    bool installed = false;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        cur = __atomic_load_n(&g_bdevfs_sb, __ATOMIC_ACQUIRE);
        if (cur == nullptr) {
            __atomic_store_n(&g_bdevfs_sb, sb, __ATOMIC_RELEASE);
            cur = sb;
            installed = true;
        }
    }
    if (!installed) vfs_sb_free(sb);   /* 输掉初始化竞态：无 inode，直接释放 */
    return cur;
}

} // namespace

/* ══════════════════════════ 观测计数器实现 ══════════════════════════ */

void bdev_stats_note_load_request()   { counter_inc(g_bdev_counters.load_requests); }
void bdev_stats_note_cache_hit()      { counter_inc(g_bdev_counters.cache_hits); }
void bdev_stats_note_cache_miss()     { counter_inc(g_bdev_counters.cache_misses); }
void bdev_stats_note_readpage_request(){ counter_inc(g_bdev_counters.readpage_requests); }
void bdev_stats_note_readpage_error() { counter_inc(g_bdev_counters.readpage_failures); }
void bdev_stats_note_writeback_attempt(){ counter_inc(g_bdev_counters.writeback_attempts); }
void bdev_stats_note_writeback_success(uint64_t bytes)
{
    counter_inc(g_bdev_counters.writeback_pages);
    counter_add(g_bdev_counters.writeback_bytes, bytes);
}
void bdev_stats_note_writeback_error(){ counter_inc(g_bdev_counters.writeback_failures); }
void bdev_stats_note_fsync()          { counter_inc(g_bdev_counters.fsync_calls); }
void bdev_stats_note_release()        { counter_inc(g_bdev_counters.release_calls); }
void bdev_stats_note_evict_attempt()  { counter_inc(g_bdev_counters.evict_attempts); }
void bdev_stats_note_evict_error()    { counter_inc(g_bdev_counters.evict_failures); }
void bdev_stats_note_msync()          { counter_inc(g_bdev_counters.msync_calls); }

void bdev_stats_reset()
{
    __atomic_store_n(&g_bdev_counters.load_requests, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.cache_hits, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.cache_misses, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.readpage_requests, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.readpage_failures, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.writeback_attempts, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.writeback_pages, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.writeback_bytes, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.writeback_failures, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.fsync_calls, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.release_calls, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.msync_calls, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.evict_attempts, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bdev_counters.evict_failures, 0ull, __ATOMIC_RELAXED);
}

void bdev_get_stats(bdev_stats_t* out)
{
    if (out == nullptr) return;
    *out = bdev_stats_t{};

    uint32_t nr = 0;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) ++nr;
    }
    out->registered_devices = nr;

    /* 当前 dirty chunk 统计：锁内只取 inode 引用快照，锁外逐个扫 host.lock；
     * 绝不把表锁与 host.lock 嵌套。 */
    uint64_t dirty = 0;
    if (nr != 0) {
        inode_t** arr = new inode_t*[nr];
        if (arr != nullptr) {
            uint32_t got = 0;
            {
                spinlock_interrupt_about_guard g(g_bdev_table_lock);
                for (auto it = g_bdev_list.begin();
                     it != g_bdev_list.end() && got < nr; ++it) {
                    inode_t* ino = it->bdev_inode;
                    if (ino == nullptr) continue;
                    vfs_inode_get(ino);
                    arr[got++] = ino;
                }
            }
            for (uint32_t i = 0; i < got; ++i) {
                inode_t* ino = arr[i];
                spinlock_interrupt_about_guard hg(ino->host.lock);
                content_host_tree(&ino->host)->pages.for_each(
                    [&](uint64_t, chunk& c) {
                        if (c.has_flag(ummu::chunk_flags::kDirty)) ++dirty;
                        return true;
                    });
            }
            for (uint32_t i = 0; i < got; ++i) vfs_inode_put(arr[i]);
            delete[] arr;
        }
    }
    out->dirty_chunks = dirty;

    out->load_requests       = counter_load(g_bdev_counters.load_requests);
    out->cache_hits          = counter_load(g_bdev_counters.cache_hits);
    out->cache_misses        = counter_load(g_bdev_counters.cache_misses);
    out->readpage_requests   = counter_load(g_bdev_counters.readpage_requests);
    out->readpage_failures   = counter_load(g_bdev_counters.readpage_failures);
    out->writeback_attempts  = counter_load(g_bdev_counters.writeback_attempts);
    out->writeback_pages     = counter_load(g_bdev_counters.writeback_pages);
    out->writeback_bytes     = counter_load(g_bdev_counters.writeback_bytes);
    out->writeback_failures  = counter_load(g_bdev_counters.writeback_failures);
    out->fsync_calls         = counter_load(g_bdev_counters.fsync_calls);
    out->release_calls       = counter_load(g_bdev_counters.release_calls);
    out->msync_calls         = counter_load(g_bdev_counters.msync_calls);
    out->evict_attempts      = counter_load(g_bdev_counters.evict_attempts);
    out->evict_failures      = counter_load(g_bdev_counters.evict_failures);
}

/* ══════════════════════════ 注册 / 注销 ══════════════════════════════ */

namespace {

int bdev_register_impl(kblk::gendisk* disk, uint64_t start_lba,
                          uint64_t nr_lbas, const char* name,
                          const bdev_pin_ops* pin_ops, uint32_t* out_rdev)
{
    if (disk == nullptr || name == nullptr || name[0] == '\0') {
        return -EINVAL;
    }

    uint32_t nlen = 0;
    while (nlen < BDEV_NAME_MAX && name[nlen] != '\0') ++nlen;
    if (nlen == 0 || nlen >= BDEV_NAME_MAX) {
        return -EINVAL;
    }

    const uint32_t lbs = disk->get_limits().logical_block_size;
    if (lbs == 0 || lbs > 4096u || (4096u % lbs) != 0u) {
        /* B-R11：4K 页缓存要求 LBS 整除 4K 且 <=4K；8K/3K/0 一律拒绝。 */
        return -EOPNOTSUPP;
    }

    const uint64_t disk_lbas = disk->capacity_lbas();
    if (disk_lbas == 0 || nr_lbas == 0 || start_lba > disk_lbas ||
        nr_lbas > disk_lbas - start_lba) {
        return -EINVAL;
    }
    if (nr_lbas > (UINT64_MAX / static_cast<uint64_t>(lbs))) {
        return -EINVAL;
    }
    const uint64_t cap_bytes = nr_lbas * static_cast<uint64_t>(lbs);

    /* 注意（research R7.3 / 阶段 4）：/dev 整盘与 GPT 分区 entry 天然窗口重叠，
     * 因此 bdev_register 只是节点发现条目，**不**向 gendisk 区间登记树写 claim；
     * 真正的数据占用 claim（swap 等）由使用方在 swapon/挂载点登记。 */
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) {
            if (it->disk == disk &&
                it->whole.start_lba() == start_lba &&
                it->whole.nr_lbas() == nr_lbas) {
                return -EEXIST;
            }
        }
    }

    superblock_t* sb = bdevfs_ensure_sb();
    if (sb == nullptr) return -ENOMEM;

    bdev_entry_t* e = new bdev_entry_t{};
    if (e == nullptr) return -ENOMEM;

    for (uint32_t i = 0; i <= nlen; ++i) e->name[i] = name[i];
    e->disk = disk;
    e->lbs = lbs;
    e->capacity_bytes = cap_bytes;
    if (pin_ops != nullptr) e->pin_ops = *pin_ops;

    /* 窗口：整盘 start=0/nr=capacity；name 指向 entry 的稳定存储。 */
    const kblk::status wst =
        disk->open_window(e->whole, start_lba, nr_lbas, e->name);
    if (wst != kblk::status::ok) {
        delete e;
        return -EOPNOTSUPP;
    }

    /* minor 单调分配（原子 CAS；只增不回收；耗尽后失败且无残留）。 */
    uint32_t minor = 0;
    for (;;) {
        uint32_t cur = __atomic_load_n(&g_bdev_minor_next, __ATOMIC_ACQUIRE);
        if (cur > BDEV_MINOR_MASK) {
            delete e;
            return -ENOSPC;
        }
        if (__atomic_compare_exchange_n(&g_bdev_minor_next, &cur, cur + 1u,
                                        false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            minor = cur;
            break;
        }
    }
    e->minor = minor;
    e->rdev = bdev_make_rdev(minor);

    /* 创建共享 bdev inode（bdevfs sb 拥有；表持返回的 1 个引用）。 */
    inode_t* ino = vfs_inode_alloc(sb);
    if (ino == nullptr) {
        delete e;
        return -ENOMEM;
    }
    bdev_inode_t* bi = bdev_i(ino);
    bi->entry = e;
    e->bdev_inode = ino;

    ino->i_ino     = static_cast<uint64_t>(minor) + 1ull; /* 0 留给未分配 */
    ino->i_mode    = static_cast<uint32_t>(S_IFBLK) | BDEV_INODE_DEFAULT_PERM;
    ino->i_uid     = 0;
    ino->i_gid     = 0;
    ino->i_rdev    = e->rdev;
    ino->i_nlink   = 1;          /* 表持一个引用 + nlink=1 */
    ino->i_size    = cap_bytes;
    ino->i_blksize = lbs;
    ino->i_flags   = 0;
    ino->i_op      = bdev_inode_ops();
    ino->i_fop     = bdev_file_ops();

    /* 复用 inode_t 作为 CONTENT_BLOCK 宿主：vfs_inode_alloc 默认置
     * CONTENT_INODE/vfs_inode_host_ops，这里覆盖为 bdev 自己的 host ops。 */
    ino->host.klass = CONTENT_BLOCK;
    ino->host.ops   = bdev_host_ops();
    ino->host.window_size = 0;
    ino->tree.klass = static_cast<uint8_t>(CONTENT_BLOCK);
    ino->tree.host  = &ino->host;
    /* 文件背衬（bdev 页缓存）→ writeback_drop；publish 前定值。 */
    ino->tree.reclaim_policy = CONTENT_RECLAIM_WRITEBACK_DROP;

    if (!vfs_inode_publish(ino)) {
        ino->i_nlink = 0;
        vfs_inode_put(ino);   /* destroy_inode：无 pin、无页，delete bdev_inode */
        delete e;
        return -ENOMEM;
    }
    inode_hash_add(ino);

    /* 最小 pin：bdev inode 创建时钉住底层控制器（回调可空）。 */
    if (e->pin_ops.pin != nullptr) {
        if (!e->pin_ops.pin(e->pin_ops.ctx)) {
            {
                spinlock_interrupt_about_guard ig(ino->i_lock);
                ino->i_nlink = 0;
            }
            vfs_inode_put(ino);   /* pinned=false，不调 unpin */
            delete e;
            return -EBUSY;
        }
        e->pinned = true;
    }

    /* 发布到 bdev 表链 + 导出 gendisk 链（第二次检查并发重复登记）。
     * 同一 gendisk 可挂多个分区/整盘 entry；导出链每个 disk 只挂一次。 */
    bool linked = false;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        bool dup = false;
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) {
            if ((it->disk == disk &&
                 it->whole.start_lba() == start_lba &&
                 it->whole.nr_lbas() == nr_lbas) ||
                it->rdev == e->rdev) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            if (g_bdev_list.push_back(*e)) {
                if (disk->disk_link.linked) {
                    linked = true;
                } else if (g_exported_disks.push_back(*disk)) {
                    linked = true;
                } else {
                    g_bdev_list.erase(*e);
                }
            }
        }
    }

    if (!linked) {
        {
            spinlock_interrupt_about_guard ig(ino->i_lock);
            ino->i_nlink = 0;
        }
        vfs_inode_put(ino);   /* destroy_inode：unpin（e->pinned=true）+ delete */
        delete e;
        return -EIO;
    }

    if (out_rdev != nullptr) *out_rdev = e->rdev;
    return 0;
}

} // namespace

int bdev_register(kblk::gendisk* disk, const char* name,
                     const bdev_pin_ops* pin_ops, uint32_t* out_rdev)
{
    if (out_rdev != nullptr) *out_rdev = 0;
    if (disk == nullptr) return -EINVAL;
    return bdev_register_impl(disk, 0, disk->capacity_lbas(), name, pin_ops,
                              out_rdev);
}

int bdev_register(kblk::gendisk* disk, const char* name, uint32_t* out_rdev)
{
    return bdev_register(disk, name, nullptr, out_rdev);
}

int bdev_register_window(kblk::gendisk* disk, uint64_t start_lba,
                            uint64_t nr_lbas, const char* name,
                            const bdev_pin_ops* pin_ops, uint32_t* out_rdev)
{
    if (out_rdev != nullptr) *out_rdev = 0;
    return bdev_register_impl(disk, start_lba, nr_lbas, name, pin_ops,
                              out_rdev);
}

int bdev_register_window(kblk::gendisk* disk, uint64_t start_lba,
                            uint64_t nr_lbas, const char* name,
                            uint32_t* out_rdev)
{
    return bdev_register_window(disk, start_lba, nr_lbas, name, nullptr,
                                out_rdev);
}

int bdev_unregister(uint32_t rdev)
{
    bdev_entry_t* e = nullptr;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) {
            if (it->rdev == rdev) {
                if (it->unregistering) return -static_cast<int>(EBUSY);
                /* 0.2.3 swapoff：窗口上仍有启用/停用认领的 swap storage 时
                 * 拒绝注销（与 window_overlaps 双保险；指针读在表锁内，不
                 * 与 window_lock 嵌套）。与 bdev_swap_swapoff 的认领互斥：
                 * 置 unregistering 后 swapoff 在表锁内看到它即拒绝。 */
                if (it->swap_storage != nullptr || it->swapoff_busy) {
                    return -static_cast<int>(EBUSY);
                }
                it->unregistering = true;
                e = &*it;
                break;
            }
        }
    }
    if (e == nullptr) return -static_cast<int>(ENOENT);

    inode_t* ino = e->bdev_inode;
    bool busy = (ino == nullptr);
    if (!busy) {
        /* 统一计数（host.refcount == &i_count）：表自身持 1 个引用；额外引用
         * （open/file/lookup 未还）或 UMMU binding 引用都会使 i_count != 1。 */
        if (__atomic_load_n(&ino->i_count, __ATOMIC_ACQUIRE) != 1ull) {
            busy = true;
        } else {
            spinlock_interrupt_about_guard hg(ino->host.lock);
            /* 在 host.lock 下复核计数仍为表自身 1（并发 ummu_bind 的 host_ref
             * 也在 host.lock 下原子 +1，避免“先查后绑”竞态）。 */
            if (host_refcount_load(&ino->host) != 1ull) busy = true;
            if (!busy) {
                content_host_tree(&ino->host)->pages.for_each(
                    [&](uint64_t, chunk& c) {
                        if (c.has_flag(ummu::chunk_flags::kDirty)) {
                            busy = true;
                            return false;
                        }
                        return true;
                    });
            }
        }
    }
    /* 阶段 4（R7.3）：entry 窗口若被数据占用 claim（如 swap）覆盖，拒绝注销，
     * 防止释放 bdev_entry_t 后 swap_interval_t.blk 悬空。窗口树是叶锁，在
     * 放掉 g_bdev_table_lock 后单独检查，不与之嵌套。 */
    if (!busy && e->disk != nullptr &&
        e->disk->window_overlaps(e->whole.start_lba(), e->whole.nr_lbas())) {
        busy = true;
    }

    if (busy) {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        e->unregistering = false;
        return -static_cast<int>(EBUSY);
    }

    bool removed = false;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        removed = g_bdev_list.erase(*e);
        bool other_uses_disk = false;
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) {
            if (it->disk == e->disk) {
                other_uses_disk = true;
                break;
            }
        }
        if (!other_uses_disk && e->disk != nullptr &&
            e->disk->disk_link.linked) {
            g_exported_disks.erase(*e->disk);
        }
    }
    if (!removed) {
        /* 理论上不可达（unregistering 已挡并发）：保守归还标记。 */
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        e->unregistering = false;
        return -static_cast<int>(ENOENT);
    }

    /* 丢弃表持有的 inode 引用：nlink=0 → try_destroy 同步完成
     * （回收页缓存帧 + unpin + delete bdev_inode），之后才能删除 entry。 */
    if (ino != nullptr) {
        {
            spinlock_interrupt_about_guard ig(ino->i_lock);
            ino->i_nlink = 0;
        }
        vfs_inode_put(ino);
    }
    delete e;
    return 0;
}

int bdev_unregister_disk(kblk::gendisk* disk)
{
    if (disk == nullptr) return -static_cast<int>(EINVAL);

    uint32_t n = 0;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) {
            if (it->disk == disk) ++n;
        }
    }
    if (n == 0) return 0;

    uint32_t* rdevs = new uint32_t[n];
    if (rdevs == nullptr) return -static_cast<int>(ENOMEM);
    uint32_t got = 0;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin();
             it != g_bdev_list.end() && got < n; ++it) {
            if (it->disk == disk) rdevs[got++] = it->rdev;
        }
    }

    int first_err = 0;
    for (uint32_t i = 0; i < got; ++i) {
        const int rc = bdev_unregister(rdevs[i]);
        if (rc != 0 && first_err == 0) first_err = rc;
    }
    delete[] rdevs;
    return first_err;
}

/* ══════════════════════════ 查找 / 打开 ════════════════════════════ */

int bdev_lookup_inode(uint32_t rdev, inode_t** out)
{
    if (out == nullptr) return -static_cast<int>(EINVAL);
    *out = nullptr;
    if (bdev_decode_major(rdev) != BDEV_MAJOR) {
        return -static_cast<int>(ENODEV);
    }

    inode_t* hit = nullptr;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        for (auto it = g_bdev_list.begin(); it != g_bdev_list.end(); ++it) {
            if (it->unregistering || it->rdev != rdev) continue;
            inode_t* ino = it->bdev_inode;
            if (ino == nullptr) continue;
            vfs_inode_get(ino);   /* 锁内取 i_lock（登记边 g_bdev_table_lock > i_lock），保持 entry/inode 存活 */
            hit = ino;
            break;
        }
    }
    if (hit == nullptr) return -static_cast<int>(ENODEV);
    *out = hit;
    return 0;
}

int bdev_open_node(inode_t* node_inode, uint32_t flags, file_t** out)
{
    if (out == nullptr) return -static_cast<int>(EINVAL);
    *out = nullptr;
    if (node_inode == nullptr) return -static_cast<int>(EINVAL);
    if ((flags & O_TRUNC) != 0) return -static_cast<int>(EINVAL);

    inode_t* bino = nullptr;
    const uint32_t rdev = node_inode->i_rdev;
    if (bdev_lookup_inode(rdev, &bino) != 0 || bino == nullptr) {
        return -static_cast<int>(ENODEV);
    }

    file_t* f = vfs_file_alloc(bino, flags, bino->i_fop);
    if (f == nullptr) {
        vfs_inode_put(bino);
        return -static_cast<int>(ENOMEM);
    }
    vfs_inode_put(bino);   /* file 已另持 inode 引用；丢掉 lookup 引用 */
    *out = f;
    return 0;
}

/* ══════════════════════════ 导出 gendisk 链 ═════════════════════════ */

uint32_t bdev_exported_disk_count()
{
    uint32_t n = 0;
    spinlock_interrupt_about_guard g(g_bdev_table_lock);
    for (auto it = g_exported_disks.begin(); it != g_exported_disks.end(); ++it) {
        ++n;
    }
    return n;
}

uint32_t bdev_snapshot_exported_disks(kblk::gendisk** out, uint32_t cap)
{
    if (out == nullptr || cap == 0) return 0;
    uint32_t n = 0;
    spinlock_interrupt_about_guard g(g_bdev_table_lock);
    for (auto it = g_exported_disks.begin();
         it != g_exported_disks.end() && n < cap; ++it) {
        out[n++] = &*it;
    }
    return n;
}
