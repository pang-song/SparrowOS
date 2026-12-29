#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/vfs_types.h — VFS 公共前向声明 / 常量 / 后端能力表签名（0.2.0）
 *
 * 位置：本文件是 VFS 头文件的**最底层**，只放
 *   1) 结构体前向声明（让 dentry/inode/superblock/file 之间不互相 include）；
 *   2) 状态位与宿主 klass 常量；
 *   3) super_ops / inode_ops / file_ops 三个后端能力表的**签名**。
 *
 * 能力表这里只有声明，没有实现：0.2.0 的 M1 只交付对象存储与引用计数，
 * 具体后端（tmpfs）在 M2 填函数体。字段为 nullptr = 该操作不支持，
 * VFS 统一翻成 -EOPNOTSUPP（不额外加 capability bits）。
 *
 * 契约来源：Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md
 *   §3.2（superblock）/ §3.3（inode）/ §3.5（dentry）/ §3.6（file）/ §3.8（ops）
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "memory/memory_base.h"   /* phyaddr_t */

struct superblock_t;
struct inode_t;
struct dentry_t;
struct file_t;

struct kstat;
struct sparrow_statfs;
struct tmpfs_sb_info;
struct chunk;

/* ── inode 状态位（i_flags）── */
static constexpr uint32_t I_NEW     = 1u << 0;   /* 刚分配、尚未完整初始化/入哈希 */
static constexpr uint32_t I_ORPHAN  = 1u << 1;   /* nlink==0 但仍有引用（已 unlink） */
static constexpr uint32_t I_FREEING = 1u << 2;   /* 正在销毁，防止重复进入 */

/* ── inode 销毁公共不变量（2026-12-22 设计方拍板，VFS/UMMU/后端共同遵守）──
 *
 * 唯一销毁出口 vfs_inode_try_destroy 进入 s_op->destroy_inode 前必须同时满足：
 *   1) 引用归零且不可复活：i_count == 0（唯一统一计数；host.refcount 指针
 *      指向 &ino->i_count，故 host.refcount == 0 与 i_count == 0 同义）、
 *      i_nlink == 0、i_flags & I_FREEING、i_private_files.empty()、
 *      host.dying == 1；销毁 gate 通过后，任何外部入口（inode_hash/dentry/
 *      file/private_file/kswapd/writeback）都不得再取得 inode/host 引用或
 *      新增 pin_count/borrow_count。
 *   2) private_file 计入 inode 级引用：每个 private_file_t 在创建时持
 *      vfs_inode_get(source)、在 finalize 时才 vfs_inode_put(source)；因此
 *      borrow_count > 0（alias 未退休）=> i_count > 0，destroy 时全部 chunk
 *      的 borrow_count 必为 0。
 *   3) content_tree 收口：destroy 结束时 tree.pages 必须为空——RESIDENT 帧已
 *      归还 FPA、SWAPPED 槽已归还 swap storage、BORROWED alias 已退休；不得
 *      残留 pin_count/borrow_count/busy chunk，也不得出现「记录已删但槽未还」
 *      （released_slot_unreturned）的静默丢槽。
 *   4) 违反 1–3 任一条件 = 内核不变量破坏：带诊断 fail-fast（assert/panic），
 *      禁止静默 delete inode 或丢弃槽位。
 *
 * 设计方反馈原文（2026-12-22）：
 *   「inode在unlink过程必须保证原子性，互斥性，别的外部content_tree的访问得
 *    挡住，保证pin_count不翻上去；inode上面盖的private_file得算进inode级别的
 *    ref_count；unlink发现引用数归0执行destroy的时候发现里面的borrow不全0，
 *    要不考虑断言panic？……升格为inode的destroy的不变量」
 * 落地进度与缺口见 Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md §2 9C/不变量。 */

/* ── dentry 状态位（d_flags）── */
static constexpr uint32_t DCACHE_NEW      = 1u << 0;   /* 刚 d_alloc，未入哈希/父链 */
static constexpr uint32_t DCACHE_NEGATIVE = 1u << 1;   /* 负项：d_inode == nullptr */

/* ── content_host_t::klass ──
 * canonical 枚举定义在 ummu/host.h（content_class_t，CONTENT_INODE = 2）；
 * 本文件不再自带数值常量，避免与 CONTENT_PRIVATE_FILE = 1 冲突。
 * H-2 起 REG/LNK inode 的 tree 会 publish 到全局存活链（目录/设备不
 * publish）；inode host 的 ops 实现在 VFS 侧（vfs/inode_host.cpp）。 */

/* ── 名字哈希 ──
 * dcache 桶选择用 VFS 自己的 FNV-1a（不得复用 RavenFS 盘上 XXH64；
 * 哈希只用于选桶，正确性靠名字长度 + memcmp）。实现落在 M1-2 的 dcache，
 * 本包不提供该函数。 */

/* ════════════════════════════════════════════════════════════════════════
 * 后端能力表（非虚函数；禁 RTTI）
 *
 * 参数约定（§3.8）：dir 一律是**父目录 inode**；candidate/new_dentry 是本次
 * 解析/创建的名字载体，由 VFS 分配并持有，后端只读其 d_name，不拥有、不链接、
 * 不释放 dentry。目标 inode 的所有权经 out_inode 转交 VFS。
 * ════════════════════════════════════════════════════════════════════════ */
struct super_ops {
    inode_t* (*alloc_inode)(superblock_t* sb);   /* 后端决定真实尺寸 */
    /* 先析构，再释放存储；进入本回调前必须满足 vfs_types.h 的
     * 「inode 销毁公共不变量」（tree.pages 收口为空，无 pin/borrow/busy 残留）。 */
    void     (*destroy_inode)(inode_t* ino);
    int      (*statfs)(superblock_t* sb, struct sparrow_statfs* out); /* 只读汇总 */
    /* 释放后端 s_fs_info；VFS 不解释 s_fs_info，释放归后端。
     * VFS 在 vfs_sb_free 里、delete sb 之前调用（可空 = 后端无私有状态）。 */
    void     (*put_super)(superblock_t* sb);
};

struct inode_ops {
    /* ── lookup ──
     * candidate：VFS 私有候选 dentry（已填 parent/name/sb，d_inode=null，
     *            未入哈希/父链/LRU）。后端只读 name。
     * out_inode：命中 → 目标 inode（带一个引用，所有权转交 VFS）；
     *            未命中 → nullptr（负项）；出错 → 返回 -errno 且不写 *out_inode。 */
    int (*lookup)(inode_t* dir, dentry_t* candidate, inode_t** out_inode);

    /* ── 创建族 ──
     * new_dentry 可能是前一次 lookup 留下的 NEGATIVE，也可能是 NEW；
     * 后端只读 name；成功时 *out_inode = 新 inode（带引用）。 */
    int (*create)(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                  inode_t** out_inode);
    int (*mkdir)(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                 inode_t** out_inode);
    int (*mknod)(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                 uint32_t rdev, inode_t** out_inode);
    int (*symlink)(inode_t* dir, dentry_t* new_dentry, const char* target,
                   inode_t** out_inode);

    /* ── 删除 / 改名 ──
     * 传入已解析的正项 dentry；后端只改目录真相，不改 dentry；
     * 成功后 VFS 自己做 d_drop / d_move。 */
    int (*unlink)(inode_t* dir, dentry_t* dentry);
    int (*rmdir)(inode_t* dir, dentry_t* dentry);
    int (*rename)(inode_t* old_dir, dentry_t* old_dentry,
                  inode_t* new_dir, dentry_t* new_dentry, uint32_t flags);

    /* ── 硬链接 ──
     * old_dentry 正项，new_dentry 负项；后端插目录条目 + nlink++，
     * VFS 用 old_dentry->d_inode 实例化 new_dentry（不返回新 inode）。 */
    int (*link)(dentry_t* old_dentry, inode_t* new_dir, dentry_t* new_dentry);

    /* ── 其余 ── */
    int (*readlink)(dentry_t* dentry, char* buf, uint32_t bufsiz);
    int (*truncate)(inode_t* ino, uint64_t new_size);
    int (*fallocate)(inode_t* ino, uint32_t mode, uint64_t off, uint64_t len);
    int (*getdents)(inode_t* dir, file_t* file, void* kbuf, uint32_t cap);
    int (*stat)(inode_t* ino, struct kstat* out);

    /* ── 无副作用的内核区间读（loader / private_file 播种源读，D6 / §5.6.2）──
     * 从 off 起最多读 len 字节到 kbuf：
     *   · 返回实际读到的字节数（0..len），到 EOF 可短读；失败返回负 errno；
     *   · C9 两个都要（D13）：不分配源页（洞读 0，绝不建/插源 chunk）；
     *     不回填/修改源页缓存（不改源 inode 页树内容/状态）；
     *   · 已 SWAPPED 只换入已有页（H-6 前无 SWAPPED，可返回错误并留 TODO）；
     *   · 允许后续睡眠；调用方不持 host.lock / 自旋锁；
     *   · 不推进 f_pos、不取 s_vfs_lock / i_rwsem、不改 atime。 */
    int64_t (*read_kernel)(inode_t* ino, uint64_t off, void* kbuf,
                           uint64_t len);

    /* ── 页缓存 miss 的逻辑页创建 + 容量记账（可选，H-3 / D11）──
     * Inode host 的 chunk_load_or_found 在快路径未命中（逻辑页不存在）时
     * 优先调本回调；后端在此把「逻辑容量检查/计费 + 分配清零页 + 插入
     * tree.pages + pin + 失败回滚」收到自己的公共 chunk helper，使 #PF 懒
     * 分配与 write / fallocate 共用同一状态机与记账口径（VFS 核心不反向
     * 依赖 tmpfs 私有结构）。
     *   · 调用方不持 host.lock，也不持 i_lock / s_lock；
     *   · 成功：返回已 pin 的 RESIDENT chunk（pin_count 已 +1），*out_errno = 0；
     *     若并发已有 RESIDENT 胜者则 pin 胜者，不重复计费；若已有非驻留则失败；
     *   · 失败：返回 nullptr，*out_errno 写负 errno（-ENOSPC 逻辑容量满 /
     *     -ENOMEM 帧或记录失败 / -EIO 非驻留暂不可用 / -ERANGE 越界等），
     *     不产生 pin、不留半页、不泄漏容量计数；
     *   · 插入前须复核 `off < i_size`（truncate 并发收敛）；
     *   · nullptr = 后端不提供该槽：inode_host 走通用回退路径（分配帧 +
     *     readpage_paddr + 插入，不事后容量计费），不阻塞创建。 */
    chunk* (*page_miss_alloc)(inode_t* ino, uint64_t page_off, int* out_errno);

    /* ── 页缓存 miss 填充（Inode host 专用，唯一填充槽，0.2.2.5 S1 §2.2）──
     * 把 page_off 这一页的内容填进刚分配、已清零的 4K 帧 pa（kblk pbuf_t
     * 需要 DMA 对齐的物理地址；可读写 VA 由回调自行按 PHYACC_VA(pa) 取得，
     * 不再经参数重复传入）。字段追加在结构体末尾保持旧初始化兼容。
     *   · 返回 0：页已就绪（稀疏洞可原样留零）；
     *   · 返回负 errno：失败。
     * 契约：
     *   - 只填 [0, min(4K, i_size - page_off))；页尾保持 0，不得写脏；
     *   - 稀疏洞直接返回 0，不得为洞分配额外内存/页缓存记录；
     *   - **不得**插入/修改 ino->tree.pages、不得改 i_size/时间戳；chunk 记录
     *     由 inode_host 在回调成功后插入；
     *   - 调用方不持 host.lock；允许睡眠（后续块 I/O），但本回调不得持任何
     *     自旋锁/关中断，不得取 s_vfs_lock / i_rwsem；只用后端自有 I/O 锁
     *     （按 LockDiscipline.md 登记）；重复执行须安全（幂等）。
     * 成功插入后由 inode_host 置 chunk 的 kUptodate。 */
    int (*readpage_paddr)(inode_t* ino, uint64_t page_off, phyaddr_t pa);

    /* ── 0.2.3 阶段 4（research R7.1）：启用该 inode 背衬的 swap 窗口 ──
     * 仅块设备（S_IFBLK 节点由 VFS 按 i_rdev 重定向到共享 bdev inode 后调用
     * 其 i_op->swapon）或后续 swapfile 后端实现；tmpfs/普通文件 nullptr =
     * 不支持（VFS 翻 -EOPNOTSUPP）。
     * 调用上下文：VFS 路径解析后持有有效 inode 引用、线程态 IF=1、不持任何
     * VFS/自旋锁（回调可睡眠/做 kblk I/O）；flags 预留必须为 0（未定义位
     * 返回 -EINVAL）。
     * 返回：0 成功；负 errno（-EINVAL 参数/格式非法；-ENODEV 无块设备窗口；
     * -EOPNOTSUPP 不支持；-EBUSY/-EEXIST 窗口重叠；-ENOMEM 资源不足；
     * -EIO 读盘失败）。FS 防呆（只接受 Linux 兼容 swap 分区，拒绝 RavenFS
     * v2.0/ext/ntfs/btrfs 等）归本回调层，不归 swap 引擎。 */
    int (*swapon)(inode_t* ino, uint64_t flags);

    /* ── 0.2.3 swapoff：停用该 inode 背衬的 swap 窗口 ──
     * 追加在结构体末尾，保持既有 designated initializer 兼容；nullptr =
     * 不支持（VFS 翻 -EOPNOTSUPP）。仅块设备（S_IFBLK 节点由 VFS 按 i_rdev
     * 重定向到共享 bdev inode 后调用其 i_op->swapoff）；swapfile over
     * RavenFS/tmpfs 留后续切片。
     * 调用上下文：VFS 路径解析后持有有效 inode 引用、线程态 IF=1、不持任何
     * VFS/自旋锁（回调可睡眠/等 I/O/做 FPA）；flags 预留必须为 0（否则
     * -EINVAL）。
     * 返回：0 成功（全量换入完成、槽全空、全局表/window claim 已注销、
     * storage 已释放）；负 errno（-EINVAL 未启用/参数非法；-ENOMEM 帧预分配
     * 不足无状态改动；-EBUSY 在途/并发 swapoff/重试耗尽；-EIO I/O 失败已
     * 整体回滚；-ENODEV 无块设备窗口）。失败后原 storage 保持可重试。 */
    int (*swapoff)(inode_t* ino, uint64_t flags);
};

struct file_ops {
    /* kbuf 是内核 staging 块；fops 不碰用户指针，不推进 f_pos。 */
    int64_t (*read)(file_t* file, void* kbuf, uint64_t len);
    int64_t (*write)(file_t* file, const void* kbuf, uint64_t len);
    int64_t (*lseek)(file_t* file, int64_t off, int whence);
    int     (*fsync)(file_t* file);

    /* ── 0.2.2.5 S2 追加（结构体末尾，保持旧初始化兼容）──
     * 可选：设备 ioctl；kbuf 为内核 staging（syscall 层负责用户拷贝），
     * len 给出可用缓冲大小；返回 0 成功或 -errno；out_len 返回写回字节数。
     * 未提供或未知 cmd 由 VFS 翻成 -ENOTTY（S3 vfs_ioctl 接线）。 */
    int     (*ioctl)(file_t* file, uint32_t cmd, void* kbuf,
                     uint32_t len, uint32_t* out_len);
    /* 可选：最后一个 file 引用释放时的关闭动作（bdev 回写脏页 + flush；
     * tmpfs/console 为 nullptr 无行为变化）。S3 负责在 f_count 归零时调用。 */
    int     (*release)(file_t* file);
};
