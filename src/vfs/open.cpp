/* ────────────────────────────────────────────────────────────────────────
 * vfs/open.cpp — 打开 / 建目录 / 删除 / 读写助手（M2-3b / 0.2.0）
 *
 * 本文件是 VFS 的「语义层」，只做四件事，后端能力一律经函数指针下沉：
 *   1) flags 解释（白名单 / accmode / EXCL / TRUNC / DIRECTORY / APPEND）；
 *   2) 命名空间事务：`s_vfs_lock` 下 walk → 后端 ops → dcache 实例化；
 *   3) 数据面编排：`i_rwsem` 取放 + f_pos 唯一推进点（fops 只读快照）；
 *   4) inode → `sparrow_stat` 的快照（ABI 布局归 abi/usercall_abi.h）。
 *
 * ═══ vfs_open 状态机（§5.2）═══
 *
 *   参数/白名单
 *     view/path/out 任一为空          → -EINVAL
 *     flags 出现白名单外的位          → -EOPNOTSUPP
 *        （O_TMPFILE 含 O_DIRECTORY 位，但 0x400000 位不在白名单 → 仍被拒；
 *          O_DIRECT / O_PATH 同理）
 *
 *   sb + 锁
 *     绝对路径 / base==nullptr → view->root->mnt_sb；否则 base->mnt->mnt_sb
 *     O_CREAT → s_vfs_lock(write)（写锁**先**取，walk 与 create 同一临界区，
 *               不存在「读锁查、放锁再写」的 TOCTOU）
 *     其余    → s_vfs_lock(read)
 *
 *   walk（VFS_WALK_ALLOW_NEGATIVE 只在 O_CREAT 时加；O_DIRECTORY → DIRECTORY；
 *         O_NOFOLLOW → NOFOLLOW：最终符号链接不展开，正项入口翻 -ELOOP）
 *     错误（含不带 O_CREAT 时负项 → -ENOENT、尾斜杠非目录 → -ENOTDIR、
 *           O_CREAT + 尾斜杠 → -EISDIR）一律透传
 *
 *   ┌ 负项（只可能来自 O_CREAT）
 *   │   父 = dentry->d_parent（walk 保证存在）；父 inode 的 i_op->create
 *   │   成功 → d_instantiate(dentry, ino)（接管 ino 引用）→ vfs_file_alloc
 *   │
 *   └ 正项
 *       O_CREAT|O_EXCL                       → -EEXIST
 *       目录 + accmode != O_RDONLY           → -EISDIR
 *       目录 + O_TRUNC                       → -EISDIR
 *       目录                                 → 打开（O_CREAT 不带 EXCL 不报错）
 *       非目录 + O_DIRECTORY                 → -ENOTDIR（walk 已拦，防御）
 *       非目录 + O_TRUNC + 可写 + REG        → i_rwsem(write) 内 i_op->truncate(0)
 *       其余                                 → vfs_file_alloc(ino, flags, i_fop)
 *
 *   所有出口 path_put(path)；失败时 *out 恒为 nullptr。
 *
 * ═══ 读写锁路径（§3.9）═══
 *
 *   vfs_read : REG → i_rwsem(shared) → fops->read（fops 在 f_lock 内取 f_pos
 *              快照）→ n>0 时 f_lock 内 f_pos += n；非 REG 跳过 i_rwsem。
 *   vfs_write: REG → i_rwsem(write) → O_APPEND 时 i_lock 取 i_size 作为 off
 *              并把 f_pos 同步成 off（s_vfs_lock 不在本层，故无嵌套问题）；
 *              否则 f_lock 快照 f_pos 作为 off → fops->write → f_pos = off + n。
 *
 * 锁纪律（§6.2）：s_vfs_lock > i_rwsem > i_lock / f_lock；i_lock 与 f_lock
 * 都是叶锁，取完即放，不在其内调后端、不分配、不睡眠。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "vfs/open.h"

#include <new>                         /* placement new（pread/pwrite 栈上快照） */

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"          /* O_* / SEEK_* / E*_V / S_I* / sparrow_stat */
#include "Scheduler/sleep_sync.h"      /* krwlock_shared_guard / krwlock_unique_guard */
#include "util/lock.h"                 /* spinlock_interrupt_about_guard */

/* S3：S_IFBLK 打开解析入口（bdev_registry.cpp 定义）。声明为 weak 是为了
 * 让不链接 Bdev_module 的既有 VFS/tmpfs 宿主单测保持可链路；缺省按
 * -ENODEV（无 bdev 注册表 = 任何 rdev 都未登记）处理。 */
extern int bdev_open_node(inode_t* node_inode, uint32_t flags, file_t** out)
    __attribute__((weak));
/* 0.2.3 阶段 4：S_IFBLK swapon 重定向到共享 bdev inode（同上 weak 口径，
 * 不链 Bdev_module 的 VFS/宿主单测缺省按 -ENODEV）。 */
extern int bdev_lookup_inode(uint32_t rdev, inode_t** out)
    __attribute__((weak));

namespace {

inline int vfs_err(int64_t code) { return -static_cast<int>(code); }

/* ── 白名单：0.2.0 只认这 8 个位；其余（含 O_TMPFILE/O_DIRECT/O_PATH）拒绝。
 * O_ACCMODE 已包含两位，单列出来是让「只写 accmode」的调用也自然通过。 ── */
constexpr uint32_t kOpenAllowed =
    O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND |
    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

/* 命名空间锁挂在哪一个 sb 上：绝对路径 / 无 base 取 view 根挂载；
 * 相对路径取 base 的挂载。0.2.0 的 tmpfs_test 只挂单 sb，跨 sb 的写事务
 * 归 rename（M4）时再细化——那时同一路径会横跨两个 sb，需要两级锁。 */
superblock_t* open_target_sb(vfs_view_t* view, const path_t* base,
                             const char* path)
{
    if (path[0] == '/' || base == nullptr) {
        if (!view->root) return nullptr;
        return view->root->mnt_sb;
    }
    if (!base->mnt) return nullptr;
    return base->mnt->mnt_sb;
}

/* 名字是不是 "." / ".."：这两段是命名空间操作，不能作为 create/mkdir/unlink
 * 的名字载体（Linux 对 unlink(".") / mkdir("..") 同样 -EINVAL/-EEXIST）。 */
bool name_is_dot_or_dotdot(const char* name, uint16_t len)
{
    if (len == 1 && name[0] == '.') return true;
    return len == 2 && name[0] == '.' && name[1] == '.';
}

/* 打开一个已存在的 inode：只做 file 分配（inode 引用由 file 持）。 */
int open_inode(inode_t* ino, uint32_t flags, file_t** out)
{
    file_t* f = vfs_file_alloc(ino, flags, ino->i_fop);
    if (!f) return vfs_err(ENOMEM);
    *out = f;
    return 0;
}

/* ══════════════════════════ open（已持 s_vfs_lock）══════════════════════ */

int open_locked(vfs_view_t* view, const vfs_path_at_t& at,
                const vfs_open_opts& opts, file_t** out)
{
    const uint32_t flags = opts.flags;
    const uint32_t mode = opts.mode;
    const uint32_t accmode = flags & O_ACCMODE;
    const bool     want_dir = (flags & O_DIRECTORY) != 0;

    uint32_t wflags = 0;
    if (flags & O_CREAT)      wflags |= VFS_WALK_ALLOW_NEGATIVE;
    if (want_dir)             wflags |= VFS_WALK_DIRECTORY;
    /* O_NOFOLLOW 只关掉「最终段的符号链接展开」：walk 返回 LNK 正项，
     * 下面「正项」状态机入口再翻 -ELOOP（对外语义仍是 O_NOFOLLOW → ELOOP）。
     * 尾斜杠优先：`/link/` 按目录跟随，由 walk 的终局判定给 -ENOTDIR。 */
    if (flags & O_NOFOLLOW)   wflags |= VFS_WALK_NOFOLLOW;

    path_t p{};
    int ret = vfs_path_walk(view, at, wflags, &p);
    if (ret != 0) return ret;

    /* ── 负项：只有 O_CREAT 能走到这里（否则 walk 已返回 -ENOENT）── */
    if (p.dentry->d_inode == nullptr) {
        if (!(flags & O_CREAT)) { path_put(p); return vfs_err(ENOENT); }

        dentry_t* pd  = p.dentry->d_parent;
        inode_t*  pin = pd ? pd->d_inode : nullptr;
        if (!pin) { path_put(p); return vfs_err(ENOENT); }

        const inode_ops* iop = pin->i_op;
        if (!iop || !iop->create) { path_put(p); return vfs_err(EOPNOTSUPP); }

        inode_t* ino = nullptr;
        ret = iop->create(pin, p.dentry, mode, &ino);
        if (ret != 0) { path_put(p); return ret; }

        /* 后端成功才实例化缓存：失败路径上负项保持不变（下次还能重试）。
         * d_instantiate 接管 ino 的引用（dentry 成为它的一个持有者）。 */
        d_instantiate(p.dentry, ino);

        ret = open_inode(ino, flags, out);
        path_put(p);
        return ret;
    }

    /* ── 正项 ── */
    inode_t* ino    = p.dentry->d_inode;
    const bool is_dir = SPARROW_S_ISDIR(ino->i_mode);

    /* O_NOFOLLOW 命中最终符号链接：walk 按 NOFOLLOW 保留了 LNK 正项，
     * 这里才是「拒绝打开」的唯一判定点（§5.2「打开符号链接」）。 */
    if ((flags & O_NOFOLLOW) && SPARROW_S_ISLNK(ino->i_mode)) {
        path_put(p);
        return vfs_err(ELOOP);
    }

    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        path_put(p);
        return vfs_err(EEXIST);
    }

    if (is_dir) {
        if (accmode != O_RDONLY) { path_put(p); return vfs_err(EISDIR); }
        if (flags & O_TRUNC)     { path_put(p); return vfs_err(EISDIR); }
        ret = open_inode(ino, flags, out);
        path_put(p);
        return ret;
    }

    if (want_dir) { path_put(p); return vfs_err(ENOTDIR); }

    /* 0.2.2.5 S3：S_IFBLK 节点按 i_rdev 解析共享 bdev inode；文件对象的
     * f_inode 是 bdev inode（mode/rdev/size/blksize 与 fstat 一致），以
     * bdev inode 的 i_fop 分派。O_TRUNC 由 bdev_open_node 拒 -EINVAL；
     * 未登记 rdev → -ENODEV；O_DIRECTORY 已在上方 -ENOTDIR。 */
    if (SPARROW_S_ISBLK(ino->i_mode)) {
        if (bdev_open_node == nullptr) {
            path_put(p);
            return vfs_err(ENODEV);
        }
        file_t* bf = nullptr;
        const int bret = bdev_open_node(ino, flags, &bf);
        path_put(p);
        if (bret < 0) return bret;
        *out = bf;
        return 0;
    }

    /* 设备 / FIFO / SOCK 节点（M6-3 空桩）：非 REG/LNK/BLK → -ENODEV。
     * LNK 不在此列：不开 O_NOFOLLOW 时 walk 已跟随目标展开，
     * 带 O_NOFOLLOW 时上面的 ELOOP 先回；这里留 LNK 判断只为防御。 */
    if (!SPARROW_S_ISREG(ino->i_mode) && !SPARROW_S_ISLNK(ino->i_mode)) {
        path_put(p);
        return vfs_err(ENODEV);
    }

    /* O_TRUNC：只对可写的 REG 生效。O_RDONLY|O_TRUNC 按 §5.2 的建议给 -EINVAL
     * （Linux 在这里是「未定义」；草案把它定成显式错误，便于测试打）。 */
    if (flags & O_TRUNC) {
        if (accmode == O_RDONLY) { path_put(p); return vfs_err(EINVAL); }
        if (!SPARROW_S_ISREG(ino->i_mode)) { path_put(p); return vfs_err(EINVAL); }

        const inode_ops* iop = ino->i_op;
        if (!iop || !iop->truncate) { path_put(p); return vfs_err(EOPNOTSUPP); }

        /* 数据面锁：整次 truncate 独占（§3.9 的分层：VFS 取 i_rwsem）。 */
        krwlock_unique_guard wg(ino->i_rwsem);
        ret = iop->truncate(ino, 0);
        if (ret != 0) { path_put(p); return ret; }
    }

    ret = open_inode(ino, flags, out);
    path_put(p);
    return ret;
}

/* ══════════════════════════ 删除（unlink / rmdir 共用）══════════════════ */

int remove_locked(vfs_view_t* view, const path_t* base, const char* path,
                  bool is_rmdir)
{
    /* 名字检查必须在 walk 之前做：walk 会把 "." / ".." 规范化掉，
     * 走到终局时已看不出原始最后一段是什么（"/d/." 与 "/d" 同形）。 */
    vfs_parent_result par{};
    int ret = vfs_path_parent(view, {base, path}, &par);
    if (ret != 0) return ret;
    const bool bad = name_is_dot_or_dotdot(par.name, par.name_len);
    if (bad) { path_put(par.parent); return vfs_err(EINVAL); }

    /* 挂载点保护（rmdir → -EBUSY，§5.2 / §3.5 规则 6）。
     *
     * 必须从**父目录一侧**取挂载点 dentry 的计数：终局 walk 会跨进子挂载，
     * 拿到的是子 sb 的根 dentry（那个根的 d_mount_count 恒为 0，父挂载里的
     * 挂载点 dentry 才有计数）。vfs_path_parent 停在最后一段之前、不跨挂载，
     * 正好给出父目录；再按名字取条目即可。
     *
     * 计数在 d_lock 内取快照；dput 放锁外（dput 自己会拿 d_lock），且只认
     * 「本 sb 内该名字的 dentry」——负项/未入缓存天然没有挂载计数。
     * unlink 不走这条：目录 unlink 由后端返回 -EISDIR。 */
    if (is_rmdir) {
        dentry_t* mp = d_lookup(par.parent.dentry->d_sb, par.parent.dentry, par.name, par.name_len);
        uint32_t  mount_count = 0;
        if (mp) {
            {
                spinlock_interrupt_about_guard g(mp->d_lock);
                mount_count = mp->d_mount_count;
            }
            dput(mp);
        }
        if (mount_count > 0) {
            path_put(par.parent);
            return vfs_err(EBUSY);
        }
    }
    path_put(par.parent);

    path_t p{};
    /* NOFOLLOW：删除的是**名字本身**，绝不跟随最终符号链接（Linux unlink/rmdir
     * 同口径）。`/link/` 仍会先按目录跟随再由终局判定回 -ENOTDIR。 */
    ret = vfs_path_walk(view, {base, path}, VFS_WALK_NOFOLLOW, &p);
    if (ret != 0) return ret;

    dentry_t* d = p.dentry;
    inode_t*  target = d->d_inode;
    if (target == nullptr) { path_put(p); return vfs_err(ENOENT); }

    dentry_t* pd  = d->d_parent;
    inode_t*  pin = pd ? pd->d_inode : nullptr;
    if (!pin) { path_put(p); return vfs_err(ENOENT); }

    const inode_ops* iop = pin->i_op;
    const auto op = is_rmdir ? (iop ? iop->rmdir : nullptr)
                             : (iop ? iop->unlink : nullptr);
    if (!op) { path_put(p); return vfs_err(EOPNOTSUPP); }

    ret = op(pin, d);
    if (ret == 0) {
        /* 后端条目已删：dcache 同事务转负项，lookup 立刻看不到正项。
         * d_drop 摘哈希/别名并置新；随后 path_put 的 dput 把它释放干净
         * （未入哈希的 dentry 在 dput 归零时走 vfs_dentry_free）。
         * 另按 key 兜底清理同键残余重复 dentry（根因已由 d_add 唯一性阻止）。 */
        superblock_t* dsb = d->d_sb;
        dentry_t* dparent = d->d_parent;
        const char* dname = d->d_name;
        const uint16_t dname_len = d->d_name_len;
        d_drop(d);
        dcache_drop_duplicates(dsb, dparent, dname, dname_len, nullptr);
    }
    path_put(p);
    return ret;
}

/* ══════════════════════════════ f_pos 助手 ═════════════════════════════ */

uint64_t pos_snapshot(file_t* f)
{
    spinlock_interrupt_about_guard g(f->f_lock);
    return f->f_pos;
}

void pos_store(file_t* f, uint64_t pos)
{
    spinlock_interrupt_about_guard g(f->f_lock);
    f->f_pos = pos;
}

uint64_t inode_size_snapshot(inode_t* ino)
{
    spinlock_interrupt_about_guard g(ino->i_lock);
    return ino->i_size;
}

} // namespace

/* ═══════════════════════════════════ open ═══════════════════════════════ */

int vfs_open(vfs_view_t* view, const vfs_path_at_t& at,
             const vfs_open_opts& opts, file_t** out)
{
    if (out) *out = nullptr;
    if (!view || !at.path || !out) return vfs_err(EINVAL);
    if (opts.flags & ~kOpenAllowed) return vfs_err(EOPNOTSUPP);

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    if (opts.flags & O_CREAT) {
        /* 写锁先取：walk 与 create 在同一临界区，杜绝「查完放锁再创建」的 TOCTOU。 */
        krwlock_unique_guard g(sb->s_vfs_lock);
        return open_locked(view, at, opts, out);
    }

    krwlock_shared_guard g(sb->s_vfs_lock);
    return open_locked(view, at, opts, out);
}

/* ═══════════════════════════════════ mkdir ══════════════════════════════ */

int vfs_mkdir(vfs_view_t* view, const path_t* base, const char* path,
              uint32_t mode)
{
    if (!view || !path) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, base, path);
    if (!sb) return vfs_err(ENOENT);

    krwlock_unique_guard g(sb->s_vfs_lock);

    vfs_parent_result par{};
    int ret = vfs_path_parent(view, {base, path}, &par);
    if (ret != 0) return ret;

    if (name_is_dot_or_dotdot(par.name, par.name_len)) {
        path_put(par.parent);
        return vfs_err(EINVAL);
    }

    inode_t* pin = par.parent.dentry->d_inode;
    const inode_ops* iop = pin ? pin->i_op : nullptr;
    if (!iop || !iop->mkdir) { path_put(par.parent); return vfs_err(EOPNOTSUPP); }

    /* 已存在（正项或缓存负项都得先问后端，见下）：缓存命中正项直接 EEXIST；
     * 命中负项不能信（负项不是「不存在」的证明，§3.5 规则 3），照旧问后端。 */
    {
        dentry_t* hit = d_lookup(par.parent.dentry->d_sb, par.parent.dentry, par.name, par.name_len);
        if (hit) {
            const bool positive = (hit->d_inode != nullptr);
            dput(hit);
            if (positive) { path_put(par.parent); return vfs_err(EEXIST); }
        }
    }

    dentry_t* cand = vfs_dentry_alloc(par.parent.dentry->d_sb, par.parent.dentry,
                                    par.name, par.name_len);
    if (!cand) { path_put(par.parent); return vfs_err(ENOMEM); }

    inode_t* ino = nullptr;
    ret = iop->mkdir(pin, cand, mode, &ino);
    if (ret != 0) {
        dput(cand);             /* 未入链：dput 到 0 直接释放 */
        path_put(par.parent);
        return ret;
    }

    /* 发布：d_add 接管 ino 引用并保证同键唯一；冲突时返回 canonical +1 引用
     * （如已缓存负项就地转正），丢弃未入链候选并释放 canonical 的临时引用。 */
    dentry_t* canon = d_add(cand, ino);
    if (canon != cand) dput(canon);
    dput(cand);                 /* 归零 → 进 LRU；缓存继续持有对象 */
    path_put(par.parent);
    return 0;
}

/* ═══════════════════════════════════ mknod ═══════════════════════════════ */

/* 0.2.0 空桩：只建 inode（stat / rdev 可见），打开一律 -ENODEV。
 * 事务形状与 vfs_mkdir 完全一致：锁前只判类型（不必进临界区），锁内做
 * path_parent / 名字检查 / 已存在检查 / 后端 mknod / dcache 实例化。 */
int vfs_mknod(vfs_view_t* view, const vfs_path_at_t& at,
              uint32_t mode, uint32_t rdev)
{
    if (!view || !at.path) return vfs_err(EINVAL);

    /* 类型白名单：REG / CHR / BLK。FIFO/SOCK（无 pipe/socket 子系统）与
     * 目录（走 mkdir）都拒绝，与 §5.2「mknod（0.2.0 进，空桩）」一致。 */
    const uint32_t type = mode & S_IFMT;
    if (type != S_IFREG && type != S_IFCHR && type != S_IFBLK) {
        return vfs_err(EOPNOTSUPP);
    }

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    krwlock_unique_guard g(sb->s_vfs_lock);

    vfs_parent_result par{};
    int ret = vfs_path_parent(view, at, &par);
    if (ret != 0) return ret;

    if (name_is_dot_or_dotdot(par.name, par.name_len)) {
        path_put(par.parent);
        return vfs_err(EINVAL);
    }

    inode_t* pin = par.parent.dentry->d_inode;
    const inode_ops* iop = pin ? pin->i_op : nullptr;
    if (!iop || !iop->mknod) { path_put(par.parent); return vfs_err(EOPNOTSUPP); }

    /* 已存在：缓存正项直接 EEXIST；负项不可信（同 mkdir，照旧问后端）。 */
    {
        dentry_t* hit = d_lookup(par.parent.dentry->d_sb, par.parent.dentry, par.name, par.name_len);
        if (hit) {
            const bool positive = (hit->d_inode != nullptr);
            dput(hit);
            if (positive) { path_put(par.parent); return vfs_err(EEXIST); }
        }
    }

    dentry_t* cand = vfs_dentry_alloc(par.parent.dentry->d_sb, par.parent.dentry,
                                    par.name, par.name_len);
    if (!cand) { path_put(par.parent); return vfs_err(ENOMEM); }

    inode_t* ino = nullptr;
    ret = iop->mknod(pin, cand, mode, rdev, &ino);
    if (ret != 0) {
        dput(cand);             /* 未入链：dput 到 0 直接释放 */
        path_put(par.parent);
        return ret;
    }

    dentry_t* canon = d_add(cand, ino);   /* 接管 ino 引用；保证同键唯一 */
    if (canon != cand) dput(canon);
    dput(cand);                 /* 归零 → 进 LRU；缓存继续持有对象 */
    path_put(par.parent);
    return 0;
}

/* ═══════════════════════════════ unlink / rmdir ═════════════════════════ */

int vfs_unlink(vfs_view_t* view, const path_t* base, const char* path)
{
    if (!view || !path) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, base, path);
    if (!sb) return vfs_err(ENOENT);

    krwlock_unique_guard g(sb->s_vfs_lock);
    return remove_locked(view, base, path, false);
}

int vfs_rmdir(vfs_view_t* view, const path_t* base, const char* path)
{
    if (!view || !path) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, base, path);
    if (!sb) return vfs_err(ENOENT);

    krwlock_unique_guard g(sb->s_vfs_lock);
    return remove_locked(view, base, path, true);
}

/* ════════════════════════════════ read / write ══════════════════════════ */

namespace {

/* fops 调用 + f_pos 推进（fops 内部只读 f_pos 快照，不推进）。
 * 返回值：n > 0 → f_pos 前进 n；n == 0（EOF）与 n < 0（错误）不动 f_pos。 */
int64_t call_and_advance(file_t* f, bool is_write, void* kbuf, uint64_t len)
{
    const int64_t n = is_write ? f->f_op->write(f, kbuf, len)
                               : f->f_op->read(f, kbuf, len);
    if (n > 0) {
        spinlock_interrupt_about_guard g(f->f_lock);
        f->f_pos += static_cast<uint64_t>(n);
    }
    return n;
}

} // namespace

int64_t vfs_read(file_t* f, void* kbuf, uint64_t len)
{
    if (!f || !f->f_inode) return vfs_err(EINVAL);
    if (!f->f_op || !f->f_op->read) return vfs_err(EOPNOTSUPP);

    inode_t* ino = f->f_inode;
    if (!SPARROW_S_ISREG(ino->i_mode) && !SPARROW_S_ISBLK(ino->i_mode)) {
        /* 目录 / console：不取 i_rwsem；目录由 fops 返回 -EISDIR。 */
        return call_and_advance(f, false, kbuf, len);
    }

    krwlock_shared_guard g(ino->i_rwsem);
    return call_and_advance(f, false, kbuf, len);
}

int64_t vfs_write(file_t* f, const void* kbuf, uint64_t len)
{
    if (!f || !f->f_inode) return vfs_err(EINVAL);
    if (!f->f_op || !f->f_op->write) return vfs_err(EOPNOTSUPP);

    inode_t* ino = f->f_inode;
    if (!SPARROW_S_ISREG(ino->i_mode) && !SPARROW_S_ISBLK(ino->i_mode)) {
        return call_and_advance(f, true, const_cast<void*>(kbuf), len);
    }

    /* 数据面独占：O_APPEND 的「读 i_size + 写」必须与并发写串行。 */
    krwlock_unique_guard g(ino->i_rwsem);

    const bool append = (f->f_flags & O_APPEND) != 0;
    uint64_t off;
    if (append) {
        /* append 起点 = 当前 i_size；同时把 f_pos 对齐过去，让 fops 的快照一致。 */
        off = inode_size_snapshot(ino);
        pos_store(f, off);
    } else {
        off = pos_snapshot(f);
    }

    const int64_t n = f->f_op->write(f, kbuf, len);
    if (n > 0) {
        /* 写完 f_pos = off + n（短写也落在真实结束位置，不是 off 原地）。 */
        pos_store(f, off + static_cast<uint64_t>(n));
    }
    return n;
}

/* ═══════════════════════════════════ lseek ══════════════════════════════ */

int64_t vfs_lseek(file_t* f, int64_t off, int whence)
{
    if (!f) return vfs_err(EINVAL);
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
        return vfs_err(EINVAL);
    }

    int64_t base = 0;
    if (whence == SEEK_CUR) {
        const uint64_t cur = pos_snapshot(f);
        if (cur > static_cast<uint64_t>(INT64_MAX)) return vfs_err(EINVAL);
        base = static_cast<int64_t>(cur);
    } else if (whence == SEEK_END) {
        const uint64_t size = inode_size_snapshot(f->f_inode);
        if (size > static_cast<uint64_t>(INT64_MAX)) return vfs_err(EINVAL);
        base = static_cast<int64_t>(size);
    }

    int64_t npos = 0;
    /* 负结果 / 溢出一律 -EINVAL：检查在写 f_pos 之前做，不留半更新的偏移。 */
    if (__builtin_add_overflow(base, off, &npos) || npos < 0) {
        return vfs_err(EINVAL);
    }

    pos_store(f, static_cast<uint64_t>(npos));
    return npos;
}

/* ═══════════════════════════════════ fstat ══════════════════════════════ */

namespace {

/* inode → sparrow_stat 的唯一快照点（vfs_fstat / vfs_stat 共用）。
 * 一次 i_lock 内拷完所有可变字段：快照之间不能出现「size 已长、blocks 还旧」
 * 这类撕裂（§3.9：不睡眠、不分配，锁内只读）。
 * 调用者保证 ino / out 非空（入参防御留在各自的导出函数里）。 */
void fill_stat(inode_t* ino, sparrow_stat* out)
{
    uint32_t mode, nlink, uid, gid, rdev, blksize;
    uint64_t size;
    int64_t  atime_s, mtime_s, ctime_s;
    uint32_t atime_ns, mtime_ns, ctime_ns;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        mode     = ino->i_mode;
        nlink    = ino->i_nlink;
        uid      = ino->i_uid;
        gid      = ino->i_gid;
        rdev     = ino->i_rdev;
        size     = ino->i_size;
        blksize  = ino->i_blksize;
        atime_s  = ino->i_atime_s;  atime_ns  = ino->i_atime_ns;
        mtime_s  = ino->i_mtime_s;  mtime_ns  = ino->i_mtime_ns;
        ctime_s  = ino->i_ctime_s;  ctime_ns  = ino->i_ctime_ns;
    }

    /* sparrow_stat 是 ABI 的平凡布局（无构造函数）：整块清零合法，
     * __pad0 / __unused 必须是确定的 0，不能把栈垃圾交给用户。 */
    __builtin_memset(out, 0, sizeof *out);

    out->st_dev     = ino->i_sb ? ino->i_sb->s_dev : 0;
    out->st_ino     = ino->i_ino;
    out->st_nlink   = nlink;
    out->st_mode    = mode;
    out->st_uid     = uid;
    out->st_gid     = gid;
    out->st_rdev    = rdev;
    out->st_size    = static_cast<int64_t>(size);
    out->st_blksize = blksize ? static_cast<int64_t>(blksize) : 4096;
    /* st_blocks 以 512B 为单位：4K 页 = 8 块（目录的 i_size 是条目数，
     * 这里按同一公式给一个稳定值，测试不得把它当字节数，§5.2）。 */
    out->st_blocks  = static_cast<int64_t>(((size + 4095u) / 4096u) * 8u);

    out->st_atim.tv_sec  = atime_s;  out->st_atim.tv_nsec  = atime_ns;
    out->st_mtim.tv_sec  = mtime_s;  out->st_mtim.tv_nsec  = mtime_ns;
    out->st_ctim.tv_sec  = ctime_s;  out->st_ctim.tv_nsec  = ctime_ns;
}

} // namespace

int vfs_fstat(file_t* f, sparrow_stat* out)
{
    if (!f || !f->f_inode || !out) return vfs_err(EINVAL);
    fill_stat(f->f_inode, out);
    return 0;
}

/* ═══════════════════════════════ stat（按路径）═══════════════════════════ */

namespace {

/* syscall 层按 D-f 白名单拦过；这里仍收窄一次，保证「VFS 层不静默吞未来
 * 语义」（§8 R8）：AT_REMOVEDIR 之类落到本层也必须是 -EINVAL。 */
constexpr uint32_t kStatFlagsAllowed =
    AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH;

} // namespace

/* 只读路径 stat：walk + fill_stat 全程持目标 sb 的 `s_vfs_lock(shared)`，
 * 与并发的 unlink/rmdir/rename（`s_vfs_lock(write)` + d_drop/tmpfs_dir_del）
 * 串行，防止 `p.dentry->d_inode` 在读取前被摘空。
 *
 * 锁归属与 vfs_open 同口径：绝对路径/无 base 取 view 根挂载的 sb，相对路径
 * 取 base 的挂载；AT_EMPTY_PATH 走 base 所在挂载的 sb。单 sb 取锁、不嵌套
 * 多把 sb 锁，故不会 ABBA（跨子挂载的已知边界见 LockDiscipline/报告）。
 * walk 的引用由本层 path_put。 */
int vfs_stat(vfs_view_t* view, const vfs_path_at_t& at,
             uint32_t flags, sparrow_stat* out)
{
    if (!view || !out) return vfs_err(EINVAL);
    if (flags & ~kStatFlagsAllowed) return vfs_err(EINVAL);

    if (at.path == nullptr || at.path[0] == '\0') {
        if ((flags & AT_EMPTY_PATH) == 0) return vfs_err(ENOENT);
        if (at.base == nullptr) return vfs_err(ENOENT);
        superblock_t* bsb = (at.base->mnt != nullptr)
                                ? at.base->mnt->mnt_sb : nullptr;
        if (bsb == nullptr) return vfs_err(ENOENT);
        krwlock_shared_guard g(bsb->s_vfs_lock);
        inode_t* ino = (at.base->dentry != nullptr)
                           ? at.base->dentry->d_inode : nullptr;
        if (ino == nullptr) return vfs_err(ENOENT);
        fill_stat(ino, out);
        return 0;
    }

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    /* AT_NO_AUTOMOUNT 在此自然被忽略：0.2 没有按挂载传播的自动挂载。 */
    uint32_t wflags = 0;
    if (flags & AT_SYMLINK_NOFOLLOW) wflags |= VFS_WALK_NOFOLLOW;

    krwlock_shared_guard g(sb->s_vfs_lock);
    path_t p{};
    const int ret = vfs_path_walk(view, at, wflags, &p);
    if (ret != 0) return ret;

    inode_t* ino = p.dentry->d_inode;
    if (ino == nullptr) {           /* 缺省 walk 不会给负项，防御 */
        path_put(p);
        return vfs_err(ENOENT);
    }

    fill_stat(ino, out);
    path_put(p);
    return 0;
}

/* ═══════════════════════════ set_owner（0.2.1 B3）═══════════════════════ */

int vfs_set_owner(vfs_view_t* view, const vfs_path_at_t& at,
                  uint32_t uid, uint32_t gid)
{
    if (!view || !at.path) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    krwlock_unique_guard g(sb->s_vfs_lock);

    path_t p{};
    const int ret = vfs_path_walk(view, at, VFS_WALK_NOFOLLOW, &p);
    if (ret != 0) return ret;

    inode_t* ino = (p.dentry != nullptr) ? p.dentry->d_inode : nullptr;
    if (!ino) {
        path_put(p);
        return vfs_err(ENOENT);
    }

    {
        spinlock_interrupt_about_guard ig(ino->i_lock);
        ino->i_uid = uid;
        ino->i_gid = gid;
    }
    path_put(p);
    return 0;
}

/* ═══════════════════════════════ truncate ═══════════════════════════════ */

namespace {

/* inode 级 truncate 校验 + 执行：路径版与 fd 版共享的唯一口径。
 *   目录 → -EISDIR；非 REG 非目录 → -EINVAL；后端无 truncate → -EOPNOTSUPP。
 * 类型/能力判定在取锁之前做；i_rwsem(write) 的锁范围与旧路径版逐字相同
 * （整次后端调用独占）。调用者保证 ino 非空。 */
int truncate_inode(inode_t* ino, uint64_t size)
{
    if (SPARROW_S_ISDIR(ino->i_mode)) return vfs_err(EISDIR);
    if (!SPARROW_S_ISREG(ino->i_mode)) return vfs_err(EINVAL);

    const inode_ops* iop = ino->i_op;
    if (!iop || !iop->truncate) return vfs_err(EOPNOTSUPP);

    /* 数据面锁：整次 truncate 独占（§3.9 的分层：VFS 取 i_rwsem）。 */
    krwlock_unique_guard wg(ino->i_rwsem);
    return iop->truncate(ino, size);
}

} // namespace

/* 命名空间侧 walk + 判类型后进 i_rwsem(write) 调后端。与 open 的 O_TRUNC
 * 分支同口径：walk 到数据操作全程持 `s_vfs_lock(shared)`，锁序
 * `s_vfs_lock > i_rwsem`；namespace 写事务取 `s_vfs_lock(write)`，故 walk
 * 得到的 dentry/inode 在临界区内不会被 d_drop/tmpfs_dir_del 摘掉。 */
int vfs_truncate(vfs_view_t* view, const path_t* base, const char* path,
                 uint64_t size)
{
    if (!view || !path) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, base, path);
    if (!sb) return vfs_err(ENOENT);

    krwlock_shared_guard g(sb->s_vfs_lock);
    path_t p{};
    const int wret = vfs_path_walk(view, {base, path}, 0, &p);
    if (wret != 0) return wret;

    inode_t* ino = p.dentry->d_inode;
    if (ino == nullptr) { path_put(p); return vfs_err(ENOENT); }

    const int ret = truncate_inode(ino, size);
    path_put(p);
    return ret;
}

/* ═══════════════════════════════ fallocate ══════════════════════════════ */

namespace {

/* VFS 层 mode 白名单（§5.2）：0 / KEEP_SIZE / PUNCH_HOLE|KEEP_SIZE。
 * 后端也要再判一次（就地调 i_op 的调用方不能绕过）；这里先回 -EOPNOTSUPP
 * 让错误在进入路径解析前就确定，也让模式位不合法时不白跑一次 walk。 */
bool fallocate_mode_ok(uint32_t mode)
{
    if (mode & FALLOC_FL_PUNCH_HOLE) {
        return mode == (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE);
    }
    return mode == 0 || mode == FALLOC_FL_KEEP_SIZE;
}

/* mode / len / off 的参数校验（路径版与 fd 版共享）：
 * 坏 mode → -EOPNOTSUPP；len == 0 → -EINVAL；off + len 溢出 → -EFBIG。 */
int fallocate_args_check(uint32_t mode, uint64_t off, uint64_t len)
{
    if (!fallocate_mode_ok(mode)) return vfs_err(EOPNOTSUPP);
    if (len == 0) return vfs_err(EINVAL);
    if (off > ~0ull - len) return vfs_err(EFBIG);
    return 0;
}

/* inode 级 fallocate 校验 + 执行：路径版与 fd 版共享的唯一口径。
 *   目录 → -EISDIR；非 REG（CHR/BLK/…）→ -ENODEV；后端无 fallocate →
 *   -EOPNOTSUPP；参数校验同上。i_rwsem(write) 整次后端调用独占。
 * 调用者保证 ino 非空。 */
int fallocate_inode(inode_t* ino, uint32_t mode, uint64_t off, uint64_t len)
{
    const int arg = fallocate_args_check(mode, off, len);
    if (arg != 0) return arg;

    if (SPARROW_S_ISDIR(ino->i_mode)) return vfs_err(EISDIR);
    if (!SPARROW_S_ISREG(ino->i_mode)) return vfs_err(ENODEV);

    const inode_ops* iop = ino->i_op;
    if (!iop || !iop->fallocate) return vfs_err(EOPNOTSUPP);

    krwlock_unique_guard wg(ino->i_rwsem);
    return iop->fallocate(ino, mode, off, len);
}

} // namespace

int vfs_fallocate(vfs_view_t* view, const vfs_path_at_t& at,
                  const vfs_falloc_spec& spec)
{
    if (!view || !at.path) return vfs_err(EINVAL);

    /* 参数校验留在 walk 之前：坏 mode + 不存在路径仍先报 -EOPNOTSUPP，
     * 与抽函数之前的错误优先级逐字一致（fallocate_inode 内只是复跑防御）。 */
    const int arg = fallocate_args_check(spec.mode, spec.off, spec.len);
    if (arg != 0) return arg;

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    /* 默认 walk：跟随最终符号链接（Linux fallocate 同 truncate）。
     * 与 vfs_truncate 同口径：walk + 数据面操作全程持 s_vfs_lock(shared)，
     * 锁序 `s_vfs_lock > i_rwsem`，与 namespace 写事务互斥。 */
    krwlock_shared_guard g(sb->s_vfs_lock);
    path_t p{};
    const int wret = vfs_path_walk(view, at, 0, &p);
    if (wret != 0) return wret;

    inode_t* ino = p.dentry->d_inode;
    if (ino == nullptr) { path_put(p); return vfs_err(ENOENT); }

    const int ret = fallocate_inode(ino, spec.mode, spec.off, spec.len);
    path_put(p);
    return ret;
}

/* ═════════════════════ fd 版 truncate / fallocate（J5）══════════════════ */

/* fd 只是「已解析的 inode + flags」：类型/后端/锁全部复用路径版的
 * truncate_inode / fallocate_inode，两个入口不可能口径分叉。 */
int vfs_ftruncate(file_t* f, uint64_t size)
{
    if (!f || !f->f_inode) return vfs_err(EINVAL);
    return truncate_inode(f->f_inode, size);
}

int vfs_fallocate_at(file_t* f, uint32_t mode, uint64_t off, uint64_t len)
{
    if (!f || !f->f_inode) return vfs_err(EINVAL);

    /* 显式复跑参数白名单：与路径版同口径，且让「空 fd」优先于参数错误
     * （fd 无效时不会因为 mode 先报 EOPNOTSUPP 而掩盖 EBADF/EINVAL）。 */
    const int arg = fallocate_args_check(mode, off, len);
    if (arg != 0) return arg;

    return fallocate_inode(f->f_inode, mode, off, len);
}

/* ═══════════════════════ 显式偏移读写（J5 / D-e）═════════════════════════ */

namespace {

/* 栈上临时 file 快照的构造（§0 D-e）：
 *   · 非平凡类型必须 placement new 构造，禁止清零代替构造（宪法 §3.4.1）；
 *   · 只共享 inode / f_op / f_private / f_flags；f_pos = off；
 *   · **不持 inode 引用**、不参与真实 file 的 f_count；
 *   · f_lock 是快照自带的独立实例，不共享真实 file 的锁。
 * for_write 时清掉 O_APPEND：pwrite 的位置只由 off 决定（D-g）。 */
void snapshot_init(file_t* snap, file_t* f, uint64_t off, bool for_write)
{
    new (snap) file_t{};
    snap->f_flags   = f->f_flags;
    if (for_write) snap->f_flags &= ~O_APPEND;
    snap->f_pos     = off;
    snap->f_inode   = f->f_inode;
    snap->f_op      = f->f_op;
    snap->f_private = f->f_private;
}

} // namespace

int64_t vfs_pread(file_t* f, void* kbuf, uint64_t len, uint64_t off)
{
    if (!f || !f->f_inode) return vfs_err(EINVAL);
    /* 显式偏移按 int64 的有符号语义看：越过 INT64_MAX 视为负偏移。 */
    if (off > static_cast<uint64_t>(INT64_MAX)) return vfs_err(EINVAL);

    alignas(file_t) unsigned char storage[sizeof(file_t)];
    file_t* snap = reinterpret_cast<file_t*>(storage);
    snapshot_init(snap, f, off, false);

    const int64_t n = vfs_read(snap, kbuf, len);
    snap->~file_t();
    return n;
}

int64_t vfs_pwrite(file_t* f, const void* kbuf, uint64_t len, uint64_t off)
{
    if (!f || !f->f_inode) return vfs_err(EINVAL);
    if (off > static_cast<uint64_t>(INT64_MAX)) return vfs_err(EINVAL);

    alignas(file_t) unsigned char storage[sizeof(file_t)];
    file_t* snap = reinterpret_cast<file_t*>(storage);
    snapshot_init(snap, f, off, true);

    const int64_t n = vfs_write(snap, kbuf, len);
    snap->~file_t();
    return n;
}

/* ═══════════════════════════════ statfs（按路径）═════════════════════════ */

/* 路径解析跟随最终符号链接（Linux statfs 同 truncate）；跨挂载时 p.mnt 已是
 * 目标 mount，直接取它的 sb。walk/取 sb 期间持起点 sb 的 `s_vfs_lock(shared)`，
 * 与 namespace 写事务串行（与 vfs_open/vfs_stat 同口径）；statfs 计数本身由
 * 后端用 s_lock 做快照（§5.2）。 */
int vfs_statfs(vfs_view_t* view, const path_t* base, const char* path,
               sparrow_statfs* out)
{
    if (!view || !out) return vfs_err(EINVAL);

    /* 空路径 = view 根（与 base 无关）；vfs_path_walk 本身把空串当 ENOENT。 */
    const char*  eff_path = path;
    const path_t* eff_base = base;
    if (eff_path == nullptr || eff_path[0] == '\0') {
        eff_path = "/";
        eff_base = nullptr;
    }

    superblock_t* lock_sb = open_target_sb(view, eff_base, eff_path);
    if (!lock_sb) return vfs_err(ENOENT);

    krwlock_shared_guard g(lock_sb->s_vfs_lock);
    path_t p{};
    int ret = vfs_path_walk(view, {eff_base, eff_path}, 0, &p);
    if (ret != 0) return ret;

    superblock_t* sb = p.mnt ? p.mnt->mnt_sb : nullptr;
    if (sb == nullptr) {
        path_put(p);
        return vfs_err(ENOENT);
    }

    const super_ops* sop = sb->s_op;
    if (!sop || !sop->statfs) {
        path_put(p);
        return vfs_err(EOPNOTSUPP);
    }

    ret = sop->statfs(sb, out);
    path_put(p);
    return ret;
}

/* ═══════════════════════════ swapon（阶段 4）═══════════════════════════ */

/* swapon 分两段：walk + 取对象信息在 `s_vfs_lock(shared)` 内完成；后端
 * 回调（bdev 校验可睡眠/kblk）必须在锁外执行（见 open.h 调用上下文契约），
 * 因此锁内只做单字段快照（BLK 的 rdev）或安全取 inode 引用（REG 的
 * vfs_inode_try_get），出锁后再调回调并归还引用。 */
int vfs_swapon(vfs_view_t* view, const vfs_path_at_t& at, uint64_t flags)
{
    if (view == nullptr || at.path == nullptr || at.path[0] == '\0') {
        return vfs_err(EINVAL);
    }
    if (flags != 0) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    uint32_t rdev = 0;
    inode_t* reg_ino = nullptr;
    enum { kOther, kBlk, kReg } kind = kOther;
    {
        krwlock_shared_guard g(sb->s_vfs_lock);
        path_t p{};
        const int wret = vfs_path_walk(view, at, 0, &p);
        if (wret != 0) return wret;
        inode_t* ino = p.dentry ? p.dentry->d_inode : nullptr;
        if (ino == nullptr) {
            path_put(p);
            return vfs_err(ENOENT);
        }

        if (SPARROW_S_ISBLK(ino->i_mode)) {
            rdev = ino->i_rdev;   /* 只借节点取 rdev；回调走共享 bdev inode */
            kind = kBlk;
        } else if (SPARROW_S_ISREG(ino->i_mode)) {
            if (!vfs_inode_try_get(ino)) {
                path_put(p);
                return vfs_err(ENOENT);
            }
            reg_ino = ino;
            kind = kReg;
        }
        path_put(p);
        if (kind == kOther) return vfs_err(EOPNOTSUPP);
    }

    if (kind == kBlk) {
        if (bdev_lookup_inode == nullptr) return vfs_err(ENODEV);
        inode_t* bino = nullptr;
        const int lr = bdev_lookup_inode(rdev, &bino);
        if (lr < 0) return lr;
        if (bino == nullptr) return vfs_err(ENODEV);
        const inode_ops* iop = bino->i_op;
        const int rc = (iop != nullptr && iop->swapon != nullptr)
                           ? iop->swapon(bino, flags)
                           : vfs_err(EOPNOTSUPP);
        vfs_inode_put(bino);
        return rc;
    }

    const inode_ops* iop = reg_ino->i_op;
    const int rc = (iop != nullptr && iop->swapon != nullptr)
                       ? iop->swapon(reg_ino, flags)
                       : vfs_err(EOPNOTSUPP);
    vfs_inode_put(reg_ino);
    return rc;
}

/* ═══════════════════════════ swapoff（0.2.3）═══════════════════════════ */

/* 与 vfs_swapon 同构的两段式：`s_vfs_lock(shared)` 内只做 walk + 单字段
 * 快照（BLK 的 rdev）或安全取 inode 引用（REG 的 vfs_inode_try_get），锁外
 * 调后端回调并归还引用（回调可睡眠/等 I/O/FPA，不得持 VFS/自旋锁）。 */
int vfs_swapoff(vfs_view_t* view, const vfs_path_at_t& at, uint64_t flags)
{
    if (view == nullptr || at.path == nullptr || at.path[0] == '\0') {
        return vfs_err(EINVAL);
    }
    if (flags != 0) return vfs_err(EINVAL);

    superblock_t* sb = open_target_sb(view, at.base, at.path);
    if (!sb) return vfs_err(ENOENT);

    uint32_t rdev = 0;
    inode_t* reg_ino = nullptr;
    enum { kOther, kBlk, kReg } kind = kOther;
    {
        krwlock_shared_guard g(sb->s_vfs_lock);
        path_t p{};
        const int wret = vfs_path_walk(view, at, 0, &p);
        if (wret != 0) return wret;
        inode_t* ino = p.dentry ? p.dentry->d_inode : nullptr;
        if (ino == nullptr) {
            path_put(p);
            return vfs_err(ENOENT);
        }

        if (SPARROW_S_ISBLK(ino->i_mode)) {
            rdev = ino->i_rdev;   /* 只借节点取 rdev；回调走共享 bdev inode */
            kind = kBlk;
        } else if (SPARROW_S_ISREG(ino->i_mode)) {
            if (!vfs_inode_try_get(ino)) {
                path_put(p);
                return vfs_err(ENOENT);
            }
            reg_ino = ino;
            kind = kReg;
        }
        path_put(p);
        if (kind == kOther) return vfs_err(EOPNOTSUPP);
    }

    if (kind == kBlk) {
        if (bdev_lookup_inode == nullptr) return vfs_err(ENODEV);
        inode_t* bino = nullptr;
        const int lr = bdev_lookup_inode(rdev, &bino);
        if (lr < 0) return lr;
        if (bino == nullptr) return vfs_err(ENODEV);
        const inode_ops* iop = bino->i_op;
        const int rc = (iop != nullptr && iop->swapoff != nullptr)
                           ? iop->swapoff(bino, flags)
                           : vfs_err(EOPNOTSUPP);
        vfs_inode_put(bino);
        return rc;
    }

    const inode_ops* iop = reg_ino->i_op;
    const int rc = (iop != nullptr && iop->swapoff != nullptr)
                       ? iop->swapoff(reg_ino, flags)
                       : vfs_err(EOPNOTSUPP);
    vfs_inode_put(reg_ino);
    return rc;
}

/* ═══════════════════════════════ fsync ═══════════════════════════════════ */

int vfs_fsync(file_t* f)
{
    if (!f) return vfs_err(EINVAL);
    /* 没有 fsync 后端 = 无脏数据需要落盘（tmpfs 常态）。 */
    if (!f->f_op || !f->f_op->fsync) return 0;
    return f->f_op->fsync(f);
}

/* ═══════════════════════════════════ ioctl ═══════════════════════════════ */

/* 0.2.2.5 S3：分派 f_op->ioctl；kbuf 为内核 staging、out_len 返回后端实际
 * 写出的字节数。无回调或后端未知 cmd（后端返回 -ENOTTY）统一 -ENOTTY。 */
int vfs_ioctl_kbuf(file_t* f, uint32_t cmd, const vfs_ioctl_buf* buf)
{
    if (!f || buf == nullptr) return vfs_err(EINVAL);
    if (buf->out_len != nullptr) *buf->out_len = 0;
    if (!f->f_op || !f->f_op->ioctl) return vfs_err(ENOTTY);
    if (buf->kbuf == nullptr || buf->len == 0) return vfs_err(EINVAL);
    return f->f_op->ioctl(f, cmd, buf->kbuf, buf->len, buf->out_len);
}

/* 兼容旧签名：8 B 栈 staging（足够本切片白名单两个命令）；arg 非 0 时按
 * out_len 拷到调用方提供的内核缓冲（不解释为用户指针）。 */
int vfs_ioctl(file_t* f, uint64_t cmd, uint64_t arg)
{
    if (!f) return vfs_err(EINVAL);
    if (!f->f_op || !f->f_op->ioctl) return vfs_err(ENOTTY);
    uint8_t kbuf[8];
    __builtin_memset(kbuf, 0, sizeof kbuf);
    uint32_t out_len = 0;
    const int ret = f->f_op->ioctl(f, static_cast<uint32_t>(cmd), kbuf,
                                   static_cast<uint32_t>(sizeof kbuf),
                                   &out_len);
    if (ret < 0) return ret;
    if (out_len > sizeof kbuf) out_len = sizeof kbuf;
    if (arg != 0 && out_len > 0) {
        __builtin_memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(arg)),
                         kbuf, out_len);
    }
    return 0;
}
