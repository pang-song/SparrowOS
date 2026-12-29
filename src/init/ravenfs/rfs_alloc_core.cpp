/**
 * rfs_alloc_core.cpp — fs_allocator 语义翻译（纯内存、宿主可链接、无 I/O）
 *
 * 头文件 rfs_alloc_core.h 的逐条落地。真值 = ravenfs/juvenile_god/：
 *   · juvenile_god/fs_allocator.cpp        （mgr_slice_t / inode_data_plane_t）
 *   · juvenile_god/fs_allocator_router.cpp （片数推导 / preferred / 定点对）
 *
 * 三条内核化纪律（与 god 的差异全部集中在这里）：
 *   1. 主树 owning、副树侵入：一条区间只占一块内存（主树 Node 的 data），
 *      副树的钩子就在这块 data 里。插入 = 主树先、从树后；删除相反。
 *   2. 主树节点来自注入的 heap_env_t：insert 真分配、erase 立即归还；
 *      一次操作要插 n 条就先 prepare(n) 预占待用节点，结束后 trim 归还余量
 *      （失败原子，树里不藏内存）。
 *   3. 释放类不可逆路径（free_interval 已消费段）不回滚，与 god 同语义。
 */
#include "abi/base_types.h"
#include "init/ravenfs/rfs_alloc_core.h"

namespace rfs {

/* ════════════════════════════════════════════════════════════════════════
 * 小工具
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

/// heap 是否可用于本层（alloc/free 两向都必须有）。
inline bool heap_usable(const heap_env_t* heap)
{
    return heap != nullptr && heap->alloc_alignlog2 != nullptr &&
           heap->free != nullptr;
}

} // namespace

/* ════════════════════════════════════════════════════════════════════════
 * fr_space — 主树 owning/dynamic（by base）+ 副树侵入式（by size）
 * ════════════════════════════════════════════════════════════════════════ */
int rfs_fr_cmp_base(const rfs_fr_elem& a, const rfs_fr_elem& b)
{
    if (a.base < b.base) return -1;
    if (a.base > b.base) return 1;
    return 0;
}

int rfs_fr_cmp_size(const rfs_fr_elem& a, const rfs_fr_elem& b)
{
    if (a.len != b.len) return (a.len < b.len) ? -1 : 1;
    if (a.base < b.base) return -1;
    if (a.base > b.base) return 1;
    return 0;
}

bool fr_space::link(u64 base, u64 len)
{
    rfs_fr_elem probe{};
    probe.base = base;
    probe.len = len;

    if (!pos_.insert(probe)) return false;          /* 主树先（唯一真相源） */
    rfs_fr_elem* stored = pos_.find(probe);         /* 节点里的那份 data */
    if (stored == nullptr || !size_.insert(*stored)) {
        (void)pos_.erase(probe);                    /* 回滚主树 */
        return false;
    }
    ++count_;
    free_ += len;
    return true;
}

bool fr_space::unlink(u64 base, u64 len)
{
    rfs_fr_elem probe{};
    probe.base = base;
    probe.len = len;

    rfs_fr_elem* stored = pos_.find(probe);
    if (stored == nullptr) return false;
    size_.erase(*stored);                           /* 从树先 */
    (void)pos_.erase(probe);                        /* 主树后（归还节点） */
    if (count_ != 0) --count_;
    free_ -= len;
    return true;
}

bool fr_space::reserve()
{
    return pos_.prepare(1);
}

void fr_space::unreserve()
{
    pos_.trim();                                    /* 未用的预取节点还 heap */
}

void fr_space::clear()
{
    size_.clear();                                  /* 只清根，不碰元素 */
    pos_.reset();                                   /* 节点全部还 heap */
    count_ = 0;
    free_ = 0;
    total_inodes_ = 0;
    inited_ = false;
}

int fr_space::init(const rfs_fr_cfg& cfg, const heap_env_t* heap)
{
    clear();
    const rfs_fr_range* ranges = cfg.ranges;
    const u64 count = cfg.count;
    if (!heap_usable(heap) || cfg.total_inodes == 0) return RC_ERR_STATE;
    if (count != 0 && ranges == nullptr) return RC_ERR_STATE;

    pos_.init(heap);
    total_inodes_ = cfg.total_inodes;

    for (u64 i = 0; i < count; ++i) {
        const rfs_fr_range f = ranges[i];
        if (f.len == 0) continue;                          /* god 同：零长跳过 */
        if (f.base == 0) goto fail;                        /* idx0 归 root */
        if (f.base >= cfg.total_inodes || f.len > cfg.total_inodes - f.base) goto fail;

        {
            rfs_fr_elem probe{};
            probe.base = f.base;
            rfs_fr_elem* it = pos_.lower_bound_probe(probe);
            if (it != nullptr && it->base < f.base + f.len) goto fail;   /* 后继重叠 */
            rfs_fr_elem* prev = pos_.prev_probe(probe);
            if (prev != nullptr && prev->base + prev->len > f.base) goto fail; /* 前驱重叠 */
        }

        if (!link(f.base, f.len)) goto fail;
    }

    inited_ = true;
    return RC_OK;

fail:
    clear();
    return RC_ERR_STATE;
}

int fr_space::alloc(u64* out_inum)
{
    if (!inited_ || out_inum == nullptr) return RC_ERR_STATE;
    rfs_fr_elem* e = size_.first();          /* 最小 len（同 len 最小 base） */
    if (e == nullptr) return RC_ERR_NO_INODE;

    const u64 b = e->base;
    const u64 l = e->len;
    if (l == 0) return RC_ERR_STATE;          /* 内部错误 */

    /* 先备后用：头部下挖要插 1 条余段，先把节点要到手；
     * unlink 会立即把旧节点还给 heap，但那次释放不能反过来当 newNode 用
     * （否则又变成隐形池）。 */
    if (l > 1 && !pos_.prepare(1)) return RC_ERR_STATE;
    if (!unlink(b, l)) { pos_.trim(); return RC_ERR_STATE; }
    if (l > 1) {
        if (!link(b + 1, l - 1)) {            /* 头部下挖：余段 base 前移 */
            (void)link(b, l);                 /* 内部不变量被破坏，尽量复原 */
            pos_.trim();
            return RC_ERR_STATE;
        }
    }
    pos_.trim();
    *out_inum = b;
    return RC_OK;
}

int fr_space::free_inode(u64 inum)
{
    if (!inited_) return RC_ERR_STATE;
    if (inum == 0) return RC_OK;                          /* root 永不释放 */
    if (inum >= total_inodes_) return RC_OK;               /* 越界忽略（god 同） */
    if (contains(inum)) return RC_OK;                      /* 幂等 */

    if (!pos_.prepare(1)) return RC_ERR_STATE;             /* 先备后用：树不动 */
    const bool ok = link(inum, 1);
    pos_.trim();
    return ok ? RC_OK : RC_ERR_STATE;
}

int fr_space::add_range(u64 base, u64 len)
{
    if (!inited_ || len == 0) return RC_ERR_STATE;
    if (base == 0 || base >= total_inodes_ || len > total_inodes_ - base)
        return RC_ERR_STATE;

    /* 调用方契约：新段不与既有区间重叠（grow / 装载）。这里仍做一次防御。 */
    {
        rfs_fr_elem probe{};
        probe.base = base;
        rfs_fr_elem* it = pos_.lower_bound_probe(probe);
        if (it != nullptr && it->base < base + len) return RC_ERR_STATE;
        rfs_fr_elem* prev = pos_.prev_probe(probe);
        if (prev != nullptr && prev->base + prev->len > base) return RC_ERR_STATE;
    }

    if (!pos_.prepare(1)) return RC_ERR_STATE;
    const bool ok = link(base, len);
    pos_.trim();
    return ok ? RC_OK : RC_ERR_STATE;
}

bool fr_space::contains(u64 inum) const
{
    if (!inited_) return false;
    rfs_fr_elem probe{};
    probe.base = inum;
    const rfs_fr_elem* prev = pos_.lower_bound_probe(probe);
    if (prev == nullptr || prev->base != inum) prev = pos_.prev_probe(probe);
    return prev != nullptr && inum < prev->base + prev->len;
}

u64 fr_space::dump(rfs_fr_range* out, u64 cap) const
{
    if (out == nullptr || cap == 0) return 0;
    u64 n = 0;
    for (rfs_fr_pos_tree::const_iterator it = pos_.cbegin();
         it != pos_.cend() && n < cap; ++it, ++n) {
        out[n].base = it->base;
        out[n].len = it->len;
    }
    return n;
}

bool fr_space::check() const
{
    if (!size_.check()) return false;
    if (pos_.live() != count_) return false;

    u64 n = 0;
    u64 sum = 0;
    u64 prev_end = 0;
    for (rfs_fr_pos_tree::const_iterator it = pos_.cbegin();
         it != pos_.cend(); ++it) {
        const rfs_fr_elem& e = *it;
        if (n != 0 && e.base < prev_end) return false;     /* 不重叠 */
        if (e.len == 0) return false;
        if (e.base >= total_inodes_ || e.len > total_inodes_ - e.base) return false;
        prev_end = e.base + e.len;
        sum += e.len;
        if (size_.find(e) == nullptr) return false;        /* 从 ⊆ 主 */
        ++n;
    }
    return n == count_ && sum == free_;
}

/* ════════════════════════════════════════════════════════════════════════
 * rfs_extent_tree — 容器拥有节点，节点来自 heap
 * ════════════════════════════════════════════════════════════════════════ */
int rfs_ip_cmp(const rfs_inode_extent& a, const rfs_inode_extent& b)
{
    if (a.lblk < b.lblk) return -1;
    if (a.lblk > b.lblk) return 1;
    return 0;
}

int rfs_extent_tree::init(const heap_env_t* heap)
{
    if (!heap_usable(heap)) return RC_ERR_STATE;
    Base::init(heap);                  /* reset + 绑定 */
    return RC_OK;
}

const rfs_inode_extent* rfs_extent_tree::find_cover(u64 lblk) const
{
    /* 首个 lblk > target 的前一格即「可能覆盖 target」的映射。 */
    const_iterator it = Base::upper_bound_by([lblk](const rfs_inode_extent& e) -> int {
        if (e.lblk > lblk) return 1;
        if (e.lblk < lblk) return -1;
        return 0;
    });
    if (it == cend()) {
        if (empty()) return nullptr;
        --it;
    } else if (it == cbegin()) {
        return nullptr;
    } else {
        --it;
    }
    if (lblk >= it->lblk + it->length) return nullptr;
    return &*it;
}

/* ════════════════════════════════════════════════════════════════════════
 * blk_slice — mgr_slice_t 翻译
 * ════════════════════════════════════════════════════════════════════════ */
int rfs_blk_cmp_base(const rfs_blk_elem& a, const rfs_blk_elem& b)
{
    if (a.base < b.base) return -1;
    if (a.base > b.base) return 1;
    return 0;
}

int rfs_blk_cmp_size(const rfs_blk_elem& a, const rfs_blk_elem& b)
{
    if (a.len != b.len) return (a.len < b.len) ? -1 : 1;
    if (a.base < b.base) return -1;
    if (a.base > b.base) return 1;
    return 0;
}

bool blk_slice::link(u64 base, u64 len)
{
    rfs_blk_elem probe{};
    probe.base = base;
    probe.len = len;

    if (!pos_.insert(probe)) return false;
    rfs_blk_elem* stored = pos_.find(probe);
    if (stored == nullptr || !size_.insert(*stored)) {
        (void)pos_.erase(probe);
        return false;
    }
    return true;
}

bool blk_slice::unlink(u64 base, u64 len)
{
    rfs_blk_elem probe{};
    probe.base = base;
    probe.len = len;

    rfs_blk_elem* stored = pos_.find(probe);
    if (stored == nullptr) return false;
    size_.erase(*stored);
    (void)pos_.erase(probe);
    return true;
}

int blk_slice::init(const rfs_blk_slice_cfg& cfg, const heap_env_t* heap)
{
    const u8* bits = cfg.bits;
    const u64 origin = cfg.origin;
    const u64 count = cfg.count;
    if (workable_) return RC_ERR_STATE;
    if (bits == nullptr || count == 0 || !heap_usable(heap)) return RC_ERR_STATE;
    if (count > ~0ULL - origin) return RC_ERR_STATE;

    /* 锁与树同寿：先构造（世界实现决定它在 storage 上放什么），
     * 失败路径统一走 shutdown() 对位 destroy。 */
    lock.init();
    lock_inited_ = true;

    pos_.init(heap);
    size_.clear();

    origin_ = origin;
    bits_ = count;
    free_count_ = 0;
    hint_ = origin;

    /* 扫描位图、建双树。空位图（runs==0）也允许：运行期 free_interval
     * 仍可从 heap 取节点插入。 */
    for (u64 i = 0; i < count;) {
        const bool used = ((bits[i >> 3] >> (i & 7)) & 1u) != 0;
        if (used) { ++i; continue; }
        const u64 start = i;
        while (i < count && (((bits[i >> 3] >> (i & 7)) & 1u) == 0)) ++i;
        const u64 len = i - start;

        if (!link(origin_ + start, len)) {   /* 位图扫描保证 base 唯一；失败=OOM */
            shutdown();
            return RC_ERR_STATE;
        }
        free_count_ += len;
    }

    workable_ = true;
    return RC_OK;
}

void blk_slice::shutdown()
{
    if (lock_inited_) {
        lock.destroy();
        lock_inited_ = false;
    }
    size_.clear();
    pos_.reset();
    origin_ = 0;
    bits_ = 0;
    free_count_ = 0;
    hint_ = 0;
    workable_ = false;
}

int blk_slice::alloc_hard(u8 align_log2, u64 need, u64* out_base)
{
    if (!workable_ || out_base == nullptr || need == 0) return RC_ERR_STATE;
    if (align_log2 > 63) return RC_ERR_STATE;

    const u64 mask = (align_log2 == 0) ? 0ULL : ((1ULL << align_log2) - 1);

    rfs_blk_elem probe{};
    probe.base = 0;
    probe.len = need;

    for (rfs_blk_elem* e = size_.lower_bound(probe); e != nullptr; e = size_.next(*e)) {
        if (e->len < need) break;                       /* 防御：升序不应发生 */
        const u64 iv_base = e->base;
        const u64 iv_len = e->len;
        const u64 iv_end = iv_base + iv_len;
        if (iv_base > ~0ULL - mask) continue;
        const u64 s = (iv_base + mask) & ~mask;    /* 头部上挖 + 对齐 */
        if (s < iv_base || s > iv_end || need > iv_end - s) continue;

        const u64 left_len = s - iv_base;
        const u64 right_base = s + need;
        const u64 right_len = iv_end - right_base;
        const u64 inserts = ((left_len != 0) ? 1u : 0u) +
                                 ((right_len != 0) ? 1u : 0u);

        /* 先备后用：本次要插几条，就先从 heap 要几个节点（失败树不动）。 */
        if (inserts != 0 && !pos_.prepare(inserts)) {
            pos_.trim();
            return RC_ERR_STATE;
        }

        if (!unlink(iv_base, iv_len)) {
            pos_.trim();
            return RC_ERR_STATE;
        }
        if (left_len != 0) (void)link(iv_base, left_len);
        if (right_len != 0) (void)link(right_base, right_len);
        pos_.trim();                                    /* 还掉没用掉的待用节点 */

        free_count_ -= need;
        if (right_base > hint_) hint_ = right_base;     /* 只进不退 */
        *out_base = s;
        return RC_OK;
    }
    return RC_ERR_NO_BLOCK;
}

/* ════════════════════════════════════════════════════════════════════════
 * 软分配 — 驱动专用（trimmed 的 alloc_soft 语义）
 *
 * 与 god 的 block_alloc_soft（跨片、碎片优先、all-or-nothing）不同：
 *   · 这里只做「单片内、从 hint 起、允许部分交付」，因为 trimmed 的调用方
 *     按每次 ≤ want 的段循环填洞，要的是「每轮至少前进 1 块」；
 *   · 分片路由由 blk_group 逐片尝试，单分片世界自然退化为片内语义。
 * ════════════════════════════════════════════════════════════════════════ */
int blk_slice::alloc_soft(u64 want, u64* out_base, u64* got)
{
    if (!workable_ || out_base == nullptr || got == nullptr || want == 0)
        return RC_ERR_STATE;
    *got = 0;

    const u64 slice_end = origin_ + bits_;
    u64 start = 0;
    u64 run_end = 0;
    bool found = false;

    /* ① hint 起：先看 hint 落在哪个 run 里（左邻），否则 hint 之后首个 run。 */
    {
        rfs_blk_elem probe{};
        probe.base = hint_;
        rfs_blk_elem* left = pos_.prev_probe(probe);
        if (left != nullptr && left->base + left->len > hint_) {
            start   = hint_;
            run_end = left->base + left->len;
            found   = true;
        } else {
            rfs_blk_elem* right = pos_.lower_bound_probe(probe);
            if (right != nullptr) {
                start   = right->base;
                run_end = right->base + right->len;
                found   = true;
            }
        }
    }
    /* ② 回卷：hint 之后没有空闲 run → 从片首第一个 run 再来。 */
    if (!found) {
        rfs_blk_elem probe{};
        probe.base = origin_;
        rfs_blk_elem* first = pos_.lower_bound_probe(probe);
        if (first == nullptr) return RC_ERR_NO_BLOCK;
        start   = first->base;
        run_end = first->base + first->len;
    }
    if (start < origin_) start = origin_;
    if (start >= slice_end) return RC_ERR_NO_BLOCK;

    u64 take = want;
    if (take > run_end - start) take = run_end - start;
    if (take > slice_end - start) take = slice_end - start;
    if (take == 0) return RC_ERR_NO_BLOCK;

    /* ③ 从所在 run 里切掉 [start, start+take)：左/右余段至多 2 条，先备后用。 */
    rfs_blk_elem* e = nullptr;
    {
        rfs_blk_elem probe{};
        probe.base = start;
        rfs_blk_elem* eq = pos_.lower_bound_probe(probe);
        e = (eq != nullptr && eq->base == start) ? eq : pos_.prev_probe(probe);
    }
    if (e == nullptr || start < e->base || start >= e->base + e->len)
        return RC_ERR_STATE;                             /* 索引自相矛盾：不动树 */

    const u64 iv_base = e->base;
    const u64 iv_len  = e->len;
    const u64 iv_end  = iv_base + iv_len;
    const u64 left_len  = start - iv_base;
    const u64 right_base = start + take;
    const u64 right_len = iv_end - right_base;
    const u32 inserts = ((left_len != 0) ? 1u : 0u) +
                             ((right_len != 0) ? 1u : 0u);

    if (inserts != 0 && !pos_.prepare(inserts)) {
        pos_.trim();
        return RC_ERR_STATE;                             /* OOM：树一位不动 */
    }
    if (!unlink(iv_base, iv_len)) {
        pos_.trim();
        return RC_ERR_STATE;
    }
    if (left_len != 0)  (void)link(iv_base, left_len);
    if (right_len != 0) (void)link(right_base, right_len);
    pos_.trim();

    free_count_ -= take;
    if (start + take > hint_) hint_ = start + take;       /* 只进不退 */
    *out_base = start;
    *got      = take;
    return RC_OK;
}

u64 blk_slice::largest_run() const
{
    auto& tree = const_cast<rfs_blk_size_tree&>(size_);
    rfs_blk_elem* last = tree.last();
    return (last != nullptr) ? last->len : 0;
}

int blk_slice::free_interval(u64 base, u64 len)
{
    if (!workable_) return RC_ERR_STATE;
    if (base < origin_) return RC_ERR_STATE;
    {
        const u64 off = base - origin_;
        if (off > bits_ || len > bits_ - off) return RC_ERR_STATE;
    }
    if (len == 0) return RC_OK;

    rfs_blk_elem probe{};
    probe.base = base;
    rfs_blk_elem* it = pos_.lower_bound_probe(probe);     /* 首个 base' ≥ base */
    rfs_blk_elem* left = pos_.prev_probe(probe);          /* 最大 base' < base */

    if (left != nullptr && left->base + left->len > base) return RC_ERR_OVERLAP;
    if (it != nullptr && it->base < base + len) return RC_ERR_OVERLAP;

    const u64 left_base = (left != nullptr) ? left->base : 0;
    const u64 left_len = (left != nullptr) ? left->len : 0;
    const u64 right_base = (it != nullptr) ? it->base : 0;
    const u64 right_len = (it != nullptr) ? it->len : 0;

    const bool merge_left = (left != nullptr) && (left_base + left_len == base);
    const bool merge_right = (it != nullptr) && (right_base == base + len);
    const u64 new_base = merge_left ? left_base : base;
    const u64 new_end = merge_right ? (right_base + right_len) : (base + len);

    /* 不论纯插入还是融合，最终都要插 1 条合并段：先备好节点再动树。
     * （unlink 立即还 heap，不能拿那次释放当本次 insert 的内存。） */
    if (!pos_.prepare(1)) { pos_.trim(); return RC_ERR_STATE; }
    if (merge_left) (void)unlink(left_base, left_len);
    if (merge_right) (void)unlink(right_base, right_len);
    (void)link(new_base, new_end - new_base);
    pos_.trim();

    free_count_ += len;
    return RC_OK;
}

int blk_slice::soft_occupy(u64 base, u64 len, u64* rest)
{
    if (!workable_ || rest == nullptr) return RC_ERR_STATE;
    if (*rest > len) return RC_ERR_STATE;
    if (len == 0) return RC_OK;
    const u64 real = len - *rest;
    if (real == 0) return RC_OK;
    if (base < origin_) return RC_ERR_STATE;
    const u64 slice_end = origin_ + bits_;
    if (base > slice_end) return RC_ERR_STATE;

    rfs_blk_elem probe{};
    probe.base = base;
    rfs_blk_elem* lb = pos_.lower_bound_probe(probe);     /* 首个 base' ≥ base */
    rfs_blk_elem* e = (lb != nullptr && lb->base == base) ? lb : pos_.prev_probe(probe);
    if (e == nullptr || base >= e->base + e->len) {
        *rest = len;                                     /* base 处于占用位 */
        return RC_ERR_NO_BLOCK;
    }

    const u64 iv_base = e->base;
    const u64 iv_len = e->len;
    const u64 iv_end = iv_base + iv_len;
    u64 claimed = iv_end - base;
    if (claimed > real) claimed = real;
    if (base + claimed > slice_end) claimed = slice_end - base;

    const u64 left_len = base - iv_base;
    const u64 right_base = base + claimed;
    const u64 right_len = iv_end - right_base;
    const u64 inserts = ((left_len != 0) ? 1u : 0u) +
                             ((right_len != 0) ? 1u : 0u);

    if (inserts != 0 && !pos_.prepare(inserts)) {
        pos_.trim();
        return RC_ERR_STATE;
    }

    if (!unlink(iv_base, iv_len)) {
        pos_.trim();
        return RC_ERR_STATE;
    }
    if (left_len != 0) (void)link(iv_base, left_len);
    if (right_len != 0) (void)link(right_base, right_len);
    pos_.trim();

    free_count_ -= claimed;
    if (base + claimed > hint_) hint_ = base + claimed;
    *rest = len - claimed;
    return RC_OK;
}

int blk_slice::test_interval(bool val, u64 base, u64 len) const
{
    if (!workable_) return RC_ERR_STATE;
    if (base < origin_) return RC_ERR_STATE;
    {
        const u64 off = base - origin_;
        if (off > bits_ || len > bits_ - off) return RC_ERR_STATE;
    }
    if (len == 0) return RC_OK;

    rfs_blk_elem probe{};
    probe.base = base;

    if (!val) {
        const rfs_blk_elem* cand = pos_.lower_bound_probe(probe);
        if (cand == nullptr || cand->base != base) cand = pos_.prev_probe(probe);
        if (cand == nullptr || base >= cand->base + cand->len) return RC_ERR_NOT_FOUND;
        return (base + len <= cand->base + cand->len) ? RC_OK : RC_ERR_NOT_FOUND;
    }

    const rfs_blk_elem* it = pos_.lower_bound_probe(probe);   /* 首个 base' ≥ base */
    if (it != nullptr && it->base < base + len) return RC_ERR_NOT_FOUND;
    const rfs_blk_elem* prev = pos_.prev_probe(probe);        /* 最大 base' < base */
    if (prev != nullptr && prev->base + prev->len > base) return RC_ERR_NOT_FOUND;
    return RC_OK;
}

u64 blk_slice::dump(rfs_blk_run* out, u64 cap) const
{
    if (out == nullptr || cap == 0) return 0;
    u64 n = 0;
    for (rfs_blk_pos_tree::const_iterator it = pos_.cbegin();
         it != pos_.cend() && n < cap; ++it, ++n) {
        out[n].base = it->base;
        out[n].len = it->len;
    }
    return n;
}

bool blk_slice::check() const
{
    if (!size_.check()) return false;

    u64 sum = 0;
    u64 prev_end = origin_;
    u64 n = 0;
    for (rfs_blk_pos_tree::const_iterator it = pos_.cbegin();
         it != pos_.cend(); ++it) {
        const rfs_blk_elem& e = *it;
        if (e.base < prev_end) return false;
        if (e.len == 0) return false;
        if (e.base < origin_ || e.base > origin_ + bits_ ||
            e.len > origin_ + bits_ - e.base) return false;
        prev_end = e.base + e.len;
        sum += e.len;
        if (size_.find(e) == nullptr) return false;
        ++n;
    }
    return n == pos_.live() && sum == free_count_;
}

/* ════════════════════════════════════════════════════════════════════════
 * blk_group — 路由
 * ════════════════════════════════════════════════════════════════════════ */
int blk_group::init(const rfs_blk_group_cfg& cfg, const heap_env_t* heap)
{
    const u8* bitmap = cfg.bitmap;
    const u64 nbits = cfg.nbits;
    u32 cpu_slots = cfg.cpu_slots;
    const u64 min_slice_bits = cfg.min_slice_bits;
    u32 (*cpu_id)() = cfg.cpu_id;
    if (slices_ != nullptr) return RC_ERR_STATE;
    if (bitmap == nullptr || nbits == 0 || !heap_usable(heap)) return RC_ERR_STATE;
    const u64 msb = min_slice_bits ? min_slice_bits : 32768;
    if ((msb & 7) != 0) return RC_ERR_STATE;             /* 片起点必须整字节 */
    if (cpu_slots == 0) cpu_slots = 1;

    /* 2^n 上界 ∩ 满片数（god ctor 同式） */
    u64 n = 1;
    while (n < cpu_slots && n < (1ULL << 30)) n <<= 1;
    u64 cap = nbits / msb;
    if (cap == 0) cap = 1;
    if (n > cap) n = cap;
    if (n == 0) n = 1;

    u64 per = 0;
    for (;;) {
        per = ((nbits + n - 1) / n + msb - 1) / msb * msb;
        if (per == 0) per = msb;
        if ((n - 1) * per < nbits) break;
        if (n == 1) break;
        n >>= 1;
    }

    blk_slice* slices = static_cast<blk_slice*>(
        heap->alloc_alignlog2(heap->ctx, n * sizeof(blk_slice),
                              rfs_align_log2(alignof(blk_slice))));
    if (slices == nullptr) return RC_ERR_STATE;
    u32* preferred = static_cast<u32*>(
        heap->alloc_alignlog2(heap->ctx, (u64)cpu_slots * sizeof(u32),
                              rfs_align_log2(alignof(u32))));
    if (preferred == nullptr) {
        heap->free(heap->ctx, slices);
        return RC_ERR_STATE;
    }

    for (u64 i = 0; i < n; ++i) new (&slices[i]) blk_slice();
    for (u32 i = 0; i < cpu_slots; ++i)
        preferred[i] = (u32)(i % (u32)n);

    for (u64 i = 0; i < n; ++i) {
        const u64 begin = i * per;
        if (begin >= nbits) goto fail;
        u64 cnt = nbits - begin;
        if (cnt > per) cnt = per;

        /* begin 是 msb（默认 32768 bit = 4K）的倍数 ⇒ 位图指针保持 4K 对齐。 */
        if ((reinterpret_cast<uintptr_t>(bitmap + (begin >> 3)) & 4095ULL) != 0) goto fail;

        const rfs_blk_slice_cfg scfg{bitmap + (begin >> 3), begin, cnt};
        if (slices[i].init(scfg, heap) != RC_OK) goto fail;
    }

    slices_ = slices;
    preferred_ = preferred;
    slice_count_ = (u32)n;
    cpu_slots_ = cpu_slots;
    per_slice_bits_ = per;
    cpu_id_ = cpu_id;
    heap_ = heap;
    return RC_OK;

fail:
    for (u64 i = 0; i < n; ++i) slices[i].~blk_slice();
    heap->free(heap->ctx, preferred);
    heap->free(heap->ctx, slices);
    return RC_ERR_STATE;
}

void blk_group::shutdown()
{
    if (heap_ != nullptr && slices_ != nullptr) {
        for (u32 i = 0; i < slice_count_; ++i) slices_[i].~blk_slice();
        heap_->free(heap_->ctx, slices_);
    }
    if (heap_ != nullptr && preferred_ != nullptr)
        heap_->free(heap_->ctx, preferred_);
    slices_ = nullptr;
    preferred_ = nullptr;
    slice_count_ = 0;
    cpu_slots_ = 0;
    per_slice_bits_ = 0;
    cpu_id_ = nullptr;
    heap_ = nullptr;
}

int blk_group::alloc_hard(u64 count, u8 align_log2, u64* out_base)
{
    if (slices_ == nullptr || out_base == nullptr || count == 0) return RC_ERR_STATE;
    const u32 cpu = (cpu_id_ != nullptr) ? (cpu_id_() % cpu_slots_) : 0;
    bool saw_state = false;
    for (u32 round = 0; round < slice_count_; ++round) {
        const u32 idx = (preferred_[cpu] + round) % slice_count_;
        blk_slice& s = slices_[idx];
        if (!s.lock.try_lock()) continue;                /* 忙则换片 */
        u64 out = 0;
        const int rc = s.alloc_hard(align_log2, count, &out);
        s.lock.unlock();
        if (rc == RC_OK) {
            preferred_[cpu] = idx;
            *out_base = out;
            return RC_OK;
        }
        if (rc != RC_ERR_NO_BLOCK) saw_state = true;     /* OOM 等：记下后继续换片 */
    }
    return saw_state ? RC_ERR_STATE : RC_ERR_NO_BLOCK;
}

int blk_group::alloc_soft(u64 want, u64* out_base, u64* got)
{
    if (slices_ == nullptr || out_base == nullptr || got == nullptr || want == 0)
        return RC_ERR_STATE;
    *got = 0;

    const u32 cpu = (cpu_id_ != nullptr) ? (cpu_id_() % cpu_slots_) : 0;
    bool saw_state = false;
    for (u32 round = 0; round < slice_count_; ++round) {
        const u32 idx = (preferred_[cpu] + round) % slice_count_;
        blk_slice& s = slices_[idx];
        if (!s.lock.try_lock()) continue;                /* 忙则换片 */
        u64 base = 0, got_n = 0;
        const int rc = s.alloc_soft(want, &base, &got_n);
        s.lock.unlock();
        if (rc == RC_OK) {
            preferred_[cpu] = idx;
            *out_base = base;
            *got = got_n;
            return RC_OK;
        }
        if (rc != RC_ERR_NO_BLOCK) saw_state = true;     /* OOM 等：继续换片 */
    }
    return saw_state ? RC_ERR_STATE : RC_ERR_NO_BLOCK;
}

int blk_group::free_run(u64 base, u64 count)
{
    if (count == 0) return RC_OK;
    if (slices_ == nullptr || per_slice_bits_ == 0) return RC_ERR_STATE;
    while (count > 0) {
        const u64 idx = base / per_slice_bits_;
        if (idx >= slice_count_) return RC_ERR_STATE;
        const u64 slice_end = (idx + 1) * per_slice_bits_;
        u64 n = count;
        if (base + n > slice_end) n = slice_end - base;
        if (n == 0) return RC_ERR_STATE;
        blk_slice& s = slices_[idx];
        rfs_mutex_guard g(s.lock);
        const int rc = s.free_interval(base, n);
        if (rc != RC_OK) return rc;
        base += n;
        count -= n;
    }
    return RC_OK;
}

int blk_group::occupy_soft(u64 base, u64 count, u64* rest)
{
    if (rest != nullptr) *rest = count;
    if (count == 0 || slices_ == nullptr || per_slice_bits_ == 0) return RC_ERR_STATE;

    u64 remain = count;
    while (remain > 0 && (base / per_slice_bits_) < slice_count_) {
        const u64 idx = base / per_slice_bits_;
        blk_slice& s = slices_[idx];
        u64 left = 0;
        {
            rfs_mutex_guard g(s.lock);                   /* 定点对：阻塞抢，不换片 */
            const int rc = s.soft_occupy(base, remain, &left);
            if (rc != RC_OK) {
                if (rc != RC_ERR_NO_BLOCK && rest != nullptr) *rest = remain;
                if (rc != RC_OK && rc != RC_ERR_NO_BLOCK) return rc;  /* OOM 等透传 */
                break;                                   /* 锚点即占用 → 前缀断 */
            }
        }
        const u64 claimed = remain - left;
        base += claimed;
        remain = left;
        if (remain == 0) break;
        if (base != (idx + 1) * per_slice_bits_) break;  /* 中途撞占用 */
    }
    if (rest != nullptr) *rest = remain;
    return (count - remain > 0) ? RC_OK : RC_ERR_NO_BLOCK;
}

bool blk_group::test_block(u64 blk) const
{
    if (slices_ == nullptr || per_slice_bits_ == 0) return false;
    const u64 idx = blk / per_slice_bits_;
    if (idx >= slice_count_) return false;
    blk_slice& s = const_cast<blk_slice&>(slices_[idx]);
    rfs_mutex_guard g(s.lock);
    return s.test_interval(true, blk, 1) == RC_OK;
}

u64 blk_group::free_total() const
{
    if (slices_ == nullptr) return 0;
    u64 sum = 0;
    for (u32 i = 0; i < slice_count_; ++i) {
        blk_slice& s = const_cast<blk_slice&>(slices_[i]);
        rfs_mutex_guard g(s.lock);
        sum += s.free_count();
    }
    return sum;
}

u64 blk_group::largest_run() const
{
    if (slices_ == nullptr) return 0;
    u64 best = 0;
    for (u32 i = 0; i < slice_count_; ++i) {
        blk_slice& s = const_cast<blk_slice&>(slices_[i]);
        rfs_mutex_guard g(s.lock);
        const u64 n = s.largest_run();
        if (n > best) best = n;
    }
    return best;
}

u32 blk_group::preferred_of(u32 cpu) const
{
    if (preferred_ == nullptr || cpu >= cpu_slots_) return 0;
    return preferred_[cpu];
}

u64 blk_group::elem_used() const
{
    if (slices_ == nullptr) return 0;
    u64 sum = 0;
    for (u32 i = 0; i < slice_count_; ++i) sum += slices_[i].elem_live();
    return sum;
}

u64 blk_group::elem_peak() const
{
    if (slices_ == nullptr) return 0;
    u64 sum = 0;
    for (u32 i = 0; i < slice_count_; ++i) sum += slices_[i].elem_peak();
    return sum;
}

/* ════════════════════════════════════════════════════════════════════════
 * inode_space — fr + extent + grow
 * ════════════════════════════════════════════════════════════════════════ */
int inode_space::init(const rfs_inode_space_cfg& cfg, const heap_env_t* heap,
                      blk_group* owner)
{
    shutdown();
    if (!heap_usable(heap) || cfg.pieces == 0) return RC_ERR_STATE;
    if (cfg.extent_count == 0 || cfg.extents == nullptr) return RC_ERR_STATE;

    /* 两把读写锁与 inode_space 同寿；之后的失败路径统一走 shutdown()。 */
    fr_lock_.init();
    ext_lock_.init();
    locks_inited_ = true;

    if (ext_.init(heap) != RC_OK) return RC_ERR_STATE;

    /* 翻译面校验：稠密无洞、lblk/phys/length 全偶、Σ = pieces×2。 */
    u64 expect_lblk = 0;
    for (u64 i = 0; i < cfg.extent_count; ++i) {
        const rfs_inode_extent e = cfg.extents[i];
        if (e.length == 0 || (e.length & 1ULL) || (e.lblk & 1ULL) || (e.phys & 1ULL))
            goto fail;
        if (e.lblk != expect_lblk) goto fail;
        if (!ext_.insert(e)) goto fail;                  /* OOM / 等键 */
        expect_lblk = e.lblk + e.length;
    }
    if (expect_lblk != cfg.pieces * 2ULL) goto fail;

    {
        if (cfg.pieces > (~0ULL / 32ULL)) goto fail;
        const u64 total = cfg.pieces * 32ULL;
        const rfs_fr_cfg fcfg{cfg.fr, cfg.fr_count, total};
        if (fr_.init(fcfg, heap) != RC_OK) goto fail;
    }

    owner_ = owner;
    grow_batch_ = cfg.grow_batch_pieces ? cfg.grow_batch_pieces : 1;
    pieces_ = cfg.pieces;
    return RC_OK;

fail:
    shutdown();          /* 树 + 两把锁一起回到未初始化态（幂等） */
    return RC_ERR_STATE;
}

void inode_space::shutdown()
{
    if (locks_inited_) {
        ext_lock_.destroy();                /* 与 init 反序：ext → fr */
        fr_lock_.destroy();
        locks_inited_ = false;
    }
    fr_.clear();
    ext_.reset();
    owner_ = nullptr;
    pieces_ = 0;
    grow_batch_ = 1;
}

int inode_space::locate(u64 inum, rfs_inode_loc* out) const
{
    if (out == nullptr) return RC_ERR_STATE;
    rfs_rwlock_shared lk(ext_lock_);
    const u64 lblk = inum >> 4;                     /* 逻辑 4K 块坐标 */
    const rfs_inode_extent* e = ext_.find_cover(lblk);
    if (e == nullptr) return RC_ERR_NOT_FOUND;
    out->blkbase = e->phys + ((lblk - e->lblk) & ~1ULL); /* 8K 片基（偶） */
    out->inblk_offset = (u16)((inum & 31ULL) * 256ULL);
    return RC_OK;
}

int inode_space::alloc_locked(u64* out_inum)
{
    return fr_.alloc(out_inum);
}

int inode_space::alloc(u64* out_inum)
{
    if (out_inum == nullptr) return RC_ERR_STATE;
    rfs_rwlock_unique lk(fr_lock_);                      /* 空间写 */
    int rc = alloc_locked(out_inum);
    if (rc == RC_OK) return rc;
    if (rc != RC_ERR_NO_INODE) return rc;
    rc = grow_locked();                                  /* 用尽：fr 写内取片 */
    if (rc != RC_OK) return rc;
    return alloc_locked(out_inum);
}

int inode_space::free_inode(u64 inum)
{
    rfs_rwlock_unique lk(fr_lock_);
    return fr_.free_inode(inum);
}

bool inode_space::test_inode(u64 inum) const
{
    rfs_rwlock_shared lk(fr_lock_);
    if (inum >= pieces_ * 32ULL) return false;
    return !fr_.contains(inum);
}

int inode_space::add_free_range(u64 base, u64 len)
{
    rfs_rwlock_unique lk(fr_lock_);
    return fr_.add_range(base, len);
}

int inode_space::grow()
{
    rfs_rwlock_unique lk(fr_lock_);
    return grow_locked();
}

int inode_space::grow_locked()
{
    /* 没有 block 路由 = 只读/纯内存靶场：把「用尽」如实回给 alloc（NO_INODE），
     * 而不是伪装成 STATE。 */
    if (owner_ == nullptr) return RC_ERR_NO_INODE;

    /* 先按 batch 取片（2k 块、8K 对齐），失败逐级折半到 1（god 同）。 */
    u32 k = grow_batch_ ? grow_batch_ : 1;
    u64 blk = 0;
    for (;;) {
        const int rc = owner_->alloc_hard((u64)k * 2ULL, 1, &blk);
        if (rc == RC_OK) break;
        if (rc == RC_ERR_STATE) return RC_ERR_STATE;     /* OOM 等：折半无意义 */
        if (k <= 1) return RC_ERR_NO_BLOCK;
        k >>= 1;
        if (k == 0) k = 1;
    }

    /* 先备后用：fr 节点在 extent 变更前备好；失败退片、树不动。 */
    if (!fr_.reserve()) {
        (void)owner_->free_run(blk, (u64)k * 2ULL);
        return RC_ERR_STATE;
    }

    const u64 new_lblk = pieces_ * 2ULL;            /* 逻辑尾（稠密无洞） */
    bool merged = false;
    {
        rfs_rwlock_unique elk(ext_lock_);                /* 锁序：fr → extent */
        /* 物理尾邻接 → 扩尾；否则追加新 extent。 */
        if (!ext_.empty()) {
            auto last = ext_.end();
            --last;
            if (last->lblk + last->length == new_lblk &&
                last->phys + last->length == blk) {
                /* erase 会立刻还 heap，下面的 insert 需要新节点：先备后用。 */
                if (!ext_.prepare(1)) goto rollback;
                const rfs_inode_extent oldv = *last;
                rfs_inode_extent ne = oldv;
                ne.length += (u64)k * 2ULL;
                (void)ext_.erase(oldv);
                if (!ext_.insert(ne)) {                  /* 已备节点，正常不可达 */
                    goto rollback;
                }
                merged = true;
            }
        }
        if (!merged) {
            rfs_inode_extent ne{};
            ne.lblk = new_lblk;
            ne.phys = blk;
            ne.length = (u64)k * 2ULL;
            if (!ext_.insert(ne)) goto rollback;         /* OOM：树不动 */
        }
    }

    /* extent 已落位：先扩合法上界，再用预取节点插 fr（必成功）。
     * 注：本函数只从 fr 写锁内进入（alloc / grow），此处**不得**再取 fr_lock_。 */
    {
        const u64 old_total = pieces_ * 32ULL;
        fr_.set_total(old_total + (u64)k * 32ULL);
        if (fr_.add_range(old_total, (u64)k * 32ULL) != RC_OK) {
            fr_.set_total(old_total);                    /* 回滚上界 */
            goto rollback_extent;
        }
        pieces_ += k;
    }
    return RC_OK;

rollback:
    fr_.unreserve();
    (void)owner_->free_run(blk, (u64)k * 2ULL);
    return RC_ERR_STATE;

rollback_extent:
    fr_.unreserve();
    {
        rfs_rwlock_unique elk(ext_lock_);
        /* 回滚：撤掉刚插入/扩出的尾段。此处只发生在 fr 插入失败（不应发生）。 */
        auto last = ext_.end();
        if (!ext_.empty()) {
            --last;
            if (last->lblk + last->length == new_lblk + (u64)k * 2ULL) {
                if (last->length > (u64)k * 2ULL) {
                    /* shrink 后要重新 insert：先备节点（本路径因 fr 已预取，
                     * 正常不可达；备不到就保持原样，宁可多一段也不丢节点）。 */
                    if (ext_.prepare(1)) {
                        rfs_inode_extent ne = *last;
                        ne.length -= (u64)k * 2ULL;
                        (void)ext_.erase(*last);
                        (void)ext_.insert(ne);
                    }
                } else {
                    (void)ext_.erase(*last);
                }
            }
        }
    }
    (void)owner_->free_run(blk, (u64)k * 2ULL);
    return RC_ERR_STATE;
}

u64 inode_space::pieces() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return pieces_;
}

u64 inode_space::free_total() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.free_count();
}

u64 inode_space::extent_count() const
{
    rfs_rwlock_shared lk(ext_lock_);
    return ext_.in_use();
}

u64 inode_space::fr_entry_count() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.entry_count();
}

u64 inode_space::fr_node_live() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.node_live();
}

u64 inode_space::fr_node_spare() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.node_spare();
}

u64 inode_space::fr_node_peak() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.node_peak();
}

u64 inode_space::ext_node_peak() const
{
    rfs_rwlock_shared lk(ext_lock_);
    return ext_.node_peak();
}

u64 inode_space::dump_fr(rfs_fr_range* out, u64 cap) const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.dump(out, cap);
}

u64 inode_space::dump_extents(rfs_inode_extent* out, u64 cap) const
{
    if (out == nullptr || cap == 0) return 0;
    rfs_rwlock_shared lk(ext_lock_);
    u64 n = 0;
    for (rfs_extent_tree::const_iterator it = ext_.cbegin();
         it != ext_.cend() && n < cap; ++it, ++n)
        out[n] = *it;
    return n;
}

bool inode_space::fr_check() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.check();
}

bool inode_space::extent_ok() const
{
    rfs_rwlock_shared lk(ext_lock_);
    u64 expect = 0;
    for (rfs_extent_tree::const_iterator it = ext_.cbegin(); it != ext_.cend(); ++it) {
        if (it->lblk != expect) return false;
        if ((it->lblk & 1ULL) || (it->phys & 1ULL) || (it->length & 1ULL) || it->length == 0)
            return false;
        expect = it->lblk + it->length;
    }
    return expect == pieces_ * 2ULL;
}

} // namespace rfs
