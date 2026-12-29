/* ────────────────────────────────────────────────────────────────────────
 * fs/bdev/bdev_ops.cpp — bdev inode_ops / file_ops（read/write/fsync/ioctl/
 *                         release/read_kernel）
 *
 * 0.2.2.5 S2（draft §2.2/§2.5/§4.4/§6.1）：
 *   · read/write 走页缓存（bdev_read/bdev_write），fops 只快照 f_pos；
 *   · fsync = 全设备 [0, i_size) 脏页回写 + flush（仅 flush_supported）；
 *   · release = 最后引用关闭时的回写 + flush（无设备安全 no-op；S3 接 close）；
 *   · ioctl 白名单仅 BLKSSZGET / BLKGETSIZE64；其余 cmd 一律 -ENOTTY；
 *   · read_kernel 按 C9：FPA 临时页 bounce 逐页读 kblk，不分配源页、
 *     不回填源页缓存、不碰 tree/flags。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "bdev_internal.h"

#include <new>   /* ::operator new（FPA bounce 无 new，但保持统一头） */
#include <stdint.h>

#include "abi/usercall_abi.h"   /* errno V */
#include "fs/bdev/swap_header.h" /* Linux swap 分区头只读校验（R7.4） */
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h" /* PHYACC_VA */
#include "ummu/host.h"
#include "ummu/swap.hpp"        /* swap_storage_t / swap_interval_t */
#include "util/lock.h"
#include "vfs/writeback.h"      /* vfs_host_writeback_range */
#include "vfs/file.h"
#include "vfs/vfs_types.h"

namespace {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;

inline bool is_bdev_inode(const inode_t* ino)
{
    return ino != nullptr && ino->host.klass == CONTENT_BLOCK;
}

/* fops read/write：只读 f_pos 快照，不推进；实际偏移传 bdev_read/bdev_write。 */
int64_t bdev_fop_read(file_t* file, void* kbuf, uint64_t len)
{
    if (file == nullptr || file->f_inode == nullptr) {
        return -static_cast<int>(EINVAL);
    }
    uint64_t off;
    {
        spinlock_interrupt_about_guard g(file->f_lock);
        off = file->f_pos;
    }
    return bdev_read(file->f_inode, off, kbuf, len);
}

int64_t bdev_fop_write(file_t* file, const void* kbuf, uint64_t len)
{
    if (file == nullptr || file->f_inode == nullptr) {
        return -static_cast<int>(EINVAL);
    }
    uint64_t off;
    {
        spinlock_interrupt_about_guard g(file->f_lock);
        off = file->f_pos;
    }
    return bdev_write(file->f_inode, off, kbuf, len);
}

/* fsync / release 共用：全设备范围回写 + 支持时 flush；返回首错负 errno/0。 */
int bdev_flush_inode(inode_t* ino, bool is_release)
{
    if (!is_bdev_inode(ino)) {
        return is_release ? 0 : -static_cast<int>(EINVAL);
    }
    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr || !e->whole.bound()) {
        /* 无设备：release 安全 no-op；fsync 也按无脏数据成功（防御）。 */
        return 0;
    }

    if (is_release) bdev_stats_note_release();
    else bdev_stats_note_fsync();

    uint64_t size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        size = ino->i_size;
    }

    const int wk = vfs_host_writeback_range(&ino->host, 0, size);
    if (wk < 0) {
        return -static_cast<int>(EIO);
    }

    if (e->disk->get_limits().flush_supported) {
        if (e->whole.flush() != kblk::status::ok) {
            return -static_cast<int>(EIO);
        }
    }
    return 0;
}

int bdev_fop_fsync(file_t* file)
{
    if (file == nullptr || file->f_inode == nullptr) {
        return -static_cast<int>(EINVAL);
    }
    return bdev_flush_inode(file->f_inode, /*is_release=*/false);
}

int bdev_fop_release(file_t* file)
{
    if (file == nullptr || file->f_inode == nullptr) return 0;
    return bdev_flush_inode(file->f_inode, /*is_release=*/true);
}

/* ioctl：仅 BLKSSZGET（int lbs，out_len=4）与 BLKGETSIZE64（uint64 capacity
 * bytes，out_len=8）；其它 cmd 一律 -ENOTTY（D0-3）。kbuf 是内核 staging。 */
int bdev_fop_ioctl(file_t* file, uint32_t cmd, void* kbuf, uint32_t len,
                   uint32_t* out_len)
{
    if (file == nullptr || file->f_inode == nullptr) {
        return -static_cast<int>(EINVAL);
    }
    inode_t* ino = file->f_inode;
    if (!is_bdev_inode(ino)) return -static_cast<int>(ENOTTY);

    if (cmd == BDEV_IOCTL_BLKSSZGET) {
        if (kbuf == nullptr || len < sizeof(int32_t)) {
            return -static_cast<int>(EINVAL);
        }
        uint32_t lbs;
        {
            spinlock_interrupt_about_guard g(ino->i_lock);
            lbs = ino->i_blksize;
        }
        if (lbs == 0) {
            bdev_entry_t* e = bdev_i(ino)->entry;
            if (e != nullptr) lbs = e->lbs;
        }
        const int32_t out = static_cast<int32_t>(lbs);
        __builtin_memcpy(kbuf, &out, sizeof out);
        if (out_len != nullptr) *out_len = sizeof(int32_t);
        return 0;
    }
    if (cmd == BDEV_IOCTL_BLKGETSIZE64) {
        if (kbuf == nullptr || len < sizeof(uint64_t)) {
            return -static_cast<int>(EINVAL);
        }
        uint64_t size;
        {
            spinlock_interrupt_about_guard g(ino->i_lock);
            size = ino->i_size;
        }
        __builtin_memcpy(kbuf, &size, sizeof size);
        if (out_len != nullptr) *out_len = sizeof(uint64_t);
        return 0;
    }
    return -static_cast<int>(ENOTTY);
}

/* read_kernel：C9 无副作用区间读（private_file_t 懒播种/CoW 源读）。
 * FPA 临时页 bounce 逐页 kblk read → 拷 kbuf → 释放；不建/不插源页缓存，
 * 不改 flags/atime，不取任何锁（除 i_lock 快照 i_size）。 */
int64_t bdev_read_kernel(inode_t* ino, uint64_t off, void* kbuf, uint64_t len)
{
    if (!is_bdev_inode(ino)) return -static_cast<int>(EINVAL);
    if (len == 0) return 0;
    if (kbuf == nullptr) return -static_cast<int>(EINVAL);
    if (off > UINT64_MAX - len) return -static_cast<int>(EFBIG);

    uint64_t size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        size = ino->i_size;
    }
    if (off >= size) return 0;

    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr) {
        return -static_cast<int>(EIO);
    }

    uint64_t want = size - off;
    if (want > len) want = len;

    phyaddr_t pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_file, &pa);
    if (pa == 0 || alloc_rc < 0) {
        return -static_cast<int>(ENOMEM);
    }
    void* bounce = reinterpret_cast<void*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));

    uint8_t* dst = static_cast<uint8_t*>(kbuf);
    uint64_t done = 0;
    int rc = 0;
    while (done < want) {
        const uint64_t cur = off + done;
        const uint64_t page_off = cur & ~kPageMask;
        const uint64_t in_page = cur - page_off;
        uint64_t n = kPageSize - in_page;
        if (n > want - done) n = want - done;

        const kblk::status st = bdev_disk_read_page_for_read_kernel(
            e, page_off, pa, bounce);
        if (st != kblk::status::ok) {
            rc = -static_cast<int>(EIO);
            break;
        }
        const uint8_t* src =
            static_cast<const uint8_t*>(bounce) + in_page;
        __builtin_memcpy(dst + done, src, n);
        done += n;
    }

    (void)FreePagesAllocator::free(pa, kPageSize, /*exact=*/true);
    if (rc != 0) return rc;
    return static_cast<int64_t>(done);
}

/* ── 0.2.3 阶段 4（research R7.1）：bdev inode 的 swapon 回调 ──
 * 防呆 owner：只接受 Linux 兼容 swap 分区（首 4096B magic "SWAPSPACE2" @4086 +
 * version==1 @1024 + 合理 last_page），显式拒绝 RavenFS v2.0 / ext / ntfs /
 * btrfs（以及任何非 swap FS）。只读校验，不写 Linux 头、不自动格式化；引擎
 * 8B 头由 swap_storage_t::swapon 写入/校验。成功后 storage 对象常驻（swapoff
 * 运行期入口本阶段不做，后续接入时释放；失败删对象无残留）。
 * 调用上下文：VFS vfs_swapon 路径，线程态 IF=1、不持任何 VFS/自旋锁。 */
int bdev_swap_swapon(inode_t* ino, uint64_t flags)
{
    if (ino == nullptr || ino->host.klass != CONTENT_BLOCK) {
        return -static_cast<int>(EINVAL);
    }
    if (flags != 0) return -static_cast<int>(EINVAL);
    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr || !e->whole.bound()) {
        return -static_cast<int>(ENODEV);
    }
    const uint32_t lbs = e->lbs;
    if (lbs == 0 || lbs > 4096u || (4096u % lbs) != 0u) {
        return -static_cast<int>(EINVAL);
    }
    if (e->capacity_bytes < 2ull * swap_header::kPageBytes ||
        (e->capacity_bytes & (swap_header::kPageBytes - 1u)) != 0) {
        return -static_cast<int>(EINVAL);
    }
    const uint64_t pages = e->capacity_bytes / swap_header::kPageBytes;
    const uint64_t read_lbas = swap_header::kPageBytes / lbs;

    phyaddr_t bounce = 0;
    const int arc = FreePagesAllocator::alloc(
        swap_header::kPageBytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned,
        &bounce);
    if (arc < 0 || bounce == 0) return -static_cast<int>(ENOMEM);

    kblk::pbuf_t pbuf{bounce, swap_header::kPageBytes};
    const kblk::status st = e->whole.read(0, read_lbas, pbuf);
    int rc = 0;
    if (st != kblk::status::ok) {
        rc = -static_cast<int>(EIO);
    } else {
        const uint8_t* page = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(bounce)));
        uint64_t hdr_pages = 0;
        if (!swap_header::validate_linux_swap(page, swap_header::kPageBytes,
                                              e->capacity_bytes, &hdr_pages) ||
            hdr_pages != pages) {
            rc = -static_cast<int>(EINVAL);
        }
    }
    (void)FreePagesAllocator::free(bounce, swap_header::kPageBytes,
                                   /*exact=*/true);
    if (rc != 0) return rc;

    swap_storage_t* stg = new swap_storage_t();
    if (stg == nullptr) return -static_cast<int>(ENOMEM);

    Ktemplats::list_doubly<swap_interval_t> intervals;
    swap_interval_t iv{};
    iv.blk = &e->whole;
    iv.pages_count = pages;
    iv.in_blk_base_lba = 0;   /* 窗口内相对 LBA；block_device 提交时平移 start_lba */
    if (!intervals.push_back(iv)) {
        delete stg;
        return -static_cast<int>(ENOMEM);
    }
    rc = stg->swapon(intervals, 256);
    if (rc != 0) {
        delete stg;
        return rc;
    }

    /* 0.2.3 swapoff：成功后把 storage 指针挂到 entry，供路径 swapoff 定位。
     * 指针写只在 g_bdev_table_lock 短临界区内；期间不得调 engine/I/O/睡眠。
     * 复核失败（并发 unregister/重复启用）则回滚空 storage 并返回 -EBUSY，
     * 不覆盖既有指针、不泄漏。 */
    bool published = false;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        if (!e->unregistering && e->swap_storage == nullptr) {
            e->swap_storage = stg;
            published = true;
        }
    }
    if (!published) {
        const int rrc = stg->swapoff();
        if (rrc == 0) delete stg;
        return -static_cast<int>(EBUSY);
    }
    return 0;
}

/* ── 0.2.3 swapoff：bdev inode 的 swapoff 回调 ──
 * 防呆与 bdev_swap_swapon 同几何（inode/flags/entry/disk/whole/LBS/capacity）。
 * 在 g_bdev_table_lock 内检查 entry 有 swap_storage 且非 busy 后置
 * swapoff_busy=true（并发 swapoff 得 -EBUSY，未启用/重复得 -EINVAL），放锁调
 * stg->swapoff()（线程态 IF=1、不持任何锁，可睡眠/I/O/FPA）。返回后锁内清
 * swapoff_busy：成功则清 entry 指针并锁外 delete stg；失败保留指针可重试。
 * 调用上下文：VFS vfs_swapoff 路径，持 bdev inode 引用（挡 unregister）。 */
int bdev_swap_swapoff(inode_t* ino, uint64_t flags)
{
    if (ino == nullptr || ino->host.klass != CONTENT_BLOCK) {
        return -static_cast<int>(EINVAL);
    }
    if (flags != 0) return -static_cast<int>(EINVAL);
    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr || !e->whole.bound()) {
        return -static_cast<int>(ENODEV);
    }
    const uint32_t lbs = e->lbs;
    if (lbs == 0 || lbs > 4096u || (4096u % lbs) != 0u) {
        return -static_cast<int>(EINVAL);
    }
    if (e->capacity_bytes < 2ull * swap_header::kPageBytes ||
        (e->capacity_bytes & (swap_header::kPageBytes - 1u)) != 0) {
        return -static_cast<int>(EINVAL);
    }

    swap_storage_t* stg = nullptr;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        if (e->unregistering) return -static_cast<int>(EBUSY);
        if (e->swapoff_busy) return -static_cast<int>(EBUSY);
        stg = e->swap_storage;
        if (stg == nullptr) return -static_cast<int>(EINVAL);
        e->swapoff_busy = true;
    }

    const int rc = stg->swapoff();

    bool release_stg = false;
    {
        spinlock_interrupt_about_guard g(g_bdev_table_lock);
        e->swapoff_busy = false;
        if (rc == 0 && e->swap_storage == stg) {
            e->swap_storage = nullptr;
            release_stg = true;
        }
    }
    if (release_stg) {
        delete stg;
        return 0;
    }
    if (rc == 0) {
        /* 防御性：成功但 entry 指针已被并发改动 = 不变量违约，不二次 delete。 */
        return -static_cast<int>(EBUSY);
    }
    return rc;
}

} // namespace

/* ── inode_ops / file_ops 表（追加字段按声明顺序；bdev 不实现 truncate/fallocate）── */
namespace {
const inode_ops g_bdev_inode_ops = {
    .read_kernel    = bdev_read_kernel,
    .readpage_paddr = bdev_readpage_paddr_entry,
    .swapon         = bdev_swap_swapon,
    .swapoff        = bdev_swap_swapoff,
};

const file_ops g_bdev_file_ops = {
    .read    = bdev_fop_read,
    .write   = bdev_fop_write,
    .lseek   = nullptr,
    .fsync   = bdev_fop_fsync,
    .ioctl   = bdev_fop_ioctl,
    .release = bdev_fop_release,
};
} // namespace

const inode_ops* bdev_inode_ops()
{
    return &g_bdev_inode_ops;
}

const file_ops* bdev_file_ops()
{
    return &g_bdev_file_ops;
}
