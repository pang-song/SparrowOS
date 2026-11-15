/**
 * rfs_alloc_core.cpp — fs_allocator 语义翻译（纯内存、宿主可链接、无 I/O）
 *
 * 头文件 rfs_alloc_core.h 的逐条落地。真值 = ravenfs/juvenile_god/：
 *   · juvenile_god/fs_allocator.cpp        （mgr_slice_t / inode_data_plane_t）
 *   · juvenile_god/fs_allocator_router.cpp （片数推导 / preferred / 定点对）
 *
 * 三条内核化纪律（与 god 的差异全部集中在这里）：
 *   1. 元素来自 HCB 池：需要新元素时**先 take、后动树**；take 失败 = RC_ERR_STATE
 *      且树一位不动。切分/融合的净变化优先复用「已被摘下的元素」。
 *   2. 从树是侵入式（同一元素挂两棵），插入不分配，因此不存在 god 的
 *      「主树成功、从树抛异常」两阶段泄漏窗口。
 *   3. 释放类不可逆路径（free_interval 已消费段）不回滚，与 god 同语义。
 */
#include "init/ravenfs/rfs_alloc_core.h"

#include <new>   /* placement new：extent 节点池 */

namespace rfs {

/* ════════════════════════════════════════════════════════════════════════
 * 小工具
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

inline bool add_overflow(uint64_t a, uint64_t b, uint64_t* out)
{
    if (a > ~0ULL - b) return true;
    *out = a + b;
    return false;
}

} // namespace

/* ════════════════════════════════════════════════════════════════════════
 * rfs_elem_region
 * ════════════════════════════════════════════════════════════════════════ */
void rfs_elem_region::attach(uint8_t* base, uint64_t bytes)
{
    base_ = base;
    bytes_ = (base != nullptr) ? bytes : 0;
    off_ = 0;
}

void rfs_elem_region::detach()
{
    base_ = nullptr;
    bytes_ = 0;
    off_ = 0;
}

void* rfs_elem_region::alloc(uint64_t bytes, uint64_t align)
{
    if (base_ == nullptr || bytes == 0) return nullptr;
    if (align == 0) align = 8;
    if ((align & (align - 1)) != 0) return nullptr;   /* 非 2 的幂 */

    const uint64_t mask = align - 1;
    if (off_ > ~0ULL - mask) return nullptr;
    uint64_t start = (off_ + mask) & ~mask;
    if (start < off_) return nullptr;                 /* 回绕 */
    uint64_t end = 0;
    if (add_overflow(start, bytes, &end)) return nullptr;
    if (end > bytes_) return nullptr;

    off_ = end;
    return base_ + start;
}

/* ════════════════════════════════════════════════════════════════════════
 * fr_space — 主从双侵入树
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

rfs_fr_elem* fr_space::pool_take()
{
    if (reserved_ != nullptr) {          /* grow 预取优先（先备后用） */
        rfs_fr_elem* e = reserved_;
        reserved_ = nullptr;
        return e;
    }
    if (free_list_ != nullptr) {
        rfs_fr_elem* e = free_list_;
        free_list_ = e->next_free;
        return e;
    }
    if (pool_used_ < pool_cap_) return &pool_[pool_used_++];
    return nullptr;
}

void fr_space::pool_give(rfs_fr_elem* e)
{
    if (e == nullptr) return;
    e->next_free = free_list_;
    free_list_ = e;
}

bool fr_space::reserve()
{
    if (reserved_ != nullptr) return true;
    reserved_ = pool_take();
    return reserved_ != nullptr;
}

void fr_space::unreserve()
{
    if (reserved_ != nullptr) {
        pool_give(reserved_);
        reserved_ = nullptr;
    }
}

bool fr_space::insert_both(rfs_fr_elem* e)
{
    if (!pos_.insert(*e)) return false;      /* 主树先（唯一真相源） */
    if (!size_.insert(*e)) {                 /* 从树后（派生索引；等键不应发生） */
        pos_.erase(*e);
        return false;
    }
    return true;
}

void fr_space::erase_both(rfs_fr_elem* e)
{
    size_.erase(*e);                         /* 从树先 */
    pos_.erase(*e);                          /* 主树后 */
}

void fr_space::free_elem(rfs_fr_elem* e)
{
    erase_both(e);
    pool_give(e);
}

void fr_space::clear()
{
    while (rfs_fr_elem* e = pos_.first()) free_elem(e);
    pos_.clear();
    size_.clear();
    if (reserved_ != nullptr) {
        pool_give(reserved_);
        reserved_ = nullptr;
    }
    pool_ = nullptr;
    free_list_ = nullptr;
    reserved_ = nullptr;
    pool_cap_ = 0;
    pool_used_ = 0;
    count_ = 0;
    free_ = 0;
    total_inodes_ = 0;
    inited_ = false;
}

int fr_space::init(const rfs_fr_cfg& cfg, rfs_elem_region* region)
{
    clear();
    const rfs_fr_range* ranges = cfg.ranges;
    const uint64_t count = cfg.count;
    uint64_t capacity = cfg.capacity ? cfg.capacity : count;
    if (region == nullptr || cfg.total_inodes == 0) return RC_ERR_STATE;
    if (count != 0 && ranges == nullptr) return RC_ERR_STATE;
    if (capacity < count) capacity = count;   /* 至少容纳初始条目 */

    if (capacity != 0) {
        pool_ = static_cast<rfs_fr_elem*>(
            region->alloc(capacity * sizeof(rfs_fr_elem), alignof(rfs_fr_elem)));
        if (pool_ == nullptr) return RC_ERR_STATE;
        pool_cap_ = capacity;
    }
    total_inodes_ = cfg.total_inodes;

    for (uint64_t i = 0; i < count; ++i) {
        const rfs_fr_range f = ranges[i];
        if (f.len == 0) continue;                          /* god 同：零长跳过 */
        if (f.base == 0) goto fail;                        /* idx0 归 root */
        if (f.base >= cfg.total_inodes || f.len > cfg.total_inodes - f.base) goto fail;

        {
            rfs_fr_elem probe{};
            probe.base = f.base;
            rfs_fr_elem* it = pos_.lower_bound(probe);
            if (it != nullptr && it->base < f.base + f.len) goto fail;   /* 后继重叠 */
            rfs_fr_elem* prev = (it != nullptr) ? pos_.prev(*it) : pos_.last();
            if (prev != nullptr && prev->base + prev->len > f.base) goto fail; /* 前驱重叠 */
        }

        {
            rfs_fr_elem* e = pool_take();
            if (e == nullptr) goto fail;
            e->base = f.base;
            e->len = f.len;
            if (!insert_both(e)) {
                pool_give(e);
                goto fail;
            }
        }
        ++count_;
        free_ += f.len;
    }

    inited_ = true;
    return RC_OK;

fail:
    clear();
    return RC_ERR_STATE;
}

int fr_space::alloc(uint64_t* out_inum)
{
    if (!inited_ || out_inum == nullptr) return RC_ERR_STATE;
    rfs_fr_elem* e = size_.first();          /* 最小 len（同 len 最小 base） */
    if (e == nullptr) return RC_ERR_NO_INODE;

    const uint64_t b = e->base;
    const uint64_t l = e->len;
    if (l == 0) return RC_ERR_STATE;          /* 内部错误 */

    erase_both(e);
    if (l > 1) {
        e->base = b + 1;                      /* 头部下挖：余段 base 前移 */
        e->len = l - 1;
        if (!insert_both(e)) {                /* 侵入式不会分配，等键不应发生 */
            pool_give(e);
            return RC_ERR_STATE;
        }
    } else {
        pool_give(e);
        --count_;
    }
    --free_;
    *out_inum = b;
    return RC_OK;
}

int fr_space::free_inode(uint64_t inum)
{
    if (!inited_) return RC_ERR_STATE;
    if (inum == 0) return RC_OK;                          /* root 永不释放 */
    if (inum >= total_inodes_) return RC_OK;               /* 越界忽略（god 同） */
    if (contains(inum)) return RC_OK;                      /* 幂等 */

    rfs_fr_elem* e = pool_take();
    if (e == nullptr) return RC_ERR_STATE;                 /* 先备后用：树不动 */
    e->base = inum;
    e->len = 1;
    if (!insert_both(e)) {
        pool_give(e);
        return RC_ERR_STATE;
    }
    ++count_;
    ++free_;
    return RC_OK;
}

int fr_space::add_range(uint64_t base, uint64_t len)
{
    if (!inited_ || len == 0) return RC_ERR_STATE;
    if (base == 0 || base >= total_inodes_ || len > total_inodes_ - base)
        return RC_ERR_STATE;

    /* 调用方契约：新段不与既有区间重叠（grow / 装载）。这里仍做一次防御。 */
    {
        rfs_fr_elem probe{};
        probe.base = base;
        rfs_fr_elem* it = pos_.lower_bound(probe);
        if (it != nullptr && it->base < base + len) return RC_ERR_STATE;
        rfs_fr_elem* prev = (it != nullptr) ? pos_.prev(*it) : pos_.last();
        if (prev != nullptr && prev->base + prev->len > base) return RC_ERR_STATE;
    }

    rfs_fr_elem* e = pool_take();
    if (e == nullptr) return RC_ERR_STATE;
    e->base = base;
    e->len = len;
    if (!insert_both(e)) {
        pool_give(e);
        return RC_ERR_STATE;
    }
    ++count_;
    free_ += len;
    return RC_OK;
}

bool fr_space::contains(uint64_t inum) const
{
    if (!inited_) return false;
    rfs_fr_elem probe{};
    probe.base = inum;
    fr_space* self = const_cast<fr_space*>(this);
    rfs_fr_elem* it = self->pos_.upper_bound(probe);     /* 首个 base > inum */
    rfs_fr_elem* prev = (it != nullptr) ? self->pos_.prev(*it) : self->pos_.last();
    return prev != nullptr && inum < prev->base + prev->len;
}

uint64_t fr_space::dump(rfs_fr_range* out, uint64_t cap) const
{
    if (out == nullptr || cap == 0) return 0;
    fr_space* self = const_cast<fr_space*>(this);
    uint64_t n = 0;
    for (rfs_fr_elem* e = self->pos_.first(); e != nullptr && n < cap; e = self->pos_.next(*e)) {
        out[n].base = e->base;
        out[n].len = e->len;
        ++n;
    }
    return n;
}

bool fr_space::check() const
{
    if (!pos_.check() || !size_.check()) return false;
    fr_space* self = const_cast<fr_space*>(this);
    uint64_t n = 0;
    uint64_t sum = 0;
    uint64_t prev_end = 0;
    for (rfs_fr_elem* e = self->pos_.first(); e != nullptr; e = self->pos_.next(*e)) {
        if (n != 0 && e->base < prev_end) return false;     /* 不重叠 */
        if (e->len == 0) return false;
        if (e->base >= total_inodes_ || e->len > total_inodes_ - e->base) return false;
        prev_end = e->base + e->len;
        sum += e->len;
        if (self->size_.find(*e) == nullptr) return false;  /* 从 ⊆ 主 */
        ++n;
    }
    return n == count_ && sum == free_;
}

/* ════════════════════════════════════════════════════════════════════════
 * rfs_extent_tree — 容器拥有节点，池在 elem_region
 * ════════════════════════════════════════════════════════════════════════ */
int rfs_ip_cmp(const rfs_inode_extent& a, const rfs_inode_extent& b)
{
    if (a.lblk < b.lblk) return -1;
    if (a.lblk > b.lblk) return 1;
    return 0;
}

int rfs_extent_tree::init(rfs_elem_region* region, uint64_t capacity)
{
    reset();
    if (region == nullptr) return RC_ERR_STATE;
    if (capacity == 0) capacity = 1;
    Node* pool = static_cast<Node*>(region->alloc(capacity * sizeof(Node), alignof(Node)));
    if (pool == nullptr) return RC_ERR_STATE;
    region_ = region;
    pool_ = pool;
    cap_ = capacity;
    bump_ = 0;
    used_ = 0;
    free_list_ = nullptr;
    return RC_OK;
}

void rfs_extent_tree::reset()
{
    Base::clear();                 /* 逐节点 deallocate_node → 回空闲链 */
    free_list_ = nullptr;
    bump_ = 0;
    used_ = 0;
    pool_ = nullptr;
    cap_ = 0;
    region_ = nullptr;
}

rfs_extent_tree::Node* rfs_extent_tree::allocate_node(const rfs_inode_extent& val)
{
    Node* n = nullptr;
    if (free_list_ != nullptr) {
        n = free_list_;
        free_list_ = n->right;     /* 空闲链复用 right 字段（节点已不在树内） */
    } else if (bump_ < cap_) {
        n = &pool_[bump_++];
    } else {
        return nullptr;            /* 池空：insert 返回 false，树不动 */
    }
    (void)region_;                 /* 池页由 region_ 持有；此处仅生命周期占位 */
    new (n) Node(val);             /* Node 构造：data + 链接字段初始化 */
    ++used_;
    return n;
}

void rfs_extent_tree::deallocate_node(Node* node)
{
    if (node == nullptr) return;
    node->right = free_list_;
    free_list_ = node;
    if (used_ != 0) --used_;
}

const rfs_inode_extent* rfs_extent_tree::find_cover(uint64_t lblk) const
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

rfs_blk_elem* blk_slice::pool_take()
{
    if (free_list_ != nullptr) {
        rfs_blk_elem* e = free_list_;
        free_list_ = e->next_free;
        return e;
    }
    if (pool_used_ < pool_cap_) return &pool_[pool_used_++];
    return nullptr;
}

void blk_slice::pool_give(rfs_blk_elem* e)
{
    if (e == nullptr) return;
    e->next_free = free_list_;
    free_list_ = e;
}

bool blk_slice::insert_both(rfs_blk_elem* e)
{
    if (!pos_.insert(*e)) return false;
    if (!size_.insert(*e)) {
        pos_.erase(*e);
        return false;
    }
    return true;
}

void blk_slice::erase_both(rfs_blk_elem* e)
{
    size_.erase(*e);
    pos_.erase(*e);
}

void blk_slice::free_elem(rfs_blk_elem* e)
{
    erase_both(e);
    pool_give(e);
}

int blk_slice::init(const rfs_blk_slice_cfg& cfg, rfs_elem_region* region)
{
    const uint8_t* bits = cfg.bits;
    const uint64_t origin = cfg.origin;
    const uint64_t count = cfg.count;
    uint64_t capacity = cfg.capacity;
    if (workable_) return RC_ERR_STATE;
    if (bits == nullptr || count == 0 || region == nullptr) return RC_ERR_STATE;
    if (count > ~0ULL - origin) return RC_ERR_STATE;

    /* 第一遍：数极大空闲 run（用于精确申请池；不够 = 失败原子）。 */
    uint64_t runs = 0;
    for (uint64_t i = 0; i < count;) {
        const bool used = ((bits[i >> 3] >> (i & 7)) & 1u) != 0;
        if (used) { ++i; continue; }
        ++runs;
        while (i < count && (((bits[i >> 3] >> (i & 7)) & 1u) == 0)) ++i;
    }
    if (capacity < runs) capacity = runs;
    /* 即使当前 runs==0（整片占用），只要给了容量也要建池：运行期 free_interval
     * 可能第一次插入。容量为 0 才是真的「不许再插」（故障注入 / 只读片）。 */
    if (capacity != 0) {
        pool_ = static_cast<rfs_blk_elem*>(
            region->alloc(capacity * sizeof(rfs_blk_elem), alignof(rfs_blk_elem)));
        if (pool_ == nullptr) return RC_ERR_STATE;
        pool_cap_ = capacity;
    }

    origin_ = origin;
    bits_ = count;
    free_count_ = 0;
    hint_ = origin;

    /* 第二遍：建双树。 */
    for (uint64_t i = 0; i < count;) {
        const bool used = ((bits[i >> 3] >> (i & 7)) & 1u) != 0;
        if (used) { ++i; continue; }
        const uint64_t start = i;
        while (i < count && (((bits[i >> 3] >> (i & 7)) & 1u) == 0)) ++i;
        const uint64_t len = i - start;

        rfs_blk_elem* e = pool_take();
        if (e == nullptr) { shutdown(); return RC_ERR_STATE; }
        e->base = origin_ + start;
        e->len = len;
        if (!insert_both(e)) {          /* 位图扫描保证 base 唯一 */
            pool_give(e);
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
    if (!workable_ && pool_ == nullptr) return;
    while (rfs_blk_elem* e = pos_.first()) free_elem(e);
    pos_.clear();
    size_.clear();
    pool_ = nullptr;
    free_list_ = nullptr;
    pool_cap_ = 0;
    pool_used_ = 0;
    origin_ = 0;
    bits_ = 0;
    free_count_ = 0;
    hint_ = 0;
    workable_ = false;
}

int blk_slice::alloc_hard(uint8_t align_log2, uint64_t need, uint64_t* out_base)
{
    if (!workable_ || out_base == nullptr || need == 0) return RC_ERR_STATE;
    if (align_log2 > 63) return RC_ERR_STATE;

    const uint64_t mask = (align_log2 == 0) ? 0ULL : ((1ULL << align_log2) - 1);

    rfs_blk_elem probe{};
    probe.base = 0;
    probe.len = need;

    for (rfs_blk_elem* e = size_.lower_bound(probe); e != nullptr; e = size_.next(*e)) {
        if (e->len < need) break;                       /* 防御：升序不应发生 */
        const uint64_t iv_base = e->base;
        const uint64_t iv_end = iv_base + e->len;
        if (iv_base > ~0ULL - mask) continue;
        const uint64_t s = (iv_base + mask) & ~mask;    /* 头部上挖 + 对齐 */
        if (s < iv_base || s > iv_end || need > iv_end - s) continue;

        const uint64_t left_len = s - iv_base;
        const uint64_t right_base = s + need;
        const uint64_t right_len = iv_end - right_base;

        /* 切两段 = 净 +1 元素：先备后用（失败树不动）。 */
        rfs_blk_elem* spare = nullptr;
        if (left_len != 0 && right_len != 0) {
            spare = pool_take();
            if (spare == nullptr) return RC_ERR_STATE;
        }

        erase_both(e);
        if (left_len != 0 && right_len != 0) {
            e->base = iv_base;          e->len = left_len;  insert_both(e);
            spare->base = right_base;   spare->len = right_len; insert_both(spare);
        } else if (left_len != 0) {
            e->base = iv_base;          e->len = left_len;  insert_both(e);
        } else if (right_len != 0) {
            e->base = right_base;       e->len = right_len; insert_both(e);
        } else {
            pool_give(e);               /* 刚好用尽：净 −1 */
        }

        free_count_ -= need;
        if (right_base > hint_) hint_ = right_base;     /* 只进不退 */
        *out_base = s;
        return RC_OK;
    }
    return RC_ERR_NO_BLOCK;
}

int blk_slice::free_interval(uint64_t base, uint64_t len)
{
    if (!workable_) return RC_ERR_STATE;
    if (base < origin_) return RC_ERR_STATE;
    {
        const uint64_t off = base - origin_;
        if (off > bits_ || len > bits_ - off) return RC_ERR_STATE;
    }
    if (len == 0) return RC_OK;

    rfs_blk_elem probe{};
    probe.base = base;
    rfs_blk_elem* it = pos_.lower_bound(probe);          /* 首个 base' ≥ base */
    rfs_blk_elem* left = (it != nullptr) ? pos_.prev(*it) : pos_.last();

    if (left != nullptr && left->base + left->len > base) return RC_ERR_OVERLAP;
    if (it != nullptr && it->base < base + len) return RC_ERR_OVERLAP;

    const bool merge_left = (left != nullptr) && (left->base + left->len == base);
    const bool merge_right = (it != nullptr) && (it->base == base + len);
    const uint64_t new_base = merge_left ? left->base : base;
    const uint64_t new_end = merge_right ? (it->base + it->len) : (base + len);

    if (!merge_left && !merge_right) {
        rfs_blk_elem* e = pool_take();                   /* 纯插入：先备后用 */
        if (e == nullptr) return RC_ERR_STATE;
        e->base = new_base;
        e->len = new_end - new_base;
        insert_both(e);
    } else if (merge_left && merge_right) {
        erase_both(left);
        erase_both(it);
        pool_give(it);                                   /* 净 −1 */
        left->base = new_base;
        left->len = new_end - new_base;
        insert_both(left);
    } else if (merge_left) {
        erase_both(left);
        left->base = new_base;
        left->len = new_end - new_base;
        insert_both(left);
    } else {
        erase_both(it);
        it->base = new_base;
        it->len = new_end - new_base;
        insert_both(it);
    }

    free_count_ += len;
    return RC_OK;
}

int blk_slice::soft_occupy(uint64_t base, uint64_t len, uint64_t* rest)
{
    if (!workable_ || rest == nullptr) return RC_ERR_STATE;
    if (*rest > len) return RC_ERR_STATE;
    if (len == 0) return RC_OK;
    const uint64_t real = len - *rest;
    if (real == 0) return RC_OK;
    if (base < origin_) return RC_ERR_STATE;
    const uint64_t slice_end = origin_ + bits_;
    if (base > slice_end) return RC_ERR_STATE;

    rfs_blk_elem probe{};
    probe.base = base;
    rfs_blk_elem* hit = pos_.upper_bound(probe);         /* 首个 base' > base */
    rfs_blk_elem* e = (hit != nullptr) ? pos_.prev(*hit) : pos_.last();
    if (e == nullptr || base >= e->base + e->len) {
        *rest = len;                                     /* base 处于占用位 */
        return RC_ERR_NO_BLOCK;
    }

    const uint64_t iv_end = e->base + e->len;
    uint64_t claimed = iv_end - base;
    if (claimed > real) claimed = real;
    if (base + claimed > slice_end) claimed = slice_end - base;

    const uint64_t left_len = base - e->base;
    const uint64_t right_base = base + claimed;
    const uint64_t right_len = iv_end - right_base;

    rfs_blk_elem* spare = nullptr;
    if (left_len != 0 && right_len != 0) {
        spare = pool_take();
        if (spare == nullptr) return RC_ERR_STATE;
    }

    erase_both(e);
    if (left_len != 0 && right_len != 0) {
        e->len = left_len;                              /* 复用原元素作左段 */
        insert_both(e);
        spare->base = right_base; spare->len = right_len; insert_both(spare);
    } else if (left_len != 0) {
        e->len = left_len;      insert_both(e);
    } else if (right_len != 0) {
        e->base = right_base;   e->len = right_len;  insert_both(e);
    } else {
        pool_give(e);
    }

    free_count_ -= claimed;
    if (base + claimed > hint_) hint_ = base + claimed;
    *rest = len - claimed;
    return RC_OK;
}

int blk_slice::test_interval(bool val, uint64_t base, uint64_t len) const
{
    if (!workable_) return RC_ERR_STATE;
    if (base < origin_) return RC_ERR_STATE;
    {
        const uint64_t off = base - origin_;
        if (off > bits_ || len > bits_ - off) return RC_ERR_STATE;
    }
    if (len == 0) return RC_OK;

    blk_slice* self = const_cast<blk_slice*>(this);
    rfs_blk_elem probe{};
    probe.base = base;

    if (!val) {
        rfs_blk_elem* it = self->pos_.upper_bound(probe);
        rfs_blk_elem* prev = (it != nullptr) ? self->pos_.prev(*it) : self->pos_.last();
        if (prev == nullptr) return RC_ERR_NOT_FOUND;
        return (prev->base <= base && base + len <= prev->base + prev->len)
                   ? RC_OK : RC_ERR_NOT_FOUND;
    }

    rfs_blk_elem* it = self->pos_.lower_bound(probe);    /* 首个 base' ≥ base */
    if (it != nullptr && it->base < base + len) return RC_ERR_NOT_FOUND;
    if (it != nullptr) {
        rfs_blk_elem* prev = self->pos_.prev(*it);
        if (prev != nullptr && prev->base + prev->len > base) return RC_ERR_NOT_FOUND;
    } else {
        rfs_blk_elem* last = self->pos_.last();
        if (last != nullptr && last->base + last->len > base) return RC_ERR_NOT_FOUND;
    }
    return RC_OK;
}

uint64_t blk_slice::dump(rfs_blk_run* out, uint64_t cap) const
{
    if (out == nullptr || cap == 0) return 0;
    blk_slice* self = const_cast<blk_slice*>(this);
    uint64_t n = 0;
    for (rfs_blk_elem* e = self->pos_.first(); e != nullptr && n < cap;
         e = self->pos_.next(*e)) {
        out[n].base = e->base;
        out[n].len = e->len;
        ++n;
    }
    return n;
}

bool blk_slice::check() const
{
    if (!pos_.check() || !size_.check()) return false;
    blk_slice* self = const_cast<blk_slice*>(this);
    uint64_t sum = 0;
    uint64_t prev_end = origin_;
    for (rfs_blk_elem* e = self->pos_.first(); e != nullptr; e = self->pos_.next(*e)) {
        if (e->base < prev_end) return false;
        if (e->len == 0) return false;
        if (e->base < origin_ || e->base > origin_ + bits_ ||
            e->len > origin_ + bits_ - e->base) return false;
        prev_end = e->base + e->len;
        sum += e->len;
        if (self->size_.find(*e) == nullptr) return false;
    }
    return sum == free_count_;
}

/* ════════════════════════════════════════════════════════════════════════
 * blk_group — 路由
 * ════════════════════════════════════════════════════════════════════════ */
int blk_group::init(const rfs_blk_group_cfg& cfg, rfs_elem_region* region)
{
    const uint8_t* bitmap = cfg.bitmap;
    const uint64_t nbits = cfg.nbits;
    uint32_t cpu_slots = cfg.cpu_slots;
    const uint64_t min_slice_bits = cfg.min_slice_bits;
    const uint64_t slack_per_slice = cfg.slack_per_slice;
    uint32_t (*cpu_id)() = cfg.cpu_id;
    if (slices_ != nullptr) return RC_ERR_STATE;
    if (bitmap == nullptr || nbits == 0 || region == nullptr) return RC_ERR_STATE;
    const uint64_t msb = min_slice_bits ? min_slice_bits : 32768;
    if ((msb & 7) != 0) return RC_ERR_STATE;             /* 片起点必须整字节 */
    if (cpu_slots == 0) cpu_slots = 1;

    /* 2^n 上界 ∩ 满片数（god ctor 同式） */
    uint64_t n = 1;
    while (n < cpu_slots && n < (1ULL << 30)) n <<= 1;
    uint64_t cap = nbits / msb;
    if (cap == 0) cap = 1;
    if (n > cap) n = cap;
    if (n == 0) n = 1;

    uint64_t per = 0;
    for (;;) {
        per = ((nbits + n - 1) / n + msb - 1) / msb * msb;
        if (per == 0) per = msb;
        if ((n - 1) * per < nbits) break;
        if (n == 1) break;
        n >>= 1;
    }

    blk_slice* slices = static_cast<blk_slice*>(
        region->alloc(n * sizeof(blk_slice), alignof(blk_slice)));
    if (slices == nullptr) return RC_ERR_STATE;
    uint32_t* preferred = static_cast<uint32_t*>(
        region->alloc((uint64_t)cpu_slots * sizeof(uint32_t), alignof(uint32_t)));
    if (preferred == nullptr) return RC_ERR_STATE;

    for (uint64_t i = 0; i < n; ++i) new (&slices[i]) blk_slice();
    for (uint32_t i = 0; i < cpu_slots; ++i)
        preferred[i] = (uint32_t)(i % (uint32_t)n);

    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t begin = i * per;
        if (begin >= nbits) goto fail;
        uint64_t cnt = nbits - begin;
        if (cnt > per) cnt = per;

        /* begin 是 msb（默认 32768 bit = 4K）的倍数 ⇒ 位图指针保持 4K 对齐。 */
        if ((reinterpret_cast<uintptr_t>(bitmap + (begin >> 3)) & 4095ULL) != 0) goto fail;

        uint64_t runs = 0;
        for (uint64_t b = 0; b < cnt;) {
            const bool used = ((bitmap[(begin + b) >> 3] >> ((begin + b) & 7)) & 1u) != 0;
            if (used) { ++b; continue; }
            ++runs;
            while (b < cnt &&
                   (((bitmap[(begin + b) >> 3] >> ((begin + b) & 7)) & 1u) == 0)) ++b;
        }
        const rfs_blk_slice_cfg scfg{bitmap + (begin >> 3), begin, cnt,
                                     runs + slack_per_slice};
        if (slices[i].init(scfg, region) != RC_OK) goto fail;
    }

    slices_ = slices;
    preferred_ = preferred;
    slice_count_ = (uint32_t)n;
    cpu_slots_ = cpu_slots;
    per_slice_bits_ = per;
    cpu_id_ = cpu_id;
    return RC_OK;

fail:
    for (uint64_t i = 0; i < n; ++i) slices[i].~blk_slice();
    return RC_ERR_STATE;
}

int blk_group::alloc_hard(uint64_t count, uint8_t align_log2, uint64_t* out_base)
{
    if (slices_ == nullptr || out_base == nullptr || count == 0) return RC_ERR_STATE;
    const uint32_t cpu = (cpu_id_ != nullptr) ? (cpu_id_() % cpu_slots_) : 0;
    bool saw_state = false;
    for (uint32_t round = 0; round < slice_count_; ++round) {
        const uint32_t idx = (preferred_[cpu] + round) % slice_count_;
        blk_slice& s = slices_[idx];
        if (!s.lock.try_lock()) continue;                /* 忙则换片 */
        uint64_t out = 0;
        const int rc = s.alloc_hard(align_log2, count, &out);
        s.lock.unlock();
        if (rc == RC_OK) {
            preferred_[cpu] = idx;
            *out_base = out;
            return RC_OK;
        }
        if (rc != RC_ERR_NO_BLOCK) saw_state = true;     /* 池空等：记下后继续换片 */
    }
    return saw_state ? RC_ERR_STATE : RC_ERR_NO_BLOCK;
}

int blk_group::free_run(uint64_t base, uint64_t count)
{
    if (count == 0) return RC_OK;
    if (slices_ == nullptr || per_slice_bits_ == 0) return RC_ERR_STATE;
    while (count > 0) {
        const uint64_t idx = base / per_slice_bits_;
        if (idx >= slice_count_) return RC_ERR_STATE;
        const uint64_t slice_end = (idx + 1) * per_slice_bits_;
        uint64_t n = count;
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

int blk_group::occupy_soft(uint64_t base, uint64_t count, uint64_t* rest)
{
    if (rest != nullptr) *rest = count;
    if (count == 0 || slices_ == nullptr || per_slice_bits_ == 0) return RC_ERR_STATE;

    uint64_t remain = count;
    while (remain > 0 && (base / per_slice_bits_) < slice_count_) {
        const uint64_t idx = base / per_slice_bits_;
        blk_slice& s = slices_[idx];
        uint64_t left = 0;
        {
            rfs_mutex_guard g(s.lock);                   /* 定点对：阻塞抢，不换片 */
            const int rc = s.soft_occupy(base, remain, &left);
            if (rc != RC_OK) {
                if (rc != RC_ERR_NO_BLOCK && rest != nullptr) *rest = remain;
                if (rc != RC_OK && rc != RC_ERR_NO_BLOCK) return rc;  /* 池空等透传 */
                break;                                   /* 锚点即占用 → 前缀断 */
            }
        }
        const uint64_t claimed = remain - left;
        base += claimed;
        remain = left;
        if (remain == 0) break;
        if (base != (idx + 1) * per_slice_bits_) break;  /* 中途撞占用 */
    }
    if (rest != nullptr) *rest = remain;
    return (count - remain > 0) ? RC_OK : RC_ERR_NO_BLOCK;
}

bool blk_group::test_block(uint64_t blk) const
{
    if (slices_ == nullptr || per_slice_bits_ == 0) return false;
    const uint64_t idx = blk / per_slice_bits_;
    if (idx >= slice_count_) return false;
    blk_slice& s = const_cast<blk_slice&>(slices_[idx]);
    rfs_mutex_guard g(s.lock);
    return s.test_interval(true, blk, 1) == RC_OK;
}

uint64_t blk_group::free_total() const
{
    if (slices_ == nullptr) return 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < slice_count_; ++i) {
        blk_slice& s = const_cast<blk_slice&>(slices_[i]);
        rfs_mutex_guard g(s.lock);
        sum += s.free_count();
    }
    return sum;
}

uint32_t blk_group::preferred_of(uint32_t cpu) const
{
    if (preferred_ == nullptr || cpu >= cpu_slots_) return 0;
    return preferred_[cpu];
}

uint64_t blk_group::elem_used() const
{
    if (slices_ == nullptr) return 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < slice_count_; ++i) sum += slices_[i].pool_used();
    return sum;
}

uint64_t blk_group::elem_capacity() const
{
    if (slices_ == nullptr) return 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < slice_count_; ++i) sum += slices_[i].capacity();
    return sum;
}

/* ════════════════════════════════════════════════════════════════════════
 * inode_space — fr + extent + grow
 * ════════════════════════════════════════════════════════════════════════ */
int inode_space::init(const rfs_inode_space_cfg& cfg, rfs_elem_region* region,
                      blk_group* owner)
{
    shutdown();
    if (region == nullptr || cfg.pieces == 0) return RC_ERR_STATE;
    if (cfg.extent_count == 0 || cfg.extents == nullptr) return RC_ERR_STATE;

    const uint64_t ext_cap = cfg.ext_capacity ? cfg.ext_capacity : cfg.extent_count;
    if (ext_.init(region, ext_cap) != RC_OK) return RC_ERR_STATE;

    /* 翻译面校验：稠密无洞、lblk/phys/length 全偶、Σ = pieces×2。 */
    uint64_t expect_lblk = 0;
    for (uint64_t i = 0; i < cfg.extent_count; ++i) {
        const rfs_inode_extent e = cfg.extents[i];
        if (e.length == 0 || (e.length & 1ULL) || (e.lblk & 1ULL) || (e.phys & 1ULL))
            goto fail;
        if (e.lblk != expect_lblk) goto fail;
        if (!ext_.insert(e)) goto fail;                  /* 节点池空 / 等键 */
        expect_lblk = e.lblk + e.length;
    }
    if (expect_lblk != cfg.pieces * 2ULL) goto fail;

    {
        if (cfg.pieces > (~0ULL / 32ULL)) goto fail;
        const uint64_t total = cfg.pieces * 32ULL;
        const rfs_fr_cfg fcfg{cfg.fr, cfg.fr_count, total, cfg.fr_capacity};
        if (fr_.init(fcfg, region) != RC_OK) goto fail;
    }

    owner_ = owner;
    grow_batch_ = cfg.grow_batch_pieces ? cfg.grow_batch_pieces : 1;
    pieces_ = cfg.pieces;
    return RC_OK;

fail:
    ext_.reset();
    fr_.clear();
    owner_ = nullptr;
    grow_batch_ = 1;
    pieces_ = 0;
    return RC_ERR_STATE;
}

void inode_space::shutdown()
{
    fr_.clear();
    ext_.reset();
    owner_ = nullptr;
    pieces_ = 0;
    grow_batch_ = 1;
}

int inode_space::locate(uint64_t inum, rfs_inode_loc* out) const
{
    if (out == nullptr) return RC_ERR_STATE;
    rfs_rwlock_shared lk(ext_lock_);
    const uint64_t lblk = inum >> 4;                     /* 逻辑 4K 块坐标 */
    const rfs_inode_extent* e = ext_.find_cover(lblk);
    if (e == nullptr) return RC_ERR_NOT_FOUND;
    out->blkbase = e->phys + ((lblk - e->lblk) & ~1ULL); /* 8K 片基（偶） */
    out->inblk_offset = (uint16_t)((inum & 31ULL) * 256ULL);
    return RC_OK;
}

int inode_space::alloc_locked(uint64_t* out_inum)
{
    return fr_.alloc(out_inum);
}

int inode_space::alloc(uint64_t* out_inum)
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

int inode_space::free_inode(uint64_t inum)
{
    rfs_rwlock_unique lk(fr_lock_);
    return fr_.free_inode(inum);
}

bool inode_space::test_inode(uint64_t inum) const
{
    rfs_rwlock_shared lk(fr_lock_);
    if (inum >= pieces_ * 32ULL) return false;
    return !fr_.contains(inum);
}

int inode_space::add_free_range(uint64_t base, uint64_t len)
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
    uint32_t k = grow_batch_ ? grow_batch_ : 1;
    uint64_t blk = 0;
    for (;;) {
        const int rc = owner_->alloc_hard((uint64_t)k * 2ULL, 1, &blk);
        if (rc == RC_OK) break;
        if (rc == RC_ERR_STATE) return RC_ERR_STATE;     /* 池空等：折半无意义 */
        if (k <= 1) return RC_ERR_NO_BLOCK;
        k >>= 1;
        if (k == 0) k = 1;
    }

    /* 先备后用：fr 元素在 extent 变更前占住；失败退片、树不动。 */
    if (!fr_.reserve()) {
        (void)owner_->free_run(blk, (uint64_t)k * 2ULL);
        return RC_ERR_STATE;
    }

    const uint64_t new_lblk = pieces_ * 2ULL;            /* 逻辑尾（稠密无洞） */
    bool merged = false;
    {
        rfs_rwlock_unique elk(ext_lock_);                /* 锁序：fr → extent */
        /* 物理尾邻接 → 扩尾；否则追加新 extent。 */
        if (!ext_.empty()) {
            auto last = ext_.end();
            --last;
            if (last->lblk + last->length == new_lblk &&
                last->phys + last->length == blk) {
                const rfs_inode_extent oldv = *last;
                rfs_inode_extent ne = oldv;
                ne.length += (uint64_t)k * 2ULL;
                (void)ext_.erase(oldv);                  /* 节点回池 → 下列 insert 必成功 */
                if (!ext_.insert(ne)) {                  /* 仍失败：原样插回 */
                    (void)ext_.insert(oldv);
                    goto rollback;
                }
                merged = true;
            }
        }
        if (!merged) {
            rfs_inode_extent ne{};
            ne.lblk = new_lblk;
            ne.phys = blk;
            ne.length = (uint64_t)k * 2ULL;
            if (!ext_.insert(ne)) goto rollback;         /* 池空：树不动 */
        }
    }

    /* extent 已落位：先扩合法上界，再用预取元素插 fr（必成功）。
     * 注：本函数只从 fr 写锁内进入（alloc / grow），此处**不得**再取 fr_lock_。 */
    {
        const uint64_t old_total = pieces_ * 32ULL;
        fr_.set_total(old_total + (uint64_t)k * 32ULL);
        if (fr_.add_range(old_total, (uint64_t)k * 32ULL) != RC_OK) {
            fr_.set_total(old_total);                    /* 回滚上界 */
            goto rollback_extent;
        }
        pieces_ += k;
    }
    return RC_OK;

rollback:
    fr_.unreserve();
    (void)owner_->free_run(blk, (uint64_t)k * 2ULL);
    return RC_ERR_STATE;

rollback_extent:
    fr_.unreserve();
    {
        rfs_rwlock_unique elk(ext_lock_);
        /* 回滚：撤掉刚插入/扩出的尾段。此处只发生在 fr 插入失败（不应发生）。 */
        auto last = ext_.end();
        if (!ext_.empty()) {
            --last;
            if (last->lblk + last->length == new_lblk + (uint64_t)k * 2ULL) {
                if (last->length > (uint64_t)k * 2ULL) {
                    rfs_inode_extent ne = *last;
                    ne.length -= (uint64_t)k * 2ULL;
                    (void)ext_.erase(*last);
                    (void)ext_.insert(ne);
                } else {
                    (void)ext_.erase(*last);
                }
            }
        }
    }
    (void)owner_->free_run(blk, (uint64_t)k * 2ULL);
    return RC_ERR_STATE;
}

uint64_t inode_space::pieces() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return pieces_;
}

uint64_t inode_space::free_total() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.free_count();
}

uint64_t inode_space::extent_count() const
{
    rfs_rwlock_shared lk(ext_lock_);
    return ext_.in_use();
}

uint64_t inode_space::fr_entry_count() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.entry_count();
}

uint64_t inode_space::fr_pool_used() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.pool_used();
}

uint64_t inode_space::fr_pool_capacity() const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.capacity();
}

uint64_t inode_space::dump_fr(rfs_fr_range* out, uint64_t cap) const
{
    rfs_rwlock_shared lk(fr_lock_);
    return fr_.dump(out, cap);
}

uint64_t inode_space::dump_extents(rfs_inode_extent* out, uint64_t cap) const
{
    if (out == nullptr || cap == 0) return 0;
    rfs_rwlock_shared lk(ext_lock_);
    uint64_t n = 0;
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
    uint64_t expect = 0;
    for (rfs_extent_tree::const_iterator it = ext_.cbegin(); it != ext_.cend(); ++it) {
        if (it->lblk != expect) return false;
        if ((it->lblk & 1ULL) || (it->phys & 1ULL) || (it->length & 1ULL) || it->length == 0)
            return false;
        expect = it->lblk + it->length;
    }
    return expect == pieces_ * 2ULL;
}

} // namespace rfs
