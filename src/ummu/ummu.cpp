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
 *   · 结构体式 POD（chunk）清零用 __builtin_memset。
 *   · proxy->tree.pages / proxy->host.rmap 的节点分配/删除必须在 proxy->host.lock 的
 *     IF=0 临界区内完成，取锁一律 spinlock_interrupt_about_guard
 *     （LockDiscipline §3.4.1 受控例外）。
 *
 * 所有权 / 释放规则（详见每个函数头注释与交付报告）：
 *   · interval      —— 堆对象，ummu_interval_create 产、ummu_interval_destroy 消；
 *                      销毁前必须 bindings 为空（先 ummu_unbind_all）。
 *   · proxy         —— 全局池槽，ummu_proxy_*_create 产（refcount=1，创建方持有）、
 *                      ummu_proxy_put 放弃一个非绑定引用；归零才 pages 释放 + 还槽。
 *                      绑定引用由 ummu_bind / ummu_unbind_node 维护。
 *   · anon proxy    —— 拥有 FPA exact 物理页；释放路径逐页 exact free。
 *   · blob proxy    —— 不拥有 blob 背衬；释放不释放 blob_pbase。
 *   · proxy_node_t  —— ummu_bind 逐个 new；ummu_unbind_node / unbind_all 从两条链
 *                      摘除后 delete，绑定引用 --。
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

/* 前向声明：定义在本匿名命名空间靠后（registry helper 段）。 */
void tree_registry_remove(content_tree* t);

/* ── refcount 归零后的真正释放（内部 helper，调用前 refcount 必须已是 0）──
 *
 * 顺序（草案 §10）：anon 物理页逐页 exact free → pages.clear() → 池槽归还。
 * rmap 必须已空（refcount==0 正常意味着没有 binding；这里仍显式复核，
 * 不静默吞掉悬空反查链）。
 * 页释放沿用既有 destroy 风格：在 proxy->host.lock 的 IF=0 临界区内做
 * （LockDiscipline §3.4.1 受控例外；FreePagesAllocator 不睡眠）。
 */
KURD_t ummu_release_proxy_impl(mem_access_proxy_t* proxy, KURD_t& kurd)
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
        spinlock_interrupt_about_guard g(proxy->host.lock);
        if (!proxy->host.rmap.empty()) {
            kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                              UMMU_ERR::REASONS::RMAP_NOT_EMPTY);
            return kurd;
        }

        if (is_anon) {
            for (auto it = proxy->tree.pages.begin(); it != proxy->tree.pages.end(); ++it) {
                const chunk& c = *it;
                if (c.state == UMMU_CHUNK_RESIDENT && c.real_address != 0) {
                    (void)FreePagesAllocator::free(c.real_address, 4096,
                                                   /*exact=*/true);
                    ++freed_pages;
                }
            }
        }
        /* RBTree 无析构：节点必须显式释放（IF=0 内 delete，受控例外）。 */
        proxy->tree.pages.clear();
    }

    /* 出注册表必须在归还池槽之前；此处已放掉 host.lock，与注册表锁不嵌套。 */
    tree_registry_remove(&proxy->tree);

    /* 观测回扣：teardown 在会话 kthread 里跑（取不到用户 process）→ 不回扣，
     * 正好符合「reap 打印在 release 之前」的口径。 */
    obs_anon_free(obs_current_process(), freed_pages);

    if (!g_pool->free(proxy)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::REFCOUNT_NOT_ZERO);
        return kurd;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_DESTROY);
    return kurd;
}

/* rmap 窗口 [off, off+bytes) 是否覆盖 chunk 偏移。调用方持 host.lock。 */
bool proxy_rmap_covers(content_host_t* host, uint64_t off)
{
    for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
        const proxy_node_t& n = *it;
        if (off < n.proxy_off) continue;
        if (off - n.proxy_off < n.bytes) return true;
    }
    return false;
}

/* ── 全局 content_tree 存活链注册表（H1-b 的「池」）──
 *
 * 侵入链，节点是 content_tree::reg_next；一把全局锁（草案 §6.3 决策：先不分片）。
 * 锁序：注册表锁与 host.lock **不得嵌套**——add/remove 只做链操作。
 * H1 暂无遍历者；ummu_tree_registry_count() 供自检 / 将来 kswapd。 */
content_tree* g_trees_head = nullptr;
spinlock_cpp_t g_registry_lock;

void tree_registry_add(content_tree* t)
{
    if (t == nullptr) return;
    spinlock_interrupt_about_guard g(g_registry_lock);
    t->reg_next = g_trees_head;
    g_trees_head = t;
}

void tree_registry_remove(content_tree* t)
{
    if (t == nullptr) return;
    spinlock_interrupt_about_guard g(g_registry_lock);
    content_tree** pp = &g_trees_head;
    while (*pp != nullptr) {
        if (*pp == t) {
            *pp = t->reg_next;
            t->reg_next = nullptr;
            return;
        }
        pp = &(*pp)->reg_next;
    }
}

/* PT_LOAD 文件尾私有页：窗口开头 copy_bytes 字节从 copy_pbase 拷来。
 * H1-c：SEED host 的窗口覆盖整段 back，只有窗口首页（off==0）带文件尾字节，
 * off>0 是纯零页——所以拷贝必须由 off==0 门控，不能每个页都拷 seed。
 * 命中已存在页时重复拷贝同源字节，无副作用。 */
void copy_prefix_bytes(mem_access_proxy_t* p, uint64_t off, uint64_t dst_paddr)
{
    if (off != 0) return;             /* 只有窗口首页带 copy 前缀 */
    if (p->copy_bytes == 0) return;
    uint64_t n = p->copy_bytes;
    if (n > 0x1000) n = 0x1000;   /* 当前只支持窗口首页整段拷贝 */
    __builtin_memcpy(reinterpret_cast<void*>(PHYACC_VA(dst_paddr)),
                     reinterpret_cast<const void*>(PHYACC_VA(p->copy_pbase)),
                     n);
}

/* ── pure_mem_t 的 fault 实现（从 ummu_proxy_fetch_page 搬来）──
 *
 * 逐字复刻旧取页语义，只把输出从 paddr 换成 chunk：
 *   · anon：命中即拷 chunk；未命中锁外分配零页、回锁复检、插 tree.pages；
 *   · blob：只算偏移，不分配、不插 chunk；
 *   · 其余：inode（VFS 未落地）/ 无背衬，返回原 KURD reason。
 * 装 PTE / rmap 登记不在这里（C11）。 */
KURD_t pure_mem_fault(content_host_t* h, uint64_t off, chunk* out)
{
    if (h == nullptr || out == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }
    if ((off & 0xFFFull) != 0 || off >= h->window_size) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::PAGE_BAD_OFFSET);
    }

    /* host 是 mem_access_proxy_t 的内嵌成员：用显式非拥有反指反推具体类型。
     * 不用 offsetof：RBTree 带虚函数，mem_access_proxy_t 非 standard-layout。
     * 也不用 RTTI / 虚函数。 */
    mem_access_proxy_t* p = h->proxy;
    if (p == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }

    const uint64_t flags = p->flags;

    /* ── anon：命中即返回，未命中补一页 ── */
    if ((flags & UMMU_PROXY_ANON) != 0) {
        chunk probe{};
        probe.in_window_off = off;

        chunk hit_chunk{};
        bool have_hit = false;
        {
            spinlock_interrupt_about_guard g(p->host.lock);
            chunk* hit = p->tree.pages.find(probe);
            if (hit != nullptr) {
                if (hit->state == UMMU_CHUNK_RESIDENT && hit->real_address != 0) {
                    hit_chunk = *hit;
                    have_hit  = true;
                } else {
                    /* FAULTING / SWAPPED：等待者阻塞与换入均未落地（v0）。 */
                    return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                                      UMMU_ERR::REASONS::PAGE_NOT_BACKED);
                }
            }
        }

        if (have_hit) {
            *out = hit_chunk;
            copy_prefix_bytes(p, off, out->real_address);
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
        bool inserted = false;
        bool resident = false;
        chunk existing{};
        {
            spinlock_interrupt_about_guard g(p->host.lock);
            chunk* hit = p->tree.pages.find(probe);
            if (hit != nullptr) {
                resident = (hit->state == UMMU_CHUNK_RESIDENT &&
                            hit->real_address != 0);
                if (resident) existing = *hit;
            } else {
                /* chunk 带默认成员初始化器 → 值初始化，
                 * 不用 __builtin_memset（规避 -Werror=class-memaccess）。 */
                chunk c{};
                c.in_window_off = off;
                c.real_address  = page;
                c.order         = 0;
                c.state         = UMMU_CHUNK_RESIDENT;
                c.map_count     = 0;
                c.pin_count     = 0;
                inserted = p->tree.pages.insert(c);
            }
        }

        if (resident) {
            /* 输掉竞争：归还自己这页，返回别人已建的页。 */
            (void)FreePagesAllocator::free(page, 4096, /*exact=*/true);
            *out = existing;
            copy_prefix_bytes(p, off, out->real_address);
            return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
        }
        if (!inserted) {
            /* insert 失败 = 等键竞态 / 树节点池空；页必须还回去。 */
            (void)FreePagesAllocator::free(page, 4096, /*exact=*/true);
            return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                              UMMU_ERR::REASONS::PAGE_ALLOC_FAILED);
        }

        obs_anon_alloc(obs_current_process(), 1);
        chunk made{};
        made.in_window_off = off;
        made.real_address  = page;
        made.order         = 0;
        made.state         = UMMU_CHUNK_RESIDENT;
        made.map_count     = 0;
        made.pin_count     = 0;
        *out = made;
        copy_prefix_bytes(p, off, out->real_address);
        return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
    }

    /* ── blob（文件/镜像背衬）：只算偏移，不分配、不插 chunk ── */
    if ((flags & UMMU_PROXY_FILE) != 0 && p->blob_pbase != 0) {
        if (p->blob_pbase > UINT64_MAX - off) {
            return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                              UMMU_ERR::REASONS::PAGE_BAD_OFFSET);
        }
        out->in_window_off = off;
        out->real_address  = p->blob_pbase + off;
        out->state         = UMMU_CHUNK_RESIDENT;
        out->order         = 0;
        copy_prefix_bytes(p, off, out->real_address);
        return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
    }

    /* ── 其余：inode 背衬（VFS 未落地）或完全无背衬 ── */
    if (p->source_inode != nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::PAGE_INODE_UNSUPPORTED);
    }
    return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                      UMMU_ERR::REASONS::PAGE_NOT_BACKED);
}

/* H1 单一后端：evict / sync / truncate 为空桩（无 swap / 无回写）。 */
const content_host_ops g_pure_mem_ops = {
    pure_mem_fault,
    nullptr,
    nullptr,
    nullptr,
};

} // namespace

uint32_t ummu_tree_registry_count()
{
    spinlock_interrupt_about_guard g(g_registry_lock);
    uint32_t n = 0;
    for (content_tree* t = g_trees_head; t != nullptr; t = t->reg_next) ++n;
    return n;
}

/* ════════════════════════════════════════════════════════════════════════
 * H1-c：content_host 版创建 / 释放（装载模型）
 *
 *   image / seed / zero 都从固定槽池取槽（保持池存储，H1-d 才换 kemalloc），
 *   返回 proxy 内嵌的 host（refcount=1 的创建引用）。装载方 bind 成功后再
 *   ummu_host_put 放弃创建引用；归零由池引用计数驱动。
 *
 *   · image：FILE 背衬，blob_pbase = raw_pbase，窗口 [0, bytes)，不建 chunk；
 *   · seed ：ANON，窗口 [0, bytes)，copy_pbase/copy_bytes 描述窗口首页前缀；
 *   · zero ：ANON，窗口 [0, bytes)，页全部懒分配为零。
 * ════════════════════════════════════════════════════════════════════════ */
content_host_t* ummu_host_image_create(phyaddr_t raw_pbase, uint64_t bytes,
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

    /* 未发布前单写者，无需持 host.lock。 */
    p->blob_pbase = raw_pbase;
    p->host.ops   = &g_pure_mem_ops;
    tree_registry_add(&p->tree);

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return &p->host;
}

content_host_t* ummu_host_seed_create(uint64_t bytes, phyaddr_t seed_pbase,
                                      uint64_t seed_bytes, KURD_t& kurd)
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

    mem_access_proxy_t* p = g_pool->alloc(UMMU_PROXY_ANON, bytes, nullptr, 0);
    if (p == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::POOL_EXHAUSTED);
        return nullptr;
    }

    p->copy_pbase = seed_pbase;
    p->copy_bytes = seed_bytes;
    p->host.ops   = &g_pure_mem_ops;
    tree_registry_add(&p->tree);

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return &p->host;
}

content_host_t* ummu_host_zero_create(uint64_t bytes, KURD_t& kurd)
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

    mem_access_proxy_t* p = g_pool->alloc(UMMU_PROXY_ANON, bytes, nullptr, 0);
    if (p == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::POOL_EXHAUSTED);
        return nullptr;
    }

    p->host.ops = &g_pure_mem_ops;
    tree_registry_add(&p->tree);

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return &p->host;
}

KURD_t ummu_host_put(content_host_t* host, KURD_t& kurd)
{
    if (host == nullptr || host->proxy == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!g_pool_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return kurd;
    }

    mem_access_proxy_t* p = host->proxy;
    if (!g_pool->unref(p)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (host->refcount != 0) {
        kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_DESTROY);
        return kurd;
    }
    return ummu_release_proxy_impl(p, kurd);
}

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
        /* 调用方必须先 ummu_unbind_all；否则节点仍挂在 proxy->host.rmap 上，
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

    /* 未发布前单写者，无需持 host.lock。 */
    p->blob_pbase = blob_pbase;
    p->host.ops   = &g_pure_mem_ops;
    tree_registry_add(&p->tree);

    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return p;
}

/* ════════════════════════════════════════════════════════════════════════
 * proxy: anon（匿名页）
 *
 *   FPA exact 分配 npages（user_anonymous）→ PHYACC_VA 清零 → 每页往
 *   proxy.tree.pages 插一条 chunk{off=i*4K, real_address=pbase+i*4K}。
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

    p->host.ops = &g_pure_mem_ops;

    bool inserted = true;
    {
        spinlock_interrupt_about_guard g(p->host.lock);
        for (uint64_t i = 0; i < npages; ++i) {
            /* chunk 带默认成员初始化器，属「非平凡清零」范畴：
             * 用值初始化而非 __builtin_memset，规避 -Werror=class-memaccess。 */
            chunk c{};
            c.in_window_off = i << 12;
            c.real_address  = pbase + (i << 12);
            c.order         = 0;
            c.state         = UMMU_CHUNK_RESIDENT;
            c.map_count     = 0;
            c.pin_count     = 0;
            if (!p->tree.pages.insert(c)) {   /* 等键/池空：回滚 */
                inserted = false;
                break;
            }
        }
        if (!inserted) p->tree.pages.clear();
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
    tree_registry_add(&p->tree);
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

    /* 未发布前单写者，无需持 host.lock；pages 保持空即「全部未背衬」。 */
    p->host.ops = &g_pure_mem_ops;
    tree_registry_add(&p->tree);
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
 *   proxy->host.lock 只用 spinlock_interrupt_about_guard（先关中断再上锁），
 *   因为 pages.insert 会在临界区内 new 红黑树节点（LockDiscipline §3.4.1
 *   受控例外，要求入口 IF=0）。
 *
 *   window_size 在 create 后不再变化，读它不必持锁（只有 pages/rmap 需要）。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_proxy_fetch_page(mem_access_proxy_t* proxy, uint64_t in_window_off,
                             bool write, uint64_t* out_paddr,
                             cache_strategy_t* out_cache)
{
    /* v0 无 COW / 无文件回写：write 暂不参与决策，保留给后续语义。 */
    (void)write;

    if (proxy == nullptr || out_paddr == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }

    /* 兼容包装：取页逻辑已搬进 host.ops->fault（H1-b），这里只做 paddr 提取。 */
    chunk c{};
    KURD_t k = pure_mem_fault(&proxy->host, in_window_off, &c);
    if (error_kurd(k)) return k;

    *out_paddr = c.real_address;
    *out_cache = WB;   /* 默认提示；最终由 interval->prot 决定 */
    return k;
}

/* ════════════════════════════════════════════════════════════════════════
 * bind / unbind / interval split
 *
 *   bind：逐节点 new（kpool 堆，绝不可放进可扩容数组——双侵入链会悬空）；
 *         先按 vbase 升序插入 interval->bindings，再 ref++（池锁），
 *         最后持 proxy.host.lock 把同一节点链进 proxy->host.rmap。失败逆序回滚。
 *
 *   【锁序 / 不嵌套】process_vm_table.lock > mem_access_proxy_t.lock，
 *   池锁（proxy_pool_t::lock_）与 proxy.lock **不嵌套**：本函数对 interval 链
 *   的修改不需要任何 proxy 锁；ref++ 走池锁、出一层作用域后释放，再单独拿
 *   proxy.lock 推 rmap。这样池锁临界区里永不出现 proxy.lock。
 *
 *   unbind：从两条链摘除并 delete 节点，再放弃绑定引用（ref--）；归零则
 *   走 ummu_release_proxy_impl 释放物理页 + 池槽。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_bind(ummu_interval_t* iv, content_host_t* host,
                 uint64_t vbase, uint64_t bytes, uint64_t host_off,
                 KURD_t& kurd)
{
    if (iv == nullptr || host == nullptr || bytes == 0) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    /* I2：binding ⊆ interval。 */
    if (vbase < iv->vbase || vbase >= iv->vend ||
        bytes > iv->vend - vbase) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }
    /* vbase + bytes 不得回绕。 */
    if (vbase > UINT64_MAX - bytes) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }
    /* I3：binding ⊆ host 窗口（host_off + bytes ≤ window_size，含溢出保护）。 */
    if (host_off > host->window_size ||
        bytes > host->window_size - host_off) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }
    if (!g_pool_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::NOT_INITIALISED);
        return kurd;
    }
    mem_access_proxy_t* proxy = host->proxy;
    if (proxy == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    proxy_node_t* node = new proxy_node_t{};
    if (node == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::NO_MEMORY);
        return kurd;
    }
    node->vbase          = vbase;
    node->bytes          = bytes;
    node->proxy_off      = host_off;
    node->host           = host;
    node->owner_interval = iv;

    /* interval->bindings 无自锁：调用方（process_vm_table 写锁）保证串行。 */
    if (!iv->bindings.insert_sorted<proxy_node_vbase_cmp>(*node)) {
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND,
                          UMMU_ERR::REASONS::DUPLICATE_VBASE);
        return kurd;
    }

    /* 绑定引用 +1（池锁；与 proxy.lock 不嵌套）。 */
    if (!g_pool->ref(proxy)) {
        (void)iv->bindings.erase(*node);
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    bool linked = false;
    {
        spinlock_interrupt_about_guard g(host->lock);
        linked = host->rmap.push_back(*node);
    }
    if (!linked) {
        (void)iv->bindings.erase(*node);
        (void)g_pool->unref(proxy);      /* 回滚绑定引用 */
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::BIND);
    return kurd;
}

KURD_t ummu_unbind_node(proxy_node_t* node, KURD_t& kurd)
{
    if (node == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    ummu_interval_t* iv = node->owner_interval;
    content_host_t* h = node->host;

    /* 顺序：interval 链 → host rmap → delete node → ref--。
     * 节点 delete 前两条链都必须摘掉，否则反查链悬空。 */
    if (iv != nullptr) {
        (void)iv->bindings.erase(*node);
    }
    if (h != nullptr) {
        spinlock_interrupt_about_guard g(h->lock);
        (void)h->rmap.erase(*node);
    }
    delete node;

    mem_access_proxy_t* p = (h != nullptr) ? h->proxy : nullptr;
    if (p == nullptr) {
        kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
        return kurd;
    }

    /* 放弃一个绑定引用。池锁内只做计数，释放物理页在锁外（下面 impl 自己
     * 按既有 destroy 风格在 proxy.lock 内做）。 */
    if (!g_pool->unref(p)) {
        /* 未持有的引用：refcount==0 还来 unbind，属内部账目错。
         * KURD 细分（PROXY_REF_UNDERFLOW）待设计方编排，这里先复用现有 reason。 */
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    /* 单用户线程 0.0.x：这里读 refcount 与上面的 unref 之间无并发写者；
     * 0.3 多线程共享 AS 时需把「归零判定」并入池锁原子操作（见草案 §9/§13）。 */
    if (p->host.refcount != 0) {
        kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
        return kurd;
    }
    return ummu_release_proxy_impl(p, kurd);
}

KURD_t ummu_unbind_all(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    /* 边摘边取：front() 每次给出当前链首，unbind_node 会把节点摘掉并 delete。 */
    while (proxy_node_t* node = iv->bindings.front()) {
        KURD_t sub = ummu_unbind_node(node, kurd);
        if (kurd_failed(sub)) return sub;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
    return kurd;
}

/* ── interval 切分（单切点）──
 *
 * 前置：调用方持 process_vm_table 写锁；X 页对齐且 iv.vbase < X < iv.vend。
 * 右半继承 prot / fault / owner_slot；binding 按 §4.3 规则重新归属：
 *   · vbase >= X         ：整个节点搬到右半（不增引用）；
 *   · vbase < X < vbase+bytes：左原地缩短，右新建节点（proxy_off 平移，
 *                              绑定引用 +1）。
 * 失败时把已做的搬移/切分逆序回滚，interval 树与两条链保持原状。
 */
ummu_interval_t* ummu_interval_split(ummu_interval_t* iv, uint64_t X,
                                     KURD_t& kurd)
{
    if (iv == nullptr || (X & 0xFFFull) != 0 ||
        X <= iv->vbase || X >= iv->vend) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return nullptr;
    }

    const uint64_t right_pages = (iv->vend - X) >> 12;
    KURD_t ck{};
    ummu_interval_t* right = ummu_interval_create(X, right_pages, iv->prot, ck);
    if (right == nullptr) {
        kurd = ck;
        return nullptr;
    }
    right->fault       = iv->fault;
    right->owner_slot  = iv->owner_slot;

    const uint64_t orig_vend = iv->vend;
    /* 先缩短左半：树里 iv 的 [vbase, vend) 若仍覆盖 X，插入右半会被判重叠。 */
    iv->vend = X;

    bool right_inserted = false;
    if (iv->owner_slot != nullptr) {
        right_inserted = iv->owner_slot->insert_interval(*right);
        if (!right_inserted) {
            iv->vend = orig_vend;
            (void)ummu_interval_destroy(right, ck);
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::OUT_OF_RANGE);
            return nullptr;
        }
    }

    /* 逆序回滚：把右半已有的节点搬回左半，恢复 vend，出树，销毁右半。
     * 跨切点节点会在使用前先自行撤销，因此这里看到的都是「整体搬移」节点。 */
    auto rollback = [&]() {
        while (!right->bindings.empty()) {
            proxy_node_t* n = right->bindings.front();
            (void)right->bindings.erase(*n);
            n->owner_interval = iv;
            (void)iv->bindings.insert_sorted<proxy_node_vbase_cmp>(*n);
        }
        iv->vend = orig_vend;
        if (right_inserted) {
            (void)iv->owner_slot->erase_interval(*right);
        }
        KURD_t dk{};
        (void)ummu_interval_destroy(right, dk);
    };

    /* 1) vbase >= X 的 binding 整体搬到右半。bindings 升序，这些都在尾部。 */
    while (!iv->bindings.empty()) {
        proxy_node_t* b = iv->bindings.back();
        if (b->vbase < X) break;
        (void)iv->bindings.erase(*b);
        b->owner_interval = right;
        if (!right->bindings.insert_sorted<proxy_node_vbase_cmp>(*b)) {
            /* 键唯一且节点已摘链，理论不可达；兜底放回后整体回滚。 */
            b->owner_interval = iv;
            (void)iv->bindings.insert_sorted<proxy_node_vbase_cmp>(*b);
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::DUPLICATE_VBASE);
            return nullptr;
        }
    }

    /* 2) 跨 X 的 binding：[V, V+B) → 左 [V, X) 原地缩短 + 右 [X, V+B) 新建。 */
    proxy_node_t* cross = iv->bindings.empty() ? nullptr : iv->bindings.back();
    if (cross != nullptr && cross->vbase < X &&
        cross->vbase + cross->bytes > X) {
        const uint64_t left_bytes = X - cross->vbase;
        proxy_node_t* rn = new proxy_node_t{};
        if (rn == nullptr) {
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::NO_MEMORY);
            return nullptr;
        }
        rn->vbase          = X;
        rn->bytes          = cross->vbase + cross->bytes - X;
        rn->proxy_off      = cross->proxy_off + left_bytes;
        rn->host           = cross->host;
        rn->owner_interval = right;

        /* 先链 interval（右半），再 ref++（池锁），再 host.lock 推 rmap；
         * 与 ummu_bind 同序，失败逆序回滚。 */
        if (!g_pool->ref(cross->host->proxy)) {
            delete rn;
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::POOL_EXHAUSTED);
            return nullptr;
        }
        cross->bytes = left_bytes;

        if (!right->bindings.insert_sorted<proxy_node_vbase_cmp>(*rn)) {
            cross->bytes += rn->bytes;
            (void)g_pool->unref(cross->host->proxy);
            delete rn;
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::DUPLICATE_VBASE);
            return nullptr;
        }

        bool linked = false;
        {
            spinlock_interrupt_about_guard g(cross->host->lock);
            linked = cross->host->rmap.push_back(*rn);
        }
        if (!linked) {
            (void)right->bindings.erase(*rn);
            cross->bytes += rn->bytes;
            (void)g_pool->unref(cross->host->proxy);
            delete rn;
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::INVALID_PARAM);
            return nullptr;
        }
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::INTERVAL_CREATE);
    return right;
}

KURD_t ummu_interval_teardown(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    /* 只 unbind：每个绑定 ref--，最后一个引用归零的 proxy 由 unbind 内部释放。
     * 不再按 interval 收集 proxy 去 destroy（草案 §10）。 */
    KURD_t sub = ummu_unbind_all(iv, kurd);
    if (kurd_failed(sub)) return sub;

    return ummu_interval_destroy(iv, kurd);
}

/* ════════════════════════════════════════════════════════════════════════
 * ummu_interval_teardown_sweep — 解绑 + 对存活共享 proxy 清扫空洞
 *
 * 部分 munmap / brk 收缩删的是 proxy 的一个子窗口，proxy 常被别的 interval
 * （同一进程的左右残段，或跨进程）继续绑定。unbind 后这些 proxy 仍活着，
 * 而 PTE 已由调用方撤掉；此时必须立即 sweep，把落在空洞里的 chunk 释放
 * （草案 §7.5：孤儿在产生它的那次操作内回收，永不进 swap）。
 *
 * 存活判定的关键：unbind_all 可能把某个 proxy 的 refcount 打到 0 并当场
 * 释放（pages 清空、槽归还）。释放后再 sweep 就是 use-after-free。所以
 * 先做「本 interval 内每个 proxy 的绑定节点数」快照；refcount 严格大于该
 * 数目的 proxy，解绑后必然还剩外部引用，才进入 sweep 名单。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_interval_teardown_sweep(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    /* 0.0.2 单 interval 的绑定数很小（PT_LOAD ≤ 3、mmap 1、heap 1~2）；
     * 固定数组避免锁内堆分配。溢出只影响「孤儿回收及时性」，不影响正确性：
     * 溢出的 proxy 不 sweep，等它最后一个绑定者 teardown 时再回收。 */
    constexpr uint32_t kMaxProxies = 32;
    content_host_t* survivors[kMaxProxies];
    uint32_t bind_counts[kMaxProxies];
    uint32_t n = 0;

    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        content_host_t* h = it->host;
        if (h == nullptr) continue;
        uint32_t k = 0;
        while (k < n && survivors[k] != h) ++k;
        if (k < n) {
            ++bind_counts[k];
        } else if (n < kMaxProxies) {
            survivors[n]   = h;
            bind_counts[n] = 1;
            ++n;
        }
    }

    /* 在 unbind 之前定下存活名单（此时本 interval 的节点还没扣减 refcount）。 */
    bool alive[kMaxProxies];
    for (uint32_t i = 0; i < n; ++i) {
        alive[i] = (survivors[i]->refcount > bind_counts[i]);
    }

    KURD_t sub = ummu_unbind_all(iv, kurd);
    if (kurd_failed(sub)) return sub;

    for (uint32_t i = 0; i < n; ++i) {
        if (alive[i]) ummu_proxy_sweep_holes(survivors[i]);
    }

    return ummu_interval_destroy(iv, kurd);
}

/* ════════════════════════════════════════════════════════════════════════
 * proxy 引用：put / destroy / 空洞清扫
 * ════════════════════════════════════════════════════════════════════════ */

/* 放弃一个非绑定引用（创建 / 快照）；归零才释放。
 * 旧名 ummu_proxy_destroy 保留为别名：语义从「强制销毁」收窄为「放弃一个
 * 创建引用」，与草案 §11 一致。 */
KURD_t ummu_proxy_put(mem_access_proxy_t* proxy, KURD_t& kurd)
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
    if (!g_pool->unref(proxy)) {
        /* refcount==0 还来 put：账目错。细分 reason 待设计方编排。 */
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (proxy->host.refcount != 0) {
        kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_DESTROY);
        return kurd;
    }
    return ummu_release_proxy_impl(proxy, kurd);
}

KURD_t ummu_proxy_destroy(mem_access_proxy_t* proxy, KURD_t& kurd)
{
    return ummu_proxy_put(proxy, kurd);
}

/* ── 空洞清扫（草案 §7.4）──
 *
 * C = ∪ [n.proxy_off, n.proxy_off+n.bytes)，H = [0,window_size) \ C。
 * 收集落在 H 里的 chunk，从 pages 擦除：anon 释放物理页，file 只丢记录。
 *
 * 复杂度：每批扫一遍 pages × 每条 rmap（O(|pages|·|rmap|)）后擦除至多
 * kBatch 个，直到没有新的孤儿；页数很小，接受这种简单实现（RBTree 不能
 * 边遍历边 erase，所以必须先收集副本、再按 key 擦除）。
 */
void ummu_proxy_sweep_holes(content_host_t* host)
{
    if (host == nullptr || host->proxy == nullptr) return;

    mem_access_proxy_t* p = host->proxy;
    const bool is_anon = (p->flags & UMMU_PROXY_ANON) != 0;
    constexpr uint32_t kBatch = 32;

    for (;;) {
        chunk victims[kBatch];
        uint32_t n = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            for (auto it = host->tree->pages.begin();
                 it != host->tree->pages.end() && n < kBatch; ++it) {
                const chunk& c = *it;
                if (proxy_rmap_covers(host, c.in_window_off)) continue;
                victims[n++] = c;
            }
            if (n == 0) break;

            /* 收集完再擦：erase 会让当前迭代器失效。 */
            for (uint32_t i = 0; i < n; ++i) {
                chunk key{};
                key.in_window_off = victims[i].in_window_off;
                (void)host->tree->pages.erase(key);
            }
        }

        uint64_t freed = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (!is_anon) continue;   /* 文件 chunk：只丢记录，背衬不动 */
            if (victims[i].state == UMMU_CHUNK_RESIDENT &&
                victims[i].real_address != 0) {
                (void)FreePagesAllocator::free(victims[i].real_address, 4096,
                                               /*exact=*/true);
                ++freed;
            }
        }
        obs_anon_free(obs_current_process(), freed);
    }
}
