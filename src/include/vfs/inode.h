#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode.h — inode：身份 + 元数据 + 页宿主（0.2.0）
 *
 * ⚠️ 宿主纪律（ummu/host.h）：`content_host_t host` 必须是**首成员**（偏移 0），
 * 页回调才能从 content_host_t* 直投回 inode_t。`content_tree tree` **内联**
 * 在 inode 里（base 不再存 tree 指针），随 inode 一起构造/析构；目录型与
 * 特殊设备 inode 的树恒空。
 *
 * 统一引用（D8 / §5.5；2026-12-22 9C-IV 根治法）：
 *   · `i_count` 是 inode 的**唯一权威引用计数**（uint64_t，原子访问），同时
 *     计入 VFS 对象引用（dentry/file/path/private_file）与 UMMU binding /
 *     临时宿主引用；`host.refcount` 指针绑定为 `&ino->i_count`。
 *   · 只有最后归零者触发 `vfs_inode_try_destroy`：`vfs_inode_put` 与
 *     `inode_host_ops.release`/`bdev_host_release` 都汇入同一出口，销毁 gate
 *     （`i_lock > host.lock` 内复核 `i_count==0 && i_nlink==0 &&
 *     i_private_files.empty()` 后置 `host.dying=1` + `I_FREEING`）保证恰好一次。
 *   · 外部入口取引用必须走 `vfs_inode_try_get`（`i_lock` 内查 `I_FREEING`，
 *     拒绝复活）；同域已持引用者走 `vfs_inode_get`（遇 `I_FREEING` fail-fast）。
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
struct private_file_t;
struct private_file_src_hooks;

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
    /* S4：源 inode 失效/回收期间的「禁止新建 BORROWED 别名」闸门。
     * 受 i_lock 保护；punch_hole / truncate / release_all 在撤借/释放期间
     * 递增，private_file_borrow_alias 在 i_lock 内复核 >0 则回退私有复制，
     * 与 alias 建立串行（锁序不新增）。 */
    uint32_t              i_borrow_hold;
    uint32_t              _pad2;
    int64_t               i_atime_s;   /* [软] */
    uint32_t              i_atime_ns;  /* [软] */
    int64_t               i_mtime_s;   /* [软] */
    uint32_t              i_mtime_ns;  /* [软] */
    int64_t               i_ctime_s;   /* [软] */
    uint32_t              i_ctime_ns;  /* [软] */

    uint64_t              i_count;     /* [冻] 统一活动引用（原子）；VFS 引用 +
                                        *      UMMU host.refcount（指针指向本字段） */
    spinlock_cpp_t        i_lock;      /* [软] 保护 i_size/i_nlink/i_flags/时间 */
    krwlock               i_rwsem;     /* [软] 读共享/写独占；串行 read/write/truncate */

    Ktemplats::ListIntrusiveNode i_hash;    /* [软] 全局 inode 身份表桶链 */
    Ktemplats::ListIntrusiveNode i_sb_node; /* [软] sb->s_inodes 拥有链 */
    /* 本 inode 的所有 dentry 别名（弱链；dentry 才持引用）。
     * 注意：inode 这一侧是**链头**，节点在 dentry 的 d_alias_node 上。 */
    Ktemplats::ListIntrusive<dentry_t, dentry_alias_hooks> i_dentry_aliases;

    /* S2 反指：所有以本 inode 为 source_inode 的 private_file_t（节点在
     * private_file_t::i_src_link；hooks 定义见 vfs/private_file.h）。
     * 保护锁复用 i_lock：只在锁内做 link/unlink/短快照，锁内不做
     * unmap/分配/睡眠（锁序见 Docs/LockDiscipline.md）。 */
    Ktemplats::ListIntrusive<private_file_t, private_file_src_hooks>
        i_private_files;

    /* 0.2.2.5 S2：逻辑块大小提示（软，i_lock 护）。0 = 未设置，VFS fill_stat
     * 按历史口径回退 4096；bdev inode 置为设备 limits.logical_block_size，
     * 使 fstat.st_blksize 与 BLKSSZGET 一致。tmpfs/目录保持 0。 */
    uint32_t i_blksize;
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

/* ── 生命期入口（M1-1 / H-2）──
 * vfs_inode_alloc 走 sb->s_op->alloc_inode：后端决定真实尺寸（tmpfs_inode_t
 * 内嵌 inode_t），VFS 不 `new inode_t`、不 memset。分配返回即 i_count = 1；
 * 同时补齐 host/tree 的 klass/ops/host 反指，并绑定 host.refcount = &i_count
 * （host.window_size 不使用，inode host 的范围权威是 i_size，D10）。
 * s_op / alloc_inode 缺失 → 返回 nullptr（调用者按 -ENOMEM/内部错误处理）。
 * vfs_inode_try_get/get/put 在 i_lock 下取引用（try_get 遇 I_FREEING 返回
 * false，get 遇 I_FREEING fail-fast panic）；put 归零后汇入
 * vfs_inode_try_destroy。 */
inode_t* vfs_inode_alloc(superblock_t* sb);
/* 外部入口取引用（如 inode_hash_find）：取 i_lock，若 I_FREEING 返回 false；
 * 否则原子 +1 返回 true。锁序：调用方若持 g_inode_hash.lock / d_lock /
 * g_bdev_table_lock 等上层锁，须遵守已登记边（hash > i_lock 等）。 */
bool     vfs_inode_try_get(inode_t* ino);
/* 同域取引用（调用方已持有效引用，不可能处于 I_FREEING）：取 i_lock 复核，
 * 遇 I_FREEING 属不变量破坏，panic_v2 fail-fast；否则原子 +1。 */
void     vfs_inode_get(inode_t* ino);
void     vfs_inode_put(inode_t* ino);

/* inode 唯一销毁出口（D8）：仅当统一计数 i_count==0 && i_nlink==0 &&
 * i_private_files.empty() 且未 I_FREEING 时销毁（摘 inode_hash → unpublish
 * tree → s_op->destroy_inode）。锁序 i_lock > host.lock：先置 host.dying=1，
 * 再置 I_FREEING；出锁后做摘链/销毁。可从 inode_host_ops.release
 * （host.lock 外）或 vfs_inode_put 调用；两者只在各自是最后归零者时进入，
 * I_FREEING gate 保证唯一胜者。 */
void     vfs_inode_try_destroy(inode_t* ino);

/* REG/LNK inode 的 content_tree 发布/摘除（转调 UMMU 存活链注册表）。
 * 目录/设备 inode 不 publish；unpublish 对未发布树安全（no-op）。 */
bool     vfs_inode_publish(inode_t* ino);
void     vfs_inode_unpublish(inode_t* ino);

/* inode 作为 content_host 的 ops 表（实现：src/vfs/inode_host.cpp）。 */
const content_host_ops* vfs_inode_host_ops();

struct vfs_page_load_result {
    int  rc;   /* 0 成功；失败为负 errno（-EINVAL/-EFAULT/-ENOMEM/-EOPNOTSUPP/-EIO） */
    bool hit;  /* 快路径/竞争胜者命中 */
};

/* ── 通用 inode host 页缓存慢路径 helper（0.2.2.5 S2 抽出）──
 * 原来只在 inode_host.cpp 内部的 get-or-fill+pin 逻辑抽成公共入口，供
 * inode_host（CONTENT_INODE）与 bdev host（CONTENT_BLOCK）共用：
 *   · 调用方已完成 h/ino 非空与 klass 校验；off 必须 4K 对齐；
 *   · 快路径命中 RESIDENT → pin++ 返回并 out->hit=true；
 *   · 未命中 → 优先 i_op->page_miss_alloc；否则锁外分配 user_file 4K 帧、
 *     清零、调 readpage_paddr，再以 `i_lock > host.lock`
 *     复核 i_size 并插树（kUptodate）；失败成对回收帧/记录，不插树；
 *   · 成功返回已 pin 的 chunk 且 out->rc = 0；失败返回 nullptr 且 out->rc 为
 *     负 errno：-EINVAL 参数/对齐/越 i_size（含 page_miss_alloc ERANGE/EINVAL
 *     归并）、-EFAULT 非驻留（含 page_miss_alloc 其它错误归并）、-ENOMEM
 *     分配/构建/插入失败（含 page_miss_alloc ENOSPC/ENOMEM 归并）、
 *     -EOPNOTSUPP 后端无 readpage_paddr 能力、-EIO readpage_paddr 失败；失败不产生 pin；
 *   · out == nullptr 返回 nullptr 且不写；成功返回的 pin 由调用方消费一次。
 * 不可重试：需调用方释放资源/修正参数或等待后端恢复后重试。 */
chunk* vfs_inode_host_page_load_or_found(content_host_t* h, inode_t* ino,
                                         uint64_t off,
                                         vfs_page_load_result* out);

/* ── S1：MAP_SHARED 提前映射请求（字段一一对应调用方入参）── */
class AddressSpace;
struct ummu_interval_t;
struct vfs_inode_premap_req {
    AddressSpace*    as;        /* 目标地址空间 */
    ummu_interval_t* iv;        /* 本次 bind 的 interval（按 host/host_off/bytes 匹配 binding） */
    content_host_t*  host;      /* CONTENT_INODE 或 CONTENT_BLOCK 宿主 */
    uint64_t         host_off;  /* binding 起始 host 偏移（4K 对齐） */
    uint64_t         bytes;     /* binding 字节数（4K 对齐） */
    uint64_t         vend;      /* 区间上界（4K 对齐） */
};

/* ── S1：MAP_SHARED 提前映射 ──
 * 扫描 inode host 中落在 binding 窗口 [host_off, host_off+bytes) ∩ [vbase,vend)
 * 且页偏移 < i_size 的现成 RESIDENT chunk，逐个经 ummu_chunk_map 装 PTE。
 * best-effort：不分配、不读盘；单块失败只跳过该块，由后续 #PF 兜底。
 * 调用方不得持 vm.lock / host.lock（内部锁内只快照+pin，锁外调 AS）。
 * 返回：0 成功（best-effort，单块映射失败跳过）；-EINVAL 参数非法/klass 不匹配/
 *       binding 未找到；ummu_host_scan_resident 失败时透传其负 errno。
 * 失败副作用：已映射块不回滚（可能已有部分 PTE/绑定记账）；不可重试，由后续
 *       #PF 兜底；实现：src/vfs/inode_host.cpp。 */
int vfs_inode_premap_resident(const vfs_inode_premap_req& req, pgaccess prot);

/* ── S2：源 inode 失效遍历入口（骨架）──
 * 源 inode 释放/失效前调用：对落在源偏移 [src_off_lo, src_off_hi) 内的
 * BORROWED 借用页撤借 PTE + 删除 alias；已 CoW 的私有自有页一律保留
 * （D4 宽松政策）。调用方已改好源 i_size/洞几何，且在任何源帧 free/release
 * 之前调用。
 * 遍历 src->i_private_files（i_lock 内短快照 + ummu_host_get 临时引用保活，
 * 放锁后逐个处理并 put）；S3a 起对每个 pf 调
 * ummu_host_unmap_range_filtered(BORROWED) 撤 PTE，成功后才删 alias 并
 * 归还源 borrow_count；owned 私有页保留（D4）。
 * 实现：src/vfs/private_file.cpp。 */
int vfs_private_invalidate_borrowed_range(inode_t* src,
                                          uint64_t src_off_lo,
                                          uint64_t src_off_hi);
