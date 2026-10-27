/**
 * entity.cpp — 公共头 ravenfs_entity_t 的实现（W1：只有挂载/卸载骨架）
 *
 * W1 边界：
 *   · 构造 = 挂载（rfs::mount::boot）；失败时不留半挂载态，析构安全；
 *   · 析构 = 兜底提交 + 卸载：先替未 close 的句柄写回 inode，再 sync、再拆 mount；
 *   · open/close/read/write/pread/pwrite/lseek/punch_hole/truncate 一律返回
 *     NOT_SUPPORTED / STATE —— 数据面在 W2~W5 才落地，此处不假装成功；
 *   · sync 返回 0：W1 位图/fr 的写回路径（rfs_alloc）尚未接线，无可落盘之物。
 *
 * 单线程世界：无锁、无并发持有；dev 是借入，不负责关闭。
 */
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"

ravenfs_entity_t::ravenfs_entity_t(blk::device* dev, int* res)
{
    /* 公共契约允许 res == nullptr；内部一律用局部码兜底 */
    int local_res = RC_ERR_STATE;
    int* out = (res != nullptr) ? res : &local_res;

    dev_ = dev;
    if (dev_ == nullptr) {
        *out = RC_ERR_STATE;
        return;
    }

    mnt_ = new rfs::mount();
    if (mnt_ == nullptr) {
        /* rc.hpp 无「无资源」专用码：拿不到堆只报内部状态异常 */
        *out = RC_ERR_STATE;
        return;
    }

    if (!mnt_->boot(dev_, out)) {
        /* boot 失败时自身已 shutdown；这里只回收对象 */
        delete mnt_;
        mnt_ = nullptr;
        return;
    }
}

ravenfs_entity_t::~ravenfs_entity_t()
{
    if (mnt_ == nullptr) return;   /* 未挂载：不做任何 I/O */

    /* 未 close 的句柄逐个兜底提交（等同 close）。W1 表恒空，保留骨架给 W4。 */
    for (auto it = files_.begin(); it != files_.end(); ++it) {
        (void)rfs::inode_write(*mnt_, (*it).d_ino, (*it).disk_data);
    }
    files_.clear();

    (void)sync();                  /* W1 返回 0：无可落盘的分配器账本 */

    delete mnt_;
    mnt_ = nullptr;
}

living_file_t ravenfs_entity_t::open(const char* path)
{
    (void)path;
    living_file_t f;               /* fs=nullptr, d_ino=invalid_ino, err=0 */
    f.err = -RC_ERR_NOT_SUPPORTED; /* W1：dentry 查找/插入未接线（W3） */
    return f;
}

int ravenfs_entity_t::close(living_file_t file)
{
    (void)file;
    return -RC_ERR_STATE;          /* 表恒空，任何句柄都不属于本 entity */
}

int64_t ravenfs_entity_t::read(living_file_t file, void* buf, uint64_t len)
{
    (void)file; (void)buf; (void)len;
    return -RC_ERR_NOT_SUPPORTED;
}

int64_t ravenfs_entity_t::write(living_file_t file, const void* buf, uint64_t len)
{
    (void)file; (void)buf; (void)len;
    return -RC_ERR_NOT_SUPPORTED;
}

int64_t ravenfs_entity_t::pread(living_file_t file, void* buf, uint64_t len, uint64_t offset)
{
    (void)file; (void)buf; (void)len; (void)offset;
    return -RC_ERR_NOT_SUPPORTED;
}

int64_t ravenfs_entity_t::pwrite(living_file_t file, const void* buf, uint64_t len, uint64_t offset)
{
    (void)file; (void)buf; (void)len; (void)offset;
    return -RC_ERR_NOT_SUPPORTED;
}

int ravenfs_entity_t::punch_hole(living_file_t file, uint64_t offset, uint64_t len)
{
    (void)file; (void)offset; (void)len;
    return -RC_ERR_NOT_SUPPORTED;
}

int ravenfs_entity_t::truncate(living_file_t file, uint64_t new_size)
{
    (void)file; (void)new_size;
    return -RC_ERR_NOT_SUPPORTED;
}

int64_t ravenfs_entity_t::lseek(living_file_t file, int64_t offset, int whence)
{
    (void)file; (void)offset; (void)whence;
    return -RC_ERR_NOT_SUPPORTED;
}

int ravenfs_entity_t::sync()
{
    /* W1：位图 / inode 面 fr / SB 的写回归 rfs_alloc（W2）。此刻盘面未被本实体改过，
     * 报 0 才是诚实的（没有“未落盘的账本”）。 */
    return 0;
}
