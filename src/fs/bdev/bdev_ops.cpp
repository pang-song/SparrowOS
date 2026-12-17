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

#include "bdev_internal.h"

#include <new>   /* ::operator new（FPA bounce 无 new，但保持统一头） */
#include <stdint.h>

#include "abi/usercall_abi.h"   /* errno V */
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h" /* PHYACC_VA */
#include "ummu/host.h"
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
        return -static_cast<int>(EINVAL_V);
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
        return -static_cast<int>(EINVAL_V);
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
        return is_release ? 0 : -static_cast<int>(EINVAL_V);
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

    const KURD_t wk = vfs_host_writeback_range(&ino->host, 0, size);
    if (error_kurd(wk)) {
        return -static_cast<int>(EIO_V);
    }

    if (e->disk->get_limits().flush_supported) {
        if (e->whole.flush() != kblk::status::ok) {
            return -static_cast<int>(EIO_V);
        }
    }
    return 0;
}

int bdev_fop_fsync(file_t* file)
{
    if (file == nullptr || file->f_inode == nullptr) {
        return -static_cast<int>(EINVAL_V);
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
        return -static_cast<int>(EINVAL_V);
    }
    inode_t* ino = file->f_inode;
    if (!is_bdev_inode(ino)) return -static_cast<int>(ENOTTY_V);

    if (cmd == BDEV_IOCTL_BLKSSZGET) {
        if (kbuf == nullptr || len < sizeof(int32_t)) {
            return -static_cast<int>(EINVAL_V);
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
            return -static_cast<int>(EINVAL_V);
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
    return -static_cast<int>(ENOTTY_V);
}

/* read_kernel：C9 无副作用区间读（private_file_t 懒播种/CoW 源读）。
 * FPA 临时页 bounce 逐页 kblk read → 拷 kbuf → 释放；不建/不插源页缓存，
 * 不改 flags/atime，不取任何锁（除 i_lock 快照 i_size）。 */
int64_t bdev_read_kernel(inode_t* ino, uint64_t off, void* kbuf, uint64_t len)
{
    if (!is_bdev_inode(ino)) return -static_cast<int>(EINVAL_V);
    if (len == 0) return 0;
    if (kbuf == nullptr) return -static_cast<int>(EINVAL_V);
    if (off > UINT64_MAX - len) return -static_cast<int>(EFBIG_V);

    uint64_t size;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        size = ino->i_size;
    }
    if (off >= size) return 0;

    bdev_entry_t* e = bdev_i(ino)->entry;
    if (e == nullptr || e->disk == nullptr) {
        return -static_cast<int>(EIO_V);
    }

    uint64_t want = size - off;
    if (want > len) want = len;

    KURD_t ak{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kPageSize, BUDDY_ALLOC_EXACT, page_state_t::user_file, ak);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        ak.result != result_code::SUCCESS) {
        return -static_cast<int>(ENOMEM_V);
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
            rc = -static_cast<int>(EIO_V);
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

} // namespace

/* ── inode_ops / file_ops 表（追加字段按声明顺序；bdev 不实现 truncate/fallocate）── */
namespace {
const inode_ops g_bdev_inode_ops = {
    .read_kernel    = bdev_read_kernel,
    .readpage_paddr = bdev_readpage_paddr_entry,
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
