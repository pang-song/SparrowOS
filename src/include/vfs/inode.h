#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode.h — inode：身份 + 元数据 + 页宿主（0.2.0）
 *
 * ⚠️ 宿主纪律（ummu/host.h）：`content_host_t host` 必须是**首成员**（偏移 0），
 * 页回调才能从 content_host_t* 直投回 inode_t。`content_tree tree` **内联**
 * 在 inode 里（base 不再存 tree 指针），随 inode 一起构造/析构；目录型与
 * 特殊设备 inode 的树恒空。
 *
 * 两个计数不是一回事：
 *   · host.refcount —— 映射/绑定引用（0.2.2 才有）；
 *   · i_count       —— VFS 对象（dentry/file/path）对本 inode 的引用。
 * 0.2.0 **禁止**对 inode 宿主调用 ummu_host_put；inode 的销毁由
 * `i_nlink == 0 && i_count == 0` 驱动，经后端 s_op->destroy_inode 完成。
 *
 * 本包边界：只做分配 / 引用计数 / 销毁回调。inode_hash、i_dentry_aliases
 * 的实际挂接归 M1-2。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "vfs/vfs_types.h"
#include "vfs/dentry.h"          /* i_dentry_aliases 用 dentry_alias_hooks */
#include "ummu/host.h"           /* content_host_t */
#include "ummu/content_tree.h"   /* content_tree（内联成员） */
#include "Scheduler/sleep_sync.h" /* krwlock i_rwsem（只声明，M2 使用） */
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct inode_sb_hooks;
struct inode_hash_hooks;

struct inode_t {
    /* ⚠️ 偏移 0：宿主纪律（ummu/host.h）。所有「页背衬宿主」必须把
     * content_host_t 放在首成员，ops 回调才能回投到具体类型。 */
    content_host_t        host;        /* [冻] klass = INODE；偏移 0 */
    content_tree          tree;        /* [冻] 文件页真相；**内联**（宿主自己持有，
                                        *      见 ummu/content_tree.h 所有权注释）；
                                        *      目录型以及特殊设备文件 inode 恒空 */

    uint64_t              i_ino;       /* [冻] 与 sb 组成身份键 */
    superblock_t*         i_sb;        /* [冻] */
    const inode_ops*      i_op;        /* [实验] 后端能力表 */
    const file_ops*       i_fop;       /* [实验] 默认打开文件的操作表 */

    uint32_t              i_mode;      /* [冻] S_IFMT | 权限位（Linux 编码） */
    uint32_t              i_uid;       /* [软] 默认 0；0.2.1 B3 起溶解器可经
                                        *      vfs_set_owner 落 image uid（i_lock 护） */
    uint32_t              i_gid;       /* [软] 默认 0；同上（i_lock 护） */
    uint32_t              i_nlink;     /* [冻] REG/LNK=名字数；DIR=2+直属子目录数 */
    uint32_t              i_flags;     /* [软] I_NEW / I_ORPHAN / I_FREEING */
    uint32_t              i_rdev;      /* [软] CHR/BLK 设备号；其余 0 */
    uint32_t              _pad;

    uint64_t              i_size;      /* [冻] 字节数；目录=条目数（后端定义） */
    int64_t               i_atime_s;   /* [软] */
    uint32_t              i_atime_ns;  /* [软] */
    int64_t               i_mtime_s;   /* [软] */
    uint32_t              i_mtime_ns;  /* [软] */
    int64_t               i_ctime_s;   /* [软] */
    uint32_t              i_ctime_ns;  /* [软] */

    uint32_t              i_count;     /* [冻] 活动引用（原子）；dentry/file/path */
    spinlock_cpp_t        i_lock;      /* [软] 保护 i_size/i_nlink/i_flags/时间 */
    krwlock               i_rwsem;     /* [软] 读共享/写独占；串行 read/write/truncate */

    Ktemplats::ListIntrusiveNode i_hash;    /* [软] 全局 inode 身份表桶链 */
    Ktemplats::ListIntrusiveNode i_sb_node; /* [软] sb->s_inodes 拥有链 */
    /* 本 inode 的所有 dentry 别名（弱链；dentry 才持引用）。
     * 注意：inode 这一侧是**链头**，节点在 dentry 的 d_alias_node 上。 */
    Ktemplats::ListIntrusive<dentry_t, dentry_alias_hooks> i_dentry_aliases;
};

static_assert(offsetof(inode_t, host) == 0,
              "content_host_t 必须是 inode_t 的首成员（偏移 0）");
static_assert(offsetof(inode_t, tree) == sizeof(content_host_t),
              "content_tree 必须紧跟 content_host_t 内联在 inode_t 中");

struct inode_sb_hooks {
    static Ktemplats::ListIntrusiveNode& node(inode_t& n) { return n.i_sb_node; }
    static inode_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<inode_t*>(
            reinterpret_cast<char*>(&x) - offsetof(inode_t, i_sb_node));
    }
};
struct inode_hash_hooks {
    static Ktemplats::ListIntrusiveNode& node(inode_t& n) { return n.i_hash; }
    static inode_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<inode_t*>(
            reinterpret_cast<char*>(&x) - offsetof(inode_t, i_hash));
    }
};

/* ── 生命期入口（M1-1）──
 * vfs_inode_alloc 走 sb->s_op->alloc_inode：后端决定真实尺寸（tmpfs_inode_t
 * 内嵌 inode_t），VFS 不 `new inode_t`、不 memset。分配返回即 i_count = 1。
 * s_op / alloc_inode 缺失 → 返回 nullptr（调用者按 -ENOMEM/内部错误处理）。
 * vfs_inode_get/put 用原子加减；put 归零且 i_nlink == 0 时调 destroy_inode。 */
inode_t* vfs_inode_alloc(superblock_t* sb);
void     vfs_inode_get(inode_t* ino);
void     vfs_inode_put(inode_t* ino);
