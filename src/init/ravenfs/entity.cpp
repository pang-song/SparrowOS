/**
 * entity.cpp — 公共头 ravenfs_entity_t 的实现（W1 挂载/卸载骨架 + W4 句柄面）
 *
 * W4 边界（契约见 init/trimmed_ravenfs_driver.hpp）：
 *   · 构造 = 挂载（rfs::mount::boot）；失败时不留半挂载态，析构安全；
 *   · open  = dentry_lookup 命中直接打开；未命中走 dentry_create 建 REGULAR；
 *             读 inode 入句柄；同一 inode 已有句柄 → -RC_ERR_BUSY；
 *   · close = 句柄 inode 写回盘（正常路径唯一的 inode 提交点）→ 释放句柄挂账的
 *             旧 run（W5）→ 摘表；
 *   · 析构  = 兜底提交（对仍未 close 的句柄逐个 inode_write + 释放挂账 run）
 *             + sync + 拆 mount；
 *   · sync  = mount::meta_sync（位图 → 映射树节点 → fr 快照 → flush →
 *             单块换 SB → flush）；任一步失败即返回对应 -RC_ERR_*；
 *             显式 meta_sync() 是同一入口，语义见 trimmed_ravenfs_driver.hpp；
 *   · W5/W6 数据面 = read/write/pread/pwrite/lseek/truncate/punch_hole 全部接线
 *     rfs_file（inline / direct / extent 三形态）；truncate 扩缩、回迁 inline /
 *     坍缩 direct、punch 三分支都在数据面完成；
 *   · 被替换/回收的物理区间（direct 旧 run / extent 数据块 / 树节点块）走
 *     mount.pending_（按 d_ino 分桶），close/析构把 inode 写回成功后才 flush
 *     （draft §5.1：先 inode 后 free；提交失败只泄漏，绝不留悬垂引用）。
 *
 * 单线程世界：无锁、无并发持有；dev 是借入，不负责关闭。
 * 句柄表 key = d_ino（Ktemplats::RBTree），表内每个 file_t 自带 256B inode 映像，
 * 不是全局元数据缓存（契约 §“句柄内持有 disk_data”）。
 */
#include <new>   /* placement new：mount 由注入的堆交出内存 */

#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_dentry.h"
#include "init/ravenfs/rfs_file.h"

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

ravenfs_entity_t::ravenfs_entity_t(blk::device* dev, int* res, const rfs_env_t* env)
{
    /* 公共契约允许 res == nullptr；内部一律用局部码兜底 */
    int local_res = RC_ERR_STATE;
    int* out = (res != nullptr) ? res : &local_res;

    /* 注入校验：给了 env 就必须是整套——五张表都在、每张表的回调指针都非空。
     * 一张半空的表比没有表更危险，调用方迟早撞到 null 函数指针。 */
    if (env != nullptr && !rfs_env_complete(env)) {
        *out = RC_ERR_STATE;
        return;
    }

    env_ = env;
    dev_ = dev;
    if (dev_ == nullptr) {
        *out = RC_ERR_STATE;
        return;
    }

    /* mount 自身经堆能力取得（env 未注入 → 退回链接期 operator new）。 */
    void* raw = rfs_heap_alloc(env_ != nullptr ? env_->heap : nullptr,
                               sizeof(rfs::mount));
    if (raw == nullptr) {
        /* rc.hpp 无「无资源」专用码：拿不到堆只报内部状态异常 */
        *out = RC_ERR_STATE;
        return;
    }
    mnt_ = new (raw) rfs::mount();

    if (!mnt_->boot(dev_, out, env_)) {
        /* boot 失败时自身已 shutdown；这里只回收对象 */
        mnt_->~mount();
        rfs_heap_free(env_ != nullptr ? env_->heap : nullptr, raw);
        mnt_ = nullptr;
        return;
    }
}

ravenfs_entity_t::~ravenfs_entity_t()
{
    if (mnt_ == nullptr) return;   /* 未挂载：不做任何 I/O */

    /* 未 close 的句柄逐个兜底提交（等同 close，W4）。单线程世界保证此刻没有
     * 并发使用者；错误无法上报——要确认落盘请显式 close + sync()。
     * W5：先写 inode（新引用落盘），再释放句柄挂账的旧 run（draft §5.1）。
     * W6：extent 树节点 / punch / truncate 的待释放区间在 mount.pending_，
     *     同样等 inode 写成功之后才 flush（按 d_ino 分桶，不误放别人的块）。 */
    for (auto it = files_.begin(); it != files_.end(); ++it) {
        file_t& h = *it;
        if (rfs::inode_write(*mnt_, h.d_ino, h.disk_data)) {
            for (uint32_t i = 0; i < h.delayed_count; ++i)
                (void)mnt_->blk_free(h.delayed[i].base, h.delayed[i].blocks);
            mnt_->pending_.flush(*mnt_, h.d_ino);
        }
        h.delayed_count = 0;
    }
    files_.clear();

    (void)sync();                  /* 位图 → fr（含 SB）→ flush */

    mnt_->~mount();
    rfs_heap_free(env_ != nullptr ? env_->heap : nullptr, mnt_);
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
     *    名字非法 / 超长 / 嵌套目录 / 盘面状态异常等错误由 W3 层原码上抛，不猜不吞。
     *
     *    ⚠ 权限模型（设计方 2026-10-28 明确固定）：**本驱动没有权限检查**。
     *    创建属性恒为 uid=gid=0 / mode=0744（见 rfs::dentry_create），但 open
     *    路径解析**不做任何 x（执行）权限判定**，也不比对 uid/gid/mode——
     *    init.elf / panic.elf 世界是单线程 root 语义，挂载即全能力
     *    （trimmed_ravenfs_driver.hpp「挂载即全能力：不区分只读/读写句柄，
     *    不做权限检查」）。不要在后续维护中"顺手加"权限判断：那会改变契约，
     *    并让现场日志落盘在 mode 位被改坏的卷上失败。 */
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

    /* W5：新 inode 已落盘，现在才能释放被替换的旧 run（draft §5.1）。
     * free 失败只泄漏（位图仍标 used），不回滚已提交的 inode。
     * W6：extent 树节点 / punch / truncate 的待释放区间同刻 flush。 */
    for (uint32_t i = 0; i < h->delayed_count; ++i)
        (void)mnt_->blk_free(h->delayed[i].base, h->delayed[i].blocks);
    h->delayed_count = 0;
    mnt_->pending_.flush(*mnt_, h->d_ino);

    /* erase 按值取键：h 指向节点内数据，节点会在 erase 里被释放。 */
    const file_t key = *h;
    files_.erase(key);
    return 0;
}

int64_t ravenfs_entity_t::read(living_file_t file, void* buf, uint64_t len)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino)
        return (file.err < 0) ? file.err : -RC_ERR_STATE;

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    /* 顺序读：游标是句柄状态；EOF 短读按实际字节推进（POSIX read） */
    const int64_t n = rfs::file_pread(*mnt_, h->disk_data, h->cursor, buf, len);
    if (n > 0) {
        if ((uint64_t)n > ~0ULL - h->cursor) h->cursor = ~0ULL;
        else                                 h->cursor += (uint64_t)n;
    }
    return n;
}

int64_t ravenfs_entity_t::write(living_file_t file, const void* buf, uint64_t len)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino)
        return (file.err < 0) ? file.err : -RC_ERR_STATE;

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    rfs::run_ref sup{};
    const int64_t n = rfs::file_pwrite(*mnt_, h->disk_data, h->cursor, buf, len, &sup,
                                       h->d_ino);
    if (n > 0) {
        if ((uint64_t)n > ~0ULL - h->cursor) h->cursor = ~0ULL;
        else                                 h->cursor += (uint64_t)n;
        /* W5：换 run 产生的旧区间挂到句柄，close/析构写回 inode 后再释放 */
        if (sup.blocks != 0) {
            if (h->delayed_count < delayed_run_capacity) {
                h->delayed[h->delayed_count].base   = sup.base;
                h->delayed[h->delayed_count].blocks = sup.blocks;
                ++h->delayed_count;
            } else {
                (void)mnt_->blk_free(sup.base, sup.blocks);
            }
        }
    }
    return n;
}

int64_t ravenfs_entity_t::pread(living_file_t file, void* buf, uint64_t len, uint64_t offset)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino)
        return (file.err < 0) ? file.err : -RC_ERR_STATE;

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    /* 定位读：不动 cursor */
    return rfs::file_pread(*mnt_, h->disk_data, offset, buf, len);
}

int64_t ravenfs_entity_t::pwrite(living_file_t file, const void* buf, uint64_t len, uint64_t offset)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino)
        return (file.err < 0) ? file.err : -RC_ERR_STATE;

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    rfs::run_ref sup{};
    const int64_t n = rfs::file_pwrite(*mnt_, h->disk_data, offset, buf, len, &sup,
                                       h->d_ino);
    if (n > 0 && sup.blocks != 0) {
        /* 旧 run 释放必须晚于 inode 提交（§5.1）；句柄是唯一提交点 */
        if (h->delayed_count < delayed_run_capacity) {
            h->delayed[h->delayed_count].base   = sup.base;
            h->delayed[h->delayed_count].blocks = sup.blocks;
            ++h->delayed_count;
        } else {
            (void)mnt_->blk_free(sup.base, sup.blocks);
        }
    }
    return n;
}

int ravenfs_entity_t::punch_hole(living_file_t file, uint64_t offset, uint64_t len)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino) {
        return (file.err < 0) ? file.err : -RC_ERR_STATE;
    }

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    return rfs::file_punch_hole(*mnt_, h->disk_data, offset, len, h->d_ino);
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

    /* 全语义（W6）：扩/缩、三形态互转、尾部块释放、EOF 残块清零都在 rfs_file。
     * 释放出去的物理区间进 mount.pending_（按 d_ino 分桶），close/析构写回
     * inode 成功之后才真正 free（draft §5.1）。cursor 按 POSIX 不动。 */
    return rfs::file_truncate(*mnt_, h->disk_data, new_size, h->d_ino);
}

int64_t ravenfs_entity_t::lseek(living_file_t file, int64_t offset, int whence)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (file.fs != this || file.d_ino == living_file_t::invalid_ino)
        return (file.err < 0) ? file.err : -RC_ERR_STATE;

    file_t* h = files_.find_by([ino = file.d_ino](const file_t& x) {
        return (x.d_ino > ino) - (x.d_ino < ino);
    });
    if (h == nullptr) return (file.err < 0) ? file.err : -RC_ERR_STATE;

    uint64_t base = 0;
    switch (whence) {
    case seek_set: base = 0;               break;
    case seek_cur: base = h->cursor;       break;
    case seek_end: base = h->disk_data.size; break;
    default: return -RC_ERR_STATE;
    }

    uint64_t next = 0;
    if (offset < 0) {
        /* 先取 |offset|，避免对 INT64_MIN 直接取负 */
        const uint64_t mag = (uint64_t)(-(offset + 1)) + 1;
        if (mag > base) return -RC_ERR_STATE;       /* 负偏移到文件头之前 */
        next = base - mag;
    } else {
        if ((uint64_t)offset > ~0ULL - base) return -RC_ERR_STATE;
        next = base + (uint64_t)offset;
    }
    if (next > (uint64_t)INT64_MAX) return -RC_ERR_STATE;  /* 返回值是 int64_t */

    h->cursor = next;
    return (int64_t)next;
}

int ravenfs_entity_t::mkdir(const char* path)
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (path == nullptr) return -RC_ERR_STATE;

    uint64_t ino = 0;
    int rc = rfs::dentry_lookup(*mnt_, path, &ino);
    if (rc == RC_OK) {
        /* 已存在：确认是目录再放行（同名普通文件 / 悬空条目都不当目录用） */
        raven_Inode_t in{};
        if (!rfs::inode_read(*mnt_, ino, &in)) return -RC_ERR_IO;
        if (RFS_INO1_GET_TYPE(in.word1) != INODE_TYPE_DIR) return -RC_ERR_STATE;
        return 0;
    }
    if (rc != RC_ERR_NOT_FOUND) return -rc;

    rc = rfs::dentry_mkdir(*mnt_, path, &ino);
    if (rc == RC_ERR_EXIST) return 0;      /* 并发/重试：已存在即可 */
    return (rc == RC_OK) ? 0 : -rc;
}

int ravenfs_entity_t::recover_dirty_inode_free_set()
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    if (!mnt_->unclean_previous_session()) return 0;
    const int rc = mnt_->reconcile_inode_free_set();
    return (rc == RC_OK) ? 0 : -rc;
}

int ravenfs_entity_t::sync()
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;

    /* 元数据提交的唯一落盘点已收口到 mount::meta_sync（位图 → 映射树节点
     * → fr 快照 → flush → 单块换 SB → flush），此处只做错误码符号转换。 */
    const int rc = mnt_->meta_sync();
    return (rc == RC_OK) ? 0 : -rc;
}

int ravenfs_entity_t::meta_sync()
{
    if (mnt_ == nullptr) return -RC_ERR_STATE;
    const int rc = mnt_->meta_sync();
    return (rc == RC_OK) ? 0 : -rc;
}

int ravenfs_entity_t::space_info(space_info_t* out)
{
    if (mnt_ == nullptr || out == nullptr) return -RC_ERR_STATE;

    rfs::mount::space_info sp{};
    const int rc = mnt_->space_scan(&sp);
    if (rc != RC_OK) return -rc;

    out->data_start  = sp.data_start;
    out->data_end    = sp.data_end;
    out->free_blocks = sp.free_blocks;
    out->largest_run = sp.largest_run;
    return 0;
}
