#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/proxy.h — 映射对象（mem_access_proxy_t）与绑定节点（proxy_node_t）
 *
 * proxy ≈ vm_object / address_space，是「共享与记账的单位」；
 * proxy_node_t 是「虚拟子窗 → proxy」的一次绑定，双归属：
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
struct mem_access_proxy_t;
struct Inode_t;             /* 占位：VFS 落地时接真身 */

inline constexpr uint32_t UMMU_PROXY_SLOT_NONE = 0xFFFFFFFFu;

/* ── 绑定节点 ──
 * 必须逐个分配（kpoolmemmgr），**绝不能放进可扩容数组**——扩容搬移会让两条
 * 侵入链的指针全部悬空。 */
struct proxy_node_t {
    uint64_t vbase = 0;                 /* 该 proxy 窗口在 interval 里的落点 */
    uint64_t bytes = 0;                 /* 本次绑定覆盖的虚拟字节数：窗口 = [vbase, vbase+bytes) */
    uint64_t proxy_off = 0;             /* 从 host 窗口哪个偏移起映射（子窗口绑定；I3） */
    content_host_t* host = nullptr;     /* H1-c：绑定指向背衬层，不再直指 proxy */
    ummu_interval_t* owner_interval = nullptr;    /* 回指 → process_vm_table → AddressSpace */
    Ktemplats::ListIntrusiveNode by_vma{};        /* 值初始化：linked=false */
    Ktemplats::ListIntrusiveNode by_proxy{};
};

struct proxy_node_vma_hooks {
    static Ktemplats::ListIntrusiveNode& node(proxy_node_t& n) { return n.by_vma; }
    static proxy_node_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<proxy_node_t*>(
            reinterpret_cast<char*>(&x) - offsetof(proxy_node_t, by_vma));
    }
};
struct proxy_node_rmap_hooks {
    static Ktemplats::ListIntrusiveNode& node(proxy_node_t& n) { return n.by_proxy; }
    static proxy_node_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<proxy_node_t*>(
            reinterpret_cast<char*>(&x) - offsetof(proxy_node_t, by_proxy));
    }
};

inline int proxy_node_vbase_cmp(const proxy_node_t& a, const proxy_node_t& b)
{
    if (a.vbase < b.vbase) return -1;
    if (a.vbase > b.vbase) return 1;
    return 0;
}

using proxy_binding_list_t = Ktemplats::ListIntrusive<proxy_node_t, proxy_node_vma_hooks>;
using proxy_rmap_list_t    = Ktemplats::ListIntrusive<proxy_node_t, proxy_node_rmap_hooks>;

/* ── content host（H1-b：从 proxy 里抽出的背衬/共享/反查层）──
 *
 * ops 是函数指针表（非虚函数，禁 RTTI）。H1 只实现 fault，其余空桩。
 * fault 只产出/取回覆盖 off 的 chunk；装 PTE / map_count++ / rmap 登记
 * 仍归 UMMU / #PF（content_tree_draft.md C11）。
 */
struct content_host_ops {
    KURD_t (*fault)(content_host_t* h, uint64_t off, chunk* out);
    KURD_t (*evict)(content_host_t* h, chunk* c);
    KURD_t (*sync)(content_host_t* h, chunk* c);
    KURD_t (*truncate)(content_host_t* h, uint64_t start, uint64_t len);
};

struct content_host_t {
    content_tree*          tree = nullptr;   /* 非拥有反指；指向所属 proxy 内嵌的 tree */
    /* 非拥有反指：ops->fault 从 host 反推具体 host 类型。
     * 不用 offsetof —— mem_access_proxy_t 内嵌的 RBTree 带虚函数，整体非
     * standard-layout，offsetof 属条件支持并与 -Winvalid-offsetof 冲突。 */
    mem_access_proxy_t*    proxy = nullptr;
    uint64_t               window_size = 0;
    proxy_rmap_list_t      rmap;
    uint64_t               refcount = 0;
    uint8_t                klass = 0;
    const content_host_ops* ops = nullptr;
    spinlock_cpp_t         lock;             /* H1 单锁：保护 tree->pages + rmap + window_size */
};

/* ── 映射对象 ── */
enum ummu_proxy_flag_t : uint64_t {
    UMMU_PROXY_ANON   = 1ull << 0,   /* 匿名内存（无 inode） */
    UMMU_PROXY_FILE   = 1ull << 1,   /* 文件背衬（source_inode 有效） */
    UMMU_PROXY_SHARED = 1ull << 2,   /* MAP_SHARED：多绑定共享同一 paddr */
};

struct mem_access_proxy_t {
    uint64_t flags = 0;            /* ummu_proxy_flag_t */
    Inode_t* source_inode = nullptr;   /* 匿名 = nullptr */
    uint64_t in_inode_base = 0;    /* 文件窗口在 inode 内的字节偏移 */
    uint32_t slot_index = UMMU_PROXY_SLOT_NONE;  /* 所属全局槽池下标 */

    /* 文件/镜像 proxy 的物理背衬基址（FPA exact，PCB.image_pbase 同源）。
     * 0 = 纯匿名 / 无外部背衬；本结构**不拥有**它——销毁 proxy 时不得释放，
     * 背衬生命周期归创建方（loader / process PCB）。
     * 访问方式：(void*)PHYACC_VA(blob_pbase)，不经 AddressSpace::vaddr_to_paddr。 */
    phyaddr_t blob_pbase = 0;

    /* 可选：本 proxy 窗口开头的 copy_bytes 字节不是零，而是从 copy_pbase 拷来。
     * 用于 PT_LOAD 文件尾不足一页的私有页：anon 先给零页，fault 再拷文件尾。
     * 同样**不拥有** copy_pbase 的背衬；blob 页不设这两个字段（保持 0）。 */
    phyaddr_t copy_pbase = 0;
    uint64_t  copy_bytes = 0;

    /* 页元数据容器（H1-a 从 proxy 抽出）；注意：RBTree 无析构函数，proxy 回收前
     * 必须显式 tree.pages.clear()，否则节点泄漏。
     * tree.pages 节点在 host.lock 临界区内 new/delete（§3.4.1 受控例外）。 */
    content_tree  tree;
    /* H1-b：窗口 / rmap / refcount / klass / ops / lock 全部收进内嵌 host。
     * host.tree 由池在 alloc 时指向本对象的 tree（恒非空）。 */
    content_host_t host;

    mem_access_proxy_t() = default;
    mem_access_proxy_t(const mem_access_proxy_t&) = delete;
    mem_access_proxy_t& operator=(const mem_access_proxy_t&) = delete;
};
