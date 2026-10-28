/**
 * entity.cpp — 公共头 ravenfs_entity_t 的实现（W1 挂载/卸载骨架 + W4 句柄面）
 *
 * W4 边界（契约见 init/trimmed_ravenfs_driver.hpp）：
 *   · 构造 = 挂载（rfs::mount::boot）；失败时不留半挂载态，析构安全；
 *   · open  = dentry_lookup 命中直接打开；未命中走 dentry_create 建 REGULAR；
 *             读 inode 入句柄；同一 inode 已有句柄 → -RC_ERR_BUSY；
 *   · close = 句柄 inode 写回盘（正常路径唯一的 inode 提交点）后摘表；
 *   · 析构  = 兜底提交（对仍未 close 的句柄逐个 inode_write）+ sync + 拆 mount；
 *   · sync  = 位图（blk_alloc_.sync）→ fr（fr_alloc_.sync，内部按需写 SB）→
 *             dev->flush()；任一步失败即返回对应 -RC_ERR_*；
 *   · truncate(file, 0) = **只重置 inode 元数据**（size / data_root / inline_data），
 *             块释放与 extent 回收属数据面，见函数内 TODO（W5/W6）；
 *   · read/write/pread/pwrite/punch_hole/lseek 仍返回 NOT_SUPPORTED——数据面在
 *     W5/W6 落地，此处不假装成功。
 *
 * 单线程世界：无锁、无并发持有；dev 是借入，不负责关闭。
 * 句柄表 key = d_ino（Ktemplats::RBTree），表内每个 file_t 自带 256B inode 映像，
 * 不是全局元数据缓存（契约 §“句柄内持有 disk_data”）。
 */
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_dentry.h"

namespace {

/**
 * open 契约把关：名字 "." / ".." 一律 NAME_INVALID（driver.hpp「open 语义」）。
 * W3 的 parse_root_name 只管空名/嵌套/超长；若把 "." 放过去，dentry_create 会
 * 老老实实建一个名为 "." 的普通文件——这正是契约禁止的。trimmed 只有单层根
 * 目录，所以"最终分量是 . / .."等价于"去掉一个前导 '/' 后整串是 . / .."。
 */
bool name_is_dot_or_dotdot(const char* path)
{
    if (path == nullptr) return false;
    const char* p = path;
    if (*p == '/') ++p;
    if (p[0] == '.' && p[1] == '\0') return true;
    if (p[0] == '.' && p[1] == '.' && p[2] == '\0') return true;
    return false;
}

} // namespace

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

    /* 未 close 的句柄逐个兜底提交（等同 close，W4）。单线程世界保证此刻没有
     * 并发使用者；错误无法上报——要确认落盘请显式 close + sync()。 */
    for (auto it = files_.begin(); it != files_.end(); ++it) {
        (void)rfs::inode_write(*mnt_, (*it).d_ino, (*it).disk_data);
    }
    files_.clear();

    (void)sync();                  /* 位图 → fr（含 SB）→ flush */

    delete mnt_;
    mnt_ = nullptr;
}

living_file_t ravenfs_entity_t::open(const char* path)
{
    living_file_t f;               /* fs=nullptr, d_ino=invalid_ino, err=0 */

    if (mnt_ == nullptr) {
        f.err = -RC_ERR_STATE;
        return f;
    }

    /* ⓪ 名字边界（契约）："." / ".." 不是可打开的普通文件。W3 解析层不拦这两个
     *    名字（它只管空名/嵌套/超长），放行会被 dentry_create 建成真文件。 */
    if (name_is_dot_or_dotdot(path)) {
        f.err = -RC_ERR_NAME_INVALID;
        return f;
    }

    /* ① 路径解析：命中即打开；未命中在父目录创建 REGULAR（W3 dentry API）。
     *    名字非法 / 超长 / 嵌套目录 / 叶满等错误由 W3 层原码上抛，不猜不吞。 */
    uint64_t ino = 0;
    int rc = rfs::dentry_lookup(*mnt_, path, &ino);
    if (rc == RC_ERR_NOT_FOUND) {
        rc = rfs::dentry_create(*mnt_, path, &ino);
    }
    if (rc != RC_OK) {
        f.err = -rc;
        return f;
    }

    /* ② BUSY：同一 inode 在同一个 entity 内只允许一个句柄（key = d_ino）。
     *    先查表再读 inode，省一次盘 I/O，也让“重复 open”不产生任何副作用。 */
    file_t* exist = files_.find_by([ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (exist != nullptr) {
        f.err = -RC_ERR_BUSY;
        return f;
    }

    /* ③ 读 inode 入句柄：句柄自己持有这份映像，close 写回；无全局缓存。 */
    raven_Inode_t in{};
    if (!rfs::inode_read(*mnt_, ino, &in)) {
        f.err = -RC_ERR_IO;
        return f;
    }
    const uint32_t type = RFS_INO1_GET_TYPE(in.word1);
    if (type == INODE_TYPE_DIR) {
        f.err = -RC_ERR_IS_DIR;      /* 最终分量是目录 */
        return f;
    }
    if (type != INODE_TYPE_REGULAR) {
        /* trimmed 只创建/打开普通文件；god 建的设备/FIFO/符号链接不在范围内 */
        f.err = -RC_ERR_NOT_SUPPORTED;
        return f;
    }

    /* ④ 入表。insert 返回 false 只能是同 ino 重复（上一步已排除）——防御性 BUSY。 */
    file_t slot{};
    slot.d_ino     = ino;
    slot.cursor    = 0;
    slot.disk_data = in;
    if (!files_.insert(slot)) {
        f.err = -RC_ERR_BUSY;
        return f;
    }

    f.fs    = this;
    f.d_ino = ino;
    f.err   = 0;
    return f;
}

int ravenfs_entity_t::close(living_file_t file)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    /* 已关闭的句柄 / 别的 entity 的句柄 / 构造失败的句柄：一律 STATE。
     * （open 失败返回 err<0 且 fs == nullptr，也走这条。） */
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino) {
        return (file.err < 0) ? file.err : -RC_ERR_STATE;
    }

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    /* 写回失败时**不摘表**：句柄仍有效，调用方可重试 close，析构也会再兜底一次。
     * 写成功才是提交点，摘表在此之前会让这份 inode 映像彻底丢失。 */
    if (!rfs::inode_write(*mnt_, h->d_ino, h->disk_data)) {
        return -RC_ERR_IO;
    }

    /* erase 按值取键：h 指向节点内数据，节点会在 erase 里被释放。 */
    const file_t key = *h;
    files_.erase(key);
    return 0;
}

int64_t ravenfs_entity_t::read(living_file_t file, void* buf, uint64_t len)
{
    (void)file; (void)buf; (void)len;
    return -RC_ERR_NOT_SUPPORTED;  /* 数据面：W5（inline/direct read） */
}

int64_t ravenfs_entity_t::write(living_file_t file, const void* buf, uint64_t len)
{
    (void)file; (void)buf; (void)len;
    return -RC_ERR_NOT_SUPPORTED;  /* 数据面：W5（inline/direct write） */
}

int64_t ravenfs_entity_t::pread(living_file_t file, void* buf, uint64_t len, uint64_t offset)
{
    (void)file; (void)buf; (void)len; (void)offset;
    return -RC_ERR_NOT_SUPPORTED;  /* 数据面：W5/W6 */
}

int64_t ravenfs_entity_t::pwrite(living_file_t file, const void* buf, uint64_t len, uint64_t offset)
{
    (void)file; (void)buf; (void)len; (void)offset;
    return -RC_ERR_NOT_SUPPORTED;  /* 数据面：W5/W6 */
}

int ravenfs_entity_t::punch_hole(living_file_t file, uint64_t offset, uint64_t len)
{
    (void)file; (void)offset; (void)len;
    return -RC_ERR_NOT_SUPPORTED;  /* 数据面：W6（punch/truncate 通用） */
}

int ravenfs_entity_t::truncate(living_file_t file, uint64_t new_size)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino) {
        return (file.err < 0) ? file.err : -RC_ERR_STATE;
    }

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    if (new_size != 0) {
        /* 扩容/缩容要动数据面（inline↔direct↔extent、尾部块释放），W5/W6 落地。 */
        return -RC_ERR_NOT_SUPPORTED;
    }

    /* ── truncate(0)：只做 inode 元数据重置 ──
     * 句柄映像回到“空 inline 文件”形态；真正的提交点是 close（或析构兜底）。
     *
     * TODO(W5/W6)：块释放 / extent 树 unmap 不在这里做。W4 还没有数据面，
     * 不存在本 entity 自己分配出去的块；一旦 W5/W6 让 size / data_root 真的指向
     * 物理块，truncate(0) 必须按 draft §5.1 的顺序补上
     * 「先写新 inode（close）→ 再释放旧 run → sync 位图/fr/SB」，
     * 归属：W5 的 inline/direct 回收、W6 的 extent unmap。 */
    h->disk_data.size      = 0;
    h->disk_data.data_root = PTR_INVALID;
    __builtin_memset(h->disk_data.inline_data, 0, sizeof(h->disk_data.inline_data));

    /* cursor 按 POSIX truncate 语义不动（truncate 不改文件位置）；后续读越过
     * EOF 自然是短读，写则由 W5 决定是否补洞。 */
    return 0;
}

int64_t ravenfs_entity_t::lseek(living_file_t file, int64_t offset, int whence)
{
    (void)file; (void)offset; (void)whence;
    return -RC_ERR_NOT_SUPPORTED;  /* 顺序 I/O 游标面：随 W5 read/write 一起接线 */
}

int ravenfs_entity_t::sync()
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;

    /* 契约顺序：脏 block 位图 → inode 数据面 fr 快照（内部按需写 SB）→ flush。
     * 每一步失败立刻返回对应 RC —— 后面的步骤依赖前面的盘面状态，
     * 继续往下写只会把“账本半新旧”扩大成双引用风险（draft §5.1）。 */
    int rc = mnt_->blk_alloc_.sync();
    if (rc != RC_OK) return -rc;

    rc = mnt_->fr_alloc_.sync();   /* 条目数变化时在内部追写 SB（crc 重算） */
    if (rc != RC_OK) return -rc;

    /* SB 本身没有别的脏字段：几何由 boot 推导，不写；分配器账本已由上面两步
     * 落盘（fr 内按需提交）。这里只需要把设备写缓存刷到介质。 */
    if (!mnt_->io_.flush()) return -RC_ERR_IO;

    return 0;
}
