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

#include "user/user_obs.h"   /* anon 页观测账本（每进程 mem_obs） */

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
        constexpr uint8_t FETCH_PAGE       = 7;   /* ummu_proxy_fetch_page */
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
        /* 取页（fetch）专用；0x108/0x109 已被 destroy/init 占用，故从 0x10a 起。
         * 草案，待设计方拍板（原任务书给的 0x108..0x10b 与本文件既有码撞车）。 */
        constexpr uint16_t PAGE_BAD_OFFSET      = 0x10a;
        constexpr uint16_t PAGE_NOT_BACKED      = 0x10b;
        constexpr uint16_t PAGE_INODE_UNSUPPORTED = 0x10c;
        constexpr uint16_t PAGE_ALLOC_FAILED    = 0x10d;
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

    obs_anon_alloc(obs_current_process(), npages);
    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return p;
}

/* ════════════════════════════════════════════════════════════════════════
 * proxy: 懒 anon（窗口占位，物理页按需补）
 *
 *   eager 版（ummu_proxy_anon_create）一次性 FPA 整窗分配 + 清零 + 逐页插
 *   chunk；懒版只向池取槽、写 window_size，pages 保持空。物理页由
 *   ummu_proxy_fetch_page 在真正 #PF 时单页补，形成「先有虚拟窗口、后有物理
 *   背衬」的语义。
 *
 *   代价/边界：destroy 仍按 pages 里实际存在的 chunk 逐页 exact free，所以
 *   懒版与 eager 共用同一套回收路径；未被 fetch 过的页天然不占物理内存。
 * ════════════════════════════════════════════════════════════════════════ */
mem_access_proxy_t* ummu_proxy_anon_create_lazy(uint64_t npages, KURD_t& kurd)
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

    /* window_size 先占位：窗口 = [0, npages*4K)，页记录由 fetch_page 补。 */
    const uint64_t bytes = npages << 12;

    mem_access_proxy_t* p = g_pool->alloc(UMMU_PROXY_ANON, bytes, nullptr, 0);
    if (p == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::POOL_EXHAUSTED);
        return nullptr;
    }

    /* 未发布前单写者，无需持 proxy.lock；pages 保持空即「全部未背衬」。 */
    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return p;
}

/* ════════════════════════════════════════════════════════════════════════
 * ummu_proxy_fetch_page — 缺页路径的取页帮助函数
 *
 *   调用时序（handler 内）：
 *     ① 锁内 find 命中 → 拷 paddr 出来，放锁返回（热路径，不分配）。
 *     ② 未命中 → 放锁分配单页 + 清零 → 再锁内 find：
 *        - 别人已插入 → free 自己这页，返回已存在页（并发同页只赢一个）；
 *        - 仍未命中 → 插 chunk{off, paddr, RESIDENT}，失败则 free 页报错。
 *
 *   锁纪律（宪法 §3.3）：FPA 分配/清零、将来的 inode I/O 都在锁外；
 *   proxy->lock 只用 spinlock_interrupt_about_guard（先关中断再上锁），
 *   因为 pages.insert 会在临界区内 new 红黑树节点（LockDiscipline §3.4.1
 *   受控例外，要求入口 IF=0）。
 *
 *   window_size 在 create 后不再变化，读它不必持锁（只有 pages/rmap 需要）。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_proxy_fetch_page(mem_access_proxy_t* proxy, uint64_t in_window_off,
                             bool write, uint64_t* out_paddr,
                             cache_strategy_t* out_cache)
{
    if (proxy == nullptr || out_paddr == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }
    if ((in_window_off & 0xFFFull) != 0 ||
        in_window_off >= proxy->window_size) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::PAGE_BAD_OFFSET);
    }

    /* v0 无 COW / 无文件回写：write 暂不参与决策，保留给后续语义。 */
    (void)write;

    const uint64_t flags = proxy->flags;

    /* ── anon：命中即返回，未命中补一页 ── */
    if ((flags & UMMU_PROXY_ANON) != 0) {
        /* 探针只带键（in_window_off），比较函数只看该字段。 */
        in_window_chunk probe{};
        probe.in_window_off = in_window_off;

        uint64_t hit_pa = 0;
        {
            spinlock_interrupt_about_guard g(proxy->lock);
            in_window_chunk* hit = proxy->pages.find(probe);
            if (hit != nullptr) {
                if (hit->state == UMMU_CHUNK_RESIDENT && hit->real_address != 0) {
                    hit_pa = hit->real_address;
                } else {
                    /* FAULTING / SWAPPED：等待者阻塞与换入均未落地（v0）。 */
                    return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                                      UMMU_ERR::REASONS::PAGE_NOT_BACKED);
                }
            }
        }

        if (hit_pa != 0) {
            *out_paddr = hit_pa;
            *out_cache = WB;   /* 默认提示；最终由 interval->prot 决定 */
            return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
        }

        /* 慢路径：锁外分配 + 清零（原始页区 = 字节区，允许 __builtin_memset）。 */
        KURD_t alloc_kurd{};
        const phyaddr_t page = FreePagesAllocator::alloc(
            4096, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, alloc_kurd);
        if (page == 0 || page == FreePagesAllocator::INVALID_ALLOC_BASE ||
            kurd_failed(alloc_kurd)) {
            return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                              UMMU_ERR::REASONS::PAGE_ALLOC_FAILED);
        }
        __builtin_memset(reinterpret_cast<void*>(PHYACC_VA(page)), 0, 4096);

        /* 回锁复检：可能已有并发 fault 把同页插进来了。 */
        bool inserted  = false;
        bool resident  = false;
        uint64_t existing_pa = 0;
        {
            spinlock_interrupt_about_guard g(proxy->lock);
            in_window_chunk* hit = proxy->pages.find(probe);
            if (hit != nullptr) {
                resident = (hit->state == UMMU_CHUNK_RESIDENT &&
                            hit->real_address != 0);
                if (resident) existing_pa = hit->real_address;
            } else {
                /* in_window_chunk 带默认成员初始化器 → 值初始化，
                 * 不用 __builtin_memset（规避 -Werror=class-memaccess）。 */
                in_window_chunk c{};
                c.in_window_off = in_window_off;
                c.real_address  = page;
                c.order         = 0;
                c.state         = UMMU_CHUNK_RESIDENT;
                c.map_count     = 0;
                c.pin_count     = 0;
                inserted = proxy->pages.insert(c);
            }
        }

        if (resident) {
            /* 输掉竞争：归还自己这页，返回别人已建的页。 */
            (void)FreePagesAllocator::free(page, 4096, /*exact=*/true);
            *out_paddr = existing_pa;
            *out_cache = WB;
            return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
        }
        if (!inserted) {
            /* insert 失败 = 等键竞态 / 树节点池空；页必须还回去。 */
            (void)FreePagesAllocator::free(page, 4096, /*exact=*/true);
            return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                              UMMU_ERR::REASONS::PAGE_ALLOC_FAILED);
        }

        obs_anon_alloc(obs_current_process(), 1);
        *out_paddr = page;
        *out_cache = WB;
        return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
    }

    /* ── blob（文件/镜像背衬）：只算偏移，不分配、不插 chunk ── */
    if ((flags & UMMU_PROXY_FILE) != 0 && proxy->blob_pbase != 0) {
        if (proxy->blob_pbase > UINT64_MAX - in_window_off) {
            return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                              UMMU_ERR::REASONS::PAGE_BAD_OFFSET);
        }
        *out_paddr = proxy->blob_pbase + in_window_off;
        *out_cache = WB;
        return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
    }

    /* ── 其余：inode 背衬（VFS 未落地）或完全无背衬 ── */
    if (proxy->source_inode != nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::PAGE_INODE_UNSUPPORTED);
    }
    return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                      UMMU_ERR::REASONS::PAGE_NOT_BACKED);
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
    uint64_t freed_pages = 0;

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
                    ++freed_pages;
                }
            }
        }
        /* RBTree 无析构：节点必须显式释放（受控例外，IF=0 内 delete）。 */
        proxy->pages.clear();
    }

    /* 观测回扣：teardown 在会话 kthread 里跑（取不到用户 process）→ 不回扣，
     * 正好符合「reap 打印在 release 之前」的口径。 */
    obs_anon_free(obs_current_process(), freed_pages);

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
