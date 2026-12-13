/* ────────────────────────────────────────────────────────────────────────
 * vfs/namei.cpp — 路径解析实现（M2-3a / 0.2.0）
 *
 * 两件事：
 *   1) `vfs_path_walk`：从起点逐段解析，返回一个带引用的 `path_t`；
 *   2) `vfs_path_parent`：解析父目录 + 把最后一段名字留在原串里（不拷贝），
 *      供 mkdir/unlink/create 的名字载体使用。
 *
 * 状态机（§7.1 / §3.2）——每个出口都成对放引用：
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
 *     顺序反了会让 mount/dentry 在中途出现 0 引用。
 *
 * 本文件不取 `s_vfs_lock`（M2 单线程；M2-3b 统一加锁时再补），不打印。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"   /* ENOENT_V / ENOTDIR_V / ENAMETOOLONG_V / ... */

namespace {

inline int vfs_err(int64_t code) { return -static_cast<int>(code); }

/* 段长判据：0 或超 sb->s_max_name_len → -ENAMETOOLONG。
 * 长度是 uint32（可能在 65535 以上），比较完再窄化成 uint16 给 dentry/dcache，
 * 避免先截断再比较造成「超长名字被当成短名」。 */
inline bool name_too_long(uint32_t len, const superblock_t* sb)
{
    return len == 0 || len > sb->s_max_name_len;
}

} // namespace

/* ════════════════════════════════ walk ══════════════════════════════════ */

int vfs_path_walk(vfs_view_t* view, const path_t* base, const char* path,
                  uint32_t flags, path_t* out)
{
    if (out) {
        out->mnt    = nullptr;
        out->dentry = nullptr;
    }
    if (!view || !path || !out) return vfs_err(EINVAL_V);

    uint32_t path_len = 0;
    while (path[path_len] != '\0') ++path_len;
    if (path_len == 0) return vfs_err(ENOENT_V);   /* 空路径不是「当前目录」 */

    const bool trailing_slash = (path[path_len - 1] == '/');

    /* ── 起点：绝对路径 / 无 base 都从 view 根起（0.2.0 无 cwd）── */
    path_t cur{};
    if (path[0] == '/' || base == nullptr) {
        if (view->root == nullptr) return vfs_err(ENOENT_V);   /* no-root */
        cur.mnt    = view->root;
        cur.dentry = view->root->mnt_root;
    } else {
        if (base->mnt == nullptr || base->dentry == nullptr) {
            return vfs_err(EINVAL_V);
        }
        cur.mnt    = base->mnt;
        cur.dentry = base->dentry;
    }
    if (cur.dentry == nullptr) return vfs_err(ENOENT_V);

    /* 解析期间持自己那一组引用；成功时原样转交 *out。 */
    path_get(cur);

    const char* p = path;
    for (;;) {
        while (*p == '/') ++p;      /* 连续斜杠折叠 / 前导斜杠 */
        if (*p == '\0') break;

        const char* seg = p;
        while (*p != '\0' && *p != '/') ++p;
        const uint32_t seg_len = static_cast<uint32_t>(p - seg);

        /* 预看：本段之后还有没有非斜杠字节（尾斜杠不算「还有一段」）。 */
        const char* q = p;
        while (*q == '/') ++q;
        const bool is_last = (*q == '\0');

        /* "." —— 不改变 current。 */
        if (seg_len == 1 && seg[0] == '.') continue;

        /* ".." —— 不查挂载、不查类型：它是命名空间操作，不是 lookup。 */
        if (seg_len == 2 && seg[0] == '.' && seg[1] == '.') {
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
            continue;
        }

        /* VFS_WALK_PARENT：最后一段只做名字分离，不查（vfs_path_parent 复用）。 */
        if ((flags & VFS_WALK_PARENT) && is_last) break;

        inode_t* din = cur.dentry->d_inode;
        if (din == nullptr) { path_put(cur); return vfs_err(ENOENT_V); }
        if (!SPARROW_S_ISDIR(din->i_mode)) { path_put(cur); return vfs_err(ENOTDIR_V); }

        superblock_t* sb = din->i_sb;
        if (name_too_long(seg_len, sb)) {
            path_put(cur);
            return vfs_err(ENAMETOOLONG_V);
        }
        const uint16_t nlen = static_cast<uint16_t>(seg_len);

        /* ── dcache 命中：自带 +1 引用；miss：造候选 → 后端 lookup → 回填 ── */
        dentry_t* child = d_lookup(sb, cur.dentry, seg, nlen);
        if (child == nullptr) {
            dentry_t* cand = vfs_dentry_alloc(sb, cur.dentry, seg, nlen);
            if (cand == nullptr) { path_put(cur); return vfs_err(ENOMEM_V); }

            const inode_ops* iop = din->i_op;
            if (iop == nullptr || iop->lookup == nullptr) {
                dput(cand);
                path_put(cur);
                return vfs_err(EOPNOTSUPP_V);
            }

            inode_t* got = nullptr;
            int ret = iop->lookup(din, cand, &got);
            if (ret < 0) {
                dput(cand);         /* 候选未入链：dput 到 0 直接释放 */
                path_put(cur);
                return ret;         /* 透传后端 errno */
            }

            /* d_add 接管 got 的所有权（nullptr = 负项）。候选从 NEW 变
             * POSITIVE/NEGATIVE 入哈希 + 父链；分配时那一个引用继续由本段持有，
             * 走到下一段时 dput —— 归零后进 LRU，不释放（§3.5 规则 4）。 */
            d_add(cand, got);
            child = cand;
        }

        /* ── 跨挂载：只在「往下走进子项」时查 view->mounts（`..` 不走这里）。
         * 根挂载 mnt_mountpoint == nullptr，天然不会命中。── */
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

        /* 中间段必须是目录；负项没有 inode，视作不存在。 */
        if (!is_last) {
            inode_t* cin = cur.dentry->d_inode;
            if (cin == nullptr) { path_put(cur); return vfs_err(ENOENT_V); }
            if (!SPARROW_S_ISDIR(cin->i_mode)) { path_put(cur); return vfs_err(ENOTDIR_V); }
        }
    }

    /* ── 终局判定（§5.2 / §7.1 步骤 3）── */
    const bool have_inode = (cur.dentry->d_inode != nullptr);
    const bool is_dir = have_inode && SPARROW_S_ISDIR(cur.dentry->d_inode->i_mode);

    if (trailing_slash) {
        /* 创建语义 + 尾斜杠：路径指向「一个必须是目录的已有对象」，与创建互斥。 */
        if (flags & VFS_WALK_ALLOW_NEGATIVE) {
            path_put(cur);
            return vfs_err(EISDIR_V);
        }
        if (!is_dir) { path_put(cur); return vfs_err(ENOTDIR_V); }
    }

    if (!have_inode) {
        if (!(flags & VFS_WALK_ALLOW_NEGATIVE)) { path_put(cur); return vfs_err(ENOENT_V); }
        if (flags & VFS_WALK_DIRECTORY)        { path_put(cur); return vfs_err(ENOENT_V); }
    } else if ((flags & VFS_WALK_DIRECTORY) && !is_dir) {
        path_put(cur);
        return vfs_err(ENOTDIR_V);
    }

    /* 成功：这一组引用转交调用者（path_put 由调用者成对调用）。 */
    *out = cur;
    return 0;
}

/* ════════════════════════════════ parent ════════════════════════════════ */

int vfs_path_parent(vfs_view_t* view, const path_t* base, const char* path,
                    path_t* out_parent, const char** out_name,
                    uint16_t* out_len)
{
    if (out_parent) {
        out_parent->mnt    = nullptr;
        out_parent->dentry = nullptr;
    }
    if (out_name) *out_name = nullptr;
    if (out_len) *out_len = 0;

    if (!view || !path || !out_parent || !out_name || !out_len) {
        return vfs_err(EINVAL_V);
    }

    uint32_t path_len = 0;
    while (path[path_len] != '\0') ++path_len;
    if (path_len == 0) return vfs_err(EINVAL_V);
    /* 末尾斜杠 = 要求「已存在的目录」，与 mkdir/unlink/create 的名字语义互斥。 */
    if (path[path_len - 1] == '/') return vfs_err(EINVAL_V);

    /* 最后一段：从串尾往前找最后一个 '/'。 */
    uint32_t start = path_len;
    while (start > 0 && path[start - 1] != '/') --start;
    const uint32_t name_len = path_len - start;
    if (name_len == 0) return vfs_err(EINVAL_V);   /* 全斜杠（理论上已被上面拦住） */

    /* 父目录：PARENT 标志让 walk 停在最后一段之前（"." / ".." 仍会被规范化）。 */
    int ret = vfs_path_walk(view, base, path, VFS_WALK_PARENT, out_parent);
    if (ret != 0) return ret;

    inode_t* pin = out_parent->dentry->d_inode;
    if (pin == nullptr) {                      /* 父是负项：不存在 */
        path_put(*out_parent);
        return vfs_err(ENOENT_V);
    }
    if (!SPARROW_S_ISDIR(pin->i_mode)) {       /* mkdir under 普通文件 → ENOTDIR */
        path_put(*out_parent);
        return vfs_err(ENOTDIR_V);
    }
    /* 名字上限是后端能力（tmpfs 255 / RavenFS 552），不是 VFS 常量。
     * 先按 uint32 判，再窄化，避免截断后漏判。 */
    if (name_len > pin->i_sb->s_max_name_len || name_len > 0xFFFFu) {
        path_put(*out_parent);
        return vfs_err(ENAMETOOLONG_V);
    }

    *out_name = path + start;      /* 指向调用者的路径串内部，不拷贝（§冻结接口） */
    *out_len  = static_cast<uint16_t>(name_len);
    return 0;
}
