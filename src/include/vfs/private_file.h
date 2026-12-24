#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file.h — private_file_t：有 inode 背衬的私有窗口宿主（H-4）
 *
 * 归属（uelf_three_host_lazy_load_draft.md §5.3 / D7）：
 *   声明与实现都在 VFS 侧，`ummu/host.h` 只保留通用 content_host_t /
 *   content_host_ops；本类型不反向污染 UMMU 核心，也不依赖 tmpfs 私有结构。
 *
 * 语义：
 *   · 窗口开头 [0, file_bytes) 的字节来自源 inode 的 [source_off,
 *     source_off + file_bytes)（页对齐源偏移；file_bytes 可非页对齐）；
 *   · 窗口其余 [file_bytes, window_size) 为私有零页（BSS / 文件尾 padding）；
 *   · 首次缺页（chunk_load_or_found）时经 vfs_inode_read_kernel 从源 inode
 *     懒播种到私有页；**不分配源页、不回填/修改源页缓存**（C9 两个都是，
 *     D13），只要读不改写源 inode；
 *   · 写入只进私有 chunk，不回写源 inode（因此不实现 sync）。
 *
 * 生命周期：
 *   · 创建返回 content_host_t*（host.refcount == 1 的创建引用），不分配任何
 *     chunk/物理帧、不读文件内容；创建成功 *out 填宿主指针并返回 0；
 *   · 调用方 bind 成功后用 ummu_host_put 放弃创建引用；refcount 归零由
 *     host.ops->release 回收树/帧、摘存活链、vfs_inode_put 源 inode 并 delete。
 *
 * 锁纪律（Docs/LockDiscipline.md）：
 *   · host.lock 只保护 tree.pages / refcount / rmap；分配、清零、源 inode
 *     读取、FPA 释放都在锁外完成；
 *   · release 由 ummu 在 host.lock 释放后调用，本回调不反向重入 host.lock。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include <cerrno>                       /* 标准负 errno 契约 */
#include "ummu/host.h"                  /* content_host_t / content_host_ops */
#include "ummu/content_tree.h"          /* content_tree（内联成员） */
#include "lib/xarray.h"                 /* S4 detached BORROWED alias 挂起表 */

struct inode_t;
class AddressSpace;

/* 私有窗口的 EOF/尾零语义模式（R-02）：
 *   · ELF_TAIL：既有 ELF PT_LOAD 语义——窗口 [0, file_bytes) 来自源 inode，
 *     [file_bytes, window_size) 是 BSS/尾零合法零页；越 file_bytes 的整页也
 *     返回零页（uelf 三宿主懒加载要求）。
 *   · USER_MAP：file-backed 用户 MAP_PRIVATE 映射语义（0.2.2）——最后部分页
 *     [file_bytes, align_up(file_bytes)) 仍零填充合法，但整页落在
 *     page_off >= align_up(file_bytes)（含空文件 / offset>=i_size）时缺页必须
 *     失败（走 #PF kill 口径），不得静默返回零页。窗口边界本身仍由
 *     range_ok 按 window_size 校验。 */
enum private_file_mode_t : uint8_t {
    PRIVATE_FILE_ELF_TAIL = 0,
    PRIVATE_FILE_USER_MAP = 1,
};

struct private_file_t {
    /* ⚠️ 必须是首成员（偏移 0）：ops 回调通过 reinterpret_cast 从
     * content_host_t* 回投到本类型。改布局会静默读错字段。 */
    content_host_t host;          /* klass = CONTENT_PRIVATE_FILE；window_size = 窗口字节数 */

    content_tree   tree;          /* 私有页真相；创建时 publish 到存活链 */

    struct inode_t* source_inode; /* 持有 VFS 引用（vfs_inode_get），release 时 put */
    uint64_t       source_off;    /* 源 inode 内起始字节偏移（页对齐） */
    uint64_t       file_bytes;    /* 窗口开头多少字节来自源 inode（span_file / partial） */
    private_file_mode_t mode = PRIVATE_FILE_ELF_TAIL;   /* EOF 语义模式（R-02） */

    /* S2：挂在 source_inode->i_private_files 上的侵入节点。
     * 值初始化 `{}` 即未入链（linked=false）。 */
    Ktemplats::ListIntrusiveNode i_src_link{};

    /* S4 延迟退休账目（保护：host.lock；release 期间另见注释）：
     *   · orphan_borrowed：已从 pf 树摘除、但仍有在途 pin_count>0 的
     *     BORROWED 别名数；这些别名仍持有源 borrow_count 引用，直到最后
     *     一个 pin 经 ummu_chunk_put 归零后由 retire_borrowed 回调归还并
     *     delete。
     *   · release_pending / release_active：private_file_release 遇到
     *     pinned orphan 时不立即销毁 pf（保住 source_inode 与 host），等
     *     orphan 归零回调完成最终 unpublish/put/delete。 */
    uint32_t       orphan_borrowed  = 0;
    bool           release_pending  = false;
    bool           release_active   = false;
    /* private_file_t 自己的真实生命周期计数器；host.refcount 指向本字段
     * （vfs_private_file_create 绑定）。 */
    uint64_t       own_refcount     = 0;

    /* S4 P0：已从 tree.pages 摘除但尚未退休/delete 的 BORROWED alias
     * 挂起表（键 = chunk* 指针值，值 = chunk*；host.lock 保护）。只存指针
     * 身份不拥有对象；插入/认领均在本表内完成，锁外 retire/delete。
     * XArray 节点分配沿用 host.lock > kemalloc 受控例外（与 tree.pages 同）。 */
    Ktemplats::XArray<chunk> pending_borrowed;

    private_file_t() = default;
    private_file_t(const private_file_t&) = delete;
    private_file_t& operator=(const private_file_t&) = delete;
};

static_assert(offsetof(private_file_t, host) == 0,
              "content_host_t 必须是 private_file_t 的首成员（偏移 0）");
static_assert(offsetof(private_file_t, tree) == sizeof(content_host_t),
              "content_tree 必须紧跟 content_host_t 内联（content_host_tree 约定）");

/* S2：inode_t::i_private_files 的侵入链 hooks（offsetof 回投）。 */
struct private_file_src_hooks {
    static Ktemplats::ListIntrusiveNode& node(private_file_t& n) {
        return n.i_src_link;
    }
    static private_file_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<private_file_t*>(
            reinterpret_cast<char*>(&x) - offsetof(private_file_t, i_src_link));
    }
};

/* 私有窗口几何：源起始偏移 / 来自源 inode 的字节数 / 窗口总字节数。 */
struct private_file_window {
    uint64_t source_off;    /* 源 inode 内起始字节偏移（4K 对齐） */
    uint64_t file_bytes;    /* 窗口开头来自源 inode 的字节数 */
    uint64_t window_bytes;  /* 窗口总字节数（>0 且 4K 对齐） */
};

/* ── 创建工厂（VFS 侧实现：src/vfs/private_file.cpp）──
 * 校验：
 *   · src 非空；window.window_bytes > 0 且 4K 对齐；window.source_off 4K 对齐；
 *   · window.file_bytes <= window.window_bytes；source_off + file_bytes 无溢出；
 *   · ELF_TAIL 或 file_bytes > 0 时还要求 source_off + file_bytes <=
 *     src->i_size（i_lock 下快照）；USER_MAP 且 file_bytes == 0（空文件 /
 *     offset >= i_size 的越 EOF 映射）允许 source_off 超过当前 i_size，
 *     越 EOF 页由缺页路径拒绝（D7/R-02）。
 * mode 显式选择 EOF/尾零语义（见 private_file_mode_t / R-02）：
 *   · ELF loader 既有调用点传 PRIVATE_FILE_ELF_TAIL（行为不变）；
 *   · 用户文件映射传 PRIVATE_FILE_USER_MAP（越文件有效页整页缺页失败）。
 * 返回：0 成功且 *out = &pf->host（refcount=1 创建引用，不分配 chunk/frame、
 *         不读内容）；-EINVAL 参数/i_size 校验失败（out 空时返回不改写任何
 *         内存；其余 *out 置 nullptr）；-ENOMEM 对象分配或发布/反指链失败。
 * 失败副作用：*out 置 nullptr，源 inode 引用与对象全部成对回滚、无残留。
 * 不可重试：需调用方修正入参或等待内存压力缓解后重试，失败不留下任何状态。 */
int vfs_private_file_create(inode_t* src, const private_file_window& win,
                            private_file_mode_t mode, content_host_t** out);

/* private_file_t 的 content_host_ops 表。 */
const content_host_ops* vfs_private_file_host_ops();

/* 提前映射窗口描述（字段与调用方地址空间/区间参数一一对应）。 */
struct vfs_premap_window {
    AddressSpace* as;      /* 目标地址空间 */
    uint64_t      vbase;   /* 映射起始 VA（4K 对齐） */
    uint64_t      bytes;   /* 映射字节数（4K 对齐） */
    uint64_t      vend;    /* 区间上界（不含，4K 对齐） */
};

/* ── S3a：MAP_PRIVATE 只读提前罩（实现：src/vfs/private_file_premap.cpp）──
 * 扫描源 inode 在 [source_off, source_off+file_bytes) 内现成 RESIDENT
 * order=0 且整页有效的 chunk，按 D7/§5.3 协议在 pf 树里建 BORROWED alias
 * 并映射只读 PTE（prot.is_writeable 强制清 0）。非驻留/partial/越 EOF 页
 * 跳过，留给后续 #PF 懒路径；不分配/不读盘、单页失败 best-effort 跳过。
 * 调用方不得持 vm.lock / host.lock；实现内部锁内只快照+pin/记账，锁外调
 * AddressSpace；所有 pin 必消费一次。仅用于只读 MAP_PRIVATE VMA（S3a 写
 * VMA 不调用，保持旧私有复制路径）。
 * 返回：0 成功（含无可映射页/单页 best-effort 跳过；成功/跳过后可能已有部分
 *         映射为副作用，失败不回滚已装 PTE）；-EINVAL 参数非法；
 *       ummu_host_scan_resident 失败时透传其负 errno（现行实现）；
 * 不可重试：由命令路径按 best-effort 忽略，后续 #PF 兜底。 */
int vfs_private_premap_resident(private_file_t* pf,
                                const vfs_premap_window& win, pgaccess prot);
