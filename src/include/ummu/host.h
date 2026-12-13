#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/host.h — 映射对象（pure_mem_t）与绑定节点（binding_t）
 *
 * proxy ≈ vm_object / address_space，是「共享与记账的单位」；
 * binding_t 是「虚拟子窗 → proxy」的一次绑定，双归属：
 *   · interval 的有序链 by_vma  （前向：vaddr → 绑定，按 vbase 升序）
 *   · proxy 的反查链 by_proxy   （反向：proxy → 所有绑定，无序）
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include <lib/Ktemplats.h>
#include <util/lock.h>

#include <abi/os_error_definitions.h>   /* KURD_t（content_host_ops 返回类型） */
#include "memory/memory_base.h"    /* phyaddr_t */
#include "ummu/chunk.h"
#include "ummu/content_tree.h"

struct ummu_interval_t;     /* interval.h */
struct pure_mem_t;
struct Inode_t;             /* 占位：VFS 落地时接真身 */

/* ── 绑定节点 ──
 * 必须逐个分配（kpoolmemmgr），**绝不能放进可扩容数组**——扩容搬移会让两条
 * 侵入链的指针全部悬空。 */
struct binding_t {
    uint64_t vbase = 0;                 /* 该 proxy 窗口在 interval 里的落点 */
    uint64_t bytes = 0;                 /* 本次绑定覆盖的虚拟字节数：窗口 = [vbase, vbase+bytes) */
    uint64_t host_off = 0;             /* 从 host 窗口哪个偏移起映射（子窗口绑定；I3） */
    content_host_t* host = nullptr;     /* H1-c：绑定指向背衬层，不再直指 proxy */
    ummu_interval_t* owner_interval = nullptr;    /* 回指 → process_vm_table → AddressSpace */
    Ktemplats::ListIntrusiveNode by_vma{};        /* 值初始化：linked=false */
    Ktemplats::ListIntrusiveNode by_proxy{};
};

struct binding_vma_hooks {
    static Ktemplats::ListIntrusiveNode& node(binding_t& n) { return n.by_vma; }
    static binding_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<binding_t*>(
            reinterpret_cast<char*>(&x) - offsetof(binding_t, by_vma));
    }
};
struct binding_rmap_hooks {
    static Ktemplats::ListIntrusiveNode& node(binding_t& n) { return n.by_proxy; }
    static binding_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<binding_t*>(
            reinterpret_cast<char*>(&x) - offsetof(binding_t, by_proxy));
    }
};

inline int binding_vbase_cmp(const binding_t& a, const binding_t& b)
{
    if (a.vbase < b.vbase) return -1;
    if (a.vbase > b.vbase) return 1;
    return 0;
}

using ummu_binding_list_t = Ktemplats::ListIntrusive<binding_t, binding_vma_hooks>;
using ummu_rmap_list_t    = Ktemplats::ListIntrusive<binding_t, binding_rmap_hooks>;

/* ── content host（H1-b：从 proxy 里抽出的背衬/共享/反查层）──
 *
 * ops 是函数指针表（非虚函数，禁 RTTI）。当前只保留 fault（换出/回写未落地，
 * evict / sync / truncate 已删除，不保留空桩）。
 *
 * chunk_load_or_found 语义（2026-12-13 起）：**get-or-fill + pin**。
 *   · 成功：返回页索引里的 chunk 记录，并已对 chunk->pin_count +1；
 *     *out_kurd 必须写成 success（不许留默认值）。
 *   · 失败：返回 nullptr，*out_kurd 写成错误；**不产生 pin**，调用方无需消费。
 *   · nullptr 是唯一失败信号；不存在「成功但 chunk 为空」。
 *   · out_kurd 不得为 nullptr；off 必须 4K 对齐。
 *   · 成功返回的 pin 必须由调用方在 PTE 写好之后经 ummu_chunk_map /
 *     ummu_chunk_put 消费一次（同时补 map_count），失败路径同样要消费。
 *   · pin 的目标是「映射窗口内不许换出/回收」，所以调用方可以**不持
 *     host.lock** 去写页表（避免 host.lock → AddressSpace::lock 的新锁序）。
 *   · 装 PTE / map_count 记账仍归 UMMU / #PF（content_tree_draft.md C11）。
 */
struct content_host_ops {
    chunk* (*chunk_load_or_found)(content_host_t* h, uint64_t off,
                                  KURD_t* out_kurd);
};

struct content_host_t {
    /* 不持有 content_tree 指针：树由**具体宿主自己内联**并由宿主自己管理
     * 生命周期（v0：pure_mem_t::tree）。base 只保留所有宿主共用的映射 /
     * 引用计数面；非页背衬 host 没有树（BAR/GOP 之类，§5 C8）。 */
    uint64_t               window_size = 0;
    ummu_rmap_list_t      rmap;
    uint64_t               refcount = 0;
    uint8_t                klass = 0;
    const content_host_ops* ops = nullptr;
    spinlock_cpp_t         lock;             /* H1 单锁：保护宿主内联树的 pages + rmap + window_size */
};

/* ════════════════════════════════════════════════════════════════════════
 * 宿主类型纪律（2026-12-12 设计方整改）
 *
 * content_host_t 是**宿主对象的基类**（头子对象），不是宿主持有的字段：
 * 具体宿主（pure_mem_t / private_file_t / Inode …）必须把 content_host_t
 * 放在**偏移 0**，因此 ops 回调拿到 content_host_t* 后可以第一步就
 * reinterpret_cast 回具体类型，不需要再存一个 `pure_mem_t* proxy` 反指。
 *
 * 反例（已删除）：content_host_t 里放 `pure_mem_t* proxy`——宿主是谁由字段
 * 冗余记录，多一份可失效的指针，且 Inode 之类别的宿主也得往同一字段塞自己
 * 的类型，类型语义被压成一个指针。
 *
 * 同理（2026-12-13 设计方拍板）：content_host_t **不存 `content_tree*`**。
 * 树是宿主自己的成员（v0：pure_mem_t::tree），由宿主决定分配/内联时机与
 * 挂摘分桶链表的时序；base 只保留所有宿主共用的映射/引用计数面。
 * ════════════════════════════════════════════════════════════════════════ */

/* ── 映射对象 ── */
enum ummu_proxy_flag_t : uint64_t {
    UMMU_PROXY_ANON   = 1ull << 0,   /* 匿名内存（无 inode） */
    UMMU_PROXY_FILE   = 1ull << 1,   /* 文件背衬（blob_pbase 有效） */
    UMMU_PROXY_SHARED = 1ull << 2,   /* MAP_SHARED：多绑定共享同一 paddr */
};

struct pure_mem_t {
    /* ⚠️ 必须是首成员（偏移 0）：ops 回调通过 host_as_pure_mem() 从
     * content_host_t* reinterpret_cast 回本类型。改布局会静默读错字段。 */
    content_host_t host;

    /* 宿主自己拥有的页元数据树（基类不再存 tree 指针）。
     * 它随 pure_mem_t 一起构造 / 析构；挂入全局分桶存活链的时机由
     * ummu_host_*_create 在字段全部填好之后显式 publish（见 ummu.cpp
     * host_publish），不是一分配就可见。 */
    content_tree tree;

    uint64_t flags = 0;            /* ummu_proxy_flag_t */

    /* 文件/镜像 proxy 的物理背衬基址（FPA exact，PCB.image_pbase 同源）。
     * 0 = 纯匿名 / 无外部背衬；本结构**不拥有**它——销毁 proxy 时不得释放，
     * 背衬生命周期归创建方（loader / process PCB）。
     * 访问方式：(void*)PHYACC_VA(blob_pbase)，不经 AddressSpace::vaddr_to_paddr。
     *
     * TODO(private_file_t)：纯匿名宿主按 content_tree_draft 不应有文件背衬 /
     * copy 语义；这两组字段与 file 分支最终要迁到 private_file_t（或独立
     * image host）。当前 image/seed 装载仍复用 pure_mem_t，属过渡态。 */
    phyaddr_t blob_pbase = 0;

    /* 可选：本 proxy 窗口开头的 copy_bytes 字节不是零，而是从 copy_pbase 拷来。
     * 用于 PT_LOAD 文件尾不足一页的私有页：anon 先给零页，fault 再拷文件尾。
     * 同样**不拥有** copy_pbase 的背衬；blob 页不设这两个字段（保持 0）。 */
    phyaddr_t copy_pbase = 0;
    uint64_t  copy_bytes = 0;

    pure_mem_t() = default;
    pure_mem_t(const pure_mem_t&) = delete;
    pure_mem_t& operator=(const pure_mem_t&) = delete;
};

/* 宿主基类 → pure_mem_t 的唯一合法回投。调用前必须保证 h 指向的确实是
 * pure_mem_t（当前 v0 所有 host 都是；Inode / private_file_t 落地后按
 * content_host_t::klass 分派到各自的 cast）。 */
static_assert(offsetof(pure_mem_t, host) == 0,
              "content_host_t 必须是宿主的首成员（偏移 0）");

inline pure_mem_t* host_as_pure_mem(content_host_t* h) noexcept
{
    return reinterpret_cast<pure_mem_t*>(h);
}
inline const pure_mem_t* host_as_pure_mem(const content_host_t* h) noexcept
{
    return reinterpret_cast<const pure_mem_t*>(h);
}
