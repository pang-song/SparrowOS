/* ════════════════════════════════════════════════════════════════════════
 * ummu/ummu.cpp — UMMU 元数据层的可链接实体（WP1）
 *
 * 定位：本文件只做「元数据建立/销毁」——VMA(interval) / 映射对象(proxy) /
 *       绑定(proxy_node_t)。页表 PTE 的物理写入仍归 AddressSpace；这里不碰
 *       第二套页表。
 *
 * 构造纪律（宪法 §3.4 / §3.4.1）：
 *   · proxy 全局池对象（proxy_pool_t）落在静态对齐存储上，bring-up 时
 *     placement new；其槽背衬由 FPA exact 一次性分配，经 PHYACC_VA 访问。
 *   · interval / proxy_node_t 都是非平凡或含侵入节点的类型，一律用
 *     `new T{}`（真构造），绝不用 ksetmem/memset 覆盖构造结果。
 *   · 结构体式 POD（in_window_chunk）清零用 __builtin_memset。
 *   · proxy->pages / proxy->rmap 的节点分配/删除必须在 proxy->lock 的
 *     IF=0 临界区内完成，取锁一律 spinlock_interrupt_about_guard
 *     （LockDiscipline §3.4.1 受控例外）。
 *
 * 所有权 / 释放规则（详见每个函数头注释与交付报告）：
 *   · interval      —— 堆对象，ummu_interval_create 产、ummu_interval_destroy 消；
 *                      销毁前必须 bindings 为空（先 ummu_unbind_all）。
 *   · proxy         —— 全局池槽，ummu_proxy_*_create 产（refcount=1，创建方持有）、
 *                      ummu_proxy_destroy 消（丢弃创建引用）。
 *   · anon proxy    —— 拥有 FPA exact 物理页；destroy 逐页 exact free。
 *   · blob proxy    —— 不拥有 blob 背衬；destroy 不释放 blob_pbase。
 *   · proxy_node_t  —— ummu_bind 逐个 new；ummu_unbind_all 从两条链摘除后 delete。
 *   · 物理页        —— 只有 anon proxy 拥有；blob 背衬归 loader/PCB。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/ummu.h"

#include <stdint.h>

#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"

/* ────────────────────────────────────────────────────────────────────────
 * KURD 拓扑（草案，待设计方拍板；当前只保证 module=VMM、同文件内自洽）
 *
 * 位置码 34 是本模块自用，避免与 memory 既有码撞车（1..33 已占用）。
 * reason 只用本命名空间，不借用别模块的 event/reason 枚举。
 * ──────────────────────────────────────────────────────────────────────── */
namespace {

namespace UMMU_ERR {
    constexpr uint8_t LOCATION_CODE_UMMU = 34;

    namespace EVENTS {
        constexpr uint8_t INIT             = 0;
        constexpr uint8_t INTERVAL_CREATE  = 1;
        constexpr uint8_t INTERVAL_DESTROY = 2;
        constexpr uint8_t PROXY_CREATE     = 3;
        constexpr uint8_t PROXY_DESTROY    = 4;
        constexpr uint8_t BIND             = 5;
        constexpr uint8_t UNBIND           = 6;
    }

    namespace REASONS {
        constexpr uint16_t NOT_INITIALISED      = 0x100;
        constexpr uint16_t INVALID_PARAM        = 0x101;
        constexpr uint16_t NO_MEMORY            = 0x102;
        constexpr uint16_t POOL_EXHAUSTED       = 0x103;
        constexpr uint16_t BINDINGS_NOT_EMPTY   = 0x104;
        constexpr uint16_t RMAP_NOT_EMPTY       = 0x105;
        constexpr uint16_t DUPLICATE_VBASE      = 0x106;
        constexpr uint16_t OUT_OF_RANGE         = 0x107;
        constexpr uint16_t REFCOUNT_NOT_ZERO    = 0x108;
        constexpr uint16_t ALREADY_INITIALISED  = 0x109;
    }
}

KURD_t ummu_kurd_base()
{
    /* 简化版 7 参构造：result, reason, module_code, mod_loc, event, level, domain */
    return KURD_t(0, 0, module_code::VMM, UMMU_ERR::LOCATION_CODE_UMMU,
                  0, 0, err_domain::CORE_MODULE);
}

KURD_t ummu_success(uint8_t evt)
{
    KURD_t k = ummu_kurd_base();
    k.result = result_code::SUCCESS;
    k.level  = level_code::INFO;
    k.event_code = evt;
    return k;
}

KURD_t ummu_error(uint8_t evt, uint16_t reason)
{
    KURD_t k = ummu_kurd_base();
    k.result = result_code::FAIL;
    k.level  = level_code::ERROR;
    k.event_code = evt;
    k.reason = reason;
    return k;
}

/* ── proxy 全局池：静态对齐存储 + FPA exact 槽背衬 ──
 * 池对象本身寿命 = 内核寿命，从不在运行时释放；槽背衬同理（整体一次性）。 */
alignas(proxy_pool_t) unsigned char g_pool_storage[sizeof(proxy_pool_t)];
proxy_pool_t* g_pool        = nullptr;
phyaddr_t     g_pool_pbase  = 0;
bool          g_pool_ready  = false;

inline bool kurd_failed(const KURD_t& k) { return error_kurd(k); }

} // namespace

/* ════════════════════════════════════════════════════════════════════════
 * ummu_init — 幂等初始化
 *
 *   · 首次：placement new 池对象 → FPA exact 分配槽背衬 → pool->init。
 *   · 再次：直接返回成功（不重复分配；多一次调用不泄漏）。
 *   · 单线程 bring-up 上下文调用；不做并发保护（v0.0.0 约定）。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_init(KURD_t& kurd)
{
    if (g_pool_ready) {
        kurd = ummu_success(UMMU_ERR::EVENTS::INIT);
        return kurd;
    }

    if (g_pool == nullptr) {
        g_pool = new (g_pool_storage) proxy_pool_t();
    }

    const uint64_t bytes = static_cast<uint64_t>(UMMU_PROXY_POOL_CAPACITY)
                           * sizeof(proxy_slot_t);

    KURD_t alloc_kurd{};
    const phyaddr_t pbase = FreePagesAllocator::alloc(
        bytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, alloc_kurd);
    if (pbase == 0 || pbase == FreePagesAllocator::INVALID_ALLOC_BASE ||
        kurd_failed(alloc_kurd)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INIT, UMMU_ERR::REASONS::NO_MEMORY);
        return kurd;
    }

    void* backing = reinterpret_cast<void*>(PHYACC_VA(pbase));
    if (!g_pool->init(reinterpret_cast<proxy_slot_t*>(backing))) {
        (void)FreePagesAllocator::free(pbase, bytes, /*exact=*/true);
        kurd = ummu_error(UMMU_ERR::EVENTS::INIT, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    g_pool_pbase = pbase;
    g_pool_ready = true;
    kurd = ummu_success(UMMU_ERR::EVENTS::INIT);
    return kurd;
}

proxy_pool_t* ummu_pool()
{
    return g_pool_ready ? g_pool : nullptr;
}

/* ════════════════════════════════════════════════════════════════════════
 * interval
 *
 *   create：堆分配 + 真构造；prot 存入 VMA 供 AddressSpace 生成 PTE。
 *   destroy：要求 bindings 已空（先 ummu_unbind_all），否则拒绝，不静默漏节点。
 * ════════════════════════════════════════════════════════════════════════ */
ummu_interval_t* ummu_interval_create(uint64_t vbase, uint64_t npages,
                                      pgaccess prot, KURD_t& kurd)
{
    if (npages == 0 || npages > (UINT64_MAX >> 12)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return nullptr;
    }
    const uint64_t bytes = npages << 12;
    if (vbase == 0 || vbase > UINT64_MAX - bytes) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                          UMMU_ERR::REASONS::OUT_OF_RANGE);
        return nullptr;
    }

    ummu_interval_t* iv = new ummu_interval_t{};
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                          UMMU_ERR::REASONS::NO_MEMORY);
        return nullptr;
    }

    iv->vbase      = vbase;
    iv->vend       = vbase + bytes;
    iv->prot       = prot;
    iv->owner_slot = nullptr;    /* 由 process_vm_table 插入方回填 */

    kurd = ummu_success(UMMU_ERR::EVENTS::INTERVAL_CREATE);
    return iv;
}

KURD_t ummu_interval_destroy(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!iv->bindings.empty()) {
        /* 调用方必须先 ummu_unbind_all；否则节点仍挂在 proxy->rmap 上，
         * 直接 delete interval 会让那些反查链悬空。 */
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_DESTROY,
                          UMMU_ERR::REASONS::BINDINGS_NOT_EMPTY);
        return kurd;
    }

    delete iv;
    kurd = ummu_success(UMMU_ERR::EVENTS::INTERVAL_DESTROY);
    return kurd;
}

/* ════════════════════════════════════════════════════════════════════════
 * proxy: blob（文件/镜像）
 *
 *   blob_pbase 只记录、不拥有：destroy 绝不释放它；0 = 纯匿名无背衬。
 *   pages 由后续文件 map 流程按需填充（v0.0.0 先空）。
 * ════════════════════════════════════════════════════════════════════════ */
mem_access_proxy_t* ummu_proxy_blob_create(phyaddr_t blob_pbase, uint64_t bytes,
                                           KURD_t& kurd)
{
    if (!g_pool_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return nullptr;
    }
    if (bytes == 0) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return nullptr;
    }

    mem_access_proxy_t* p = g_pool->alloc(UMMU_PROXY_FILE, bytes, nullptr, 0);
    if (p == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::POOL_EXHAUSTED);
        return nullptr;
    }

    /* 未发布前单写者，无需持 proxy.lock。 */
    p->blob_pbase = blob_pbase;

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return p;
}

/* ════════════════════════════════════════════════════════════════════════
 * proxy: anon（匿名页）
 *
 *   FPA exact 分配 npages（user_anonymous）→ PHYACC_VA 清零 → 每页往
 *   proxy.pages 插一条 in_window_chunk{off=i*4K, real_address=pbase+i*4K}。
 *   页树插入必须在 proxy.lock 的 IF=0 临界区内（节点分配是受控例外）。
 *   任何一步失败：回滚已建 chunk、释放物理页、归还池槽。
 * ════════════════════════════════════════════════════════════════════════ */
mem_access_proxy_t* ummu_proxy_anon_create(uint64_t npages, KURD_t& kurd)
{
    if (!g_pool_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return nullptr;
    }
    if (npages == 0 || npages > (UINT64_MAX >> 12)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return nullptr;
    }

    const uint64_t bytes = npages << 12;

    KURD_t alloc_kurd{};
    const phyaddr_t pbase = FreePagesAllocator::alloc(
        bytes, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, alloc_kurd);
    if (pbase == 0 || pbase == FreePagesAllocator::INVALID_ALLOC_BASE ||
        kurd_failed(alloc_kurd)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NO_MEMORY);
        return nullptr;
    }

    /* 原始页区清零（字节区，允许 __builtin_memset）。 */
    __builtin_memset(reinterpret_cast<void*>(PHYACC_VA(pbase)), 0, bytes);

    mem_access_proxy_t* p = g_pool->alloc(UMMU_PROXY_ANON, bytes, nullptr, 0);
    if (p == nullptr) {
        (void)FreePagesAllocator::free(pbase, bytes, /*exact=*/true);
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::POOL_EXHAUSTED);
        return nullptr;
    }

    bool inserted = true;
    {
        spinlock_interrupt_about_guard g(p->lock);
        for (uint64_t i = 0; i < npages; ++i) {
            /* in_window_chunk 带默认成员初始化器，属「非平凡清零」范畴：
             * 用值初始化而非 __builtin_memset，规避 -Werror=class-memaccess。 */
            in_window_chunk c{};
            c.in_window_off = i << 12;
            c.real_address  = pbase + (i << 12);
            c.order         = 0;
            c.state         = UMMU_CHUNK_RESIDENT;
            c.map_count     = 0;
            c.pin_count     = 0;
            if (!p->pages.insert(c)) {   /* 等键/池空：回滚 */
                inserted = false;
                break;
            }
        }
        if (!inserted) p->pages.clear();
    }

    if (!inserted) {
        (void)FreePagesAllocator::free(pbase, bytes, /*exact=*/true);
        (void)g_pool->unref(p);       /* 丢弃创建引用 */
        (void)g_pool->free(p);
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NO_MEMORY);
        return nullptr;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return p;
}

/* ════════════════════════════════════════════════════════════════════════
 * bind / unbind
 *
 *   bind：逐节点 new（kpool 堆，绝不可放进可扩容数组——双侵入链会悬空）；
 *         先按 vbase 升序插入 interval->bindings，再把同一节点链进
 *         proxy->rmap（持 proxy.lock）。两链各自用不同 ListIntrusiveNode。
 *   unbind：从两条链摘除并 delete 节点；遍历用 front() 边摘边取。
 *
 *   v0.0.0 简化：bind 不增减 proxy.refcount（引用计数只记创建/快照引用，
 *   绑定关系由 rmap 表达）；若要按绑定计数，需在 pool 侧加 ref 助手。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_bind(ummu_interval_t* iv, mem_access_proxy_t* proxy,
                 uint64_t vbase, uint64_t bytes, KURD_t& kurd)
{
    if (iv == nullptr || proxy == nullptr || bytes == 0) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (vbase < iv->vbase || vbase >= iv->vend ||
        bytes > iv->vend - vbase) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }
    if (bytes > proxy->window_size) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }
    if (vbase > UINT64_MAX - bytes) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }

    proxy_node_t* node = new proxy_node_t{};
    if (node == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::NO_MEMORY);
        return kurd;
    }
    node->vbase          = vbase;
    node->bytes          = bytes;
    node->proxy_off      = 0;
    node->proxy          = proxy;
    node->owner_interval = iv;

    /* interval->bindings 无自锁：调用方（process_vm_table 写锁）保证串行。 */
    if (!iv->bindings.insert_sorted<proxy_node_vbase_cmp>(*node)) {
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND,
                          UMMU_ERR::REASONS::DUPLICATE_VBASE);
        return kurd;
    }

    bool linked = false;
    {
        spinlock_interrupt_about_guard g(proxy->lock);
        linked = proxy->rmap.push_back(*node);
    }
    if (!linked) {
        (void)iv->bindings.erase(*node);
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::BIND);
    return kurd;
}

KURD_t ummu_unbind_all(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    /* 边摘边取：front() 每次给出当前链首，erase 后节点不再属于 interval。 */
    while (proxy_node_t* node = iv->bindings.front()) {
        (void)iv->bindings.erase(*node);

        mem_access_proxy_t* p = node->proxy;
        if (p != nullptr) {
            spinlock_interrupt_about_guard g(p->lock);
            (void)p->rmap.erase(*node);
        }
        delete node;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
    return kurd;
}

KURD_t ummu_interval_teardown(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    /* v0.0.0：一段 interval 最多绑 2 个 proxy（文件 + 匿名）；给 8 个余量。
     * 同一 proxy 重复绑定只销毁一次（按绑定出现顺序去重）。 */
    constexpr uint32_t MAX_BOUND_PROXIES = 8;
    mem_access_proxy_t* proxies[MAX_BOUND_PROXIES] = {};
    uint32_t n = 0;
    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        mem_access_proxy_t* p = it->proxy;
        if (p == nullptr) continue;
        bool seen = false;
        for (uint32_t i = 0; i < n; ++i) {
            if (proxies[i] == p) { seen = true; break; }
        }
        if (seen) continue;
        if (n == MAX_BOUND_PROXIES) {
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_DESTROY,
                              UMMU_ERR::REASONS::OUT_OF_RANGE);
            return kurd;
        }
        proxies[n++] = p;
    }

    KURD_t sub = ummu_unbind_all(iv, kurd);
    if (kurd_failed(sub)) return sub;

    for (uint32_t i = 0; i < n; ++i) {
        sub = ummu_proxy_destroy(proxies[i], kurd);
        if (kurd_failed(sub)) return sub;
    }

    return ummu_interval_destroy(iv, kurd);
}

/* ════════════════════════════════════════════════════════════════════════
 * proxy destroy
 *
 *   前置：rmap 为空（所有绑定已 unbind）。anon：逐页 exact free 后 pages.clear()。
 *   blob：不释放 blob_pbase（不拥有），只清元数据。
 *   最后丢弃创建引用并归还池槽（pool->free 要求 refcount==0 / pages 空 / rmap 空）。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_proxy_destroy(mem_access_proxy_t* proxy, KURD_t& kurd)
{
    if (proxy == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!g_pool_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return kurd;
    }

    const bool is_anon = (proxy->flags & UMMU_PROXY_ANON) != 0;

    {
        spinlock_interrupt_about_guard g(proxy->lock);
        if (!proxy->rmap.empty()) {
            kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                              UMMU_ERR::REASONS::RMAP_NOT_EMPTY);
            return kurd;
        }

        /* anon 页逐页 exact 释放；blob 背衬不归本对象，跳过。 */
        if (is_anon) {
            for (auto it = proxy->pages.begin(); it != proxy->pages.end(); ++it) {
                const in_window_chunk& c = *it;
                if (c.state == UMMU_CHUNK_RESIDENT && c.real_address != 0) {
                    (void)FreePagesAllocator::free(c.real_address, 4096,
                                                   /*exact=*/true);
                }
            }
        }
        /* RBTree 无析构：节点必须显式释放（受控例外，IF=0 内 delete）。 */
        proxy->pages.clear();
    }

    /* 丢弃创建引用（create 时 refcount=1）。若仍有外部快照引用，free 会拒绝。 */
    (void)g_pool->unref(proxy);
    if (!g_pool->free(proxy)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::REFCOUNT_NOT_ZERO);
        return kurd;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_DESTROY);
    return kurd;
}
