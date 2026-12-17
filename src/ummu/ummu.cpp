/* ════════════════════════════════════════════════════════════════════════
 * ummu/ummu.cpp — UMMU 元数据层的可链接实体（WP1）
 *
 * 定位：本文件只做「元数据建立/销毁」——VMA(interval) / 映射对象(proxy) /
 *       绑定(binding_t)。页表 PTE 的物理写入仍归 AddressSpace；这里不碰
 *       第二套页表。
 *
 * 构造纪律（宪法 §3.4 / §3.4.1）：
 *   · proxy 走 `new pure_mem_t{}`（全局 operator new = kemalloc），真构造；
 *     refcount 归零后 `delete` 归还。
 *   · interval / binding_t 都是非平凡或含侵入节点的类型，一律用
 *     `new T{}`（真构造），绝不用 ksetmem/memset 覆盖构造结果。
 *   · 结构体式 POD（chunk）清零用 __builtin_memset。
 *   · host 内联树的 pages / proxy->host.rmap 的节点分配/删除必须在 proxy->host.lock 的
 *     IF=0 临界区内完成，取锁一律 spinlock_interrupt_about_guard
 *     （LockDiscipline §3.4.1 受控例外）。
 *
 * 所有权 / 释放规则（详见每个函数头注释与交付报告）：
 *   · interval      —— 堆对象，ummu_interval_create 产、ummu_interval_destroy 消；
 *                      销毁前必须 bindings 为空（先 ummu_unbind_all）。
 *   · proxy         —— 堆对象（kemalloc），ummu_host_*_create 产（refcount=1，
 *                      创建方持有）、ummu_host_put 放弃一个非绑定引用；
 *                      归零才 pages 释放 + delete。绑定引用由 ummu_bind /
 *                      ummu_unbind_node 维护。
 *   · anon proxy    —— pure_mem_t（纯匿名宿主），拥有 FPA exact 物理页；
 *                     释放路径逐页 exact free。
 *   · binding_t  —— ummu_bind 逐个 new；ummu_unbind_node / unbind_all 从两条链
 *                      摘除后 delete，绑定引用 --。
 *   · 物理页        —— 只有 anon host 拥有；文件背衬归 Inode / private_file_t。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/ummu.h"
#include "ummu/ensure.h"

#include <stdint.h>

#include "memory/FreePagesAllocator.h"
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"

#include "Scheduler/process.h"   /* ummu_ensure_page：process / vm / as */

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
        constexpr uint8_t FETCH_PAGE       = 7;   /* pure_mem_fault */
        constexpr uint8_t FAULT_EFAULT     = 8;   /* 补页几何/order 异常（与 #PF 默认 handler 同码） */
        constexpr uint8_t HOST_GET         = 9;   /* 跨锁临时 pin 一个 content_host */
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

/* ── UMMU 初始化状态：POD 标志，不分配任何池 ── */
bool g_ummu_ready = false;

inline bool kurd_failed(const KURD_t& k) { return error_kurd(k); }

/* 前向声明：定义在本匿名命名空间靠后（registry helper 段）。 */
bool tree_registry_add(content_tree* t);
void tree_registry_remove(content_tree* t);
bool tree_registry_ready();

/* ── H1-d / H1-e：host 分配 / 挂链 / 引用计数 ──
 *
 * host_alloc_raw：`new pure_mem_t{}` 真构造（全局 operator new = kemalloc）。
 *   tree 是 pure_mem_t 的内联成员，随对象一起构造；这里只接好 tree->host
 *   反指、refcount 置 1（创建引用），**不挂链**——此时 flags / window_size /
 *   ops 还没填，提前 publish 会让 kswapd 看到半初始化宿主。
 * host_publish：字段全部填完后，把内联树挂进分桶存活链（创建路径最后一跳）。
 * host_ref / host_unref：只取 h->lock 一把锁，不做任何树 / 链操作；
 *   调用方不得已持同一把锁（避免递归加锁）。
 */
pure_mem_t* host_alloc_raw()
{
    if (!tree_registry_ready()) return nullptr;

    pure_mem_t* p = new pure_mem_t{};
    if (p == nullptr) return nullptr;
    p->host.refcount = 1;
    p->tree.host     = &p->host;   /* 非拥有反指；kswapd 据此取 ops */
    return p;
}

bool host_publish(pure_mem_t* p)
{
    if (p == nullptr) return false;
    return tree_registry_add(&p->tree);
}

bool host_ref(content_host_t* h)
{
    spinlock_interrupt_about_guard g(h->lock);
    if (h->refcount == UINT64_MAX) return false;
    /* S4 refcount 0↔回升窗口：ANON/PRIVATE 宿主 refcount==0 表示已进入
     * release 尾声，禁止重新借尸还魂；INODE/BLOCK 宿主 0 是正常活态（由
     * VFS i_count/i_nlink 决定生命周期，bdev 共享 inode 同样由表持引用），
     * 允许 MAP_SHARED binding / 快照 0→1（0.2.2.5 S5 真实盘 mmap 验收发现：
     * 原实现只放 INODE，bdev host 首次 ummu_bind 被拒 → mmap ENOMEM）。 */
    if (h->refcount == 0 && h->klass != CONTENT_INODE &&
        h->klass != CONTENT_BLOCK) return false;
    ++h->refcount;
    return true;
}

/* 原子 unref + 归零判定；调用方据此在锁外调用 ops->release。 */
bool host_unref_became_zero(content_host_t* h, bool* underflow)
{
    spinlock_interrupt_about_guard g(h->lock);
    if (h->refcount == 0) {
        if (underflow != nullptr) *underflow = true;
        return false;
    }
    --h->refcount;
    return h->refcount == 0;
}

bool host_unref(content_host_t* h)
{
    bool underflow = false;
    (void)host_unref_became_zero(h, &underflow);
    return !underflow;
}

/* 回收一个已从页索引摘下的 chunk：可选释放 anon 物理页，然后 delete 记录。
 * 返回释放的物理页数（0 或 1），供 obs 账本累加。
 * H1.5-c2 起「chunk 记录回收」统一走本函数；H1.5-d 换 XArray 后再为树节点
 * 引入 retire_node。 */
uint64_t retire_chunk(chunk* c, bool free_physical)
{
    if (c == nullptr) return 0;
    uint64_t freed = 0;
    /* BORROWED 不拥有物理帧：绝不把 real_address（源 chunk*）当 paddr free。
     * 源借用引用（borrow_count--）由调用方/宿主回调按协议归还。 */
    if (free_physical && c->state() == ummu::chunk_state::resident &&
        c->real_address != 0) {
        const uint64_t bytes = 4096ull << c->order();
        (void)FreePagesAllocator::free(c->real_address, bytes, /*exact=*/true);
        freed = 1ull << c->order();
    }
    delete c;
    return freed;
}

/* ── pure_mem_t 的释放钩子（host.ops->release；调用前 refcount 必须已是 0）──
 *
 * 顺序（草案 §10 / uelf_three_host_lazy_load_draft §5.5）：逐 chunk 回收 →
 * 删 chunk 记录 → pages.clear() → 出注册表 → delete（归还 kemalloc）。
 * H-5 起 pure_mem_t 是纯匿名宿主：所有 resident chunk 都是自有的 FPA 帧。
 * rmap 必须已空（refcount==0 正常意味着没有 binding；这里仍显式复核，
 * 不静默吞掉悬空反查链）。
 * 页释放沿用既有 destroy 风格：在 proxy->host.lock 的 IF=0 临界区内做
 * （LockDiscipline §3.4.1 受控例外；FreePagesAllocator 不睡眠）。
 * 本回调由 ummu_host_put / ummu_unbind_node 在 host.lock 释放后、锁外调用，
 * 回调内部不得反向重入 host.lock（本函数只在自己的判定临界区取一次锁）。
 */
void pure_mem_release(content_host_t* h)
{
    if (h == nullptr) return;
    pure_mem_t* proxy = host_as_pure_mem(h);

    uint64_t freed_pages = 0;
    content_tree& tree = proxy->tree;

    {
        spinlock_interrupt_about_guard g(proxy->host.lock);
        /* 契约防御：归零后调用才允许释放；refcount/rmap 非空属调用方违约，
         * 不 delete 对象（与旧 impl 返回错误、保留现场的口径一致）。 */
        if (proxy->host.refcount != 0 || !proxy->host.rmap.empty()) return;

        /* H1.5-c1：chunk 独立分配，page_index 只存 chunk*。
         * H1.5-c2：release 统一走 retire_chunk（释放物理页 + delete）。
         * H1.5-c3：xarray walk 推进 slot 下标，delete chunk 后不解引用旧指针。 */
        tree.pages.for_each([&](uint64_t off, chunk& c) {
            (void)off;
            freed_pages += retire_chunk(&c, /*free_physical=*/true);
            return true;
        });
        /* 页索引无析构：节点必须显式释放（IF=0 内 delete，受控例外）。 */
        tree.pages.clear();
    }

    /* 出注册表必须在 delete 之前；此处已放掉 host.lock，与桶锁不嵌套。
     * tree 是 proxy 的内联成员，随 proxy 一起析构，不再单独归还。 */
    tree_registry_remove(&proxy->tree);

    /* 观测回扣：teardown 在会话 kthread 里跑（取不到用户 process）→ 不回扣，
     * 正好符合「reap 打印在 release 之前」的口径。 */
    obs_anon_free(obs_current_process(), freed_pages);

    delete proxy;
}

/* pure_mem_t 的窗口范围校验：溢出安全地判断 [off, off+len) ⊆ [0, window_size]。 */
bool pure_mem_range_ok(content_host_t* h, uint64_t off, uint64_t len)
{
    if (h == nullptr) return false;
    return off <= h->window_size && len <= h->window_size - off;
}

/* rmap 窗口 [off, off+bytes) 是否覆盖 chunk 偏移。调用方持 host.lock。 */
bool proxy_rmap_covers(content_host_t* host, uint64_t off)
{
    for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
        const binding_t& n = *it;
        if (off < n.host_off) continue;
        if (off - n.host_off < n.bytes) return true;
    }
    return false;
}

/* ── 全局 content_tree 存活链注册表：分桶（H1-b → 2026-12-13 分桶）──
 *
 * 单条 g_trees_head 链在活树多时让 kswapd 遍历退化为单链扫描，插入/摘除也
 * 全部串行在同一把锁上。这里按 boot.cfg `ummu.tree.shards` **提前分桶**
 * （缺省 64，按 2 的幂取整，1..4096）：
 *
 *   · 桶数组与每桶锁在 kernel_start 单线程 `new[]` 出来；.bss 只存发布指针 /
 *     分片数 / 掩码 / PRNG 状态——桶数由旋钮运行时决定，静态数组表达不了。
 *   · 每桶独立 `spintrylock_cpp_t`：插入时随机选桶并 try_lock，撞上忙桶就
 *     **退让**到下一个桶（有限次），全忙时回起始桶阻塞等待，不在忙锁上干耗。
 *   · 删除按 `content_tree::reg_bucket` 精确定位，不再线性扫全表。
 *
 * 锁序：每桶锁都是**叶锁**，与 host.lock **不嵌套**；add/remove 只做链操作。
 * 初始化锁 `g_registry_init_lock` 只在首次建立桶数组时使用，内部再调
 * kemalloc（init lock > kemalloc bin/extent，唯一方向）。
 *
 * H1 暂无遍历者；ummu_tree_registry_count() 供自检 / 将来 kswapd。
 * kswapd 遍历应逐桶持锁取快照，不要把全部桶锁一起拿。 */

namespace {

constexpr uint32_t kTreeRegistryDefaultShards = 64;
constexpr uint32_t kTreeRegistryMaxShards     = 4096;
constexpr uint32_t kTreeRegistryRetreatTries  = 4;

struct tree_registry_bucket {
    content_tree*     head = nullptr;
    spintrylock_cpp_t lock;
};

/* .bss：桶数组本体在 kernel_start 才 new 出来，这里只存发布指针与配置。 */
tree_registry_bucket* g_tree_registry        = nullptr;
uint32_t              g_tree_registry_shards = 0;
uint32_t              g_tree_registry_mask   = 0;
uint64_t              g_tree_registry_rng    = 0;
spinlock_cpp_t        g_registry_init_lock;

uint32_t tree_registry_round_pow2(uint32_t n)
{
    if (n <= 1) return 1;
    n |= n >> 1;  n |= n >> 2;  n |= n >> 4;
    n |= n >> 8;  n |= n >> 16;
    return n + 1;   /* n < 2^32，不会回绕 */
}

uint64_t tree_registry_seed()
{
    uint32_t lo = 0, hi = 0;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

/* splitmix64：fetch_add 返回旧状态，每个调用者拿到不同序列；再和对象地址
 * 混一次，抵消 kemalloc 地址复用时“总落在同一个桶”的倾向。 */
uint64_t tree_registry_rand(content_tree* t)
{
    uint64_t s = __atomic_fetch_add(&g_tree_registry_rng,
                                    0x9E3779B97F4A7C15ull, __ATOMIC_RELAXED);
    s = (s ^ (s >> 30)) * 0xBF58476D1CE4E5B9ull;
    s = (s ^ (s >> 27)) * 0x94D049BB133111EBull;
    s ^= s >> 31;
    s ^= reinterpret_cast<uint64_t>(t) * 0x9E3779B97F4A7C15ull;
    return s;
}

void tree_registry_link_locked(tree_registry_bucket& b, content_tree* t)
{
    t->reg_next = b.head;
    b.head      = t;
}

} // namespace

bool tree_registry_add(content_tree* t)
{
    if (t == nullptr) return false;
    tree_registry_bucket* arr =
        __atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE);
    if (arr == nullptr) return false;

    const uint32_t mask  = g_tree_registry_mask;
    const uint32_t start = static_cast<uint32_t>(tree_registry_rand(t)) & mask;

    /* 随机起点 + try_lock：撞上忙桶就退让到下一个桶（不排队等它）。
     * 有限次都忙说明并发/桶数不匹配，再回起始桶阻塞等待，保证前进。 */
    for (uint32_t i = 0; i < kTreeRegistryRetreatTries; ++i) {
        const uint32_t b = (start + i) & mask;
        spintrylock_try_interrupt_about_guard g(&arr[b].lock);
        if (!g.is_locked()) continue;   /* 退让：这一轮不占，试下一个桶 */
        tree_registry_link_locked(arr[b], t);
        t->reg_bucket = b;
        return true;
    }

    spintrylock_spin_interrupt_about_guard g(arr[start].lock);
    tree_registry_link_locked(arr[start], t);
    t->reg_bucket = start;
    return true;
}

void tree_registry_remove(content_tree* t)
{
    if (t == nullptr) return;
    tree_registry_bucket* arr =
        __atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE);
    if (arr == nullptr) return;

    const uint32_t mask = g_tree_registry_mask;
    const uint32_t b    = t->reg_bucket & mask;
    spintrylock_spin_interrupt_about_guard g(arr[b].lock);

    content_tree** pp = &arr[b].head;
    while (*pp != nullptr) {
        if (*pp == t) {
            *pp = t->reg_next;
            t->reg_next = nullptr;
            return;
        }
        pp = &(*pp)->reg_next;
    }
}

/* ── 存活链分桶注册表：就绪兜底 ──
 *
 * 正常路径由 kernel_start 按 boot.cfg `ummu.tree.shards` 建好；这里只给
 * 单线程 boot / 宿主单测兜底：未初始化时按缺省 64 分片补建一次。
 * 不在这里分配树——树是各宿主自己的内联成员。 */
bool tree_registry_ready()
{
    if (__atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE) != nullptr)
        return true;
    KURD_t k{};
    (void)ummu_tree_registry_init(kTreeRegistryDefaultShards, k);
    return __atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE) != nullptr;
}

/* anon 预取 order 上限：默认 3（32 KiB，content_tree_draft §3.2 的目标粒度）。
 * 测试钩子 ummu_anon_max_order_set(0) 可退回逐页分配，用来做 #PF 次数的 A/B 对照。 */
uint8_t g_anon_max_order = 3;

/* ── pure_mem_t 的 chunk_load_or_found（纯匿名懒分配，§5.2）──
 *
 *   · 命中 RESIDENT：pin++ 返回；
 *   · 未命中：按 order 3→0 试探分配连续帧（默认 3 = 32 KiB），清零后建
 *     chunk（order 可大于 0）；
 *   · 非驻留（FAULTING/SWAPPED）：等待/换入未落地（H-6），返回
 *     PAGE_NOT_BACKED；
 *   · 不做任何文件背衬/拷贝——H1 image/seed 过渡路径已删除。
 * 装 PTE / rmap 登记不在这里（C11）。
 *
 * 返回值契约（host.h）：成功返回已 pin 的 chunk，失败返回 nullptr 并写
 * *out_kurd；两条路径都必须写 KURD，成功也写（KURD_t() 的 result==SUCCESS，
 * 留默认值会让失败看起来像成功）。 */
chunk* pure_mem_chunk_load_or_found(content_host_t* h, uint64_t off,
                                    KURD_t* out_kurd)
{
    if (out_kurd == nullptr) return nullptr;
    if (h == nullptr || h->klass != CONTENT_ANON) {
        *out_kurd = ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                               UMMU_ERR::REASONS::INVALID_PARAM);
        return nullptr;
    }
    *out_kurd = ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                           UMMU_ERR::REASONS::INVALID_PARAM);
    if ((off & 0xFFFull) != 0 || off >= h->window_size) {
        *out_kurd = ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                               UMMU_ERR::REASONS::PAGE_BAD_OFFSET);
        return nullptr;
    }

    /* host 是 pure_mem_t 的首成员（偏移 0）：直接回投，不再有 proxy 反指。 */
    pure_mem_t* p = host_as_pure_mem(h);

    chunk* hit_chunk = nullptr;
    bool saw_nonresident = false;
    {
        spinlock_interrupt_about_guard g(p->host.lock);
        chunk* hit = p->tree.pages.find(off);
        if (hit != nullptr) {
            if (hit->state() == ummu::chunk_state::resident && hit->real_address != 0) {
                ++hit->pin_count;       /* 交出引用：调用方负责 put */
                hit_chunk = hit;
            } else {
                /* FAULTING / SWAPPED：等待者阻塞与换入均未落地（H-6）。 */
                saw_nonresident = true;
            }
        }
    }
    if (hit_chunk != nullptr) {
        *out_kurd = ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
        return hit_chunk;
    }
    if (saw_nonresident) {
        *out_kurd = ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                               UMMU_ERR::REASONS::PAGE_NOT_BACKED);
        return nullptr;
    }

    /* 慢路径：order 从大到小试探（默认 3 = 32 KiB）。
     * 降级条件（任一不满足就降一档）：
     *   · 窗口右界：base + 2^(12+order) 越出 host 窗口（尾部余量不足）；
     *   · 邻块：页索引里 [base, base+bytes) 已有 chunk —— 相邻 chunk
     *     禁止交集，XArray 的多 index entry 也不接受重叠；
     *   · 物理：FPA exact 拿不到 2^order 连续页（碎片）。
     * base 取 off 按 bytes 对齐下取整，所以 chunk 一定覆盖 off；一次
     * #PF 把整块映射进去，块内后续页不再缺页。 */
    const uint8_t max_order = g_anon_max_order;
    /* 窗口上界按页取整：binding.bytes 可能是页内尾巴（小 BSS / PT_LOAD 末段），
     * 不能因此拒绝整页映射。 */
    const uint64_t win_pages_end =
        (h->window_size + 0xFFFull) & ~0xFFFull;
    for (int o = static_cast<int>(max_order); o >= 0; --o) {
        const uint64_t bytes = 4096ull << o;
        const uint64_t base  = off & ~(bytes - 1);
        if (base >= win_pages_end || bytes > win_pages_end - base) {
            continue;   /* 尾部余量不足 */
        }
        {
            spinlock_interrupt_about_guard g(p->host.lock);
            if (p->tree.pages.has_conflict(base, static_cast<unsigned>(o))) {
                continue;   /* 邻块已占 */
            }
        }

        KURD_t alloc_kurd{};
        const phyaddr_t page = FreePagesAllocator::alloc(
            bytes, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, alloc_kurd);
        if (page == 0 || page == FreePagesAllocator::INVALID_ALLOC_BASE ||
            kurd_failed(alloc_kurd)) {
            continue;   /* 物理不连续 / 碎片：降一档 */
        }
        /* 原始页区 = 字节区，允许 __builtin_memset（§3.4.1 条件 2）。 */
        __builtin_memset(reinterpret_cast<void*>(PHYACC_VA(page)), 0, bytes);

        /* 回锁复检：可能已有并发 fault 把 off 覆盖了。 */
        bool inserted = false;
        bool race_nonresident = false;
        chunk* winner = nullptr;
        {
            spinlock_interrupt_about_guard g(p->host.lock);
            chunk* hit = p->tree.pages.find(off);
            if (hit != nullptr) {
                if (hit->state() == ummu::chunk_state::resident &&
                    hit->real_address != 0) {
                    ++hit->pin_count;
                    winner = hit;
                } else {
                    race_nonresident = true;
                }
            } else {
                /* chunk 记录独立分配；POD 值初始化即真构造。 */
                chunk* c = new chunk{};
                c->real_address  = page;
                c->set_order(static_cast<uint8_t>(o));
                c->set_state(ummu::chunk_state::resident);
                inserted = p->tree.pages.insert(base, c);
                if (inserted) {
                    c->pin_count = 1;   /* 交出引用：调用方负责 put */
                    winner = c;
                } else {
                    /* 竞争窗口里冒出相交邻块：记录删掉，物理页由下面还。 */
                    (void)retire_chunk(c, /*free_physical=*/false);
                }
            }
        }

        if (winner == nullptr) {
            (void)FreePagesAllocator::free(page, bytes, /*exact=*/true);
            if (race_nonresident) {
                *out_kurd = ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                                       UMMU_ERR::REASONS::PAGE_NOT_BACKED);
                return nullptr;
            }
            continue;   /* 出现相交邻块 → 降一档重试 */
        }
        if (!inserted) {
            /* 输掉竞争：归还自己这块，返回别人已覆盖 off 的 chunk（已 pin）。 */
            (void)FreePagesAllocator::free(page, bytes, /*exact=*/true);
        } else {
            obs_anon_alloc(obs_current_process(), 1ull << o);
        }
        *out_kurd = ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
        return winner;
    }

    *out_kurd = ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                           UMMU_ERR::REASONS::PAGE_ALLOC_FAILED);
    return nullptr;
}

/* pure_mem_t 的 ops：get-or-fill + pin / 归零释放 / 窗口范围校验
 * （换出/回写/截断未落地，不保留空桩）。 */
const content_host_ops g_pure_mem_ops = {
    .chunk_load_or_found = pure_mem_chunk_load_or_found,
    .release             = pure_mem_release,
    .range_ok            = pure_mem_range_ok,
    .range_page_ok       = nullptr,   /* D1/R-01：匿名宿主只按 window_size */
};

} // namespace

/* ── 测试钩子：anon 预取 order 上限（默认 3 = 32 KiB）──
 * 只给 A/B 测试用；生产路径不调用。order=0 即旧的逐页行为。 */
void ummu_anon_max_order_set(uint8_t order)
{
    if (order > 18) order = 18;
    __atomic_store_n(&g_anon_max_order, order, __ATOMIC_RELEASE);
}

uint8_t ummu_anon_max_order_get()
{
    return __atomic_load_n(&g_anon_max_order, __ATOMIC_ACQUIRE);
}

/* ── 存活链分桶注册表初始化（kernel_start 单线程调用；幂等）──
 *
 * shards 缺省 64，1..4096，按 2 的幂向上取整（桶下标用掩码，无除法）。
 * 桶数组与每桶锁一次 `new[]` 分配；.bss 只留发布指针 / 分片数 / 掩码 / PRNG。
 * 首次建立时持 `g_registry_init_lock`（IF=0）；内部再调 kemalloc，属
 * LockDiscipline §3.4.1 受控例外（init lock > kemalloc，唯一方向）。 */
KURD_t ummu_tree_registry_init(uint32_t shards, KURD_t& kurd)
{
    spinlock_interrupt_about_guard g(g_registry_init_lock);
    if (g_tree_registry != nullptr) {
        kurd = ummu_success(UMMU_ERR::EVENTS::INIT);
        return kurd;
    }

    if (shards == 0) shards = kTreeRegistryDefaultShards;
    if (shards > kTreeRegistryMaxShards) shards = kTreeRegistryMaxShards;
    shards = tree_registry_round_pow2(shards);

    tree_registry_bucket* arr = new tree_registry_bucket[shards]();
    if (arr == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::INIT,
                          UMMU_ERR::REASONS::NO_MEMORY);
        return kurd;
    }

    g_tree_registry_shards = shards;
    g_tree_registry_mask   = shards - 1;
    g_tree_registry_rng    = tree_registry_seed();
    __atomic_store_n(&g_tree_registry, arr, __ATOMIC_RELEASE);

    kurd = ummu_success(UMMU_ERR::EVENTS::INIT);
    return kurd;
}

uint32_t ummu_tree_registry_count()
{
    tree_registry_bucket* arr =
        __atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE);
    if (arr == nullptr) return 0;

    const uint32_t shards = g_tree_registry_shards;
    uint32_t n = 0;
    for (uint32_t b = 0; b < shards; ++b) {
        spintrylock_spin_interrupt_about_guard g(arr[b].lock);
        for (content_tree* t = arr[b].head; t != nullptr; t = t->reg_next) ++n;
    }
    return n;
}

uint32_t ummu_tree_registry_shards()
{
    return __atomic_load_n(&g_tree_registry_shards, __ATOMIC_ACQUIRE);
}

/* ── H-2：VFS inode host 树发布/摘除（复用分桶存活链注册表）── */
bool ummu_content_tree_publish(content_tree* t)
{
    return tree_registry_add(t);
}

void ummu_content_tree_unpublish(content_tree* t)
{
    tree_registry_remove(t);
}

/* ── D14 测试期通用 FETCH_PAGE KURD helper（不改拓扑）──
 * 内部 REASONS 数值与头文件公开常量保持一致（编译期复核）。 */
static_assert(UMMU_ERR::REASONS::INVALID_PARAM == UMMU_FETCH_INVALID_PARAM,
              "ummu fetch reason drift: INVALID_PARAM");
static_assert(UMMU_ERR::REASONS::PAGE_BAD_OFFSET == UMMU_FETCH_PAGE_BAD_OFFSET,
              "ummu fetch reason drift: PAGE_BAD_OFFSET");
static_assert(UMMU_ERR::REASONS::PAGE_NOT_BACKED == UMMU_FETCH_PAGE_NOT_BACKED,
              "ummu fetch reason drift: PAGE_NOT_BACKED");
static_assert(UMMU_ERR::REASONS::PAGE_INODE_UNSUPPORTED ==
                  UMMU_FETCH_PAGE_INODE_UNSUPPORTED,
              "ummu fetch reason drift: PAGE_INODE_UNSUPPORTED");
static_assert(UMMU_ERR::REASONS::PAGE_ALLOC_FAILED ==
                  UMMU_FETCH_PAGE_ALLOC_FAILED,
              "ummu fetch reason drift: PAGE_ALLOC_FAILED");

KURD_t ummu_fetch_page_success()
{
    return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
}

KURD_t ummu_fetch_page_error(uint16_t reason)
{
    return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE, reason);
}

/* ── 释放 fault 交出的 chunk pin，并把「本次实际新增的 PTE 数」记进 map_count ──
 *
 * 调用时序：ops->chunk_load_or_found 返回已 pin 的 chunk* → 写页表 →
 * 本函数补账。正常路径请优先用 ummu_chunk_map，它把两步包成一次调用；
 * 本函数保留给映射前置检查失败（还没写页表）时归还 pin，pte_new 传 0。
 *
 * 为什么记账要与 unpin 同一临界区：pin 撤销后 chunk 可能被回收，map_count
 * 必须在此之前落到对象上。pte_new 取「新写值 != 旧值」的口径，所以同一 chunk
 * 因 PD 边界裁剪二次进入时，重复写的已存在 PTE 不会被重复计数。
 *
 * map_count 溢出（uint32）在 4 KiB 粒度下需要 16 TiB 的同一页映射，暂不处理。 */
void ummu_chunk_put(content_host_t* host, chunk* c, uint64_t pte_new)
{
    if (host == nullptr || c == nullptr) return;
    chunk* orphan = nullptr;
    {
        spinlock_interrupt_about_guard g(host->lock);
        chunk_map_count_add(c, pte_new);
        if (c->pin_count > 0) --c->pin_count;
        /* S4 延迟退休热点：已从宿主树摘除的 BORROWED 别名，最后一个 pin
         * 归零时（且无残留 PTE map_count）交给宿主回调归还源 borrow_count
         * 并 delete。回调必须在 host.lock 释放后调用（不得锁内 delete/重入）。 */
        if (c->state() == ummu::chunk_state::borrowed && c->pin_count == 0 &&
            c->map_count == 0 &&
            c->has_flag(ummu::chunk_flags::kDetached)) {
            orphan = c;
        }
    }
    if (orphan != nullptr) {
        if (host->ops != nullptr && host->ops->retire_borrowed != nullptr) {
            host->ops->retire_borrowed(host, orphan);
        } else {
            delete orphan;
        }
    }
}

/* ── #PF 主提交：写页表 + 记账 + 解除 pin，一次完成 ──
 *
 * 锁序：AddressSpace::lock（enable 内部持写锁）先于 content_host_t::lock
 * （ummu_chunk_put 内部持）。反向（host.lock 里拿 AS.lock）禁止。
 * 嵌套的 IF=0 guard 是安全的：外层已关中断，内层保存/还原的都是 IF=0。
 *
 * 失败语义：enable 可能已经写入部分 PTE，所以无论返回什么都要 put，
 * pages_new 就是已经落进页表的页面数。 */
KURD_t ummu_chunk_map(const ummu_chunk_map_req* req,
                      ummu_chunk_map_result* res)
{
    if (res != nullptr) res->pages_new = 0;

    if (req == nullptr || req->as == nullptr || req->host == nullptr ||
        req->c == nullptr || req->npages == 0 ||
        (req->vbase & 0xFFFull) != 0 || (req->phys_base & 0xFFFull) != 0) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }

    vm_interval mi{};
    mi.vpn    = req->vbase >> 12;
    mi.ppn    = req->phys_base >> 12;
    mi.npages = req->npages;
    mi.access = req->prot;

    /* AddressSpace 自己按 4K/2M/1G 与 512 项边界分段，调用方不用再手工切。 */
    vm_map_stats_t st{};
    KURD_t k = req->as->enable_low_half_vm_interval(mi, &st);

    /* D0-1「首次 writable 映射/写」：可写 PTE 落表成功后通知宿主标脏。
     * enable 返回时 AS 写锁已释放；本函数此刻不持 host.lock/i_lock/vm.lock，
     * 且 chunk 仍被调用方的 pin 钉住（紧随其后的 ummu_chunk_put 才解除），
     * 因此回调可安全解引用 c / 短取 host.lock 置 kDirty。回调约定见 host.h；
     * 未提供回调时零行为变化（tmpfs / private CoW 路径不受影响）。 */
    if (!error_kurd(k) && req->prot.is_writeable &&
        req->host->ops != nullptr &&
        req->host->ops->note_writable_map != nullptr) {
        req->host->ops->note_writable_map(req->host, req->host_off, req->c,
                                          req->npages);
    }

    /* 成败都消费 pin：失败也可能已经写入部分页表。 */
    ummu_chunk_put(req->host, req->c, st.pte_new);
    if (res != nullptr) res->pages_new = st.pte_new;
    return k;
}

/* ── S1：批量扫描宿主现成 RESIDENT chunk ──
 * 锁内只做 for_each_range 快照 + pin；BORROWED / 非驻留跳过并推进 cursor。
 * cursor 只在返回的 chunk 之后（或跳过之后）前进；达到 cap 时停在下一个
 * RESIDENT 条目的基址，下一批从该偏移继续，不重不漏。 */
uint32_t ummu_host_scan_resident(content_host_t* h,
                                 uint64_t off_lo, uint64_t off_hi,
                                 uint64_t* cursor,
                                 ummu_resident_snap* out, uint32_t cap,
                                 KURD_t* out_kurd)
{
    if (out_kurd == nullptr) return 0;
    if (h == nullptr || cursor == nullptr || out == nullptr || cap == 0 ||
        off_lo > off_hi || (off_lo & 0xFFFull) != 0 ||
        (off_hi & 0xFFFull) != 0) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
        return 0;
    }
    *out_kurd = ummu_fetch_page_success();

    spinlock_interrupt_about_guard g(h->lock);

    uint64_t scan_from = *cursor;
    if (scan_from < off_lo) scan_from = off_lo;
    if (scan_from >= off_hi) {
        *cursor = off_hi;
        return 0;
    }

    content_tree* tree = content_host_tree(h);
    uint32_t n = 0;
    bool stopped_cap = false;

    tree->pages.for_each_range(scan_from, off_hi - scan_from, [&](uint64_t off, chunk& c) {
        if (stopped_cap) return false;
        if (off >= off_hi) return false;
        if (c.order() > 18) {
            /* 坏 order：不返回、不 deref，保守跳到窗口尾避免死循环。 */
            *cursor = off_hi;
            return false;
        }
        const uint64_t cbytes = 4096ull << c.order();
        const uint64_t c_hi = (off > UINT64_MAX - cbytes)
                                  ? UINT64_MAX
                                  : off + cbytes;
        if (c_hi <= scan_from) return true;

        if (c.state() == ummu::chunk_state::resident && c.real_address != 0) {
            if (n >= cap) {
                *cursor = off > scan_from ? off : scan_from;
                stopped_cap = true;
                return false;
            }
            ++c.pin_count;
            out[n].off   = off;
            out[n].bytes = cbytes;
            out[n].c     = &c;
            ++n;
            uint64_t next = c_hi < off_hi ? c_hi : off_hi;
            if (next > *cursor) *cursor = next;
            return true;
        }

        /* 非 RESIDENT（含 BORROWED / 洞外的 SWAPPED/FAULTING）：跳过并推进。 */
        uint64_t next = c_hi < off_hi ? c_hi : off_hi;
        if (next > *cursor) *cursor = next;
        return true;
    });

    if (!stopped_cap) *cursor = off_hi;
    return n;
}

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.2.5 D0-1 路径 B：mark_dirty_from_ptes
 *
 * 两段式：host.lock 内只做 binding 值快照（不调 AS / 不分配）；放锁后调
 * AddressSpace::scan_clear_pte_dirty（其内部 AS 写锁清 D → 锁外 TLB 失效），
 * 再回 host.lock 按 host 偏移查 chunk 置 kDirty。禁止 host.lock → AS 嵌套。
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kDirtyScanPageSize = 4096ull;
constexpr uint64_t kDirtyScanPageMask = kDirtyScanPageSize - 1;
constexpr uint32_t kDirtyScanVpnBatch = 32;

struct dirty_binding_snap {
    AddressSpace* as = nullptr;
    uint64_t vbase = 0;       /* binding.vbase（页对齐） */
    uint64_t host_off = 0;    /* binding.host_off（页对齐） */
    uint64_t vpn = 0;         /* 本次扫描起始 vpn */
    uint64_t npages = 0;      /* 本次扫描页数 */
};

uint64_t dirty_align_up_sat(uint64_t v)
{
    if (v > UINT64_MAX - kDirtyScanPageMask) return UINT64_MAX;
    return (v + kDirtyScanPageMask) & ~kDirtyScanPageMask;
}

uint64_t dirty_add_sat(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

/* 计算 binding 与 [t_lo, t_hi) 在 host 页粒度的交集。调用方持 host.lock。 */
bool dirty_binding_overlap(const binding_t& node,
                           uint64_t t_lo, uint64_t t_hi,
                           dirty_binding_snap* out)
{
    if (node.host == nullptr) return false;
    ummu_interval_t* iv = node.owner_interval;
    if (iv == nullptr || iv->owner_slot == nullptr) return false;
    AddressSpace* as = iv->owner_slot->address_space;
    if (as == nullptr) return false;
    if (node.bytes == 0) return false;

    /* binding 的 host 字节窗口 [host_off, host_off+bytes) 与目标区间求交。 */
    const uint64_t b_lo = node.host_off;
    const uint64_t b_hi = dirty_align_up_sat(dirty_add_sat(node.host_off,
                                                           node.bytes));
    const uint64_t lo = b_lo > t_lo ? b_lo : t_lo;
    const uint64_t hi = b_hi < t_hi ? b_hi : t_hi;
    if (hi <= lo) return false;

    /* 交集 host 偏移 → binding VA 子区间：va = vbase + (host - host_off)。 */
    const uint64_t va_lo = node.vbase + (lo - node.host_off);
    uint64_t va_hi = node.vbase + (hi - node.host_off);
    const uint64_t bind_va_end = dirty_add_sat(node.vbase, node.bytes);
    if (va_hi > bind_va_end) va_hi = bind_va_end;
    if (va_hi <= va_lo) return false;
    va_hi = dirty_align_up_sat(va_hi);

    const uint64_t start_vpn = va_lo >> 12;
    const uint64_t end_vpn = va_hi >> 12;
    if (end_vpn <= start_vpn) return false;

    out->as = as;
    out->vbase = node.vbase;
    out->host_off = node.host_off;
    out->vpn = start_vpn;
    out->npages = end_vpn - start_vpn;
    return true;
}

uint32_t dirty_bind_collect_locked(content_host_t* host,
                                   uint64_t t_lo, uint64_t t_hi,
                                   dirty_binding_snap* out, uint32_t cap,
                                   bool* overflow)
{
    *overflow = false;
    if (host == nullptr || t_lo >= t_hi) return 0;
    uint32_t n = 0;
    for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
        const binding_t& node = *it;
        if (node.host != host) continue;
        dirty_binding_snap snap{};
        if (!dirty_binding_overlap(node, t_lo, t_hi, &snap)) continue;
        if (n >= cap) {
            *overflow = true;
            break;
        }
        out[n++] = snap;
    }
    return n;
}

/* 回 host.lock：按 host 偏移找覆盖该页的 RESIDENT/非 BORROWED chunk 置 kDirty。 */
void dirty_mark_chunk_at(content_host_t* host, uint64_t off)
{
    if (host == nullptr) return;
    spinlock_interrupt_about_guard g(host->lock);
    content_tree* tree = content_host_tree(host);
    uint64_t found_off = 0;
    chunk* c = tree->pages.find_with_key(off, &found_off);
    if (c == nullptr) return;
    if (c->state() != ummu::chunk_state::resident || c->real_address == 0) return;
    if (c->order() > 18) return;
    const uint64_t cbytes = kDirtyScanPageSize << c->order();
    if (off < found_off || off - found_off >= cbytes) return;
    c->add_flag(ummu::chunk_flags::kDirty);
}

} // namespace

KURD_t ummu_mark_dirty_from_ptes(content_host_t* host,
                                 uint64_t off_lo, uint64_t off_hi)
{
    if (host == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }
    if (off_lo >= off_hi) {
        return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
    }
    const uint64_t t_lo = off_lo & ~kDirtyScanPageMask;
    const uint64_t t_hi = (off_hi == UINT64_MAX)
                              ? UINT64_MAX
                              : dirty_align_up_sat(off_hi);
    if (t_lo >= t_hi) {
        return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
    }

    /* 1) 锁内计数 → 锁外分配 → 锁内填快照（期间变化则重试）；不持锁分配。 */
    dirty_binding_snap* snaps = nullptr;
    uint32_t nsnaps = 0;
    for (;;) {
        uint32_t need = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
                const binding_t& node = *it;
                if (node.host != host) continue;
                dirty_binding_snap tmp{};
                if (dirty_binding_overlap(node, t_lo, t_hi, &tmp)) ++need;
            }
        }
        if (need == 0) return ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
        snaps = new dirty_binding_snap[need];
        if (snaps == nullptr) {
            return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                              UMMU_ERR::REASONS::NO_MEMORY);
        }
        bool overflow = false;
        {
            spinlock_interrupt_about_guard g(host->lock);
            nsnaps = dirty_bind_collect_locked(host, t_lo, t_hi, snaps, need,
                                               &overflow);
        }
        if (!overflow) break;
        delete[] snaps;
        snaps = nullptr;
    }

    KURD_t first_err{};
    bool failed = false;
    for (uint32_t i = 0; i < nsnaps; ++i) {
        const dirty_binding_snap& s = snaps[i];
        if (s.as == nullptr || s.npages == 0) continue;

        uint64_t vpns[kDirtyScanVpnBatch];
        uint64_t cursor = s.vpn;
        const uint64_t end_vpn = s.vpn + s.npages;
        for (;;) {
            uint32_t got = 0;
            const uint64_t before = cursor;
            /* 2) 锁外调 AS：清 D + 记录脏 vpn（内部出 AS 锁后做 TLB 失效）。 */
            KURD_t sk = s.as->scan_clear_pte_dirty(
                s.vpn, s.npages, vpns, kDirtyScanVpnBatch, &cursor, &got);
            const bool scan_err = error_kurd(sk);
            if (scan_err && !failed) {
                first_err = sk;
                failed = true;
            }
            /* 3) 回 host.lock 置对应 chunk 的 kDirty（逐页短锁）。 */
            for (uint32_t j = 0; j < got; ++j) {
                const uint64_t vpn = vpns[j];
                const uint64_t va = vpn << 12;
                if (va < s.vbase) continue;
                const uint64_t off = s.host_off + (va - s.vbase);
                dirty_mark_chunk_at(host, off);
            }
            if (scan_err) break;
            if (got == 0 && cursor <= before) break;   /* 防御：无进展 */
            if (cursor >= end_vpn) break;
        }
    }
    delete[] snaps;

    return failed ? first_err : ummu_success(UMMU_ERR::EVENTS::FETCH_PAGE);
}

/* ════════════════════════════════════════════════════════════════════════
 * R-05 / R-06 / R-07：撤 PTE 记账 + 宿主范围失效（0.2.2 第一阶段）
 *
 * 锁纪律（Docs/LockDiscipline.md）：
 *   · 不持 host.lock 调 AddressSpace（disable / TLB 失效）或分配；
 *   · 反查快照与 chunk 几何在 host.lock 内只做值拷贝；
 *   · 清完 PTE 后回 host.lock 按实际 cleared 数扣 chunk.map_count；
 *   · TLB 失效走 AddressSpace::invalidate_low_half_range（当前 AS 逐页
 *     invlpg / 非当前 AS INVPCID type 3）。
 * ════════════════════════════════════════════════════════════════════════ */

namespace {

constexpr uint64_t kUnmapPageSize = 4096;
constexpr uint64_t kUnmapPageMask = kUnmapPageSize - 1;
constexpr uint32_t kIntervalChunkBatch = 32;

uint64_t unmap_align_up_sat(uint64_t v)
{
    if (v > UINT64_MAX - kUnmapPageMask) return UINT64_MAX;
    return (v + kUnmapPageMask) & ~kUnmapPageMask;
}

uint64_t unmap_align_down(uint64_t v)
{
    return v & ~kUnmapPageMask;
}

/* 同一段清除结果里，把实际清掉的页数记回对应 chunk（调用方不持 host.lock）。 */
void unmap_sub_chunk_map_count(content_host_t* host, uint64_t chunk_off,
                               uint64_t cleared)
{
    if (host == nullptr || cleared == 0) return;
    spinlock_interrupt_about_guard g(host->lock);
    chunk* live = content_host_tree(host)->pages.find(chunk_off);
    chunk_map_count_sub(live, cleared);
}

/* 清一段 [vpn, vpn+npages) 的 PTE 并失效 TLB，返回实际清掉的 PTE 数。
 * 不持任何 host/vm 锁；按 PD 边界分段（pte_4kb 单次最多 512 项）。 */
uint64_t unmap_pte_segment_run(AddressSpace* as, uint64_t vpn, uint64_t ppn,
                               uint64_t npages, pgaccess prot,
                               KURD_t* first_fail, bool* failed)
{
    uint64_t total_cleared = 0;
    while (npages > 0) {
        uint64_t seg = npages;
        const uint64_t pd_left = 512 - ((vpn) & 511);
        if (seg > pd_left) seg = pd_left;

        vm_interval mi{};
        mi.vpn    = vpn;
        mi.ppn    = ppn;
        mi.npages = seg;
        mi.access = prot;

        vm_unmap_stats_t st{};
        KURD_t dk = as->disable_low_half_vm_interval(mi, &st);
        if (error_kurd(dk) && !*failed) {
            *first_fail = dk;
            *failed = true;
        }
        total_cleared += st.pte_cleared;
        (void)as->invalidate_low_half_range(vpn, seg);

        vpn    += seg;
        ppn    += seg;
        npages -= seg;
    }
    return total_cleared;
}

/* 沿 host.rmap + 宿主页树收集「binding × chunk」在宿主偏移区间内的清除任务。
 * 调用方持 host.lock；只做几何求交与值拷贝，不调 AS、不分配。 */
struct host_unmap_task {
    AddressSpace* as = nullptr;
    uint64_t      chunk_off = 0;
    uint64_t      vpn = 0;
    uint64_t      ppn = 0;
    uint64_t      npages = 0;
    pgaccess      prot{};
};

/* S3a：chunk 是否属于本次过滤撤 PTE 的范围。
 *   · ALL      → RESIDENT(real!=0) + BORROWED；
 *   · BORROWED → 仅 state==BORROWED；
 *   · OWNED    → 仅 RESIDENT(real!=0)。
 * 其它状态（SWAPPED/FAULTING）不参与。 */
bool chunk_matches_unmap_filter(const chunk& c,
                                ummu_unmap_chunk_filter_t filter)
{
    const bool owned = (c.state() == ummu::chunk_state::resident && c.real_address != 0);
    const bool borrowed = (c.state() == ummu::chunk_state::borrowed);
    switch (filter) {
    case UMMU_UNMAP_BORROWED: return borrowed;
    case UMMU_UNMAP_OWNED:    return owned;
    case UMMU_UNMAP_ALL:
    default:                  return owned || borrowed;
    }
}

/* 取撤 PTE 需要的物理基址：RESIDENT 用 real_address；BORROWED 必须经
 * chunk_phys_base 解源 chunk（源非 RESIDENT 返回 0 → 调用方跳过坏记录，
 * 绝不把源 chunk* 当 paddr）。 */
uint64_t chunk_unmap_phys_base(const chunk& c)
{
    if (c.state() == ummu::chunk_state::borrowed) return chunk_phys_base(c);
    return c.real_address;
}

uint32_t host_unmap_collect_locked(content_host_t* host,
                                   uint64_t t_lo, uint64_t t_hi,
                                   ummu_unmap_chunk_filter_t filter,
                                   host_unmap_task* out, uint32_t cap,
                                   bool* overflow)
{
    *overflow = false;
    if (host == nullptr || t_lo >= t_hi) return 0;
    content_tree* tree = content_host_tree(host);
    uint32_t n = 0;

    for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
        const binding_t& node = *it;
        if (node.host != host) continue;
        ummu_interval_t* iv = node.owner_interval;
        if (iv == nullptr || iv->owner_slot == nullptr) continue;
        AddressSpace* as = iv->owner_slot->address_space;
        if (as == nullptr) continue;

        const uint64_t b_lo = node.host_off;
        const uint64_t b_hi = unmap_align_up_sat(node.host_off + node.bytes);
        const uint64_t blo = b_lo > t_lo ? b_lo : t_lo;
        const uint64_t bhi = b_hi < t_hi ? b_hi : t_hi;
        if (bhi <= blo) continue;

        const pgaccess prot = iv->prot;
        tree->pages.for_each([&](uint64_t c_lo, chunk& c) {
            if (!chunk_matches_unmap_filter(c, filter)) return true;
            if (c.order() > 18) return true;
            const uint64_t cbase = chunk_unmap_phys_base(c);
            if (cbase == 0) return true;   /* 坏/非驻留源：不映射也不误解 paddr */
            const uint64_t cbytes = kUnmapPageSize << c.order();
            const uint64_t c_hi = c_lo + cbytes;
            const uint64_t lo = c_lo > blo ? c_lo : blo;
            const uint64_t hi = c_hi < bhi ? c_hi : bhi;
            if (hi <= lo) return true;

            if (n >= cap) {
                *overflow = true;
                return false;
            }
            host_unmap_task& t = out[n++];
            t.as = as;
            t.chunk_off = c_lo;
            t.vpn = (node.vbase + (lo - node.host_off)) >> 12;
            t.ppn = (cbase + (lo - c_lo)) >> 12;
            t.npages = (hi - lo) >> 12;
            t.prot = prot;
            return true;
        });
        if (*overflow) break;
    }
    return n;
}

} // namespace

KURD_t ummu_interval_unmap_range(AddressSpace* as, ummu_interval_t* iv,
                                 uint64_t va_from, uint64_t va_to,
                                 ummu_unmap_result* res)
{
    if (res != nullptr) res->pte_cleared = 0;
    if (as == nullptr || iv == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::UNBIND,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }
    const uint64_t from = unmap_align_down(va_from);
    const uint64_t to = unmap_align_up_sat(va_to);
    if (from >= to) return ummu_success(UMMU_ERR::EVENTS::UNBIND);

    KURD_t first_fail{};
    bool failed = false;
    uint64_t total_cleared = 0;

    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        binding_t* node = &*it;
        content_host_t* host = node->host;
        if (host == nullptr) continue;

        const uint64_t b_va_lo = node->vbase;
        const uint64_t b_va_hi =
            unmap_align_up_sat(node->vbase + node->bytes);
        const uint64_t vlo = b_va_lo > from ? b_va_lo : from;
        const uint64_t vhi = b_va_hi < to ? b_va_hi : to;
        if (vhi <= vlo) continue;

        /* binding 的 VA 子区间 → host 偏移子区间（页对齐）。 */
        const uint64_t h_start = node->host_off + (vlo - b_va_lo);
        const uint64_t h_end   = node->host_off + (vhi - b_va_lo);

        uint64_t done_idx = 0;
        for (;;) {
            struct interval_chunk_snap {
                uint64_t off;
                chunk c;
            };
            interval_chunk_snap batch[kIntervalChunkBatch];
            uint32_t n = 0;
            {
                spinlock_interrupt_about_guard g(host->lock);
                content_tree* tree = content_host_tree(host);
                uint64_t idx = 0;
                tree->pages.for_each([&](uint64_t off, chunk& c) {
                    if (idx++ < done_idx) return true;
                    batch[n++] = interval_chunk_snap{off, c};
                    return n < kIntervalChunkBatch;
                });
            }
            if (n == 0) break;

            for (uint32_t i = 0; i < n; ++i) {
                const chunk& c = batch[i].c;
                const uint64_t c_lo = batch[i].off;
                if (!chunk_matches_unmap_filter(c, UMMU_UNMAP_ALL)) continue;
                if (c.order() > 18) continue;
                const uint64_t cbase = chunk_unmap_phys_base(c);
                if (cbase == 0) continue;   /* BORROWED 源非驻留：坏记录跳过 */

                const uint64_t cbytes = kUnmapPageSize << c.order();
                const uint64_t c_hi = c_lo + cbytes;
                const uint64_t lo = c_lo > h_start ? c_lo : h_start;
                const uint64_t hi = c_hi < h_end ? c_hi : h_end;
                if (hi <= lo) continue;

                const uint64_t vpn = (node->vbase + (lo - node->host_off)) >> 12;
                const uint64_t ppn = (cbase + (lo - c_lo)) >> 12;
                const uint64_t npages = (hi - lo) >> 12;
                if (npages == 0) continue;

                const uint64_t cleared = unmap_pte_segment_run(
                    as, vpn, ppn, npages, iv->prot, &first_fail, &failed);
                total_cleared += cleared;
                unmap_sub_chunk_map_count(host, c_lo, cleared);
            }
            done_idx += n;
        }
    }

    if (res != nullptr) res->pte_cleared = total_cleared;
    return failed ? first_fail : ummu_success(UMMU_ERR::EVENTS::UNBIND);
}

KURD_t ummu_host_unmap_range_filtered(content_host_t* host,
                                      uint64_t host_off_start,
                                      uint64_t host_off_end,
                                      ummu_unmap_chunk_filter_t filter,
                                      ummu_unmap_result* res)
{
    if (res != nullptr) res->pte_cleared = 0;
    if (host == nullptr ||
        (filter != UMMU_UNMAP_ALL && filter != UMMU_UNMAP_BORROWED &&
         filter != UMMU_UNMAP_OWNED)) {
        return ummu_error(UMMU_ERR::EVENTS::UNBIND,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }
    if (host_off_start >= host_off_end) {
        return ummu_success(UMMU_ERR::EVENTS::UNBIND);
    }

    const uint64_t t_lo = unmap_align_down(host_off_start);
    const uint64_t t_hi = (host_off_end == UINT64_MAX)
                              ? UINT64_MAX
                              : unmap_align_up_sat(host_off_end);
    if (t_lo >= t_hi) return ummu_success(UMMU_ERR::EVENTS::UNBIND);

    /* 锁内计数 → 锁外分配 → 锁内填快照（期间变化则扩容重试）。
     * 分配在 host.lock 之外（i_rwsem > kemalloc，不违反 IF=0 临界区纪律）。 */
    host_unmap_task* tasks = nullptr;
    uint32_t ntasks = 0;
    for (;;) {
        uint32_t need = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            content_tree* tree = content_host_tree(host);
            for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
                const binding_t& node = *it;
                if (node.host != host) continue;
                ummu_interval_t* iv = node.owner_interval;
                if (iv == nullptr || iv->owner_slot == nullptr) continue;
                if (iv->owner_slot->address_space == nullptr) continue;
                const uint64_t b_lo = node.host_off;
                const uint64_t b_hi =
                    unmap_align_up_sat(node.host_off + node.bytes);
                const uint64_t blo = b_lo > t_lo ? b_lo : t_lo;
                const uint64_t bhi = b_hi < t_hi ? b_hi : t_hi;
                if (bhi <= blo) continue;
                tree->pages.for_each([&](uint64_t c_lo, chunk& c) {
                    if (!chunk_matches_unmap_filter(c, filter)) return true;
                    if (c.order() > 18) return true;
                    if (chunk_unmap_phys_base(c) == 0) return true;
                    const uint64_t c_hi =
                        c_lo + (kUnmapPageSize << c.order());
                    const uint64_t lo = c_lo > blo ? c_lo : blo;
                    const uint64_t hi = c_hi < bhi ? c_hi : bhi;
                    if (hi > lo) ++need;
                    return true;
                });
            }
        }
        if (need == 0) return ummu_success(UMMU_ERR::EVENTS::UNBIND);
        tasks = new host_unmap_task[need];
        if (tasks == nullptr) {
            return ummu_error(UMMU_ERR::EVENTS::UNBIND,
                              UMMU_ERR::REASONS::NO_MEMORY);
        }
        bool overflow = false;
        {
            spinlock_interrupt_about_guard g(host->lock);
            ntasks = host_unmap_collect_locked(host, t_lo, t_hi, filter, tasks,
                                               need, &overflow);
        }
        if (!overflow) break;
        delete[] tasks;
        tasks = nullptr;
    }

    KURD_t first_fail{};
    bool failed = false;
    uint64_t total_cleared = 0;
    for (uint32_t i = 0; i < ntasks; ++i) {
        const host_unmap_task& t = tasks[i];
        if (t.as == nullptr || t.npages == 0) continue;
        const uint64_t cleared = unmap_pte_segment_run(
            t.as, t.vpn, t.ppn, t.npages, t.prot, &first_fail, &failed);
        total_cleared += cleared;
        unmap_sub_chunk_map_count(host, t.chunk_off, cleared);
    }
    delete[] tasks;

    if (res != nullptr) res->pte_cleared = total_cleared;
    return failed ? first_fail : ummu_success(UMMU_ERR::EVENTS::UNBIND);
}

KURD_t ummu_host_unmap_range(content_host_t* host,
                             uint64_t host_off_start,
                             uint64_t host_off_end,
                             ummu_unmap_result* res)
{
    /* 兼容包装：ALL（RESIDENT + BORROWED）。 */
    return ummu_host_unmap_range_filtered(host, host_off_start, host_off_end,
                                          UMMU_UNMAP_ALL, res);
}

/* S4：mprotect 私有映射可写前置快照（见 ummu.h 契约）。 */
uint32_t ummu_interval_snapshot_private_bindings(
    ummu_interval_t* iv, uint64_t va_lo, uint64_t va_hi,
    ummu_private_bind_desc* out, uint32_t cap, KURD_t* out_kurd)
{
    if (out_kurd != nullptr) {
        *out_kurd = ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
    }
    if (iv == nullptr || out == nullptr || out_kurd == nullptr || cap == 0) {
        return 0;
    }
    if (va_lo >= va_hi) {
        *out_kurd = ummu_fetch_page_success();
        return 0;
    }

    uint32_t n = 0;
    KURD_t err{};
    bool failed = false;
    for (auto it = iv->bindings.begin();
         it != iv->bindings.end() && !failed; ++it) {
        binding_t& node = *it;
        if (node.host == nullptr ||
            node.host->klass != CONTENT_PRIVATE_FILE) {
            continue;
        }
        const uint64_t b_lo = node.vbase;
        const uint64_t b_hi = node.vbase + node.bytes;
        const uint64_t lo = b_lo > va_lo ? b_lo : va_lo;
        const uint64_t hi = b_hi < va_hi ? b_hi : va_hi;
        if (hi <= lo) continue;
        if (n >= cap) {
            err = ummu_fetch_page_error(UMMU_FETCH_PAGE_ALLOC_FAILED);
            failed = true;
            break;
        }
        KURD_t hk{};
        if (error_kurd(ummu_host_get(node.host, hk))) {
            err = hk;
            failed = true;
            break;
        }
        out[n].host = node.host;
        out[n].host_off_lo = node.host_off + (lo - b_lo);
        out[n].host_off_hi = node.host_off + (hi - b_lo);
        ++n;
    }

    if (failed) {
        for (uint32_t i = 0; i < n; ++i) {
            KURD_t pk{};
            (void)ummu_host_put(out[i].host, pk);
            out[i] = ummu_private_bind_desc{};
        }
        *out_kurd = err;
        return 0;
    }
    *out_kurd = ummu_fetch_page_success();
    return n;
}

/* ════════════════════════════════════════════════════════════════════════
 * 可返回的补页核心（ensure.h）
 *
 * 设计方 2026-12-14 拍板（P1）：把 #PF 默认 handler 的取页/裁剪/映射段抽成
 * 非 noreturn 的 KURD_t 函数，供 user_mem 的 copy 路径同步补页复用。
 * 输入全部是锁内快照值，不持有 interval / binding 裸指针。
 * ════════════════════════════════════════════════════════════════════════ */

namespace {

/* 几何异常 / 坏 chunk 的 EFAULT 类 KURD。与 ummu_fault_default.cpp 的
 * fault_efault_kurd 同码（VMM + 34 + event 8 + EFAULT/14 + ERROR/USER），
 * 这样 #PF 路径改成调用本核心后，日志里看到的 KURD 逐位不变。 */
KURD_t ensure_efault_kurd()
{
    return KURD_t(result_code::FAIL, 14, module_code::VMM,
                  UMMU_ERR::LOCATION_CODE_UMMU, UMMU_ERR::EVENTS::FAULT_EFAULT,
                  level_code::ERROR, err_domain::USER);
}

} // namespace

KURD_t ummu_host_get(content_host_t* host, KURD_t& kurd)
{
    if (host == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::HOST_GET,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!g_ummu_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::HOST_GET,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return kurd;
    }
    /* host_ref 内部只取 host.lock（叶锁），调用方不得已持同一把锁。 */
    if (!host_ref(host)) {
        kurd = ummu_error(UMMU_ERR::EVENTS::HOST_GET,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    kurd = ummu_success(UMMU_ERR::EVENTS::HOST_GET);
    return kurd;
}

KURD_t ummu_faultin_page(const ummu_faultin_req* req,
                         ummu_chunk_map_result* res)
{
    if (res != nullptr) res->pages_new = 0;
    if (req == nullptr || req->as == nullptr || req->host == nullptr) {
        return ummu_error(UMMU_ERR::EVENTS::FETCH_PAGE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
    }

    /* 故障地址 → proxy 窗口内偏移（按页下取整）。快照里的 vbase / vaddr
     * 都来自同一 binding，vaddr 已保证落在 [vbase, vbase+bytes)。 */
    const uint64_t off =
        (req->vaddr - req->vbase + req->host_off) & ~0xFFFull;

    /* 按需取页：get-or-fill + pin。失败返回 nullptr 且 k 里是错误 KURD。
     * S3b：
     *   · private_file host + write_fault：优先走 chunk_cow_break（owned
     *     命中/借用 alias CoW/P=0 直写播种），并把旧 alias 的只读 present
     *     PTE 按两段式清掉（disable 记 pte_cleared → 扣 alias.map_count →
     *     invalidate TLB），随后新私有帧由 ummu_chunk_map 写可写 PTE（新
     *     chunk 按 pte_new 记 map_count）。
     *   · 读请求（write_fault=false）或其它 host：优先可选 RO/借用槽，即使
     *     VMA prot 可写也允许只读借用（BORROWED 映射强制 RO）；写请求否则
     *     走 chunk_load_or_found。 */
    for (;;) {
    chunk* c = nullptr;
    KURD_t k{};
    bool had_old_alias = false;
    const bool private_write =
        req->write_fault && req->host->klass == CONTENT_PRIVATE_FILE &&
        req->host->ops != nullptr &&
        req->host->ops->chunk_cow_break != nullptr;
    if (private_write) {
        /* 快照旧 BORROWED alias（仅用于清旧 present PTE / 扣 map_count）。
         * 锁内只拷值，放锁后调 AS（AS.lock 叶锁，不与 host.lock 同持）。 */
        chunk* old_alias = nullptr;
        uint64_t old_map_count = 0;
        uint64_t old_phys = 0;
        {
            spinlock_interrupt_about_guard g(req->host->lock);
            chunk* cur = content_host_tree(req->host)->pages.find(off);
            if (cur != nullptr && cur->state() == ummu::chunk_state::borrowed &&
                cur->map_count > 0) {
                const uint64_t phys = chunk_phys_base(*cur);
                if (phys != 0) {
                    old_alias = cur;
                    old_map_count = cur->map_count;
                    old_phys = phys;
                }
            }
        }
        if (old_alias != nullptr) {
            had_old_alias = true;
            const uint64_t va = req->vbase + (off - req->host_off);
            const uint64_t vpn = va >> 12;
            if (old_map_count == 1) {
                vm_interval mi{};
                mi.vpn    = vpn;
                mi.ppn    = old_phys >> 12;
                mi.npages = 1;
                mi.access = req->prot;
                vm_unmap_stats_t st{};
                (void)req->as->disable_low_half_vm_interval(mi, &st);
                if (st.pte_cleared > 0) {
                    spinlock_interrupt_about_guard g(req->host->lock);
                    chunk* cur = content_host_tree(req->host)->pages.find(off);
                    if (cur == old_alias && cur->state() == ummu::chunk_state::borrowed) {
                        chunk_map_count_sub(cur, st.pte_cleared);
                    }
                }
                (void)req->as->invalidate_low_half_range(vpn, 1);
            } else {
                /* 同一 alias 有多个 PTE（多绑定/切分）：必须把全部旧 PTE
                 * 清掉并 TLB 失效，否则删掉 alias 记录会留下悬空旧 PTE。
                 * 清不干净就中止本次 CoW（alias 记录保留，写 fault 失败）。 */
                ummu_unmap_result ur{};
                KURD_t uk = ummu_host_unmap_range_filtered(
                    req->host, off, off + 4096, UMMU_UNMAP_BORROWED, &ur);
                if (error_kurd(uk)) return uk;
                if (ur.pte_cleared < old_map_count) return ensure_efault_kurd();
            }
        }
        c = req->host->ops->chunk_cow_break(req->host, off, &k);
    } else if (!req->write_fault && req->host->ops != nullptr &&
               req->host->ops->chunk_load_or_found_ro != nullptr) {
        c = req->host->ops->chunk_load_or_found_ro(req->host, off, &k);
    } else {
        c = req->host->ops->chunk_load_or_found(req->host, off, &k);
    }
    if (c == nullptr) {
        return k;
    }

    /* 防御：order 由分配器给出，超出页表最大粒度就视为坏 chunk。 */
    if (c->order() > 18) {
        ummu_chunk_put(req->host, c, 0);
        return ensure_efault_kurd();
    }
    const uint64_t cbytes = 1ull << (12 + c->order());
    const uint64_t coff   = off & ~(cbytes - 1);
    /* BORROWED 统一经 chunk_phys_base 解源 chunk；返回 0（源非 RESIDENT /
     * 坏记录）按坏 chunk 报错，绝不静默映射 paddr 0。 */
    const uint64_t cbase  = chunk_phys_base(*c);
    if (cbase == 0) {
        ummu_chunk_put(req->host, c, 0);
        return ensure_efault_kurd();
    }
    const uint64_t cphys  = cbase & ~(cbytes - 1);

    /* binding 的 host 起点必须页对齐（ummu_bind 已校验），按页取整计算。 */
    const uint64_t b_lo = req->host_off;
    const uint64_t b_hi = (req->host_off + req->bytes + 0xFFFull) & ~0xFFFull;

    uint64_t lo = coff > b_lo ? coff : b_lo;
    uint64_t hi = coff + cbytes;
    if (hi > b_hi) hi = b_hi;

    uint64_t cvirt = req->vbase + (lo - req->host_off);
    if (hi > lo && cvirt + (hi - lo) > req->vend) {
        hi = lo + (req->vend - cvirt);
    }
    if (hi <= lo) {
        /* 不该发生：故障页本身就在 binding 内。按内核 bug 处理，别静默恢复。 */
        ummu_chunk_put(req->host, c, 0);
        return ensure_efault_kurd();
    }
    uint64_t ppn = (cphys + (lo - coff)) >> 12;

    ummu_chunk_map_req mreq{};
    mreq.as        = req->as;
    mreq.host      = req->host;
    mreq.c         = c;
    mreq.vbase     = cvirt;
    mreq.phys_base = ppn << 12;
    mreq.npages    = (hi - lo) >> 12;
    mreq.prot      = req->prot;
    /* chunk 已去自描述化：宿主偏移显式传入（note_writable_map 消费）。 */
    mreq.host_off  = lo;
    /* BORROWED 别名永远只读映射（即使调用方 prot 带写，也不把源页映射成
     * 可直接写；S3a 写 VMA 不会生成 BORROWED，这里是防御性硬约束）。 */
    if (c->state() == ummu::chunk_state::borrowed) mreq.prot.is_writeable = 0;

    /* S4 源失效竞态修复：BORROWED alias 的 PTE 映射必须与源失效借闸
     * （i_borrow_hold）原子复核。先 enable PTE，再由 host 的
     * borrow_map_commit 在 host.lock 内复核 alias 仍在树且闸门未关：
     *   · 通过：提交 map_count/pin，返回；
     *   · 不通过：撤销刚写的 PTE/TLB、归还 pin（不改 map_count），重试补页。
     * 这样 punch/truncate 的 filtered unmap 之后不会再落下悬空 BORROWED PTE，
     * 也不会在 alias 已被摘除/borrow 已归还后继续映射旧源帧。 */
    if (c->state() == ummu::chunk_state::borrowed && req->host->ops != nullptr &&
        req->host->ops->borrow_map_commit != nullptr) {
        vm_interval mi{};
        mi.vpn    = cvirt >> 12;
        mi.ppn    = ppn;
        mi.npages = (hi - lo) >> 12;
        mi.access = mreq.prot;
        vm_map_stats_t est{};
        KURD_t ek = req->as->enable_low_half_vm_interval(mi, &est);
        if (!req->host->ops->borrow_map_commit(req->host, c, est.pte_new)) {
            /* 只撤销本次新写入的 PTE（pte_new>0）；pte_new==0 表示别人已写，
             * 不替其做无记账的 disable，交由源失效的 filtered unmap 清。 */
            if (est.pte_new > 0) {
                vm_unmap_stats_t ust{};
                (void)req->as->disable_low_half_vm_interval(mi, &ust);
                (void)req->as->invalidate_low_half_range(mi.vpn, mi.npages);
            }
            ummu_chunk_put(req->host, c, 0);
            asm volatile("pause" ::: "memory");
            continue;
        }
        if (res != nullptr) res->pages_new = est.pte_new;
        return ek;
    }

    ummu_chunk_map_result local{};
    KURD_t mk = ummu_chunk_map(&mreq, res != nullptr ? res : &local);
    /* S4：写 fault 落到「已 owned 但 PTE 仍只读」的竞态页（无旧 alias 可撤，
     * 例如并发 CoW winner 已提交但其它线程的旧只读 PTE/TLB 仍在）：enable
     * 只重写 PTE 不会自动失效已缓存的只读 TLB 项，必须在锁外补一次定向
     * TLB 失效，否则用户重试会无限重入 present 写 fault。map_count 由
     * enable 的 pte_new（真实覆盖变化口径）维护，不重复计数。 */
    if (private_write && !had_old_alias) {
        (void)req->as->invalidate_low_half_range(cvirt >> 12,
                                                 (hi - lo) >> 12);
    }
    return mk;
    }
}

/* ── 进程上下文补页（user_mem copy 路径）──
 *
 * 锁口径：只在 vm 读锁内取快照 / 回锁校验；chunk_load_or_found 与
 * AddressSpace 写 PTE 都在锁外（与 #PF 快照路径一致，不引入
 * process_vm_table.lock → AddressSpace::lock 的新锁序）。
 * host 用 ummu_host_get 保活跨锁；munmap 竞态由回锁校验 + host pin 兜底。
 */
KURD_t ummu_ensure_page(process* p, uint64_t vaddr, bool for_write)
{
    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        return ensure_efault_kurd();
    }

    const uint64_t va = vaddr & ~0xFFFull;

    content_host_t* host = nullptr;
    uint64_t host_off = 0;
    uint64_t bytes    = 0;
    uint64_t vbase    = 0;
    uint64_t vend     = 0;
    pgaccess prot{};

    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        ummu_interval_t* iv = p->vm->find_by_vaddr(va);
        if (iv == nullptr || iv->fault == nullptr) {
            return ensure_efault_kurd();   /* 未映射 / 本 VMA 不可缺页 */
        }
        binding_t* b = iv->find_binding(va);
        if (b == nullptr) {
            return ensure_efault_kurd();
        }

        host     = b->host;
        host_off = b->host_off;
        bytes    = b->bytes;
        vbase    = b->vbase;
        vend     = iv->vend;
        prot     = iv->prot;

        KURD_t hk{};
        if (error_kurd(ummu_host_get(host, hk))) {
            return hk;
        }
    }

    /* 写方向：VMA 权限必须可写。只读映射（含未落地的匿名只读页）→ EFAULT，
     * 不补页。与 user_mem 既有「写只读页 = EFAULT」口径一致。 */
    if (for_write && !prot.is_writeable) {
        KURD_t pk{};
        (void)ummu_host_put(host, pk);
        return ensure_efault_kurd();
    }

    /* 回锁校验：同一 VA 仍指向同一 binding（vbase / host / host_off /
     * bytes / vend 全一致），否则说明期间发生 munmap / 重映射 → EFAULT。 */
    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        ummu_interval_t* iv = p->vm->find_by_vaddr(va);
        binding_t* b = (iv != nullptr) ? iv->find_binding(va) : nullptr;
        const bool same = (iv != nullptr && b != nullptr &&
                           iv->vend == vend &&
                           b->vbase == vbase &&
                           b->host == host &&
                           b->host_off == host_off &&
                           b->bytes == bytes);
        if (!same) {
            KURD_t pk{};
            (void)ummu_host_put(host, pk);
            return ensure_efault_kurd();
        }
    }

    ummu_faultin_req req{};
    req.as          = p->as;
    req.host        = host;
    req.vbase       = vbase;
    req.bytes       = bytes;
    req.host_off    = host_off;
    req.vend        = vend;
    req.vaddr       = vaddr;
    req.prot        = prot;
    req.write_fault = for_write;

    KURD_t k = ummu_faultin_page(&req, nullptr);

    KURD_t pk{};
    (void)ummu_host_put(host, pk);
    return k;
}

/* ════════════════════════════════════════════════════════════════════════
 * content_host 版创建 / 释放（装载 / 映射用）
 *
 *   zero 走 host_alloc_raw（`new pure_mem_t{}`，全局 operator new = kemalloc），
 *   返回 host 内嵌指针（refcount=1 的创建引用）。装载方 bind 成功后用
 *   ummu_host_put 放弃创建引用；归零由 host.lock 保护的 refcount 驱动，
 *   delete 归还。
 *
 *   · zero ：ANON，窗口 [0, bytes)，页全部懒分配为零（BSS / 栈 / mmap）。
 * H-5 起 H1 image / seed 入口已淘汰；文件背衬走 Inode / private_file_t。
 * ════════════════════════════════════════════════════════════════════════ */
content_host_t* ummu_host_zero_create(uint64_t bytes, KURD_t& kurd)
{
    if (!g_ummu_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return nullptr;
    }
    if (bytes == 0) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return nullptr;
    }

    pure_mem_t* p = host_alloc_raw();
    if (p == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NO_MEMORY);
        return nullptr;
    }

    p->flags             = UMMU_PROXY_ANON;
    p->host.window_size  = bytes;
    p->host.klass        = CONTENT_ANON;
    p->host.ops          = &g_pure_mem_ops;

    if (!host_publish(p)) {
        delete p;
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_CREATE,
                          UMMU_ERR::REASONS::NO_MEMORY);
        return nullptr;
    }
    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_CREATE);
    return &p->host;
}

KURD_t ummu_host_put(content_host_t* host, KURD_t& kurd)
{
    if (host == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!g_ummu_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::NOT_INITIALISED);
        return kurd;
    }

    /* 通用宿主释放：不假设具体宿主类型；refcount 递减与归零判定在同一
     * host.lock 临界区内原子完成，归零后先放锁再调 ops->release（锁外）。 */
    bool underflow = false;
    const bool became_zero = host_unref_became_zero(host, &underflow);
    if (underflow) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!became_zero) {
        kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_DESTROY);
        return kurd;
    }
    if (host->ops == nullptr || host->ops->release == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::PROXY_DESTROY,
                          UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    host->ops->release(host);
    kurd = ummu_success(UMMU_ERR::EVENTS::PROXY_DESTROY);
    return kurd;
}

/* ════════════════════════════════════════════════════════════════════════
 * ummu_init — 幂等初始化
 *
 *   H1-d 起不再分配任何固定槽池：proxy 走 kemalloc（`new`）。本函数只剩
 *   「置就绪标志」，首次成功后再次调用直接返回成功。
 *   单线程 bring-up 上下文调用；不做并发保护（v0.0.0 约定）。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_init(KURD_t& kurd)
{
    g_ummu_ready = true;
    kurd = ummu_success(UMMU_ERR::EVENTS::INIT);
    return kurd;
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
 * bind / unbind / interval split
 *
 *   bind：逐节点 new（kpool 堆，绝不可放进可扩容数组——双侵入链会悬空）；
 *         先按 vbase 升序插入 interval->bindings，再 host_ref（host.lock），
 *         最后持 proxy.host.lock 把同一节点链进 proxy->host.rmap。失败逆序回滚。
 *
 *   【锁序 / 不嵌套】process_vm_table.lock > pure_mem_t.lock。
 *   host_ref/host_unref 内部只取 host.lock，调用时不得已持同一把锁：
 *   bind 里先 ref（独立临界区）再单独进 rmap 锁块；unbind 里先出 rmap 锁块
 *   再 unref。refcount 增减与 rmap 修改同锁，但不递归取锁。
 *
 *   unbind：从两条链摘除并 delete 节点，再放弃绑定引用（ref--）；归零则
 *   在 host.lock 释放后、锁外调用 host->ops->release（不 cast 具体宿主）。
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
    /* I3：binding ⊆ host 窗口。优先走宿主自己的 range_ok（inode 按 i_size，
     * 忽略 window_size）；未提供时回退到溢出安全的 window_size 检查。
     * D1/R-01：range_ok 失败后再尝试可选 range_page_ok（inode host 的页粒度
     * 窗口校验：只查页对齐/无溢出，不按 i_size 截断，允许越 EOF 映射）。 */
    bool range_ok = false;
    if (host->ops != nullptr && host->ops->range_ok != nullptr) {
        range_ok = host->ops->range_ok(host, host_off, bytes);
    } else {
        range_ok = (host_off <= host->window_size &&
                    bytes <= host->window_size - host_off);
    }
    if (!range_ok && host->ops != nullptr &&
        host->ops->range_page_ok != nullptr) {
        range_ok = host->ops->range_page_ok(host, host_off, bytes);
    }
    if (!range_ok) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::OUT_OF_RANGE);
        return kurd;
    }
    /* 映射层按页粒度裁剪（fault / unmap 都从 binding 起点换回 VA），所以
     * vbase / host_off 必须 4K 对齐；bytes 允许是页内尾巴（PT_LOAD 末段）。 */
    if (((vbase | host_off) & 0xFFFull) != 0) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!g_ummu_ready) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::NOT_INITIALISED);
        return kurd;
    }
    binding_t* node = new binding_t{};
    if (node == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::NO_MEMORY);
        return kurd;
    }
    node->vbase          = vbase;
    node->bytes          = bytes;
    node->host_off      = host_off;
    node->host           = host;
    node->owner_interval = iv;

    /* interval->bindings 无自锁：调用方（process_vm_table 写锁）保证串行。 */
    if (!iv->bindings.insert_sorted<binding_vbase_cmp>(*node)) {
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND,
                          UMMU_ERR::REASONS::DUPLICATE_VBASE);
        return kurd;
    }

    /* 绑定引用 +1（host.lock；与后续 rmap 锁块分开，不递归取锁）。 */
    if (!host_ref(host)) {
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
        (void)host_unref(host);      /* 回滚绑定引用 */
        delete node;
        kurd = ummu_error(UMMU_ERR::EVENTS::BIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    kurd = ummu_success(UMMU_ERR::EVENTS::BIND);
    return kurd;
}

KURD_t ummu_unbind_node(binding_t* node, KURD_t& kurd)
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

    if (h == nullptr) {
        kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
        return kurd;
    }

    /* 放弃一个绑定引用；refcount 递减与归零判定在同一 host.lock 内原子完成
     * （上面 rmap 锁块已退出），归零后的释放经 host->ops->release 在锁外调用。 */
    bool underflow = false;
    const bool became_zero = host_unref_became_zero(h, &underflow);
    if (underflow) {
        /* 未持有的引用：refcount==0 还来 unbind，属内部账目错。
         * KURD 细分（PROXY_REF_UNDERFLOW）待设计方编排，这里先复用现有 reason。 */
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    if (!became_zero) {
        kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
        return kurd;
    }
    if (h->ops == nullptr || h->ops->release == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }
    h->ops->release(h);
    kurd = ummu_success(UMMU_ERR::EVENTS::UNBIND);
    return kurd;
}

KURD_t ummu_unbind_all(ummu_interval_t* iv, KURD_t& kurd)
{
    if (iv == nullptr) {
        kurd = ummu_error(UMMU_ERR::EVENTS::UNBIND, UMMU_ERR::REASONS::INVALID_PARAM);
        return kurd;
    }

    /* 边摘边取：front() 每次给出当前链首，unbind_node 会把节点摘掉并 delete。 */
    while (binding_t* node = iv->bindings.front()) {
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
 *   · vbase < X < vbase+bytes：左原地缩短，右新建节点（host_off 平移，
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
            binding_t* n = right->bindings.front();
            (void)right->bindings.erase(*n);
            n->owner_interval = iv;
            (void)iv->bindings.insert_sorted<binding_vbase_cmp>(*n);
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
        binding_t* b = iv->bindings.back();
        if (b->vbase < X) break;
        (void)iv->bindings.erase(*b);
        b->owner_interval = right;
        if (!right->bindings.insert_sorted<binding_vbase_cmp>(*b)) {
            /* 键唯一且节点已摘链，理论不可达；兜底放回后整体回滚。 */
            b->owner_interval = iv;
            (void)iv->bindings.insert_sorted<binding_vbase_cmp>(*b);
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::DUPLICATE_VBASE);
            return nullptr;
        }
    }

    /* 2) 跨 X 的 binding：[V, V+B) → 左 [V, X) 原地缩短 + 右 [X, V+B) 新建。 */
    binding_t* cross = iv->bindings.empty() ? nullptr : iv->bindings.back();
    if (cross != nullptr && cross->vbase < X &&
        cross->vbase + cross->bytes > X) {
        const uint64_t left_bytes = X - cross->vbase;
        binding_t* rn = new binding_t{};
        if (rn == nullptr) {
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::NO_MEMORY);
            return nullptr;
        }
        rn->vbase          = X;
        rn->bytes          = cross->vbase + cross->bytes - X;
        rn->host_off      = cross->host_off + left_bytes;
        rn->host           = cross->host;
        rn->owner_interval = right;

        /* 先链 interval（右半），再 host_ref（host.lock 独立临界区），
         * 再 host.lock 推 rmap；与 ummu_bind 同序，失败逆序回滚。 */
        if (!host_ref(cross->host)) {
            delete rn;
            rollback();
            kurd = ummu_error(UMMU_ERR::EVENTS::INTERVAL_CREATE,
                              UMMU_ERR::REASONS::NO_MEMORY);
            return nullptr;
        }
        cross->bytes = left_bytes;

        if (!right->bindings.insert_sorted<binding_vbase_cmp>(*rn)) {
            cross->bytes += rn->bytes;
            (void)host_unref(cross->host);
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
            (void)host_unref(cross->host);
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
 * 空洞清扫
 * ════════════════════════════════════════════════════════════════════════ */

/* ── 空洞清扫（草案 §7.4）──
 *
 * C = ∪ [n.host_off, n.host_off+n.bytes)，H = [0,window_size) \ C。
 * 收集落在 H 里的 chunk，锁内从 pages 摘链，锁外交给 retire_chunk：
 * anon 释放物理页 + delete 记录，file 只 delete 记录（背衬不归 proxy）。
 *
 * 复杂度：每批扫一遍 pages × 每条 rmap（O(|pages|·|rmap|)）后擦除至多
 * kBatch 个，直到没有新的孤儿；页数很小，接受这种简单实现（XArray 也不能
 * 边遍历边 erase，所以必须先收集副本、再按 key 擦除）。
 */
void ummu_proxy_sweep_holes(content_host_t* host)
{
    if (host == nullptr) return;

    /* 0.2.2 收口（R-08）：
     *   · CONTENT_INODE：共享页缓存，洞里的 chunk 仍属于 inode 缓存，
     *     sweep 不释放任何 chunk，直接返回；
     *   · CONTENT_ANON：匿名宿主，孤儿 chunk 回收物理帧 + delete 记录，
     *     并回扣 anon obs 账本；
     *   · CONTENT_PRIVATE_FILE：私有窗口，孤儿 chunk 已无 binding 覆盖且
     *     PTE/pin 已撤，回收其物理帧（retire_chunk 只对 RESIDENT 帧 free，
     *     不把非驻留槽编码当帧 free）+ delete 记录；不产生 tmpfs 计费动作，
     *     也不回扣 anon obs（private_file 帧不进 anon 账本）。
     * 其它 klass（BLOCK 等）本路径不处理。用 klass 判断，通用树访问经
     * content_host_tree()，不再回投 pure_mem_t。 */
    if (host->klass == CONTENT_INODE) return;
    if (host->klass != CONTENT_ANON && host->klass != CONTENT_PRIVATE_FILE)
        return;
    const bool is_anon = (host->klass == CONTENT_ANON);
    content_tree* tree = content_host_tree(host);
    constexpr uint32_t kBatch = 32;

    for (;;) {
        chunk* retired[kBatch];
        uint32_t n = 0;
        {
            /* 锁内只摘链：先收集孤儿指针，再按 key 擦除。
             * 不能边 for_each 边 erase（XArray 遍历游标会失效），所以先收集副本、
             * 再逐个 erase；erase 返回被摘下的 chunk*，即锁外要 retire 的对象。 */
            spinlock_interrupt_about_guard g(host->lock);
            chunk* victims[kBatch];
            uint64_t victim_keys[kBatch];
            uint32_t vn = 0;
            tree->pages.for_each([&](uint64_t off, chunk& c) {
                /* 被 pin 的页（DMA 或 #PF 在途映射）不许回收；本轮跳过，
                 * unpin 后的下一次 sweep 再判断。 */
                if (c.pin_count != 0) return true;
                /* R-05：仍挂着 PTE（map_count != 0）的页同样不许当孤儿回收；
                 * 正常路径应在撤 PTE 时已精确扣减到 0。 */
                if (c.map_count != 0) return true;
                /* 被借用引用的源 chunk 不许回收（异常/并发保护）。 */
                if (c.borrow_count != 0) return true;
                if (proxy_rmap_covers(host, off)) return true;
                victim_keys[vn] = off;
                victims[vn++] = &c;
                return vn < kBatch;
            });
            if (vn == 0) break;

            for (uint32_t i = 0; i < vn; ++i) {
                /* victims[i] 在 erase 前有效；erase 后旧指针作废，用返回的 old。
                 * erase 返回 null 理论上不可达（刚在锁内看到过），跳过不碰野指针。 */
                (void)victims;
                chunk* old = tree->pages.erase(victim_keys[i]);
                if (old != nullptr) {
                    if (old->state() == ummu::chunk_state::borrowed) {
                        old->add_flag(ummu::chunk_flags::kDetached);
                    }
                    retired[n++] = old;
                }
            }
        }

        /* 锁外做重活：物理页 free + delete 记录，与「锁内只摘链、锁外重活」
         * 的既有模式一致（FreePagesAllocator 不睡眠，但这里避免长临界区）。
         * BORROWED 绝不 free 源帧：经宿主可选回调归还源 borrow_count 后
         * delete 记录（旧 host 无回调时仅 delete，同样不 free）。 */
        uint64_t freed = 0;
        for (uint32_t i = 0; i < n; ++i) {
            chunk* c = retired[i];
            if (c == nullptr) continue;
            if (c->state() == ummu::chunk_state::borrowed) {
                if (host->ops != nullptr &&
                    host->ops->retire_borrowed != nullptr) {
                    host->ops->retire_borrowed(host, c);
                } else {
                    delete c;
                }
                continue;
            }
            freed += retire_chunk(c, /*free_physical=*/true);
        }
        if (is_anon) obs_anon_free(obs_current_process(), freed);
    }
}
