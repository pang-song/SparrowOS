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
     * 不用 offsetof —— pure_mem_t 内嵌的 RBTree 带虚函数，整体非
     * standard-layout，offsetof 属条件支持并与 -Winvalid-offsetof 冲突。 */
    pure_mem_t*    proxy = nullptr;
    uint64_t               window_size = 0;
    ummu_rmap_list_t      rmap;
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

struct pure_mem_t {
    uint64_t flags = 0;            /* ummu_proxy_flag_t */
    Inode_t* source_inode = nullptr;   /* 匿名 = nullptr */
    uint64_t in_inode_base = 0;    /* 文件窗口在 inode 内的字节偏移 */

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

    /* 页元数据容器（H1-a 从 proxy 抽出）；H1.5-c1 起 page_index 只存 chunk*，
     * chunk 独立分配，**不归树所有**。H1.5-c2 起 chunk 回收统一走
     * ummu.cpp 的 retire_chunk（疑似 anon 物理页 free + delete 记录）；
     * 摘链（erase/clear）后由调用方 retire，proxy 回收前必须显式 clear()，
     * 否则树节点泄漏。H1.5-d 换 XArray 后再为树节点引入 retire_node。
     * tree.pages 节点在 host.lock 临界区内 new/delete（§3.4.1 受控例外）。 */
    content_tree  tree;
    /* H1-b：窗口 / rmap / refcount / klass / ops / lock 全部收进内嵌 host。
     * host.tree 在创建（host_alloc_raw）时指向本对象的 tree（恒非空）。 */
    content_host_t host;

    pure_mem_t() = default;
    pure_mem_t(const pure_mem_t&) = delete;
    pure_mem_t& operator=(const pure_mem_t&) = delete;
};
