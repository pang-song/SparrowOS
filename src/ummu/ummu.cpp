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
#include "ummu/chunk_account.h"
#include "ummu/ensure.h"
#include "ummu/swap.hpp"   /* swap_decode_area（0.2.3 swapoff 冻结查询前解 area） */

#include <stdint.h>
#include <cerrno>

#include "memory/FreePagesAllocator.h"
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"

#include "Scheduler/process.h"   /* ummu_ensure_page：process / vm / as */
#include "Scheduler/bq_system.h" /* bq_pop_all / bq_flush_pending（page_wait 唤醒） */
#include "Scheduler/kthread_abi.h" /* block_if_equal（page_wait 序数法） */

/* swap.cpp 定义的强符号；宿主单测可不链接 swap.cpp，弱声明解析为 nullptr。 */
extern "C" int swap_engine_swapin_sync(chunk* c, content_host_t* h,
                                       page_state_t ps)
    __attribute__((weak));
extern "C" int swap_engine_swapout_sync(chunk* c, content_host_t* h,
                                        page_state_t ps)
    __attribute__((weak));
/* 阶段6：调用方已原子拿好 kOnDma latch 的 latched 两阶段入口（失败负责清
 * latch + 唤醒 page_wait；成功由引擎提交/还槽/放帧）。 */
extern "C" int swap_engine_swapin_latched_sync(chunk* c, content_host_t* h,
                                               page_state_t ps, uint32_t gen)
    __attribute__((weak));
extern "C" int swap_engine_swapout_latched_sync(chunk* c, content_host_t* h,
                                                page_state_t ps, uint32_t gen)
    __attribute__((weak));
/* 0.2.3 swapoff 冻结查询桥：返回 0 时 *out_swapping 表示该 area 是否正在
 * swapoff（两次短叶锁 global→storage，互不嵌套）；宿主单测未链接 swap.cpp 时
 * 弱符号解析为 nullptr → 视为未冻结，保持既有行为。 */
extern "C" int swap_engine_area_swapping_off(uint8_t area_id, bool* out_swapping)
    __attribute__((weak));

#include "user/user_obs.h"   /* anon 页观测账本（每进程 mem_obs） */

/* content_tree::page_wait 完成侧 helper（0.2.3 R2.2 序数法）：
 * 锁内 bump page_seq 一次 + bq_pop_all，出锁 bq_flush_pending；>64 等待者
 * 分多批弹出，page_seq 只在首批 bump 一次。调用方线程态 IF=1、不持
 * host.lock / 任何 IF=0 自旋锁（本函数只用队列锁再出锁 flush）。 */
void content_page_wake_all(content_tree* tree) noexcept
{
    if (tree == nullptr) return;
    blocked_tasks_clamps_t batch;
    bool bumped = false;
    for (;;) {
        bool more = false;
        {
            spinlock_interrupt_about_guard g(tree->page_wait.lock);
            if (!bumped) {
                ++tree->page_seq;
                bumped = true;
            }
            bq_pop_all(&tree->page_wait, &batch);
            more = !tree->page_wait.inner.empty();
        }
        bq_flush_pending(&batch);
        if (!more) break;
    }
}

namespace {

/* ── UMMU 元数据层错误语言：标准负 errno（见 ummu/ummu.h 各接口契约）──
 * AddressSpace / FreePagesAllocator 已迁为 int rc（0 成功 / 负 errno 失败），
 * 这里直接按契约检查 rc<0 并归并为 -EIO / 跳过分配重试。 */

/* ── UMMU 初始化状态：POD 标志，不分配任何池 ── */
bool g_ummu_ready = false;

/* ── 0.2.3 阶段6 R1：全局单调 bind_id（0 保留；vm.lock 写临界区内分配）── */
uint64_t g_next_bind_id = 1;

inline uint64_t bind_id_next()
{
    return __atomic_fetch_add(&g_next_bind_id, 1ull, __ATOMIC_RELAXED);
}

/* 前向声明：定义在文件后段 unmap/snapshot 辅助区（同一匿名命名空间）。 */
bool chunk_matches_unmap_filter(const chunk& c,
                                ummu_unmap_chunk_filter_t filter);
bool rmap_binding_version_ok_locked(content_host_t* host, uint64_t bind_id,
                                    uint64_t vbase, uint64_t bytes,
                                    uint64_t host_off);
int unmap_range_filtered_impl(content_host_t* host,
                              uint64_t host_off_start,
                              uint64_t host_off_end,
                              ummu_unmap_chunk_filter_t filter,
                              ummu_unmap_result* res,
                              bool* out_version_changed);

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
    p->own_refcount  = 1;
    p->host.refcount = &p->own_refcount;   /* 绑定到自身真实计数器 */
    p->tree.host     = &p->host;   /* 非拥有反指；kswapd 据此取 ops */
    /* 纯匿名树走 swapout（publish 前定值，之后只读）。 */
    p->tree.reclaim_policy = CONTENT_RECLAIM_SWAPOUT;
    return p;
}

bool host_publish(pure_mem_t* p)
{
    if (p == nullptr) return false;
    return tree_registry_add(&p->tree);
}

bool host_ref(content_host_t* h)
{
    if (h == nullptr || h->refcount == nullptr) return false;
    spinlock_interrupt_about_guard g(h->lock);
    if (h->dying) return false;
    /* 统一计数可能被 VFS 侧（INODE/BLOCK）原子增减，这里一律用原子操作。 */
    const uint64_t cur = __atomic_load_n(h->refcount, __ATOMIC_ACQUIRE);
    if (cur == UINT64_MAX) return false;
    /* S4 refcount 0↔回升窗口：ANON/PRIVATE 宿主 refcount==0 表示已进入
     * release 尾声，禁止重新借尸还魂；INODE/BLOCK 宿主 0 是正常活态（由
     * VFS i_count/i_nlink 决定生命周期，bdev 共享 inode 同样由表持引用），
     * 允许 MAP_SHARED binding / 快照 0→1（0.2.2.5 S5 真实盘 mmap 验收发现：
     * 原实现只放 INODE，bdev host 首次 ummu_bind 被拒 → mmap ENOMEM）。 */
    if (cur == 0 && h->klass != CONTENT_INODE &&
        h->klass != CONTENT_BLOCK) return false;
    __atomic_add_fetch(h->refcount, 1ull, __ATOMIC_ACQ_REL);
    return true;
}

/* 原子 unref + 归零判定；调用方据此在锁外调用 ops->release。 */
bool host_unref_became_zero(content_host_t* h, bool* underflow)
{
    if (underflow != nullptr) *underflow = false;
    if (h == nullptr || h->refcount == nullptr) {
        if (underflow != nullptr) *underflow = true;
        return false;
    }
    spinlock_interrupt_about_guard g(h->lock);
    if (__atomic_load_n(h->refcount, __ATOMIC_ACQUIRE) == 0) {
        if (underflow != nullptr) *underflow = true;
        return false;
    }
    return __atomic_sub_fetch(h->refcount, 1ull, __ATOMIC_ACQ_REL) == 0;
}

bool host_unref(content_host_t* h)
{
    bool underflow = false;
    (void)host_unref_became_zero(h, &underflow);
    return !underflow;
}

/* 放弃一个 host 引用；归零时在 host.lock 外调用 ops->release。
 * 返回 0 成功（含未归零），-EINVAL 下溢/缺 release 回调。 */
int host_unref_and_release(content_host_t* h)
{
    if (h == nullptr) return -EINVAL;
    bool underflow = false;
    const bool became_zero = host_unref_became_zero(h, &underflow);
    if (underflow) return -EINVAL;
    if (!became_zero) return 0;
    if (h->ops == nullptr || h->ops->release == nullptr) return -EINVAL;
    h->ops->release(h);
    return 0;
}

/* ── pure_mem_t 的释放钩子（host.ops->release；调用前 refcount 必须已是 0）──
 *
 * 顺序（草案 §10 / uelf_three_host_lazy_load_draft §5.5）：锁内摘 chunk →
 * 锁外统一状态分派（ummu_chunk_release：RESIDENT 放帧 / SWAPPED 还槽 /
 * BORROWED 不碰源帧）→ 删记录 → pages.clear → 出注册表 → delete。
 * 锁内不做 FPA / storage lock / 睡眠；在途 kOnDma/FAULTING 在锁外经
 * ummu_chunk_release_wait（线程态 IF=1，page_wait 序数法）等待后再重试。
 * 若调用方处于 IF=0 且有在途 chunk，无法安全睡眠：保守返回保留宿主对象
 * （宁可泄漏也不 UAF；正常 teardown 均为线程态 IF=1）。
 * rmap 必须已空（refcount==0 正常意味着没有 binding；这里仍显式复核，
 * 不静默吞掉悬空反查链）。
 * 本回调由 ummu_host_put / ummu_unbind_node 在 host.lock 释放后、锁外调用。 */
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
        if (host_refcount_load(&proxy->host) != 0 ||
            !proxy->host.rmap.empty()) return;
    }

    constexpr uint32_t kBatch = 32;
    for (;;) {
        chunk* detached[kBatch];
        uint64_t keys[kBatch];
        uint32_t n = 0;
        bool saw_busy = false;

        {
            spinlock_interrupt_about_guard g(proxy->host.lock);
            /* XArray for_each 期间禁止 erase：先按 key 收集，再逐条摘除。 */
            tree.pages.for_each([&](uint64_t off, chunk& c) {
                if (n >= kBatch) return false;
                if (chunk_is_busy(c)) {
                    saw_busy = true;
                    return true;
                }
                keys[n] = off;
                detached[n] = &c;
                ++n;
                return true;
            });
            for (uint32_t i = 0; i < n; ++i) {
                chunk* old = tree.pages.erase(keys[i]);
                detached[i] = old;
            }
        }

        for (uint32_t i = 0; i < n; ++i) {
            chunk* c = detached[i];
            if (c == nullptr) continue;
            ummu_chunk_release_info info{};
            const int rc = ummu_chunk_release(&proxy->host, c, nullptr, &info);
            if (rc != 0) {
                /* fail-closed（SWAPPED 还槽失败等）：记录未删，放回树里并保留
                 * 宿主对象；本回调无错误返回，不能 delete 宿主（会丢记录/槽）。 */
                spinlock_interrupt_about_guard g(proxy->host.lock);
                if (tree.pages.find(keys[i]) != c)
                    (void)tree.pages.insert(keys[i], c);
                return;
            }
            if (info.status != ummu_chunk_release_status::released) {
                /* 摘链后才发现 busy（并发注入的防御路径）：放回树里留待下一轮 */
                spinlock_interrupt_about_guard g(proxy->host.lock);
                if (tree.pages.find(keys[i]) != c)
                    (void)tree.pages.insert(keys[i], c);
                saw_busy = true;
                continue;
            }
            freed_pages += info.released_pages;
        }

        if (n != 0) continue;   /* 可能还有下一批 */

        if (!saw_busy) {
            /* 确认已无条目（正常收敛为空）。 */
            bool empty = false;
            {
                spinlock_interrupt_about_guard g(proxy->host.lock);
                empty = (tree.pages.nr_entries() == 0);
            }
            if (empty) break;
            continue;
        }

        /* 只剩在途 chunk：找 offset 在锁外等待（线程态 IF=1）。 */
        uint64_t busy_off = 0;
        bool has_busy = false;
        {
            spinlock_interrupt_about_guard g(proxy->host.lock);
            tree.pages.for_each([&](uint64_t off, chunk& c) {
                if (chunk_is_busy(c)) {
                    busy_off = off;
                    has_busy = true;
                    return false;
                }
                return true;
            });
        }
        if (!has_busy) continue;
        const int wr = ummu_chunk_release_wait(&proxy->host, busy_off);
        if (wr < 0) return;   /* IF=0 不能睡：保留宿主，避免 UAF/删在途记录 */
    }

    {
        spinlock_interrupt_about_guard g(proxy->host.lock);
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

/* ── sweep O(N) 辅助：把 rmap 窗口合并成有序不交区间的覆盖表 ──
 * 调用方持 host.lock。最多收 kMaxSweepCover 段；超出返回 false 让调用方
 * 回退到逐条 proxy_rmap_covers（保护正确性，不静默漏判）。窗口按
 * [host_off, host_off+bytes) 语义，与 binding 校验一致无回绕。 */
struct sweep_cover_t {
    uint64_t lo;
    uint64_t hi;
};
constexpr uint32_t kMaxSweepCover = 32;

bool sweep_cover_locked(content_host_t* host,
                        sweep_cover_t* out, uint32_t* out_n)
{
    uint32_t n = 0;
    for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
        const binding_t& b = *it;
        if (b.bytes == 0) continue;
        const uint64_t lo = b.host_off;
        uint64_t hi = lo + b.bytes;
        if (hi < lo) hi = UINT64_MAX;   /* 饱和兜底（绑定校验已排除回绕） */

        uint32_t i = 0;
        while (i < n && out[i].hi < lo) ++i;
        if (i < n) {
            if (lo < out[i].lo) out[i].lo = lo;
            if (hi > out[i].hi) out[i].hi = hi;
            uint32_t j = i + 1;
            while (j < n && out[j].lo <= out[i].hi) {
                if (out[j].hi > out[i].hi) out[i].hi = out[j].hi;
                ++j;
            }
            for (uint32_t k = j; k < n; ++k) out[i + 1 + (k - j)] = out[k];
            n -= (j - i - 1);
            continue;
        }
        if (n >= kMaxSweepCover) return false;
        out[n].lo = lo;
        out[n].hi = hi;
        ++n;
    }
    *out_n = n;
    return true;
}

bool sweep_cover_contains(const sweep_cover_t* covers, uint32_t n, uint64_t off)
{
    for (uint32_t i = 0; i < n; ++i) {
        if (off < covers[i].lo) return false;
        if (off < covers[i].hi) return true;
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
    (void)ummu_tree_registry_init(kTreeRegistryDefaultShards);
    return __atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE) != nullptr;
}

/* anon 预取 order 上限：默认 3（32 KiB，content_tree_draft §3.2 的目标粒度）。
 * 宿主单测可调 ummu_anon_max_order_set(0) 退回逐页分配（确定性语义）。 */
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
 * 返回值契约（host.h）：成功返回 0 且 *out 为已 pin 的 chunk；失败返回负
 * errno 且 *out = nullptr（-EINVAL 参数 / -EFAULT 未 backing / -ENOMEM 分配）。 */
int pure_mem_chunk_load_or_found(content_host_t* h, uint64_t off,
                                chunk** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (h == nullptr || h->klass != CONTENT_ANON) return -EINVAL;
    if ((off & 0xFFFull) != 0 || off >= h->window_size) return -EINVAL;

    /* host 是 pure_mem_t 的首成员（偏移 0）：直接回投，不再有 proxy 反指。 */
    pure_mem_t* p = host_as_pure_mem(h);

    for (;;) {
        chunk* hit_chunk = nullptr;
        bool saw_busy_or_nonresident = false;
        {
            spinlock_interrupt_about_guard g(p->host.lock);
            chunk* hit = p->tree.pages.find(off);
            if (hit != nullptr) {
                if (hit->state() == ummu::chunk_state::resident &&
                    hit->real_address != 0 &&
                    !hit->has_flag(ummu::chunk_flags::kOnDma)) {
                    ++hit->pin_count;       /* 交出引用：调用方负责 put */
                    chunk_mark_accessed(hit);
                    hit_chunk = hit;
                } else if (hit->state() == ummu::chunk_state::borrowed) {
                    return -EFAULT;         /* 匿名树不应出现 BORROWED alias */
                } else {
                    saw_busy_or_nonresident = true;
                }
            }
        }
        if (hit_chunk != nullptr) {
            *out = hit_chunk;
            return 0;
        }
        if (saw_busy_or_nonresident) {
            const int wr = ummu_host_wait_page_ready(&p->host, off);
            if (wr < 0) return wr;
            continue;   /* 换入/等待完成后重查快路径（pin） */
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
        bool retry_resolve = false;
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

            phyaddr_t page = 0;
            int alloc_rc = FreePagesAllocator::alloc(
                bytes, BUDDY_ALLOC_EXACT, page_state_t::user_anonymous, &page);
            if (alloc_rc < 0 || page == 0) {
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
                        hit->real_address != 0 &&
                        !hit->has_flag(ummu::chunk_flags::kOnDma)) {
                        ++hit->pin_count;
                        chunk_mark_accessed(hit);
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
                    c->add_flag(ummu::chunk_flags::kAccessed);
                    inserted = p->tree.pages.insert(base, c);
                    if (inserted) {
                        c->pin_count = 1;   /* 交出引用：调用方负责 put */
                        winner = c;
                    } else {
                        /* 竞争窗口里冒出相交邻块：记录删掉，物理页由下面还。 */
                        delete c;
                    }
                }
            }

            if (winner == nullptr) {
                (void)FreePagesAllocator::free(page, bytes, /*exact=*/true);
                if (race_nonresident) {
                    retry_resolve = true;
                    break;
                }
                continue;   /* 出现相交邻块 → 降一档重试 */
            }
            if (!inserted) {
                /* 输掉竞争：归还自己这块，返回别人已覆盖 off 的 chunk（已 pin）。 */
                (void)FreePagesAllocator::free(page, bytes, /*exact=*/true);
            } else {
                obs_anon_alloc(obs_current_process(), 1ull << o);
            }
            *out = winner;
            return 0;
        }
        if (retry_resolve) {
            const int wr = ummu_host_wait_page_ready(&p->host, off);
            if (wr < 0) return wr;
            continue;
        }
        return -ENOMEM;
    }
}

int pure_mem_mem_wiring(content_host_t* h, uint32_t budget_pages,
                        content_mem_wiring_result* out)
{
    return ummu_host_mem_wiring_common(h, budget_pages, out);
}

/* pure_mem_t 的 ops：get-or-fill + pin / 归零释放 / 窗口范围校验
 * （换出/回写/截断未落地，不保留空桩）。 */
const content_host_ops g_pure_mem_ops = {
    .chunk_load_or_found = pure_mem_chunk_load_or_found,
    .release             = pure_mem_release,
    .range_ok            = pure_mem_range_ok,
    .range_page_ok       = nullptr,   /* D1/R-01：匿名宿主只按 window_size */
    .mem_wiring          = pure_mem_mem_wiring,
};

} // namespace

/* ── 测试钩子：anon 预取 order 上限（默认 3 = 32 KiB）──
 * 只给宿主单测用；生产路径不调用。order=0 即旧的逐页行为。 */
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
int ummu_tree_registry_init(uint32_t shards)
{
    spinlock_interrupt_about_guard g(g_registry_init_lock);
    if (g_tree_registry != nullptr) return 0;

    if (shards == 0) shards = kTreeRegistryDefaultShards;
    if (shards > kTreeRegistryMaxShards) shards = kTreeRegistryMaxShards;
    shards = tree_registry_round_pow2(shards);

    tree_registry_bucket* arr = new tree_registry_bucket[shards]();
    if (arr == nullptr) return -ENOMEM;

    g_tree_registry_shards = shards;
    g_tree_registry_mask   = shards - 1;
    g_tree_registry_rng    = tree_registry_seed();
    __atomic_store_n(&g_tree_registry, arr, __ATOMIC_RELEASE);
    return 0;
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

/* ── 0.2.3 阶段 7：kswapd 逐桶存活链扫描（ref 保活，零分配）──
 *
 * 每轮只持当前桶锁，遍历该桶链表并给每个宿主取临时引用（host_ref；
 * 锁序 g_tree_registry[b].lock > content_host_t::lock，仅短原子 ref，
 * 无反向边）。已 dying / refcount 0 的 ANON/PRIVATE 由 host_ref 拒绝跳过；
 * 不持桶锁调 ops/睡眠/分配。cursor 用 (bucket, after, buckets_left) 做
 * round-robin：一次调用最多扫完一个完整轮次（out_rotation_done=true）。 */
void ummu_tree_cursor_reset(ummu_tree_cursor* cur)
{
    if (cur == nullptr) return;
    cur->bucket = 0;
    cur->after = nullptr;
    cur->buckets_left = 0;
}

int ummu_tree_registry_scan(ummu_tree_cursor* cur, content_host_t** out_hosts,
                            uint32_t cap, uint32_t* out_count,
                            bool* out_rotation_done)
{
    if (cur == nullptr || out_hosts == nullptr || out_count == nullptr ||
        cap == 0) {
        return -EINVAL;
    }
    *out_count = 0;
    if (out_rotation_done != nullptr) *out_rotation_done = false;

    tree_registry_bucket* arr =
        __atomic_load_n(&g_tree_registry, __ATOMIC_ACQUIRE);
    const uint32_t shards = __atomic_load_n(&g_tree_registry_shards,
                                            __ATOMIC_ACQUIRE);
    if (arr == nullptr || shards == 0) {
        if (out_rotation_done != nullptr) *out_rotation_done = true;
        return 0;
    }
    if (cur->bucket >= shards) {
        cur->bucket = 0;
        cur->after = nullptr;
    }
    if (cur->buckets_left == 0 || cur->buckets_left > shards) {
        cur->buckets_left = shards;
    }

    uint32_t n = 0;
    while (n < cap && cur->buckets_left > 0) {
        const uint32_t b = cur->bucket;
        {
            spintrylock_spin_interrupt_about_guard g(arr[b].lock);
            content_tree* t = arr[b].head;
            if (cur->after != nullptr) {
                content_tree* p = t;
                while (p != nullptr && p != cur->after) p = p->reg_next;
                t = (p != nullptr) ? p->reg_next : arr[b].head;
            }
            while (t != nullptr && n < cap) {
                content_tree* next = t->reg_next;
                content_host_t* h = t->host;
                if (h != nullptr && host_ref(h)) {
                    out_hosts[n++] = h;
                }
                cur->after = t;
                t = next;
            }
            if (t == nullptr) {
                cur->after = nullptr;
                cur->bucket = (b + 1u) % shards;
                --cur->buckets_left;
                if (cur->buckets_left == 0) {
                    if (out_rotation_done != nullptr)
                        *out_rotation_done = true;
                }
            }
        }
    }
    *out_count = n;
    return 0;
}

namespace {

/* 锁内按指针值身份查询私有宿主 pending 挂起表：绝不解引用 c（c 可能来自
 * 已被并发退休/delete 的 stale 快照）。返回表中仍存活的 chunk* 或 nullptr。 */
inline chunk* lookup_pending_borrowed_locked(content_host_t* host,
                                             const chunk* c)
{
    if (host == nullptr || c == nullptr || host->ops == nullptr ||
        host->ops->borrowed_pending_find_locked == nullptr) {
        return nullptr;
    }
    return host->ops->borrowed_pending_find_locked(host, c);
}

/* 锁内一次性认领可退休的 detached BORROWED alias（从 host pending 表摘除 +
 * 清 kDetached）；仅当 pin_count==0 && map_count==0 才成功。私有宿主须提供
 * pending 表回调；无表宿主保留旧的 kDetached 直判（兼容合成测试 host）。
 * 返回非空表示调用方必须在放掉 host.lock 后调用 retire_detached_borrowed。 */
inline chunk* claim_detached_borrowed_orphan_locked(content_host_t* host,
                                                    chunk* c)
{
    if (host == nullptr || c == nullptr) return nullptr;
    if (host->ops != nullptr &&
        host->ops->borrowed_pending_claim_locked != nullptr) {
        return host->ops->borrowed_pending_claim_locked(host, c);
    }
    if (c->state() != ummu::chunk_state::borrowed || c->pin_count != 0 ||
        c->map_count != 0 || !c->has_flag(ummu::chunk_flags::kDetached)) {
        return nullptr;
    }
    c->clear_flag(ummu::chunk_flags::kDetached);
    return c;
}

/* 锁外退休回调：归还源 borrow_count 并 delete（不得持 host.lock 调用）。 */
inline void retire_detached_borrowed(content_host_t* host, chunk* c)
{
    if (c == nullptr) return;
    if (host != nullptr && host->ops != nullptr &&
        host->ops->retire_borrowed != nullptr) {
        host->ops->retire_borrowed(host, c);
    } else {
        delete c;
    }
}

} // namespace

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
         * 并 delete。回调必须在 host.lock 释放后调用（不得锁内 delete/重入）。
         * 通过 claim helper 一次性取走，避免与撤 PTE 扣账路径重复退休。 */
        orphan = claim_detached_borrowed_orphan_locked(host, c);
    }
    if (orphan != nullptr) retire_detached_borrowed(host, orphan);
}

/* ── #PF 主提交：写页表 + 记账 + 解除 pin，一次完成 ──
 *
 * 锁序：AddressSpace::lock（enable 内部持写锁）先于 content_host_t::lock
 * （ummu_chunk_put 内部持）。反向（host.lock 里拿 AS.lock）禁止。
 * 嵌套的 IF=0 guard 是安全的：外层已关中断，内层保存/还原的都是 IF=0。
 *
 * 失败语义：enable 可能已经写入部分 PTE，所以无论返回什么都要 put，
 * pages_new 就是已经落进页表的页面数。 */
int ummu_chunk_map(const ummu_chunk_map_req* req,
                   ummu_chunk_map_result* res)
{
    if (res != nullptr) res->pages_new = 0;

    if (req == nullptr || req->as == nullptr || req->host == nullptr ||
        req->c == nullptr || req->npages == 0 ||
        (req->vbase & 0xFFFull) != 0 || (req->phys_base & 0xFFFull) != 0) {
        return -EINVAL;
    }

    vm_interval mi{};
    mi.vpn    = req->vbase >> 12;
    mi.ppn    = req->phys_base >> 12;
    mi.npages = req->npages;
    mi.access = req->prot;

    /* AddressSpace 自己按 4K/2M/1G 与 512 项边界分段，调用方不用再手工切。 */
    vm_map_stats_t st{};
    int en = req->as->enable_low_half_vm_interval(mi, &st);
    const bool en_failed = en < 0;

    /* D0-1「首次 writable 映射/写」：可写 PTE 落表成功后通知宿主标脏。
     * enable 返回时 AS 写锁已释放；本函数此刻不持 host.lock/i_lock/vm.lock，
     * 且 chunk 仍被调用方的 pin 钉住（紧随其后的 ummu_chunk_put 才解除），
     * 因此回调可安全解引用 c / 短取 host.lock 置 kDirty。回调约定见 host.h；
     * 未提供回调时零行为变化（tmpfs / private CoW 路径不受影响）。 */
    if (!en_failed && req->prot.is_writeable &&
        req->host->ops != nullptr &&
        req->host->ops->note_writable_map != nullptr) {
        req->host->ops->note_writable_map(req->host, req->host_off, req->c,
                                          req->npages);
    }

    /* 成败都消费 pin：失败也可能已经写入部分页表。 */
    ummu_chunk_put(req->host, req->c, st.pte_new);
    if (res != nullptr) res->pages_new = st.pte_new;
    return en_failed ? -EIO : 0;
}

/* ── S1：批量扫描宿主现成 RESIDENT chunk ──
 * 锁内只做 for_each_range 快照 + pin；BORROWED / 非驻留跳过并推进 cursor。
 * cursor 只在返回的 chunk 之后（或跳过之后）前进；达到 cap 时停在下一个
 * RESIDENT 条目的基址，下一批从该偏移继续，不重不漏。 */
int ummu_host_scan_resident(content_host_t* h,
                            uint64_t off_lo, uint64_t off_hi,
                            uint64_t* cursor,
                            ummu_resident_snap* out, uint32_t cap)
{
    if (h == nullptr || cursor == nullptr || out == nullptr || cap == 0 ||
        off_lo > off_hi || (off_lo & 0xFFFull) != 0 ||
        (off_hi & 0xFFFull) != 0) {
        return -EINVAL;
    }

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

        if (c.state() == ummu::chunk_state::resident && c.real_address != 0 &&
            !c.has_flag(ummu::chunk_flags::kOnDma)) {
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
    return static_cast<int>(n);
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
    uint64_t bind_id = 0;
    uint64_t vbase = 0;
    uint64_t bytes = 0;
    uint64_t host_off = 0;
    uint64_t vpn = 0;
    uint64_t npages = 0;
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
    if (node.host == nullptr || node.owner_vm == nullptr) return false;
    AddressSpace* as = node.owner_vm->address_space;
    if (as == nullptr) return false;
    if (node.bytes == 0) return false;

    const uint64_t b_lo = node.host_off;
    const uint64_t b_hi = dirty_align_up_sat(dirty_add_sat(node.host_off,
                                                           node.bytes));
    const uint64_t lo = b_lo > t_lo ? b_lo : t_lo;
    const uint64_t hi = b_hi < t_hi ? b_hi : t_hi;
    if (hi <= lo) return false;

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
    out->bind_id = node.bind_id;
    out->vbase = node.vbase;
    out->bytes = node.bytes;
    out->host_off = node.host_off;
    out->vpn = start_vpn;
    out->npages = end_vpn - start_vpn;
    return true;
}

constexpr uint32_t kDirtyBindBatch = 16;

/* 调用方持 host.lock：以 bind_id 升序游标（> *cursor）收集最多 cap 个
 * 与区间相交的 binding；成功输出者已 as_try_get_reclaim 保活（dying 跳过）。
 * 零分配。 */
uint32_t dirty_bind_collect_locked(content_host_t* host,
                                   uint64_t t_lo, uint64_t t_hi,
                                   uint64_t* cursor,
                                   dirty_binding_snap* out, uint32_t cap)
{
    if (host == nullptr || t_lo >= t_hi || cursor == nullptr) return 0;
    uint32_t n = 0;
    uint64_t last = *cursor;
    for (;;) {
        if (n >= cap) break;
        const binding_t* best = nullptr;
        uint64_t best_id = UINT64_MAX;
        for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
            const binding_t& b = *it;
            if (b.host != host || b.bind_id <= last || b.bind_id == 0) continue;
            if (b.bind_id < best_id) {
                best_id = b.bind_id;
                best = &b;
            }
        }
        if (best == nullptr) break;
        last = best->bind_id;
        dirty_binding_snap snap{};
        if (!dirty_binding_overlap(*best, t_lo, t_hi, &snap)) continue;
        if (snap.as == nullptr || snap.as->as_reclaim_dying()) continue;
        if (!snap.as->as_try_get_reclaim()) continue;
        out[n++] = snap;
    }
    *cursor = last;
    return n;
}

/* 回 host.lock：复核 binding 版本后按 host 偏移找覆盖该页的 RESIDENT/非
 * BORROWED chunk 置 kDirty。 */
void dirty_mark_chunk_at(content_host_t* host, uint64_t off,
                         const dirty_binding_snap& snap)
{
    if (host == nullptr) return;
    spinlock_interrupt_about_guard g(host->lock);
    if (!rmap_binding_version_ok_locked(host, snap.bind_id, snap.vbase,
                                        snap.bytes, snap.host_off)) {
        return;
    }
    content_tree* tree = content_host_tree(host);
    uint64_t found_off = 0;
    chunk* c = tree->pages.find_with_key(off, &found_off);
    if (c == nullptr) return;
    if (c->state() != ummu::chunk_state::resident || c->real_address == 0) return;
    if (c->order() > 18) return;
    const uint64_t cbytes = kDirtyScanPageSize << c->order();
    if (off < found_off || off - found_off >= cbytes) return;
    ummu::chunk_account::mark_dirty(c);
}

} // namespace

int ummu_mark_dirty_from_ptes(content_host_t* host,
                              uint64_t off_lo, uint64_t off_hi)
{
    if (host == nullptr) return -EINVAL;
    if (off_lo >= off_hi) return 0;
    const uint64_t t_lo = off_lo & ~kDirtyScanPageMask;
    const uint64_t t_hi = (off_hi == UINT64_MAX)
                              ? UINT64_MAX
                              : dirty_align_up_sat(off_hi);
    if (t_lo >= t_hi) return 0;

    bool failed = false;
    uint64_t bind_cursor = 0;
    for (;;) {
        dirty_binding_snap snaps[kDirtyBindBatch];
        uint32_t nsnaps = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            nsnaps = dirty_bind_collect_locked(host, t_lo, t_hi, &bind_cursor,
                                               snaps, kDirtyBindBatch);
        }
        if (nsnaps == 0) break;

        for (uint32_t i = 0; i < nsnaps; ++i) {
            const dirty_binding_snap& s = snaps[i];
            if (s.as == nullptr || s.npages == 0) continue;
            uint64_t vpns[kDirtyScanVpnBatch];
            uint64_t cursor = s.vpn;
            const uint64_t end_vpn = s.vpn + s.npages;
            for (;;) {
                uint32_t got = 0;
                const uint64_t before = cursor;
                int sk = s.as->scan_clear_pte_dirty(
                    s.vpn, s.npages, vpns, kDirtyScanVpnBatch, &cursor, &got);
                const bool scan_err = sk < 0;
                if (scan_err) failed = true;
                for (uint32_t j = 0; j < got; ++j) {
                    const uint64_t vpn = vpns[j];
                    const uint64_t va = vpn << 12;
                    if (va < s.vbase) continue;
                    const uint64_t off = s.host_off + (va - s.vbase);
                    dirty_mark_chunk_at(host, off, s);
                }
                if (scan_err) break;
                if (got == 0 && cursor <= before) break;
                if (cursor >= end_vpn) break;
            }
            s.as->as_put_reclaim();
        }
    }

    return failed ? -EIO : 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.3 R3.3：PTE A/D 收割（ummu_harvest_pte_ad）——零堆分配固定批次
 * 阶段6 升级：bind_id 游标 + AS 回收引用保活 + TLB ACK 后版本复核；
 * 不保留 binding/interval 裸指针；不建立 host.lock→AS 边。
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kAdScanPageSize = 4096ull;
constexpr uint64_t kAdScanPageMask = kAdScanPageSize - 1;
constexpr uint32_t kAdBindBatch = 16;
constexpr uint32_t kAdVpnBatch  = 32;

struct ad_binding_snap {
    AddressSpace* as = nullptr;
    uint64_t bind_id = 0;
    uint64_t vbase = 0;
    uint64_t bytes = 0;
    uint64_t host_off = 0;
    uint64_t vpn = 0;
    uint64_t npages = 0;
};

uint64_t ad_align_up_sat(uint64_t v)
{
    if (v > UINT64_MAX - kAdScanPageMask) return UINT64_MAX;
    return (v + kAdScanPageMask) & ~kAdScanPageMask;
}

uint64_t ad_add_sat(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

bool ad_binding_overlap(const binding_t& node, uint64_t t_lo, uint64_t t_hi,
                        ad_binding_snap* out)
{
    if (node.host == nullptr || node.owner_vm == nullptr) return false;
    AddressSpace* as = node.owner_vm->address_space;
    if (as == nullptr) return false;
    if (node.bytes == 0) return false;

    const uint64_t b_lo = node.host_off;
    const uint64_t b_hi = ad_align_up_sat(ad_add_sat(node.host_off, node.bytes));
    const uint64_t lo = b_lo > t_lo ? b_lo : t_lo;
    const uint64_t hi = b_hi < t_hi ? b_hi : t_hi;
    if (hi <= lo) return false;

    const uint64_t va_lo = node.vbase + (lo - node.host_off);
    uint64_t va_hi = node.vbase + (hi - node.host_off);
    const uint64_t bind_va_end = ad_add_sat(node.vbase, node.bytes);
    if (va_hi > bind_va_end) va_hi = bind_va_end;
    if (va_hi <= va_lo) return false;
    va_hi = ad_align_up_sat(va_hi);

    const uint64_t start_vpn = va_lo >> 12;
    const uint64_t end_vpn = va_hi >> 12;
    if (end_vpn <= start_vpn) return false;

    out->as = as;
    out->bind_id = node.bind_id;
    out->vbase = node.vbase;
    out->bytes = node.bytes;
    out->host_off = node.host_off;
    out->vpn = start_vpn;
    out->npages = end_vpn - start_vpn;
    return true;
}

uint32_t ad_bind_collect_locked(content_host_t* host,
                                uint64_t t_lo, uint64_t t_hi,
                                uint64_t* cursor,
                                ad_binding_snap* out, uint32_t cap)
{
    if (host == nullptr || t_lo >= t_hi || cursor == nullptr) return 0;
    uint32_t n = 0;
    uint64_t last = *cursor;
    for (;;) {
        if (n >= cap) break;
        const binding_t* best = nullptr;
        uint64_t best_id = UINT64_MAX;
        for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
            const binding_t& b = *it;
            if (b.host != host || b.bind_id <= last || b.bind_id == 0) continue;
            if (b.bind_id < best_id) {
                best_id = b.bind_id;
                best = &b;
            }
        }
        if (best == nullptr) break;
        last = best->bind_id;
        ad_binding_snap snap{};
        if (!ad_binding_overlap(*best, t_lo, t_hi, &snap)) continue;
        if (snap.as == nullptr || snap.as->as_reclaim_dying()) continue;
        if (!snap.as->as_try_get_reclaim()) continue;
        out[n++] = snap;
    }
    *cursor = last;
    return n;
}

/* 回 host.lock：复核 binding 版本后找覆盖该页的 live chunk 并写 A/D 摘要。
 * BORROWED 别名按 alias 自身摘要保留（源回写协议留后续阶段）。 */
void ad_apply_chunk_summary(content_host_t* host, uint64_t off,
                            bool accessed, bool dirty,
                            const ad_binding_snap& snap,
                            ummu_pte_ad_stat* stat)
{
    if (host == nullptr || (!accessed && !dirty)) return;
    spinlock_interrupt_about_guard g(host->lock);
    if (!rmap_binding_version_ok_locked(host, snap.bind_id, snap.vbase,
                                        snap.bytes, snap.host_off)) {
        return;
    }
    content_tree* tree = content_host_tree(host);
    uint64_t found_off = 0;
    chunk* c = tree->pages.find_with_key(off, &found_off);
    if (c == nullptr) return;
    if (c->order() > 18) return;
    const uint64_t cbytes = kAdScanPageSize << c->order();
    if (off < found_off || off - found_off >= cbytes) return;

    const ummu::chunk_state st = c->state();
    if (st == ummu::chunk_state::resident) {
        if (c->real_address == 0) return;
    } else if (st == ummu::chunk_state::borrowed) {
        if (chunk_borrow_source(*c) == nullptr) return;
    } else {
        return;
    }

    if (accessed) chunk_mark_accessed(c);
    if (dirty) ummu::chunk_account::mark_dirty(c);
    if (stat != nullptr) ++stat->updated_chunks;
}

} // namespace

int ummu_harvest_pte_ad(content_host_t* host, uint64_t off_lo, uint64_t off_hi,
                        ummu_pte_ad_stat* stat)
{
    if (stat != nullptr) *stat = ummu_pte_ad_stat{};
    if (host == nullptr) return -EINVAL;
    if (off_lo >= off_hi) return 0;

    const uint64_t t_lo = off_lo & ~kAdScanPageMask;
    const uint64_t t_hi = (off_hi == UINT64_MAX)
                              ? UINT64_MAX
                              : ad_align_up_sat(off_hi);
    if (t_lo >= t_hi) return 0;

    bool failed = false;
    uint64_t bind_cursor = 0;
    for (;;) {
        ad_binding_snap snaps[kAdBindBatch];
        uint32_t nsnaps = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            nsnaps = ad_bind_collect_locked(host, t_lo, t_hi, &bind_cursor,
                                            snaps, kAdBindBatch);
        }
        if (nsnaps == 0) break;

        for (uint32_t i = 0; i < nsnaps; ++i) {
            const ad_binding_snap& s = snaps[i];
            if (s.as == nullptr || s.npages == 0) continue;

            uint64_t vpns[kAdVpnBatch];
            uint8_t bits[kAdVpnBatch];
            uint64_t cursor = s.vpn;
            const uint64_t end_vpn = s.vpn + s.npages;
            for (;;) {
                uint32_t got = 0;
                const uint64_t before = cursor;
                int sk = s.as->scan_clear_pte_ad(
                    s.vpn, s.npages, vpns, bits, kAdVpnBatch, &cursor, &got);
                const bool scan_err = sk < 0;
                if (scan_err) failed = true;
                if (stat != nullptr && cursor > before) {
                    stat->scanned_pages += cursor - before;
                }
                for (uint32_t j = 0; j < got; ++j) {
                    const uint64_t vpn = vpns[j];
                    const uint8_t b = bits[j];
                    const bool a = (b & PTE_AD_ACCESSED) != 0;
                    const bool d = (b & PTE_AD_DIRTY) != 0;
                    if (stat != nullptr) {
                        if (a) ++stat->accessed_pages;
                        if (d) ++stat->dirty_pages;
                    }
                    const uint64_t va = vpn << 12;
                    if (va < s.vbase) continue;
                    const uint64_t off = s.host_off + (va - s.vbase);
                    ad_apply_chunk_summary(host, off, a, d, s, stat);
                }
                if (scan_err) break;
                if (got == 0 && cursor <= before) break;
                if (cursor >= end_vpn) break;
            }
            s.as->as_put_reclaim();
        }
    }

    return failed ? -EIO : 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.3 阶段5：page_wait 被动换入 helper + 公共 CLOCK / mem_wiring
 * ════════════════════════════════════════════════════════════════════════ */

int ummu_host_wait_page_ready(content_host_t* host, uint64_t off)
{
    if (host == nullptr) return -EINVAL;
    content_tree* tree = content_host_tree(host);

    for (;;) {
        /* 先取 page_seq 快照（page_wait.lock），再查 chunk 状态；所有状态
         * 变化方在 page_wait.lock 内 bump seq + pop，保证判谓词+入队不丢唤醒。 */
        uint64_t snap = 0;
        {
            spinlock_interrupt_about_guard g(tree->page_wait.lock);
            snap = tree->page_seq;
        }

        chunk* latched = nullptr;
        uint32_t gen = 0;
        bool need_wait = false;
        /* 候选（SWAPPED && !kOnDma）：冻结查询必须在 host.lock 外做，若未冻结
         * 再重取 host.lock 复核同一 chunk 并原子拿 latch。 */
        chunk* candidate = nullptr;
        uint8_t cand_area = 0xFF;
        /* local_irq_enabled 必须在取 host.lock 之前读：guard 会先关中断，
         * 锁内读到的恒为 IF=0。 */
        const bool if_enabled = local_irq_enabled();
        {
            spinlock_interrupt_about_guard g(host->lock);
            chunk* cur = tree->pages.find(off);
            if (cur == nullptr) return 0;
            if (cur->state() == ummu::chunk_state::borrowed) {
                /* 私有 alias：由 private_file 访问路径自行处理源状态/CoW。 */
                return 0;
            }
            if (cur->state() == ummu::chunk_state::resident) {
                if (!cur->has_flag(ummu::chunk_flags::kOnDma)) {
                    chunk_mark_accessed(cur);
                    return 0;
                }
                need_wait = true;   /* 换出/写回在途：等落地后重查 */
            } else if (cur->state() == ummu::chunk_state::faulting) {
                need_wait = true;
            } else if (cur->state() == ummu::chunk_state::swapped) {
                if (tree->reclaim_policy != CONTENT_RECLAIM_SWAPOUT) {
                    return -EFAULT;   /* writeback_drop 树不应出现 SWAPPED */
                }
                if (cur->has_flag(ummu::chunk_flags::kOnDma)) {
                    need_wait = true; /* 已有换入/swapoff 在途，等完成/失败唤醒 */
                } else if (cur->real_address == 0) {
                    return -EFAULT;
                } else if (!if_enabled) {
                    return -EAGAIN;
                } else {
                    candidate = cur;
                    cand_area = swap_decode_area(cur->real_address);
                }
            } else {
                return -EFAULT;
            }
        }

        if (candidate != nullptr) {
            /* swapoff 冻结期不得由 fault 抢 latch 触发 swapin（引擎会以
             * -EBUSY 拒绝并反复唤醒）；先放 host.lock 查询 area 冻结状态。
             * 查询只用两把叶锁（global→storage，互不嵌套），不睡眠/不分配。 */
            bool frozen = false;
            if (swap_engine_area_swapping_off != nullptr) {
                bool f = false;
                if (swap_engine_area_swapping_off(cand_area, &f) == 0 && f) {
                    frozen = true;
                }
            }
            if (frozen) {
                need_wait = true;   /* 按循环顶部 snap 睡 page_wait，等 swapoff wake 后重查 */
            } else {
                /* 放锁期间 chunk 可能已被换入/换出/摘除或另有人拿 latch：
                 * 重新持 host.lock 复核同一 chunk 再原子 chunk_dma_begin。
                 * 失败（状态已变/latch 被抢）回到循环顶部重取 snap 重查。 */
                bool ok = false;
                {
                    spinlock_interrupt_about_guard g(host->lock);
                    chunk* cur = tree->pages.find(off);
                    if (cur == nullptr) return 0;
                    if (cur == candidate &&
                        cur->state() == ummu::chunk_state::swapped &&
                        !cur->has_flag(ummu::chunk_flags::kOnDma) &&
                        cur->real_address != 0 &&
                        swap_decode_area(cur->real_address) == cand_area &&
                        chunk_dma_begin(cur, ummu::chunk_state::swapped,
                                        &gen)) {
                        /* 单赢家：kOnDma latch 在同一 host.lock 临界区
                         * 原子取得，其余等待者只能看到 on_dma 并睡 page_wait。 */
                        latched = cur;
                        ok = true;
                    }
                }
                if (!ok) continue;
            }
        }

        if (latched != nullptr) {
            int rc = -EIO;
            if (swap_engine_swapin_latched_sync != nullptr) {
                rc = swap_engine_swapin_latched_sync(
                    latched, host, host->page_state, gen);
            } else {
                spinlock_interrupt_about_guard g(host->lock);
                if (latched->state() == ummu::chunk_state::swapped &&
                    latched->has_flag(ummu::chunk_flags::kOnDma) &&
                    latched->dma_gen == gen) {
                    (void)chunk_dma_end(latched, gen);
                }
                content_page_wake_all(tree);
                rc = -EIO;
            }
            if (rc == 0) continue;   /* 已提交 RESIDENT：重查并交给调用方 pin */
            if (rc == -EBUSY) {
                /* swapoff 冻结/瞬时 busy：引擎 wrapper 已清 latch 并
                 * content_page_wake_all；回到循环顶部重取 snap 重查，若仍冻结
                 * 会命中上面的 frozen 分支睡 page_wait，而不是当作页错误上抛。 */
                continue;
            }
            /* 真实失败（-EIO/-ENOMEM 等）引擎已回滚（保持 SWAPPED/槽/帧释放）
             * 并 wake_all；保持原语义上抛。 */
            return rc;
        }

        if (need_wait) {
            if (!if_enabled) return -EAGAIN;
            (void)block_if_equal(&tree->page_wait, &tree->page_seq, snap,
                                 task::event_type_t::wait_other);
            continue;
        }
    }
}

int ummu_host_unmap_first(content_host_t* host, uint64_t off_lo,
                          uint64_t off_hi, ummu_unmap_chunk_filter_t filter)
{
    if (host == nullptr || off_lo >= off_hi) return -EINVAL;
    content_tree* tree = content_host_tree(host);

    int stagnant = 0;
    for (uint32_t round = 0; round < 64; ++round) {
        chunk* c = nullptr;
        uint32_t mapc = 0;
        {
            spinlock_interrupt_about_guard g(host->lock);
            uint64_t found_off = 0;
            c = tree->pages.find_with_key(off_lo, &found_off);
            if (c == nullptr || found_off != off_lo) return 0; /* 已摘除/替换 */
            mapc = c->map_count;
        }

        ummu_unmap_result ur{};
        bool version_changed = false;
        const int rc = unmap_range_filtered_impl(host, off_lo, off_hi, filter,
                                                 &ur, &version_changed);
        if (rc < 0) return rc;

        bool cleared_all = false;
        {
            spinlock_interrupt_about_guard g(host->lock);
            uint64_t found_off = 0;
            chunk* cur = tree->pages.find_with_key(off_lo, &found_off);
            if (cur == nullptr || found_off != off_lo) return 0;
            cleared_all = (cur == c && cur->map_count == 0 &&
                           !version_changed);
        }
        if (cleared_all) return 0;

        /* 版本变化（split/resize/unbind）要求重新采集；不计入无进展。 */
        if (version_changed) {
            stagnant = 0;
            continue;
        }
        if (mapc == 0 && ur.pte_cleared == 0) return 0;

        /* 无进展（映射有并发重装或快照批次漏项）两轮即按 busy 返回；
         * 并发重装由 fault 侧 kOnDma latch 在后续 swapout 内拒绝。 */
        if (ur.pte_cleared == 0) {
            if (++stagnant >= 2) return -EBUSY;
        } else {
            stagnant = 0;
        }
    }
    return -EBUSY;
}

namespace {

struct clk_cand {
    bool found = false;
    uint64_t off = 0;
    uint64_t bytes = 0;
    uint8_t order = 0;
    bool accessed = false;
    bool busy = false;
    bool borrowed = false;
    bool resident_valid = false;
    uint32_t pin = 0;
    uint32_t borrow = 0;
    uint32_t map_count = 0;
};

/* 调用方持 host.lock：按 tree->clock_cursor_off 取下一个条目并推进游标
 * （游标为 4K 对齐 chunk 末尾；到尾部回绕 0）；不回头重扫、不分配。
 * 返回 false 表示树空；回绕在 *wrapped 标记（调用方据此判断空转圈）。 */
bool clk_pick_next_locked(content_host_t* h, clk_cand* out, bool* wrapped)
{
    content_tree* tree = content_host_tree(h);
    const uint64_t cursor = tree->clock_cursor_off & ~0xFFFull;

    bool found = false;
    uint64_t foff = 0;
    chunk* fc = nullptr;
    tree->pages.for_each([&](uint64_t off, chunk& c) {
        if (off < cursor) return true;
        foff = off;
        fc = &c;
        found = true;
        return false;
    });
    if (!found) {
        if (cursor != 0) {
            /* 游标到尾部：回绕 0，结束本批；下一批再从头部开始（R3.1）。 */
            tree->clock_cursor_off = 0;
            *wrapped = true;
        }
        return false;
    }

    const uint8_t order = fc->order();
    const uint64_t bytes =
        (order > 18) ? kDirtyScanPageSize : (kDirtyScanPageSize << order);
    uint64_t next = 0;
    if (foff <= UINT64_MAX - bytes) next = foff + bytes;
    tree->clock_cursor_off = next;

    *out = clk_cand{};
    out->found = true;
    out->off = foff;
    out->bytes = bytes;
    out->order = order;
    out->accessed = fc->has_flag(ummu::chunk_flags::kAccessed);
    out->busy = chunk_is_busy(*fc);
    out->borrowed = (fc->state() == ummu::chunk_state::borrowed);
    out->resident_valid =
        (fc->state() == ummu::chunk_state::resident &&
         fc->real_address != 0 && order <= 18);
    out->pin = fc->pin_count;
    out->borrow = fc->borrow_count;
    out->map_count = fc->map_count;
    return true;
}

} // namespace

int ummu_host_mem_wiring_common(content_host_t* h, uint32_t budget_pages,
                                content_mem_wiring_result* out)
{
    if (out == nullptr) return -EINVAL;
    *out = content_mem_wiring_result{};
    if (h == nullptr) return -EINVAL;

    content_tree* tree = content_host_tree(h);
    const uint8_t policy = tree->reclaim_policy;
    if (policy != CONTENT_RECLAIM_SWAPOUT &&
        policy != CONTENT_RECLAIM_WRITEBACK_DROP) {
        return -EINVAL;
    }
    if (policy == CONTENT_RECLAIM_WRITEBACK_DROP &&
        (h->ops == nullptr || h->ops->sync == nullptr)) {
        return -EOPNOTSUPP;
    }
    if (budget_pages == 0) return 0;

    int first_err = 0;

    /* 清除本次 latch 并在出锁后唤醒 page_wait 等待者（失败/放弃也唤醒）。 */
    auto clear_latch = [&](chunk* c, uint32_t gen) -> bool {
        if (c == nullptr || gen == 0) return false;
        bool cleared = false;
        {
            spinlock_interrupt_about_guard g(h->lock);
            if (c->has_flag(ummu::chunk_flags::kOnDma) &&
                c->dma_gen == gen) {
                cleared = chunk_dma_end(c, gen);
            }
        }
        if (cleared) content_page_wake_all(tree);
        return cleared;
    };

    /* swapout 两阶段：先普通页，budget 仍有剩余才允许回收 borrow_count>0 的
     * 被借用源页（"最后尝试"）；writeback_drop 只有一阶段。 */
    for (int phase = 0; phase < 2; ++phase) {
        const bool allow_borrowed = (policy == CONTENT_RECLAIM_SWAPOUT &&
                                     phase == 1);
        if (policy != CONTENT_RECLAIM_SWAPOUT && phase == 1) break;
        if (out->reclaimed_pages >= budget_pages) break;
        if (first_err == -ENOMEM || first_err == -EOPNOTSUPP) break;

        bool seen_any = false;
        for (;;) {
            if (out->reclaimed_pages >= budget_pages) break;

            clk_cand cand{};
            bool wrapped = false;
            bool got = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                got = clk_pick_next_locked(h, &cand, &wrapped);
            }
            if (!got) {
                if (wrapped && !seen_any) continue;
                break;
            }
            if (wrapped || !cand.found) break;
            seen_any = true;
            ++out->scanned_chunks;

            if (cand.borrowed || !cand.resident_valid || cand.busy ||
                cand.pin != 0) {
                continue;
            }
            if (policy == CONTENT_RECLAIM_SWAPOUT && phase == 0 &&
                cand.borrow > 0) {
                continue;   /* 被借用源页最后尝试：不收割 A、不占二次机会 */
            }
            if (policy == CONTENT_RECLAIM_SWAPOUT && phase == 1 &&
                cand.borrow == 0) {
                continue;   /* 第二阶段只处理被借用源页 */
            }

            /* CLOCK 选 victim 前收割 PTE A/D（未映射页靠软件摘要）。 */
            ummu_pte_ad_stat ad{};
            const int hrc =
                ummu_harvest_pte_ad(h, cand.off, cand.off + cand.bytes, &ad);
            if (hrc < 0) {
                if (first_err == 0) first_err = -EIO;
                continue;
            }

            bool accessed = false;
            bool ready = false;
            bool has_borrow = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                uint64_t found_off = 0;
                chunk* c = tree->pages.find_with_key(cand.off, &found_off);
                if (c == nullptr || found_off != cand.off) continue;
                if (c->state() != ummu::chunk_state::resident ||
                    c->real_address == 0 || chunk_is_busy(*c) ||
                    c->pin_count != 0 || c->order() > 18) {
                    continue;
                }
                if (policy == CONTENT_RECLAIM_SWAPOUT &&
                    !allow_borrowed && c->borrow_count > 0) {
                    continue;
                }
                if (c->has_flag(ummu::chunk_flags::kAccessed)) {
                    chunk_clear_accessed(c);
                    accessed = true;
                } else {
                    ready = true;
                    has_borrow = (c->borrow_count > 0);
                }
            }
            if (accessed) {
                continue;   /* 二次机会：清 kAccessed 并跳过本轮回收 */
            }
            if (!ready) continue;

            const uint64_t pages = 1ull << cand.order;
            if (pages > budget_pages - out->reclaimed_pages) {
                continue;   /* 整块回收需 <= 剩余预算 */
            }

            /* ── 先拿 kOnDma latch，再 unmap-first ──
             * 被借用源页先经 ops->reclaim_unborrow：借闸内撤全部 alias PTE/TLB
             * 并复核 borrow_count==0，再在同一闸门窗口内拿源 chunk latch
             * （返回 dma_gen），阻止新 alias / 新 fault PTE 进入 unmap 窗口。 */
            chunk* victim = nullptr;
            uint32_t gen = 0;
            bool latched = false;
            if (policy == CONTENT_RECLAIM_SWAPOUT && has_borrow) {
                if (h->ops == nullptr ||
                    h->ops->reclaim_unborrow == nullptr) {
                    continue;
                }
                uint32_t rgen = 0;
                const int urc = h->ops->reclaim_unborrow(
                    h, cand.off, cand.off + cand.bytes, &rgen);
                if (urc < 0) {
                    if (first_err == 0) first_err = urc;
                    continue;
                }
                if (rgen == 0) continue;
                bool ok = false;
                chunk* live = nullptr;
                {
                    spinlock_interrupt_about_guard g(h->lock);
                    uint64_t found_off = 0;
                    chunk* c = tree->pages.find_with_key(cand.off, &found_off);
                    if (c != nullptr && found_off == cand.off &&
                        c->state() == ummu::chunk_state::resident &&
                        c->real_address != 0 &&
                        c->has_flag(ummu::chunk_flags::kOnDma) &&
                        c->dma_gen == rgen && c->pin_count == 1 &&
                        c->borrow_count == 0 && c->order() <= 18) {
                        ok = true;
                        live = c;
                    } else if (c != nullptr &&
                               c->has_flag(ummu::chunk_flags::kOnDma) &&
                               c->dma_gen == rgen) {
                        live = c;
                    }
                }
                if (!ok) {
                    clear_latch(live, rgen);
                    continue;
                }
                victim = live;
                gen = rgen;
                latched = true;
            } else {
                chunk* live = nullptr;
                {
                    spinlock_interrupt_about_guard g(h->lock);
                    uint64_t found_off = 0;
                    chunk* c = tree->pages.find_with_key(cand.off, &found_off);
                    if (c != nullptr && found_off == cand.off &&
                        c->state() == ummu::chunk_state::resident &&
                        c->real_address != 0 && !chunk_is_busy(*c) &&
                        c->pin_count == 0 && c->order() <= 18 &&
                        !(policy == CONTENT_RECLAIM_SWAPOUT &&
                          c->borrow_count != 0)) {
                        if (chunk_dma_begin(c, ummu::chunk_state::resident,
                                            &gen)) {
                            live = c;
                        }
                    }
                }
                if (live == nullptr) continue;
                victim = live;
                latched = true;
            }
            if (!latched || victim == nullptr) continue;

            /* unmap-first：latch 已置 → fault 看到 busy 睡 page_wait、不会
             * 重装 PTE；清所有 AS/binding PTE + 同步 TLB shootdown 等 ACK，
             * 内部复核 binding 版本并收敛 map_count==0。 */
            const int uk = ummu_host_unmap_first(
                h, cand.off, cand.off + cand.bytes, UMMU_UNMAP_OWNED);
            if (uk < 0) {
                if (first_err == 0) first_err = uk;
                clear_latch(victim, gen);
                continue;
            }

            /* ACK 后、状态翻转/放帧前复核：同一 chunk、latch/gen 仍匹配、
             * 仅持本 DMA pin（pin_count==1）、无 present PTE（map_count==0）、
             * 被借用源页 borrow_count==0。 */
            bool post_ok = false;
            bool dirty = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                uint64_t found_off = 0;
                chunk* c = tree->pages.find_with_key(cand.off, &found_off);
                if (c != nullptr && c == victim && found_off == cand.off &&
                    c->state() == ummu::chunk_state::resident &&
                    c->real_address != 0 &&
                    c->has_flag(ummu::chunk_flags::kOnDma) &&
                    c->dma_gen == gen && c->pin_count == 1 &&
                    c->map_count == 0 &&
                    (policy != CONTENT_RECLAIM_SWAPOUT ||
                     c->borrow_count == 0)) {
                    post_ok = true;
                    dirty = c->has_flag(ummu::chunk_flags::kDirty);
                }
            }
            if (!post_ok) {
                clear_latch(victim, gen);
                continue;
            }

            if (policy == CONTENT_RECLAIM_SWAPOUT) {
                if (swap_engine_swapout_latched_sync == nullptr) {
                    if (first_err == 0) first_err = -EOPNOTSUPP;
                    clear_latch(victim, gen);
                    continue;
                }
                int src = swap_engine_swapout_latched_sync(
                    victim, h, h->page_state, gen);
                if (src == -ENODEV) src = -ENOMEM;   /* 无 active swap area */
                if (src == 0) {
                    out->reclaimed_pages += static_cast<uint32_t>(pages);
                    vm_stat_kswapd_steal_add(pages);
                } else {
                    if (first_err == 0) first_err = src;
                    /* -EBUSY 含 swapoff 冻结（swapoff_in_progress）与瞬时忙：
                     * latched 引擎 wrapper 已清本 chunk latch 并唤醒 page_wait，
                     * 未占用新槽、chunk 仍 RESIDENT；本树本轮停，kswapd/上层重试。 */
                    if (src == -ENOMEM || src == -EBUSY) break;
                }
                continue;
            }

            /* ── writeback_drop ── */
            if (!dirty) {
                /* clean：latch 内摘树（清 latch + erase 同 host.lock 临界区），
                 * 出锁释放帧/delete 并唤醒等待者。 */
                chunk* removed = nullptr;
                {
                    spinlock_interrupt_about_guard g(h->lock);
                    uint64_t found_off = 0;
                    chunk* c = tree->pages.find_with_key(cand.off, &found_off);
                    if (c != nullptr && c == victim && found_off == cand.off &&
                        c->state() == ummu::chunk_state::resident &&
                        c->real_address != 0 &&
                        c->has_flag(ummu::chunk_flags::kOnDma) &&
                        c->dma_gen == gen && c->pin_count == 1 &&
                        c->map_count == 0 &&
                        !c->has_flag(ummu::chunk_flags::kDirty)) {
                        (void)chunk_dma_end(c, gen);
                        if (!chunk_is_busy(*c) && c->pin_count == 0 &&
                            c->map_count == 0 &&
                            !c->has_flag(ummu::chunk_flags::kDirty)) {
                            removed = tree->pages.erase(cand.off);
                        }
                    }
                }
                if (removed != nullptr) {
                    ummu_chunk_release_info info{};
                    const int rrc = ummu_chunk_release(h, removed, nullptr, &info);
                    if (rrc != 0 ||
                        info.status != ummu_chunk_release_status::released) {
                        /* fail-closed：还槽/释放失败时记录未删，放回树里，
                         * 不计入 reclaimed/steal，保留错误。 */
                        {
                            spinlock_interrupt_about_guard g(h->lock);
                            if (tree->pages.find(cand.off) != removed)
                                (void)tree->pages.insert(cand.off, removed);
                        }
                        if (first_err == 0)
                            first_err = rrc != 0 ? rrc : -EAGAIN;
                    } else {
                        out->reclaimed_pages += static_cast<uint32_t>(pages);
                        vm_stat_kswapd_steal_add(pages);
                    }
                    content_page_wake_all(tree);
                } else {
                    (void)clear_latch(victim, gen);
                    content_page_wake_all(tree);
                }
                continue;
            }

            /* 脏文件页：保持 latch、清 kDirty → 锁外 ops->sync → 写回后再
             * 收割 D → 无新脏/无新映射才允许清 latch + 摘树释放帧。 */
            bool dirty_cleared = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                uint64_t found_off = 0;
                chunk* c = tree->pages.find_with_key(cand.off, &found_off);
                if (c != nullptr && c == victim && found_off == cand.off &&
                    c->has_flag(ummu::chunk_flags::kOnDma) &&
                    c->dma_gen == gen && c->pin_count == 1 &&
                    c->state() == ummu::chunk_state::resident &&
                    c->map_count == 0 &&
                    c->has_flag(ummu::chunk_flags::kDirty)) {
                    ummu::chunk_account::set_dirty(c, false);
                    dirty_cleared = true;
                }
            }
            if (!dirty_cleared) {
                clear_latch(victim, gen);
                continue;
            }

            const int sk = h->ops->sync(h, cand.off, victim);
            bool sync_ok = (sk >= 0);
            ummu_pte_ad_stat ad2{};
            const int hr2 =
                ummu_harvest_pte_ad(h, cand.off, cand.off + cand.bytes, &ad2);
            if (hr2 < 0) sync_ok = false;

            chunk* removed = nullptr;
            bool still_dirty = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                uint64_t found_off = 0;
                chunk* cur = tree->pages.find_with_key(cand.off, &found_off);
                if (cur == nullptr || cur != victim ||
                    found_off != cand.off) {
                    /* 异常：不在树（不应发生，latch pin 保护）。 */
                    still_dirty = false;
                } else if (!sync_ok) {
                    ummu::chunk_account::set_dirty(cur, true);
                    if (cur->has_flag(ummu::chunk_flags::kOnDma) &&
                        cur->dma_gen == gen) {
                        (void)chunk_dma_end(cur, gen);
                    }
                    still_dirty = true;
                } else if (cur->has_flag(ummu::chunk_flags::kDirty) ||
                           cur->map_count != 0) {
                    still_dirty =
                        cur->has_flag(ummu::chunk_flags::kDirty);
                    if (cur->has_flag(ummu::chunk_flags::kOnDma) &&
                        cur->dma_gen == gen) {
                        (void)chunk_dma_end(cur, gen);
                    }
                } else {
                    if (cur->has_flag(ummu::chunk_flags::kOnDma) &&
                        cur->dma_gen == gen) {
                        (void)chunk_dma_end(cur, gen);
                    }
                    if (!chunk_is_busy(*cur) && cur->pin_count == 0 &&
                        cur->map_count == 0 &&
                        !cur->has_flag(ummu::chunk_flags::kDirty)) {
                        removed = tree->pages.erase(cand.off);
                    }
                }
            }
            if (!sync_ok) {
                if (first_err == 0) {
                    first_err = (sk < 0) ? sk : -EIO;
                }
                content_page_wake_all(tree);
            } else if (hr2 < 0) {
                if (first_err == 0) first_err = -EIO;
                content_page_wake_all(tree);
            } else if (still_dirty) {
                /* 回写期间新脏位（或保留）：latch 已清，下一轮重试。 */
                content_page_wake_all(tree);
            } else if (removed != nullptr) {
                ummu_chunk_release_info info{};
                const int rrc = ummu_chunk_release(h, removed, nullptr, &info);
                if (rrc != 0 ||
                    info.status != ummu_chunk_release_status::released) {
                    /* fail-closed：记录未删则放回树里，不误记回收量。 */
                    {
                        spinlock_interrupt_about_guard g(h->lock);
                        if (tree->pages.find(cand.off) != removed)
                            (void)tree->pages.insert(cand.off, removed);
                    }
                    if (first_err == 0)
                        first_err = rrc != 0 ? rrc : -EAGAIN;
                } else {
                    out->reclaimed_pages += static_cast<uint32_t>(pages);
                    vm_stat_kswapd_steal_add(pages);
                }
                content_page_wake_all(tree);
            } else {
                (void)clear_latch(victim, gen);
                content_page_wake_all(tree);
            }
        }
    }

    return first_err;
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
constexpr uint32_t kRmapSnapBatch = 16;

uint64_t unmap_align_up_sat(uint64_t v)
{
    if (v > UINT64_MAX - kUnmapPageMask) return UINT64_MAX;
    return (v + kUnmapPageMask) & ~kUnmapPageMask;
}

uint64_t unmap_align_down(uint64_t v)
{
    return v & ~kUnmapPageMask;
}

/* chunk 是否属于本次过滤撤 PTE 的范围。 */
bool chunk_matches_unmap_filter(const chunk& c,
                                ummu_unmap_chunk_filter_t filter)
{
    const bool owned = (c.state() == ummu::chunk_state::resident &&
                        c.real_address != 0);
    const bool borrowed = (c.state() == ummu::chunk_state::borrowed);
    switch (filter) {
    case UMMU_UNMAP_BORROWED: return borrowed;
    case UMMU_UNMAP_OWNED:    return owned;
    case UMMU_UNMAP_ALL:
    default:                  return owned || borrowed;
    }
}

uint64_t chunk_unmap_phys_base(const chunk& c)
{
    if (c.state() == ummu::chunk_state::borrowed) return chunk_phys_base(c);
    return c.real_address;
}

/* 同一段清除结果里，把实际清掉的页数记回快照时的同一 chunk（调用方不持
 * host.lock）。expected 为快照携带的身份；若该 offset 已被替换成别的 chunk
 * 则绝不扣新 chunk 的 map_count。
 *
 * S4 retire 唤醒缺口（P0 安全版）：若 expected 是并发被摘树（CoW/失效/
 * release）的 detached BORROWED alias，它可能已 delete；绝不能解引用
 * expected。仅在 host.lock 内用其指针值查询 host pending 挂起表，命中则
 * 引用表中存活 chunk* 扣 map_count，并在 pin/map 同时归零时走锁外
 * retire_borrowed 收尾；未命中（已退休/被替换）安全 skip。 */
void unmap_sub_chunk_map_count_checked(content_host_t* host, uint64_t chunk_off,
                                       chunk* expected, bool expected_borrowed,
                                       uint64_t cleared)
{
    if (host == nullptr || cleared == 0) return;
    chunk* orphan = nullptr;
    {
        spinlock_interrupt_about_guard g(host->lock);
        chunk* live = content_host_tree(host)->pages.find(chunk_off);
        chunk* target = nullptr;
        if (live != nullptr && (expected == nullptr || live == expected)) {
            target = live;
        } else if (expected_borrowed && expected != nullptr) {
            target = lookup_pending_borrowed_locked(host, expected);
        }
        if (target == nullptr) return;
        chunk_map_count_sub(target, cleared);
        orphan = claim_detached_borrowed_orphan_locked(host, target);
    }
    if (orphan != nullptr) retire_detached_borrowed(host, orphan);
}

/* 调用方持 host.lock：bind_id 仍是当前 rmap 中同一几何的 binding（TLB ACK
 * 后复核用；失败说明期间被 split/resize/unbind 改变，应重新采集）。 */
bool rmap_binding_version_ok_locked(content_host_t* host, uint64_t bind_id,
                                    uint64_t vbase, uint64_t bytes,
                                    uint64_t host_off)
{
    if (host == nullptr || bind_id == 0) return false;
    for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
        const binding_t& n = *it;
        if (n.host != host || n.bind_id != bind_id) continue;
        return n.vbase == vbase && n.bytes == bytes &&
               n.host_off == host_off;
    }
    return false;
}

/* 清一段 [vpn, vpn+npages) 的 PTE 并失效 TLB（AddressSpace 内部两阶段：
 * disable 写锁清 PTE → invalidate_low_half_range 同步本地刷新+定向 shootdown
 * 等全部 ACK），返回实际清掉的 PTE 数。不持任何 host/vm 锁。 */
uint64_t unmap_pte_segment_run(AddressSpace* as, uint64_t vpn, uint64_t ppn,
                               uint64_t npages, pgaccess prot,
                               bool* failed)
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
        int dk = as->disable_low_half_vm_interval(mi, &st);
        if (dk < 0) *failed = true;
        total_cleared += st.pte_cleared;
        (void)as->invalidate_low_half_range(vpn, seg);
        /* 页表页等全部目标核 TLB ACK 之后再归还 FPA（防并发页表行走踩复用页）。 */
        as->release_deferred_pt_pages(&st);

        vpn    += seg;
        ppn    += seg;
        npages -= seg;
    }
    return total_cleared;
}

} // namespace

/* ── 0.2.3 阶段6 R1：零分配 rmap 快照 ──────────────────────────────────
 * 在 host.lock 内按 bind_id 升序选择/拷贝；不保留 binding/interval 裸指针；
 * 目标 chunk 按 filter（ALL/OWNED/BORROWED）与目标区间求交；对 emitted binding
 * 原子 as_try_get_reclaim（dying 跳过）；每次最多输出 cap 条；cursor 推进到
 * 最后检查的 bind_id（包含被跳过/无交集的节点，防重复扫描）。 */
int ummu_host_rmap_snapshot(content_host_t* host,
                            uint64_t chunk_off, uint64_t chunk_bytes,
                            ummu_unmap_chunk_filter_t filter,
                            uint64_t* cursor,
                            ummu_rmap_snap* out, uint32_t cap)
{
    if (host == nullptr || cursor == nullptr || out == nullptr || cap == 0 ||
        chunk_bytes == 0 ||
        (chunk_off & kUnmapPageMask) != 0 ||
        (chunk_bytes & kUnmapPageMask) != 0 ||
        chunk_off > UINT64_MAX - chunk_bytes) {
        return -EINVAL;
    }
    if (filter != UMMU_UNMAP_ALL && filter != UMMU_UNMAP_BORROWED &&
        filter != UMMU_UNMAP_OWNED) {
        return -EINVAL;
    }
    const uint64_t req_hi = chunk_off + chunk_bytes;
    uint32_t n = 0;
    spinlock_interrupt_about_guard g(host->lock);
    content_tree* tree = content_host_tree(host);
    uint64_t found_off = 0;
    chunk* tc = tree->pages.find_with_key(chunk_off, &found_off);
    if (tc == nullptr || tc->order() > 18) return 0;
    const uint64_t cbytes = kUnmapPageSize << tc->order();
    const uint64_t chunk_hi =
        (found_off > UINT64_MAX - cbytes) ? UINT64_MAX : found_off + cbytes;
    const uint64_t t_lo = chunk_off > found_off ? chunk_off : found_off;
    const uint64_t t_hi = req_hi < chunk_hi ? req_hi : chunk_hi;
    if (t_hi <= t_lo) return 0;
    if (!chunk_matches_unmap_filter(*tc, filter)) return 0;
    const uint64_t cbase = chunk_unmap_phys_base(*tc);
    if (cbase == 0) return 0;

    uint64_t last = *cursor;
    for (;;) {
        if (n >= cap) break;
        const binding_t* best = nullptr;
        uint64_t best_id = UINT64_MAX;
        for (auto it = host->rmap.begin(); it != host->rmap.end(); ++it) {
            const binding_t& b = *it;
            if (b.host != host || b.owner_vm == nullptr) continue;
            if (b.bind_id <= last || b.bind_id == 0) continue;
            if (b.bind_id < best_id) {
                best_id = b.bind_id;
                best = &b;
            }
        }
        if (best == nullptr) break;
        last = best->bind_id;
        const binding_t& b = *best;
        if (b.bytes == 0) continue;

        const uint64_t b_lo = b.host_off;
        const uint64_t b_hi =
            unmap_align_up_sat(b.host_off > UINT64_MAX - b.bytes
                                   ? UINT64_MAX
                                   : b.host_off + b.bytes);
        const uint64_t lo = b_lo > t_lo ? b_lo : t_lo;
        const uint64_t hi = b_hi < t_hi ? b_hi : t_hi;
        if (hi <= lo) continue;

        const uint64_t va_lo = b.vbase + (lo - b.host_off);
        uint64_t va_hi = b.vbase + (hi - b.host_off);
        const uint64_t bind_va_end =
            unmap_align_up_sat(b.vbase > UINT64_MAX - b.bytes
                                   ? UINT64_MAX
                                   : b.vbase + b.bytes);
        if (va_hi > bind_va_end) va_hi = bind_va_end;
        if (va_hi <= va_lo) continue;
        va_hi = unmap_align_up_sat(va_hi);
        const uint64_t start_vpn = va_lo >> 12;
        const uint64_t end_vpn = va_hi >> 12;
        if (end_vpn <= start_vpn) continue;

        AddressSpace* as = b.owner_vm->address_space;
        if (as == nullptr) continue;
        if (as->as_reclaim_dying()) continue;
        if (!as->as_try_get_reclaim()) continue;

        ummu_rmap_snap& s = out[n];
        s = ummu_rmap_snap{};
        s.as        = as;
        s.vm        = b.owner_vm;
        s.bind_id   = b.bind_id;
        s.vbase     = b.vbase;
        s.bytes     = b.bytes;
        s.host_off  = b.host_off;
        s.chunk_off = found_off;
        s.vpn       = start_vpn;
        s.ppn       = (cbase + (lo - found_off)) >> 12;
        s.npages    = end_vpn - start_vpn;
        s.prot      = b.prot;
        s.chunk_ptr = tc;
        s.is_borrowed =
            (tc->state() == ummu::chunk_state::borrowed) ? 1u : 0u;
        ++n;
    }
    *cursor = last;
    return static_cast<int>(n);
}

namespace {

/* filtered unmap 的实现：逐目标 chunk（filter 匹配）→ 快照按 bind_id 游标
 * 枚举起所有覆盖 binding → 逐项保活 AS + disable/invalidate 同步等 ACK →
 * 版本复核/按实际 pte_cleared 扣同一 chunk map_count → 释放 AS 回收引用。
 * 期间若 binding 版本变化（split/resize/unbind）置 *version_changed 并继续
 * 下一枚快照（新 id 递增自然可见）；最多重扫 4 轮后返回 0 让上层以
 * map_count/版本收敛循环处理。 */
int unmap_range_filtered_impl(content_host_t* host,
                              uint64_t host_off_start,
                              uint64_t host_off_end,
                              ummu_unmap_chunk_filter_t filter,
                              ummu_unmap_result* res,
                              bool* out_version_changed)
{
    if (res != nullptr) res->pte_cleared = 0;
    if (out_version_changed != nullptr) *out_version_changed = false;
    if (host == nullptr ||
        (filter != UMMU_UNMAP_ALL && filter != UMMU_UNMAP_BORROWED &&
         filter != UMMU_UNMAP_OWNED)) {
        return -EINVAL;
    }
    if (host_off_start >= host_off_end) return 0;

    const uint64_t t_lo = unmap_align_down(host_off_start);
    const uint64_t t_hi = (host_off_end == UINT64_MAX)
                              ? UINT64_MAX
                              : unmap_align_up_sat(host_off_end);
    if (t_lo >= t_hi) return 0;

    bool failed = false;
    bool version_changed = false;
    uint64_t total_cleared = 0;

    for (int pass = 0; pass < 4; ++pass) {
        bool pass_changed = false;
        bool any_cleared = false;
        uint64_t chunk_cursor = t_lo;
        for (;;) {
            uint64_t ckey = 0;
            uint64_t cbytes = 0;
            chunk* cptr = nullptr;
            {
                spinlock_interrupt_about_guard g(host->lock);
                content_tree* tree = content_host_tree(host);
                tree->pages.for_each([&](uint64_t off, chunk& c) {
                    if (off < chunk_cursor) return true;
                    if (off >= t_hi) return false;
                    ckey = off;
                    cptr = &c;
                    cbytes = (c.order() > 18)
                                 ? 0
                                 : (kUnmapPageSize << c.order());
                    return false;
                });
            }
            if (cptr == nullptr) break;
            if (cbytes == 0) {
                chunk_cursor = (ckey > UINT64_MAX - 1) ? UINT64_MAX : ckey + 1;
                if (chunk_cursor >= t_hi) break;
                continue;
            }
            const uint64_t cend =
                (ckey > UINT64_MAX - cbytes) ? UINT64_MAX : ckey + cbytes;
            const uint64_t next_cursor = (cend > chunk_cursor) ? cend : chunk_cursor + 1;
            chunk_cursor = next_cursor;

            const uint64_t range_lo = ckey > t_lo ? ckey : t_lo;
            const uint64_t range_hi = cend < t_hi ? cend : t_hi;
            if (range_hi <= range_lo) continue;

            /* 只有 filter 匹配目标状态的 chunk 才需要撤 PTE；但仍需跨过
             * 不匹配 chunk（游标已前进）。快照内部还会复核状态。 */
            uint64_t bind_cursor = 0;
            for (;;) {
                ummu_rmap_snap snaps[kRmapSnapBatch];
                const int n = ummu_host_rmap_snapshot(
                    host, range_lo, range_hi - range_lo, filter,
                    &bind_cursor, snaps, kRmapSnapBatch);
                if (n < 0) {
                    if (res != nullptr) res->pte_cleared = total_cleared;
                    if (out_version_changed != nullptr)
                        *out_version_changed = version_changed;
                    return n;
                }
                if (n == 0) break;
                for (int i = 0; i < n; ++i) {
                    const ummu_rmap_snap& s = snaps[i];
                    if (s.as == nullptr || s.npages == 0) continue;
                    const uint64_t cleared = unmap_pte_segment_run(
                        s.as, s.vpn, s.ppn, s.npages, s.prot, &failed);
                    total_cleared += cleared;
                    if (cleared != 0) any_cleared = true;
                    bool ver_ok = false;
                    chunk* orphan = nullptr;
                    {
                        spinlock_interrupt_about_guard g(host->lock);
                        ver_ok = rmap_binding_version_ok_locked(
                            host, s.bind_id, s.vbase, s.bytes, s.host_off);
                        chunk* live =
                            content_host_tree(host)->pages.find(s.chunk_off);
                        chunk* target = nullptr;
                        if (live != nullptr && live == s.chunk_ptr) {
                            target = live;
                        } else if (cleared != 0 && s.is_borrowed != 0 &&
                                   s.chunk_ptr != nullptr) {
                            /* detached BORROWED alias：只用指针值查 pending
                             * 挂起表，禁止解引用可能已 delete 的 s.chunk_ptr。 */
                            target = lookup_pending_borrowed_locked(
                                host, s.chunk_ptr);
                        }
                        if (target != nullptr) {
                            chunk_map_count_sub(target, cleared);
                            orphan = claim_detached_borrowed_orphan_locked(
                                host, target);
                        }
                    }
                    s.as->as_put_reclaim();
                    if (orphan != nullptr)
                        retire_detached_borrowed(host, orphan);
                    if (!ver_ok) {
                        version_changed = true;
                        pass_changed = true;
                    }
                }
            }
            if (chunk_cursor == UINT64_MAX) break;
        }
        if (!pass_changed) break;
        if (pass == 3) break;
        if (!any_cleared) {
            /* 版本仍在变但无 PTE 可清（例如并发 split 重绑）：再扫一轮即可
             * 捕获新 id；不无限追。 */
        }
    }

    if (res != nullptr) res->pte_cleared = total_cleared;
    if (out_version_changed != nullptr) *out_version_changed = version_changed;
    return failed ? -EIO : 0;
}

} // namespace

int ummu_interval_unmap_range(AddressSpace* as, ummu_interval_t* iv,
                              uint64_t va_from, uint64_t va_to,
                              ummu_unmap_result* res)
{
    if (res != nullptr) res->pte_cleared = 0;
    if (as == nullptr || iv == nullptr) return -EINVAL;
    const uint64_t from = unmap_align_down(va_from);
    const uint64_t to = unmap_align_up_sat(va_to);
    if (from >= to) return 0;

    bool failed = false;
    uint64_t total_cleared = 0;

    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        binding_t* node = &*it;
        content_host_t* host = node->host;
        if (host == nullptr) continue;

        const uint64_t b_va_lo = node->vbase;
        const uint64_t b_va_hi =
            unmap_align_up_sat(node->vbase > UINT64_MAX - node->bytes
                                   ? UINT64_MAX
                                   : node->vbase + node->bytes);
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
                chunk* ptr;
            };
            interval_chunk_snap batch[kIntervalChunkBatch];
            uint32_t n = 0;
            {
                spinlock_interrupt_about_guard g(host->lock);
                content_tree* tree = content_host_tree(host);
                uint64_t idx = 0;
                tree->pages.for_each([&](uint64_t off, chunk& c) {
                    if (idx++ < done_idx) return true;
                    batch[n].off = off;
                    batch[n].c = c;
                    batch[n].ptr = &c;
                    ++n;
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
                    as, vpn, ppn, npages, node->prot, &failed);
                total_cleared += cleared;
                unmap_sub_chunk_map_count_checked(
                    host, c_lo, batch[i].ptr,
                    c.state() == ummu::chunk_state::borrowed, cleared);
            }
            done_idx += n;
        }
    }

    if (res != nullptr) res->pte_cleared = total_cleared;
    return failed ? -EIO : 0;
}

int ummu_host_unmap_range_filtered(content_host_t* host,
                                   uint64_t host_off_start,
                                   uint64_t host_off_end,
                                   ummu_unmap_chunk_filter_t filter,
                                   ummu_unmap_result* res)
{
    return unmap_range_filtered_impl(host, host_off_start, host_off_end,
                                     filter, res, nullptr);
}

int ummu_host_unmap_range(content_host_t* host,
                          uint64_t host_off_start,
                          uint64_t host_off_end,
                          ummu_unmap_result* res)
{
    /* 兼容包装：ALL（RESIDENT + BORROWED）。 */
    return ummu_host_unmap_range_filtered(host, host_off_start, host_off_end,
                                          UMMU_UNMAP_ALL, res);
}

int ummu_binding_resize(binding_t* node, uint64_t new_bytes)
{
    if (node == nullptr || node->host == nullptr || new_bytes == 0) {
        return -EINVAL;
    }
    if (new_bytes > UINT64_MAX - node->vbase) return -EINVAL;
    spinlock_interrupt_about_guard g(node->host->lock);
    node->bytes = new_bytes;
    node->bind_id = bind_id_next();
    return 0;
}

/* S4：mprotect 私有映射可写前置快照（见 ummu.h 契约）。 */
int ummu_interval_snapshot_private_bindings(
    ummu_interval_t* iv, uint64_t va_lo, uint64_t va_hi,
    ummu_private_bind_desc* out, uint32_t cap)
{
    if (iv == nullptr || out == nullptr || cap == 0) return -EINVAL;
    if (va_lo >= va_hi) return 0;

    uint32_t n = 0;
    int err = 0;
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
            err = -ENOSPC;
            failed = true;
            break;
        }
        const int hrc = ummu_host_get(node.host);
        if (hrc < 0) {
            err = hrc;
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
            (void)ummu_host_put(out[i].host);
            out[i] = ummu_private_bind_desc{};
        }
        return err;
    }
    return static_cast<int>(n);
}

/* ════════════════════════════════════════════════════════════════════════
 * 可返回的补页核心（ensure.h）
 *
 * 设计方 2026-12-14 拍板（P1）：把 #PF 默认 handler 的取页/裁剪/映射段抽成
 * 非 noreturn 的 int 函数（0 / 负 errno），供 user_mem 的 copy 路径同步补页复用。
 * 输入全部是锁内快照值，不持有 interval / binding 裸指针。
 * ════════════════════════════════════════════════════════════════════════ */

int ummu_host_get(content_host_t* host)
{
    if (host == nullptr) return -EINVAL;
    if (!g_ummu_ready) return -EINVAL;
    /* host_ref 内部只取 host.lock（叶锁），调用方不得已持同一把锁。 */
    if (!host_ref(host)) return -EINVAL;
    return 0;
}

int ummu_faultin_page(const ummu_faultin_req* req,
                      ummu_chunk_map_result* res)
{
    if (res != nullptr) res->pages_new = 0;
    if (req == nullptr || req->as == nullptr || req->host == nullptr) {
        return -EINVAL;
    }

    /* 故障地址 → proxy 窗口内偏移（按页下取整）。快照里的 vbase / vaddr
     * 都来自同一 binding，vaddr 已保证落在 [vbase, vbase+bytes)。 */
    const uint64_t off =
        (req->vaddr - req->vbase + req->host_off) & ~0xFFFull;

    /* 按需取页：get-or-fill + pin。失败返回负 errno（host_rc）。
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
    int host_rc = 0;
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
                    chunk* orphan = nullptr;
                    {
                        spinlock_interrupt_about_guard g(req->host->lock);
                        chunk* cur =
                            content_host_tree(req->host)->pages.find(off);
                        chunk* target = nullptr;
                        if (cur == old_alias &&
                            cur->state() == ummu::chunk_state::borrowed) {
                            target = cur;
                        } else if (old_alias != nullptr) {
                            /* stale 快照可能已 delete：只按指针值查 pending
                             * 挂起表，禁止解引用 old_alias。 */
                            target = lookup_pending_borrowed_locked(
                                req->host, old_alias);
                        }
                        if (target != nullptr) {
                            chunk_map_count_sub(target, st.pte_cleared);
                            orphan = claim_detached_borrowed_orphan_locked(
                                req->host, target);
                        }
                    }
                    if (orphan != nullptr)
                        retire_detached_borrowed(req->host, orphan);
                }
                (void)req->as->invalidate_low_half_range(vpn, 1);
                req->as->release_deferred_pt_pages(&st);
            } else {
                /* 同一 alias 有多个 PTE（多绑定/切分）：必须把全部旧 PTE
                 * 清掉并 TLB 失效，否则删掉 alias 记录会留下悬空旧 PTE。
                 * 清不干净就中止本次 CoW（alias 记录保留，写 fault 失败）。 */
                ummu_unmap_result ur{};
                const int uk = ummu_host_unmap_range_filtered(
                    req->host, off, off + 4096, UMMU_UNMAP_BORROWED, &ur);
                if (uk < 0) return uk;
                if (ur.pte_cleared < old_map_count) return -EFAULT;
            }
        }
        host_rc = req->host->ops->chunk_cow_break(req->host, off, &c);
    } else if (!req->write_fault && req->host->ops != nullptr &&
               req->host->ops->chunk_load_or_found_ro != nullptr) {
        host_rc = req->host->ops->chunk_load_or_found_ro(req->host, off, &c);
    } else {
        host_rc = req->host->ops->chunk_load_or_found(req->host, off, &c);
    }
    if (host_rc < 0) return host_rc;
    if (c == nullptr) return -EFAULT;

    /* 防御：order 由分配器给出，超出页表最大粒度就视为坏 chunk。 */
    if (c->order() > 18) {
        ummu_chunk_put(req->host, c, 0);
        return -EFAULT;
    }
    const uint64_t cbytes = 1ull << (12 + c->order());
    const uint64_t coff   = off & ~(cbytes - 1);
    /* BORROWED 统一经 chunk_phys_base 解源 chunk；返回 0（源非 RESIDENT /
     * 坏记录）按坏 chunk 报错，绝不静默映射 paddr 0。 */
    const uint64_t cbase  = chunk_phys_base(*c);
    if (cbase == 0) {
        ummu_chunk_put(req->host, c, 0);
        return -EFAULT;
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
        return -EFAULT;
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
        int ek = req->as->enable_low_half_vm_interval(mi, &est);
        const bool ek_failed = ek < 0;
        if (!req->host->ops->borrow_map_commit(req->host, c, est.pte_new)) {
            /* 只撤销本次新写入的 PTE（pte_new>0）；pte_new==0 表示别人已写，
             * 不替其做无记账的 disable，交由源失效的 filtered unmap 清。 */
            if (est.pte_new > 0) {
                vm_unmap_stats_t ust{};
                (void)req->as->disable_low_half_vm_interval(mi, &ust);
                (void)req->as->invalidate_low_half_range(mi.vpn, mi.npages);
                req->as->release_deferred_pt_pages(&ust);
            }
            ummu_chunk_put(req->host, c, 0);
            asm volatile("pause" ::: "memory");
            continue;
        }
        if (res != nullptr) res->pages_new = est.pte_new;
        return ek_failed ? -EIO : 0;
    }

    ummu_chunk_map_result local{};
    const int mk = ummu_chunk_map(&mreq, res != nullptr ? res : &local);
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
int ummu_ensure_page(process* p, uint64_t vaddr, bool for_write)
{
    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        return -EFAULT;
    }

    const uint64_t va = vaddr & ~0xFFFull;

    content_host_t* host = nullptr;
    uint64_t host_off = 0;
    uint64_t bytes    = 0;
    uint64_t vbase    = 0;
    uint64_t vend     = 0;
    pgaccess prot{};
    ummu_interval_t* held_iv = nullptr;

    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        ummu_interval_t* iv = p->vm->find_by_vaddr(va);
        if (iv == nullptr || iv->fault == nullptr) {
            return -EFAULT;   /* 未映射 / 本 VMA 不可缺页 */
        }
        if (!ummu_interval_try_hold(iv)) return -EFAULT;
        held_iv = iv;
        binding_t* b = iv->find_binding(va);
        if (b == nullptr) {
            ummu_interval_put(held_iv);
            return -EFAULT;
        }

        host     = b->host;
        host_off = b->host_off;
        bytes    = b->bytes;
        vbase    = b->vbase;
        vend     = iv->vend;
        prot     = iv->prot;

        const int hrc = ummu_host_get(host);
        if (hrc < 0) {
            ummu_interval_put(held_iv);
            return hrc;
        }
    }

    /* 写方向：VMA 权限必须可写。只读映射（含未落地的匿名只读页）→ EFAULT，
     * 不补页。与 user_mem 既有「写只读页 = EFAULT」口径一致。 */
    if (for_write && !prot.is_writeable) {
        (void)ummu_host_put(host);
        ummu_interval_put(held_iv);
        return -EFAULT;
    }

    /* 回锁校验：同一 VA 仍指向同一 binding（vbase / host / host_off /
     * bytes / vend 全一致），否则说明期间发生 munmap / 重映射 → EFAULT。 */
    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        ummu_interval_t* iv = p->vm->find_by_vaddr(va);
        binding_t* b = (iv != nullptr) ? iv->find_binding(va) : nullptr;
        const bool same = (iv == held_iv && iv != nullptr && !iv->dying &&
                           b != nullptr &&
                           iv->vend == vend &&
                           b->vbase == vbase &&
                           b->host == host &&
                           b->host_off == host_off &&
                           b->bytes == bytes);
        if (!same) {
            (void)ummu_host_put(host);
            ummu_interval_put(held_iv);
            return -EFAULT;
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

    const int k = ummu_faultin_page(&req, nullptr);

    (void)ummu_host_put(host);
    ummu_interval_put(held_iv);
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
int ummu_host_zero_create(uint64_t bytes, content_host_t** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (!g_ummu_ready) return -EINVAL;
    if (bytes == 0) return -EINVAL;

    pure_mem_t* p = host_alloc_raw();
    if (p == nullptr) return -ENOMEM;

    p->flags             = UMMU_PROXY_ANON;
    p->host.window_size  = bytes;
    p->host.klass        = CONTENT_ANON;
    p->host.page_state   = page_state_t::user_anonymous;
    p->host.ops          = &g_pure_mem_ops;
    p->tree.reclaim_policy = CONTENT_RECLAIM_SWAPOUT;

    if (!host_publish(p)) {
        delete p;
        return -ENOMEM;
    }
    *out = &p->host;
    return 0;
}

int ummu_host_put(content_host_t* host)
{
    if (host == nullptr) return -EINVAL;
    if (!g_ummu_ready) return -EINVAL;

    /* 通用宿主释放：不假设具体宿主类型；refcount 递减与归零判定在同一
     * host.lock 临界区内原子完成，归零后先放锁再调 ops->release（锁外）。 */
    bool underflow = false;
    const bool became_zero = host_unref_became_zero(host, &underflow);
    if (underflow) return -EINVAL;
    if (!became_zero) return 0;
    if (host->ops == nullptr || host->ops->release == nullptr) return -EINVAL;
    host->ops->release(host);
    return 0;
}

/* ── VMA 生命周期租约 ────────────────────────────────────────────────────
 *
 * `active_users` 不是新的锁：try_hold / mark_dying 在 process_vm_table.lock
 * 内调用，put 使用原子递减，摘除方在放掉 vm.lock 后等待计数归零。这样锁外
 * AddressSpace 写 PTE 的阶段仍有 interval 对象存活，且 teardown 一定晚于最后
 * 一个可能写 PTE 的调用。 */
bool ummu_interval_try_hold(ummu_interval_t* iv)
{
    if (iv == nullptr || iv->dying) return false;
    const uint32_t cur = __atomic_load_n(&iv->active_users, __ATOMIC_ACQUIRE);
    if (cur == UINT32_MAX) return false;
    __atomic_add_fetch(&iv->active_users, 1u, __ATOMIC_ACQ_REL);
    return true;
}

void ummu_interval_put(ummu_interval_t* iv)
{
    if (iv == nullptr) return;
    uint32_t cur = __atomic_load_n(&iv->active_users, __ATOMIC_ACQUIRE);
    while (cur != 0) {
        if (__atomic_compare_exchange_n(&iv->active_users, &cur, cur - 1u,
                                        false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

void ummu_interval_mark_dying(ummu_interval_t* iv)
{
    if (iv != nullptr) iv->dying = true;
}

void ummu_interval_wait_quiescent(ummu_interval_t* iv)
{
    if (iv == nullptr) return;
    while (__atomic_load_n(&iv->active_users, __ATOMIC_ACQUIRE) != 0) {
        if (local_irq_enabled()) {
            kthread_yield();
        } else {
            asm volatile("pause" ::: "memory");
        }
    }
}

/* ════════════════════════════════════════════════════════════════════════
 * ummu_init — 幂等初始化
 *
 *   H1-d 起不再分配任何固定槽池：proxy 走 kemalloc（`new`）。本函数只剩
 *   「置就绪标志」，首次成功后再次调用直接返回成功。
 *   单线程 bring-up 上下文调用；不做并发保护（v0.0.0 约定）。
 * ════════════════════════════════════════════════════════════════════════ */
int ummu_init()
{
    g_ummu_ready = true;
    return 0;
}


/* ════════════════════════════════════════════════════════════════════════
 * interval
 *
 *   create：堆分配 + 真构造；prot 存入 VMA 供 AddressSpace 生成 PTE。
 *   destroy：要求 bindings 已空（先 ummu_unbind_all），否则拒绝，不静默漏节点。
 * ════════════════════════════════════════════════════════════════════════ */
int ummu_interval_create(uint64_t vbase, uint64_t npages,
                         pgaccess prot, ummu_interval_t** out)
{
    if (out == nullptr) return -EINVAL;
    *out = nullptr;
    if (npages == 0 || npages > (UINT64_MAX >> 12)) return -EINVAL;
    const uint64_t bytes = npages << 12;
    if (vbase == 0 || vbase > UINT64_MAX - bytes) return -EINVAL;

    ummu_interval_t* iv = new ummu_interval_t{};
    if (iv == nullptr) return -ENOMEM;

    iv->vbase      = vbase;
    iv->vend       = vbase + bytes;
    iv->prot       = prot;
    iv->owner_slot = nullptr;    /* 由 process_vm_table 插入方回填 */

    *out = iv;
    return 0;
}

int ummu_interval_destroy(ummu_interval_t* iv)
{
    if (iv == nullptr) return -EINVAL;
    if (__atomic_load_n(&iv->active_users, __ATOMIC_ACQUIRE) != 0)
        return -EBUSY;
    if (!iv->bindings.empty()) {
        /* 调用方必须先 ummu_unbind_all；否则节点仍挂在 proxy->host.rmap 上，
         * 直接 delete interval 会让那些反查链悬空。 */
        return -EBUSY;
    }
    delete iv;
    return 0;
}


/* ════════════════════════════════════════════════════════════════════════
 * bind / unbind / interval split
 *
 *   bind：先做廉价参数/对齐校验，再 host_ref（host.lock，绑定引用 +1），
 *         然后 range_ok（inode 取 i_lock 快照 i_size；持引用后宿主不会
 *         在窗口内被销毁），最后逐节点 new 并插 interval 链 + host rmap。
 *         任何失败按逆序回滚（unref，若归零锁外 release）。
 *
 *   【锁序 / 不嵌套】process_vm_table.lock > pure_mem_t.lock，且
 *   process_vm_table.lock > inode::i_lock；host_ref 与 range_ok 顺序执行、
 *   各自放锁，host.lock 与 i_lock 不嵌套。unbind 先出 rmap 锁块再 unref。
 *
 *   unbind：从两条链摘除并 delete 节点，再放弃绑定引用（ref--）；归零则
 *   在 host.lock 释放后、锁外调用 host->ops->release（不 cast 具体宿主）。
 * ════════════════════════════════════════════════════════════════════════ */
int ummu_bind(ummu_interval_t* iv, content_host_t* host,
              uint64_t vbase, uint64_t bytes, uint64_t host_off)
{
    if (iv == nullptr || host == nullptr || bytes == 0) return -EINVAL;
    /* I2：binding ⊆ interval。 */
    if (vbase < iv->vbase || vbase >= iv->vend ||
        bytes > iv->vend - vbase) {
        return -EINVAL;
    }
    /* vbase + bytes 不得回绕。 */
    if (vbase > UINT64_MAX - bytes) return -EINVAL;
    /* 映射层按页粒度裁剪（fault / unmap 都从 binding 起点换回 VA），所以
     * vbase / host_off 必须 4K 对齐；bytes 允许是页内尾巴（PT_LOAD 末段）。 */
    if (((vbase | host_off) & 0xFFFull) != 0) return -EINVAL;
    if (!g_ummu_ready) return -EINVAL;

    /* 9C-IV 顺序：先 host_ref 拿到绑定引用，再做 range_ok。range_ok 对
     * inode host 会取 i_lock 读 i_size；若先校验后取引用，inode 可能在
     * 窗口内被销毁（UAF）。持引用期间宿主不会归零销毁；失败按逆序 unref
     * （若恰好归零则锁外 release，与 ummu_unbind_node 同口径）。 */
    if (!host_ref(host)) return -EINVAL;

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
        (void)host_unref_and_release(host);
        return -EINVAL;
    }

    binding_t* node = new binding_t{};
    if (node == nullptr) {
        (void)host_unref_and_release(host);
        return -ENOMEM;
    }
    node->vbase          = vbase;
    node->bytes          = bytes;
    node->host_off      = host_off;
    node->host           = host;
    node->owner_vm       = iv->owner_slot;
    node->prot           = iv->prot;
    node->bind_id        = bind_id_next();
    node->owner_interval = iv;

    /* interval->bindings 无自锁：调用方（process_vm_table 写锁）保证串行。 */
    if (!iv->bindings.insert_sorted<binding_vbase_cmp>(*node)) {
        delete node;
        (void)host_unref_and_release(host);
        return -EINVAL;
    }

    bool linked = false;
    {
        spinlock_interrupt_about_guard g(host->lock);
        linked = host->rmap.push_back(*node);
    }
    if (!linked) {
        (void)iv->bindings.erase(*node);
        delete node;
        (void)host_unref_and_release(host);   /* 回滚绑定引用 */
        return -EINVAL;
    }
    return 0;
}

int ummu_unbind_node(binding_t* node)
{
    if (node == nullptr) return -EINVAL;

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

    if (h == nullptr) return 0;

    /* 放弃一个绑定引用；refcount 递减与归零判定在同一 host.lock 内原子完成
     * （上面 rmap 锁块已退出），归零后的释放经 host->ops->release 在锁外调用。 */
    return host_unref_and_release(h);
}

int ummu_unbind_all(ummu_interval_t* iv)
{
    if (iv == nullptr) return -EINVAL;

    /* 边摘边取：front() 每次给出当前链首，unbind_node 会把节点摘掉并 delete。 */
    while (binding_t* node = iv->bindings.front()) {
        const int sub = ummu_unbind_node(node);
        if (sub < 0) return sub;
    }
    return 0;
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
int ummu_interval_split(ummu_interval_t* iv, uint64_t X,
                        ummu_interval_t** out_right)
{
    if (out_right == nullptr) return -EINVAL;
    *out_right = nullptr;
    if (iv == nullptr || (X & 0xFFFull) != 0 ||
        X <= iv->vbase || X >= iv->vend) {
        return -EINVAL;
    }

    const uint64_t right_pages = (iv->vend - X) >> 12;
    ummu_interval_t* right = nullptr;
    const int crc = ummu_interval_create(X, right_pages, iv->prot, &right);
    if (crc < 0) return crc;
    right->fault       = iv->fault;
    right->owner_slot  = iv->owner_slot;
    right->shared_file = iv->shared_file;
    right->shared_file_writeable = iv->shared_file_writeable;

    const uint64_t orig_vend = iv->vend;
    /* 先缩短左半：树里 iv 的 [vbase, vend) 若仍覆盖 X，插入右半会被判重叠。 */
    iv->vend = X;

    bool right_inserted = false;
    if (iv->owner_slot != nullptr) {
        right_inserted = iv->owner_slot->insert_interval(*right);
        if (!right_inserted) {
            iv->vend = orig_vend;
            (void)ummu_interval_destroy(right);
            return -EINVAL;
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
        (void)ummu_interval_destroy(right);
    };

    /* 1) vbase >= X 的 binding 整体搬到右半。bindings 升序，这些都在尾部。
     *    搬移不改几何/owner_vm/bind_id；owner_interval 只作回指，不再被
     *    无锁快照读取。 */
    while (!iv->bindings.empty()) {
        binding_t* b = iv->bindings.back();
        if (b->vbase < X) break;
        (void)iv->bindings.erase(*b);
        /* interval 列表/owner_interval 修改与 rmap 快照的观测面隔离：先移入
         * 右半 interval（同一 vm.lock 写临界区），再在 host.lock 内刷新回指。 */
        b->owner_interval = right;
        if (!right->bindings.insert_sorted<binding_vbase_cmp>(*b)) {
            /* 键唯一且节点已摘链，理论不可达；兜底放回后整体回滚。 */
            b->owner_interval = iv;
            (void)iv->bindings.insert_sorted<binding_vbase_cmp>(*b);
            rollback();
            return -EINVAL;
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
            return -ENOMEM;
        }
        rn->vbase          = X;
        rn->bytes          = cross->vbase + cross->bytes - X;
        rn->host_off      = cross->host_off + left_bytes;
        rn->host           = cross->host;
        rn->owner_vm       = cross->owner_vm;
        rn->prot           = cross->prot;
        rn->bind_id        = bind_id_next();
        rn->owner_interval = right;

        /* 先链 interval（右半），再 host_ref（host.lock 独立临界区），
         * 再 host.lock 推 rmap；与 ummu_bind 同序，失败逆序回滚。 */
        if (!host_ref(cross->host)) {
            delete rn;
            rollback();
            return -ENOMEM;
        }

        if (!right->bindings.insert_sorted<binding_vbase_cmp>(*rn)) {
            (void)host_unref_and_release(cross->host);
            delete rn;
            rollback();
            return -EINVAL;
        }

        /* 几何变更 + 新右节点发布：同 host.lock 临界区更新左半 bytes/bind_id
         * 并推入右半 rmap，保证 rmap 快照看不到半改的版本（若 rmap push 失败
         * 则恢复左半并把新 id 再递增，回滚下仍保持单调版本）。 */
        bool linked = false;
        {
            spinlock_interrupt_about_guard hg(cross->host->lock);
            cross->bytes = left_bytes;
            cross->bind_id = bind_id_next();
            linked = cross->host->rmap.push_back(*rn);
            if (!linked) {
                cross->bytes += rn->bytes;
                cross->bind_id = bind_id_next();
            }
        }
        if (!linked) {
            (void)right->bindings.erase(*rn);
            (void)host_unref_and_release(cross->host);
            delete rn;
            rollback();
            return -EINVAL;
        }
    }

    *out_right = right;
    return 0;
}

int ummu_interval_teardown(ummu_interval_t* iv)
{
    if (iv == nullptr) return -EINVAL;

    /* 只 unbind：每个绑定 ref--，最后一个引用归零的 proxy 由 unbind 内部释放。
     * 不再按 interval 收集 proxy 去 destroy（草案 §10）。 */
    const int sub = ummu_unbind_all(iv);
    if (sub < 0) return sub;

    return ummu_interval_destroy(iv);
}

/* ════════════════════════════════════════════════════════════════════════
 * ummu_interval_teardown_sweep — 解绑 + 对存活共享 proxy 清扫空洞
 *
 * 部分 munmap / brk 收缩删的是 proxy 的一个子窗口，proxy 常被别的 interval
 * （同一进程的左右残段，或跨进程）继续绑定。unbind 后这些 proxy 仍活着，
 * 而 PTE 已由调用方撤掉；此时必须立即 sweep，把落在空洞里的 chunk 释放
 * （草案 §7.5：孤儿在产生它的那次操作内回收，永不进 swap）。
 *
 * WP9B-2 并发/耗时修复：
 *   · 旧实现用「unbind 前快照 refcount > 绑定节点数」判定存活，存在并发
 *     trans/put 窗口（判定为存活后、真正 sweep 前外部引用可能已释放），
 *     且整个 teardown+sweep 在调用方 vm 写锁（IF=0）内执行；order0 90MiB
 *     的 O(N²) 清扫因此把同核 IF=0 卡 >500ms，锁死 IPI_RETURNABLE 递送。
 *   · 现在先对本 interval 内每个唯一宿主取一个真实临时引用（host_ref /
 *     ummu_host_get，host.lock 叶锁内原子 +1），保证跨 unbind 与 sweep
 *     宿主对象绝不 UAF；unbind_all 之后若 refcount 仍 >1（除临时引用外
 *     还有外部绑定/引用）才 sweep，最后在无锁路径 ummu_host_put 归还
 *     临时引用（归零时 release 在 host.lock 外执行）。
 *   · 本函数只在 host.lock 内做宿主树/rmap 操作，不取 vm 锁；调用方把
 *     interval 从 vm 表摘除后即可在锁外调用（间隔生命周期由调用方保证
 *     已不可达，见 ummu.h 契约）。
 * ════════════════════════════════════════════════════════════════════════ */
int ummu_interval_teardown_sweep(ummu_interval_t* iv)
{
    if (iv == nullptr) return -EINVAL;

    /* 0.0.2 单 interval 的绑定数很小（PT_LOAD ≤ 3、mmap 1、heap 1~2）；
     * 固定数组避免锁内堆分配。溢出只影响「孤儿回收及时性」，不影响正确性：
     * 溢出的 proxy 不取临时引用、不 sweep，等它最后一个绑定者 teardown 时
     * 由 host 归零释放整体回收。 */
    constexpr uint32_t kMaxProxies = 32;
    content_host_t* survivors[kMaxProxies];
    bool held[kMaxProxies];
    uint32_t n = 0;

    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        content_host_t* h = it->host;
        if (h == nullptr) continue;
        uint32_t k = 0;
        while (k < n && survivors[k] != h) ++k;
        if (k < n) continue;
        if (n >= kMaxProxies) continue;   /* 溢出：不保活、不 sweep */
        survivors[n] = h;
        held[n] = (ummu_host_get(h) == 0);
        ++n;
    }

    const int sub = ummu_unbind_all(iv);
    if (sub < 0) {
        for (uint32_t i = 0; i < n; ++i) {
            if (held[i]) (void)ummu_host_put(survivors[i]);
        }
        return sub;
    }

    for (uint32_t i = 0; i < n; ++i) {
        if (!held[i]) continue;
        /* 临时引用占 1：>1 说明还有外部引用/绑定，宿主在解绑后仍存活，
         * 需要回收本次 unbind 挖出的空洞；==1 时交由 host_put 触发的
         * release 整体回收（与旧 alive=false 跳 sweep 语义一致）。 */
        if (host_refcount_load(survivors[i]) > 1) {
            ummu_proxy_sweep_holes(survivors[i]);
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (held[i]) (void)ummu_host_put(survivors[i]);
    }

    return ummu_interval_destroy(iv);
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
 * WP9B-2 复杂度修复：旧实现每批都从 XArray 头重扫全表 + 每条 rmap
 * （O(|pages|²·|rmap|)）；现在以单调 cursor 用 for_each_range 每张 chunk
 * 本次 sweep 只访问一次，每批锁内只收集 kBatch 个并原地摘链，锁外统一
 * 释放；rmap 覆盖在锁内合并成有序区间表（小表 O(M²)/页 O(K)，rmap 超过
 * kMaxSweepCover 才回退线性覆盖判定）。不持 host.lock 调 release/睡眠。
 * XArray 不能边遍历边 erase，所以每批先在锁内收集再按 key 擦除，但 cursor
 * 推进到本批最后一条之后，不再重扫旧键。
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
    /* page_index::for_each_range 内部做 len+0xFFF 防溢出换算，这里留出 4K
     * 余量，保证从任意 cursor 到键空间末端都能覆盖且不 ulen 回绕。 */
    const uint64_t kScanLen = UINT64_MAX - 0xFFFull;
    uint64_t cursor = 0;

    for (;;) {
        chunk* retired[kBatch];
        uint64_t retired_keys[kBatch];
        uint32_t n = 0;
        bool reached_end = false;
        uint64_t next_cursor = cursor;

        {
            /* 锁内只摘链：先收集孤儿指针，再按 key 擦除。
             * 不能边 for_each 边 erase（XArray 遍历游标会失效），所以先收集副本、
             * 再逐个 erase；erase 返回被摘下的 chunk*，即锁外要 retire 的对象。 */
            spinlock_interrupt_about_guard g(host->lock);
            sweep_cover_t covers[kMaxSweepCover];
            uint32_t ncover = 0;
            const bool cover_ok = sweep_cover_locked(host, covers, &ncover);

            chunk* victims[kBatch];
            uint64_t victim_keys[kBatch];
            uint32_t vn = 0;
            uint32_t examined = 0;
            uint64_t last_off = 0;
            uint64_t last_size = 0;
            tree->pages.for_each_range(cursor, kScanLen, [&](uint64_t off, chunk& c) {
                if (off < cursor) return true;
                last_off = off;
                const uint64_t csize = 4096ULL << (c.order() & 31u);
                last_size = csize;
                ++examined;

                /* 被 pin / 仍挂 PTE / 被借用 / 在途 busy 的页不许回收，
                 * 本轮跳过，等状态解除后的下一次 sweep 再判断。
                 * busy 含 swapoff Phase1 对 SWAPPED chunk 置的 kOnDma latch：
                 * 本路径可能处于 IF=0（teardown 扫洞），不得睡眠等待，按冻结
                 * 口径接受延迟退休——跳过不摘链，记录/槽/帧都留在树里；若竞态
                 * 下摘链后才在 ummu_chunk_release 看到 deferred_busy，下方会
                 * 把记录原样插回原 key（fail-closed，不丢槽、不丢帧），待
                 * swapoff 提交/回滚 wake 后的下一次 sweep/宿主销毁回收。 */
                if (c.pin_count == 0 && c.map_count == 0 &&
                    c.borrow_count == 0 && !chunk_is_busy(c)) {
                    const bool covered = cover_ok
                        ? sweep_cover_contains(covers, ncover, off)
                        : proxy_rmap_covers(host, off);
                    if (!covered) {
                        victim_keys[vn] = off;
                        victims[vn++] = &c;
                    }
                }
                return examined < kBatch;
            });

            if (examined < kBatch) {
                reached_end = true;
            } else if (last_off > UINT64_MAX - last_size) {
                reached_end = true;
            } else {
                next_cursor = last_off + last_size;
            }

            for (uint32_t i = 0; i < vn; ++i) {
                /* victims[i] 在 erase 前有效；erase 后旧指针作废，用返回的 old。
                 * erase 返回 null 理论上不可达（刚在锁内看到过），跳过不碰野指针。 */
                (void)victims;
                chunk* old = tree->pages.erase(victim_keys[i]);
                if (old != nullptr) {
                    if (old->state() == ummu::chunk_state::borrowed) {
                        old->add_flag(ummu::chunk_flags::kDetached);
                    }
                    retired_keys[n] = victim_keys[i];
                    retired[n++] = old;
                }
            }
        }

        /* 锁外做统一状态分派：RESIDENT 放帧、SWAPPED 还槽（绝不当 paddr）、
         * BORROWED 经宿主 retire_borrowed 归还借用（缺省仅 delete），在途 busy
         * 不删并延迟（若摘链后才发现 busy 则放回树）。 */
        uint64_t freed = 0;
        for (uint32_t i = 0; i < n; ++i) {
            chunk* c = retired[i];
            if (c == nullptr) continue;
            if (c->state() == ummu::chunk_state::borrowed) {
                /* direct sweep 退休不属于 private pending orphan：清掉
                 * kDetached 再进宿主 retire 回调，防止误扣 orphan_borrowed。 */
                c->clear_flag(ummu::chunk_flags::kDetached);
            }
            ummu_chunk_release_info info{};
            const int rc = ummu_chunk_release(host, c, nullptr, &info);
            if (rc != 0) {
                /* fail-closed：还槽/释放失败时记录未删，放回树里并保留宿主，
                 * 不继续本轮 sweep（避免反复失败/丢记录）。 */
                spinlock_interrupt_about_guard g(host->lock);
                if (c->state() == ummu::chunk_state::borrowed) {
                    c->clear_flag(ummu::chunk_flags::kDetached);
                }
                if (tree->pages.find(retired_keys[i]) != c)
                    (void)tree->pages.insert(retired_keys[i], c);
                return;
            }
            if (info.status != ummu_chunk_release_status::released) {
                spinlock_interrupt_about_guard g(host->lock);
                if (c->state() == ummu::chunk_state::borrowed) {
                    c->clear_flag(ummu::chunk_flags::kDetached);
                }
                if (tree->pages.find(retired_keys[i]) != c)
                    (void)tree->pages.insert(retired_keys[i], c);
                continue;
            }
            freed += info.released_pages;
        }
        if (is_anon) obs_anon_free(obs_current_process(), freed);

        if (reached_end) break;
        cursor = next_cursor;
    }
}
