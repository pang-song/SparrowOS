/* ────────────────────────────────────────────────────────────────────────
 * vfs/namei.cpp — 路径解析实现（M2-3a / M5-1 / 0.2.0）
 *
 * 两件事：
 *   1) `vfs_path_walk`：从起点逐段解析，返回一个带引用的 `path_t`；
 *   2) `vfs_path_parent`：解析父目录 + 把最后一段名字留在原串里（不拷贝），
 *      供 mkdir/unlink/create 的名字载体使用。
 *
 * 状态机（§7.1 / §3.2 / §5.2）——每个出口都成对放引用：
 *
 *   起点
 *     path[0]=='/' 或 base==nullptr → view->root（无 root → -ENOENT）
 *     否则                          → *base（相对路径；0.2.0 无 cwd）
 *
 *   段
 *     ""（连续 '/'）  → 跳过（折叠）
 *     "."             → 不改变 current
 *     ".."            → dentry != mnt->mnt_root：d_parent
 *                       否则 mnt->mnt_parent != null：跨到 mnt_mountpoint
 *                       否则停在 view 根（mnt_root）
 *     普通名          → dcache 查；miss 造候选 → 后端 lookup → d_add 回填
 *                       逐段检查目录类型；命中后查 view->mounts 跨挂载
 *
 *   符号链接（M5-1）
 *     中间段一律展开；最终段：
 *       (NOFOLLOW && is_last && !trailing_slash) → 不展开，走终局返回 LNK 正项
 *       其余                                     → 展开：target + rest 拼成新路径，
 *                                                 外层循环以 hops+1 重走整条路径
 *     绝对 target 以 view 根为基准；相对 target 以链接所在目录为基准；
 *     hops >= VFS_MAXSYMLINKS → -ELOOP；目标长 0 / 拼接后 >= VFS_PATH_MAX
 *     → -ENAMETOOLONG。
 *
 *   终局
 *     VFS_WALK_PARENT          → 最后一段不查，直接返回父
 *     尾斜杠                    → 最终必须是目录（ENOTDIR）
 *     ALLOW_NEGATIVE + 尾斜杠   → -EISDIR（创建带尾斜杠，§5.2）
 *     负项                      → 未带 ALLOW_NEGATIVE → -ENOENT
 *     VFS_WALK_DIRECTORY        → 非目录 → -ENOTDIR
 *
 * 引用纪律（三条，任何错误出口都不许漏）：
 *   · `cur` 在解析全程持 1 个 mnt 引用 + 1 个 dentry 引用；错误出口统一
 *     `path_put(cur)`，成功出口把这一组原样转交 `*out`；
 *   · 每段查到的子 dentry 用**分配/命中时自带的那个引用**继续走，切换时只
 *     `dput` 上一段的临时引用；因为 dcache 自己不持引用，负项/正项在走完后
 *     `dput` 到 0 即进 LRU（§3.5 规则 4，沿用 M1-2 的语义）；
 *   · 跨挂载时先用 `path_get` 拿新 (mnt, dentry) 一组，再 `path_put` 旧一组，
 *     顺序反了会让 mount/dentry 在中途出现 0 引用；
 *   · 展开符号链接时 `cur` 在递归前释放；相对目标的 base 目录在释放 `cur`
 *     之前 `path_get` 取好自己的引用，递归返回后再放——两笔引用互不重叠。
 *
 * 递归层只在自己成功时写 `*out`；失败时 `*out` 保持调用方给的值（公开入口
 * 已置 nullptr）。本文件不取 `s_vfs_lock`（锁由 open/namespace 事务层持有），
 * 不打印、不读用户指针。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "vfs/vfs.h"
#include "abi/usercall_abi.h"   /* ENOENT / ENOTDIR / ENAMETOOLONG / ELOOP ... */
#include "util/lock.h"          /* spinlock_interrupt_about_guard（i_lock 快照 i_size） */

namespace {

inline int vfs_err(int64_t code) { return -static_cast<int>(code); }

/* 段长判据：0 或超 sb->s_max_name_len → -ENAMETOOLONG。
 * 长度是 uint32（可能在 65535 以上），比较完再窄化成 uint16 给 dentry/dcache，
 * 避免先截断再比较造成「超长名字被当成短名」。 */
inline bool name_too_long(uint32_t len, const superblock_t* sb)
{
    return len == 0 || len > sb->s_max_name_len;
}

/* walk 状态机上下文：一次递归层共享的解析状态（不隐藏控制流）。 */
struct walk_state {
    vfs_view_t* view;
    const path_t* base;
    const char* path;
    uint32_t flags;
    uint32_t hops;
};

struct walk_step {
    const char* rest;
    bool is_last;
    bool trailing_slash;
};

/* 展开一次符号链接：`cur` 是刚解析出的 LNK 正项（持 1 组引用），`rest`
 * 指向原路径串里该段之后的 `/...`（或空串，尾斜杠也原样保留在这里）。
 *
 * 本函数**消费** `cur` 的引用：无论成功失败，返回后调用方不得再碰 `cur`。
 * 成功时在 out_joined 分配拼接后的下一路径（调用方 delete[]），相对目标
 * 另在 out_base 持有链接所在目录的引用（调用方 path_put）；由调用方的
 * 外层循环继续解析。返回 0 或负 errno。
 *
 * 不使用递归：40 层链接会叠加 40 层 walk_impl/follow_symlink 帧，超过
 * 16 KiB 内核 priv_stack 会触发 #DF；这里只构造下一轮数据，调用栈恒定。
 */
int symlink_expand_next(path_t& cur, const char* rest, uint32_t hops,
                        char** out_joined, path_t* out_base,
                        bool* out_have_base)
{
    int     ret       = 0;
    char*   tbuf      = nullptr;
    char*   joined    = nullptr;
    path_t  rbase{};
    bool    have_base = false;
    uint64_t tlen      = 0;
    uint32_t rest_len  = 0;
    if (out_joined != nullptr) *out_joined = nullptr;
    if (out_have_base != nullptr) *out_have_base = false;
    if (out_base != nullptr) {
        out_base->mnt = nullptr;
        out_base->dentry = nullptr;
    }

    inode_t* ino = cur.dentry->d_inode;
    const inode_ops* iop = ino ? ino->i_op : nullptr;
    if (!iop || !iop->readlink) { ret = vfs_err(EOPNOTSUPP); goto out; }

    /* 展开次数上限：40 段链接的链可解析，第 41 次展开 → -ELOOP。 */
    if (hops >= VFS_MAXSYMLINKS) { ret = vfs_err(ELOOP); goto out; }

    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        tlen = ino->i_size;
    }
    /* 长度为 0 只可能来自损坏的 inode：按超长防御，不返回「0 字节的假成功」。 */
    if (tlen == 0 || tlen >= VFS_PATH_MAX) {
        ret = vfs_err(ENAMETOOLONG);
        goto out;
    }

    tbuf = new char[static_cast<size_t>(tlen) + 1u];
    if (!tbuf) { ret = vfs_err(ENOMEM); goto out; }

    {
        const int n = iop->readlink(cur.dentry, tbuf,
                                    static_cast<uint32_t>(tlen));
        if (n <= 0) {
            /* 后端没读出字节：负值是错误；0 与 i_size 快照矛盾，按超长防御。 */
            ret = (n < 0) ? n : vfs_err(ENAMETOOLONG);
            goto out;
        }
        tlen = static_cast<uint64_t>(n);
        tbuf[n] = '\0';
    }

    while (rest[rest_len] != '\0') ++rest_len;
    if (tlen + rest_len >= VFS_PATH_MAX) {
        ret = vfs_err(ENAMETOOLONG);
        goto out;
    }

    joined = new char[static_cast<size_t>(tlen) + rest_len + 1u];
    if (!joined) { ret = vfs_err(ENOMEM); goto out; }
    for (uint64_t i = 0; i < tlen; ++i) joined[i] = tbuf[i];
    for (uint32_t i = 0; i < rest_len; ++i) joined[tlen + i] = rest[i];
    joined[tlen + rest_len] = '\0';

    /* 相对目标以「符号链接所在目录」为基准；绝对目标从 view 根重启。 */
    if (joined[0] != '/') {
        dentry_t* parent = cur.dentry->d_parent;
        if (parent == nullptr) { ret = vfs_err(EINVAL); goto out; }
        rbase.mnt    = cur.mnt;
        rbase.dentry = parent;
        path_get(rbase);
        have_base = true;
    }

    *out_joined = joined;
    joined = nullptr;
    if (have_base) {
        *out_base = rbase;
        rbase.mnt = nullptr;
        rbase.dentry = nullptr;
        have_base = false;
    }
    *out_have_base = (out_base->dentry != nullptr);
    ret = 0;

out:
    delete[] joined;
    delete[] tbuf;
    if (have_base) path_put(rbase);
    path_put(cur);
    return ret;
}

/* ── 起点选择：绝对 / 无 base 取 view 根，相对取 base（只设初值，不取引用）── */
int walk_select_start(vfs_view_t* view, const path_t* base, path_t* out)
{
    if (base == nullptr) {
        if (view->root == nullptr) return vfs_err(ENOENT);   /* no-root */
        out->mnt    = view->root;
        out->dentry = view->root->mnt_root;
    } else {
        if (base->mnt == nullptr || base->dentry == nullptr) {
            return vfs_err(EINVAL);
        }
        out->mnt    = base->mnt;
        out->dentry = base->dentry;
    }
    if (out->dentry == nullptr) return vfs_err(ENOENT);
    return 0;
}

/* ── 段提取：折叠连续 '/'、切分当前段、预看本段是否最后一段 ── */
bool walk_next_segment(const char*& p, const char*& seg, uint32_t& seg_len,
                       bool& is_last)
{
    while (*p == '/') ++p;      /* 连续斜杠折叠 / 前导斜杠 */
    if (*p == '\0') return false;

    seg = p;
    while (*p != '\0' && *p != '/') ++p;
    seg_len = static_cast<uint32_t>(p - seg);

    /* 预看：本段之后还有没有非斜杠字节（尾斜杠不算「还有一段」）。 */
    const char* q = p;
    while (*q == '/') ++q;
    is_last = (*q == '\0');
    return true;
}

/* ── ".."：不查挂载、不查类型；命名空间上溯（同挂载 d_parent / 跨父挂载）── */
void walk_apply_dotdot(walk_state& st, path_t& cur)
{
    (void)st;
    if (cur.dentry != cur.mnt->mnt_root) {
        /* 同一个挂载内上溯：子 dentry 对父持强引用，d_parent 恒有效。 */
        dentry_t* par = cur.dentry->d_parent;
        if (par) {
            dget(par);
            dentry_t* old = cur.dentry;
            cur.dentry = par;
            dput(old);
        }
        /* par == nullptr 不可能出现（非 mnt_root 必有父）；保守停住。 */
    } else if (cur.mnt->mnt_parent != nullptr) {
        /* 跨回父挂载：新一组引用先取，再放旧一组。 */
        path_t np{ cur.mnt->mnt_parent, cur.mnt->mnt_mountpoint };
        if (np.dentry) {
            path_get(np);
            path_t prev{ cur.mnt, cur.dentry };
            cur = np;
            path_put(prev);
        }
    }
    /* 否则（view 根）保持不动。 */
}

/* ── 子项查找：dcache 命中自带 +1 引用；miss 造候选 → 后端 lookup → 回填 ── */
int walk_lookup_dcache(path_t& cur, const char* seg, uint32_t seg_len,
                       dentry_t** out_child)
{
    inode_t* din = cur.dentry->d_inode;
    superblock_t* sb = din->i_sb;
    const uint16_t nlen = static_cast<uint16_t>(seg_len);
    dentry_t* child = d_lookup(sb, cur.dentry, seg, nlen);
    if (child == nullptr) {
        dentry_t* cand = vfs_dentry_alloc(sb, cur.dentry, seg, nlen);
        if (cand == nullptr) return vfs_err(ENOMEM);

        const inode_ops* iop = din->i_op;
        if (iop == nullptr || iop->lookup == nullptr) {
            dput(cand);
            return vfs_err(EOPNOTSUPP);
        }

        inode_t* got = nullptr;
        int ret = iop->lookup(din, cand, &got);
        if (ret < 0) {
            dput(cand);         /* 候选未入链：dput 到 0 直接释放 */
            return ret;         /* 透传后端 errno */
        }

        /* d_add 接管 got 的所有权（nullptr = 负项），并在 g_dcache.lock 内做
         * 同键唯一性复查：无冲突发布 cand（本段原有引用继续持有）；若并发
         * 读者已发布同键 canonical，则 d_add 返回 canonical +1 引用，丢弃
         * 未入链的 cand（dput 释放）。 */
        dentry_t* canon = d_add(cand, got);
        if (canon != cand) {
            dput(cand);
            child = canon;
        } else {
            child = cand;
        }
    }
    *out_child = child;
    return 0;
}

/* ── 跨挂载：只在「往下走进子项」时查 view->mounts（`..` 不走这里）。
 * 根挂载 mnt_mountpoint == nullptr，天然不会命中。── */
void walk_cross_mount(vfs_view_t* view, path_t& cur, dentry_t* child)
{
    vfsmount_t* submnt = vfs_view_find_mount(view, child);
    if (submnt != nullptr) {
        path_t np{ submnt, submnt->mnt_root };
        if (np.dentry) {
            path_get(np);       /* 新一组：mnt_count++ / d_count++ */
            path_t prev{ cur.mnt, cur.dentry };
            dput(child);        /* 子挂载根改用 np.dentry 那一份引用 */
            cur = np;
            path_put(prev);     /* 放旧一组 */
        } else {
            /* 子挂载没有根（不该发生）：按普通子项继续，不用裸指针。 */
            dentry_t* old = cur.dentry;
            cur.dentry = child;
            dput(old);
        }
    } else {
        dentry_t* old = cur.dentry;
        cur.dentry = child;
        dput(old);
    }
}

int walk_lookup_child(vfs_view_t* view, path_t& cur, const char* seg,
                      uint32_t seg_len)
{
    inode_t* din = cur.dentry->d_inode;
    if (din == nullptr) return vfs_err(ENOENT);
    if (!SPARROW_S_ISDIR(din->i_mode)) return vfs_err(ENOTDIR);
    if (name_too_long(seg_len, din->i_sb)) return vfs_err(ENAMETOOLONG);

    dentry_t* child = nullptr;
    const int ret = walk_lookup_dcache(cur, seg, seg_len, &child);
    if (ret != 0) return ret;
    walk_cross_mount(view, cur, child);
    return 0;
}

/* 中间段必须是目录；负项没有 inode，视作不存在。 */
int walk_check_intermediate_dir(const path_t& cur, bool is_last)
{
    if (is_last) return 0;
    inode_t* cin = cur.dentry->d_inode;
    if (cin == nullptr) return vfs_err(ENOENT);
    if (!SPARROW_S_ISDIR(cin->i_mode)) return vfs_err(ENOTDIR);
    return 0;
}

/* ── 终局判定（§5.2 / §7.1 步骤 3）── */
int walk_finalize(walk_state& st, path_t& cur, bool trailing_slash,
                  path_t* out)
{
    const bool have_inode = (cur.dentry->d_inode != nullptr);
    const bool is_dir = have_inode && SPARROW_S_ISDIR(cur.dentry->d_inode->i_mode);

    if (trailing_slash) {
        /* 创建语义 + 尾斜杠：路径指向「一个必须是目录的已有对象」，与创建互斥。 */
        if (st.flags & VFS_WALK_ALLOW_NEGATIVE) {
            path_put(cur);
            return vfs_err(EISDIR);
        }
        if (!is_dir) { path_put(cur); return vfs_err(ENOTDIR); }
    }

    if (!have_inode) {
        if (!(st.flags & VFS_WALK_ALLOW_NEGATIVE)) {
            path_put(cur);
            return vfs_err(ENOENT);
        }
        if (st.flags & VFS_WALK_DIRECTORY) {
            path_put(cur);
            return vfs_err(ENOENT);
        }
    } else if ((st.flags & VFS_WALK_DIRECTORY) && !is_dir) {
        path_put(cur);
        return vfs_err(ENOTDIR);
    }

    /* 成功：这一组引用转交调用者（path_put 由调用者成对调用）。 */
    *out = cur;
    return 0;
}

/* ════════════════════════════════ walk ══════════════════════════════════ */

int walk_impl(walk_state& st, path_t* out)
{
    if (!st.view || !st.path || !out) return vfs_err(EINVAL);

    vfs_view_t* const view = st.view;
    const uint32_t flags = st.flags;
    const path_t* base = st.base;
    const char* path = st.path;
    char* owned_path = nullptr;
    path_t owned_base{};
    bool have_owned_base = false;
    uint32_t hops = 0;
    int ret = 0;

    /* 符号链接展开用外层循环重跑整条路径，而不是递归 walk_impl。
     * path 指向的 joined 串与 base 引用的生命周期由本层统一持有，
     * 每次展开替换为下一轮，函数退出时释放；调用栈不随链接层数增长。 */
    for (;;) {
        uint32_t path_len = 0;
        while (path[path_len] != '\0') ++path_len;
        if (path_len == 0) { ret = vfs_err(ENOENT); break; }

        const bool trailing_slash = (path[path_len - 1] == '/');
        path_t cur{};
        const path_t* start_base = (path[0] == '/') ? nullptr : base;
        ret = walk_select_start(view, start_base, &cur);
        if (ret != 0) break;

        /* 解析期间持自己那一组引用；成功时原样转交 *out。 */
        path_get(cur);

        walk_state cur_st{view, base, path, flags, hops};
        const char* p = path;
        bool restarted = false;
        for (;;) {
            const char* seg = nullptr;
            uint32_t seg_len = 0;
            bool is_last = false;
            if (!walk_next_segment(p, seg, seg_len, is_last)) {
                ret = walk_finalize(cur_st, cur, trailing_slash, out);
                goto done;
            }

            /* "." —— 不改变 current。 */
            if (seg_len == 1 && seg[0] == '.') continue;

            /* ".." —— 不查挂载、不查类型：它是命名空间操作，不是 lookup。 */
            if (seg_len == 2 && seg[0] == '.' && seg[1] == '.') {
                walk_apply_dotdot(cur_st, cur);
                continue;
            }

            /* VFS_WALK_PARENT：最后一段只做名字分离，不查（vfs_path_parent 复用）。 */
            if ((flags & VFS_WALK_PARENT) && is_last) {
                ret = walk_finalize(cur_st, cur, trailing_slash, out);
                goto done;
            }

            const int lret = walk_lookup_child(view, cur, seg, seg_len);
            if (lret != 0) { path_put(cur); ret = lret; goto done; }

            inode_t* nin = cur.dentry->d_inode;
            const bool is_link = (nin != nullptr && SPARROW_S_ISLNK(nin->i_mode));
            const bool keep_final =
                (flags & VFS_WALK_NOFOLLOW) && is_last && !trailing_slash;
            if (is_link && !keep_final) {
                const walk_step step{p, is_last, trailing_slash};
                char* next_path = nullptr;
                path_t next_base{};
                bool next_have_base = false;
                ret = symlink_expand_next(cur, step.rest, hops, &next_path,
                                          &next_base, &next_have_base);
                if (ret != 0) goto done;

                delete[] owned_path;
                owned_path = next_path;
                if (have_owned_base) {
                    path_put(owned_base);
                    owned_base = path_t{};
                    have_owned_base = false;
                }
                if (next_have_base) {
                    owned_base = next_base;
                    have_owned_base = true;
                    base = &owned_base;
                } else {
                    base = nullptr;
                }
                path = owned_path;
                ++hops;
                restarted = true;
                break;
            }

            const int dret = walk_check_intermediate_dir(cur, is_last);
            if (dret != 0) { path_put(cur); ret = dret; goto done; }
        }
        if (restarted) continue;
    }

done:
    delete[] owned_path;
    if (have_owned_base) path_put(owned_base);
    return ret;
}

} // namespace

/* ════════════════════════════════ walk 入口 ═════════════════════════════ */

int vfs_path_walk(vfs_view_t* view, const vfs_path_at_t& at, uint32_t flags,
                  path_t* out)
{
    if (out) {
        out->mnt    = nullptr;
        out->dentry = nullptr;
    }
    if (!view || !at.path || !out) return vfs_err(EINVAL);
    walk_state st{view, at.base, at.path, flags, 0};
    return walk_impl(st, out);
}

/* ════════════════════════════════ parent ════════════════════════════════ */

int vfs_path_parent(vfs_view_t* view, const vfs_path_at_t& at,
                    vfs_parent_result* out)
{
    if (out) {
        out->parent.mnt    = nullptr;
        out->parent.dentry = nullptr;
        out->name          = nullptr;
        out->name_len      = 0;
    }

    if (!view || !at.path || !out) return vfs_err(EINVAL);

    const char* path = at.path;
    uint32_t path_len = 0;
    while (path[path_len] != '\0') ++path_len;
    if (path_len == 0) return vfs_err(EINVAL);
    /* 末尾斜杠 = 要求「已存在的目录」，与 mkdir/unlink/create 的名字语义互斥。 */
    if (path[path_len - 1] == '/') return vfs_err(EINVAL);

    /* 最后一段：从串尾往前找最后一个 '/'。 */
    uint32_t start = path_len;
    while (start > 0 && path[start - 1] != '/') --start;
    const uint32_t name_len = path_len - start;
    if (name_len == 0) return vfs_err(EINVAL);   /* 全斜杠（理论上已被上面拦住） */

    /* 父目录：PARENT 标志让 walk 停在最后一段之前（"." / ".." 仍会被规范化）。
     * 中间段的符号链接照常展开；最终段不查，故不会在这里展开。 */
    int ret = vfs_path_walk(view, at, VFS_WALK_PARENT, &out->parent);
    if (ret != 0) return ret;

    inode_t* pin = out->parent.dentry->d_inode;
    if (pin == nullptr) {                      /* 父是负项：不存在 */
        path_put(out->parent);
        return vfs_err(ENOENT);
    }
    if (!SPARROW_S_ISDIR(pin->i_mode)) {       /* mkdir under 普通文件 → ENOTDIR */
        path_put(out->parent);
        return vfs_err(ENOTDIR);
    }
    /* 名字上限是后端能力（tmpfs 255 / RavenFS 552），不是 VFS 常量。
     * 先按 uint32 判，再窄化，避免截断后漏判。 */
    if (name_len > pin->i_sb->s_max_name_len || name_len > 0xFFFFu) {
        path_put(out->parent);
        return vfs_err(ENAMETOOLONG);
    }

    out->name = path + start;      /* 指向调用者的路径串内部，不拷贝（§冻结接口） */
    out->name_len = static_cast<uint16_t>(name_len);
    return 0;
}
