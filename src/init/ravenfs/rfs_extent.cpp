/**
 * rfs_extent.cpp — 文件区段树（extent B+tree）的 map / unmap / walk / split /
 *                  balance / 整树回收（W6）
 *
 * 逐项对照（只读参考，不复制类）：
 *   ravenfs/juvenile_god/extent_walk_lookup.cpp
 *     · extent_Bptree_walk / extent_leaf_node_lookup / extent_inner_node_lookup
 *   ravenfs/juvenile_god/extent_map_unmap.cpp
 *     · extent_map_range（叶内四形态）/ extent_unmap_range_loose（full/head/tail/mid）
 *     · extent_split_cascade
 *   ravenfs/juvenile_god/extent_split.cpp
 *     · node_meta_init / node_max_key / refresh_key_chain /
 *       leaf_split / inner_split / spilt_parent_apply / new_root_inner
 *   ravenfs/juvenile_god/extent_balance.cpp
 *     · node_balance（合并或抹匀）/ root_shrink / balance_from
 *   盘结构真值：<ravenfs/disk_struct_v2.0.h>（Bptree_extent_* / extent_t /
 *   extent_hint_t / Bptree_meta_t）+ <ravenfs/magics.h>（BPTREE_MAGIC1..4）
 *
 * 与 god 的三处显式差异（均记录在交付报告里）：
 *   1. **跨叶融合**：god 的 map 只做叶内 L/R 融合，跨界残留交激进重建
 *      （extent_rebuild_tree）。本实现把 L/R 融合扩展到前驱叶末项 / 后继叶
 *      首项（`merge_prev_leaf_last` / `merge_next_leaf_first`），使不变量
 *      「无逻辑紧贴 + 物理连续的相邻条目」在叶边界也成立——测试用 dump 逐条
 *      检查，不靠“碰运气”。
 *   2. **根收缩的旧根块延迟释放**：god 在 root_shrink 里立即 block_free 旧根；
 *      本实现把它挂到 mount.pending_（按 owner inode 分组），等 inode 提交后
 *      才 free（draft §5.1 的“先 inode 后 free”更严格）。owner_ino == 0 的
 *      直接调用方（宿主单测/无句柄场景）退回立即 free，与 W5 的 sup==nullptr
 *      同口径。
 *   3. **节点缓冲走堆**：init 栈深度不可控（W2 审核已记 4K 栈缓冲的依赖），
 *      8K 节点缓冲一律走注入的堆（rfs_heap_alloc）+ RAII，退出即还。
 *
 * W7.5（inode 数据面映射树复用）：同一套轮子按 `bptree_kind` 服务两种盘上映射面
 *   （普通文件区段树 / 全局 inode 数据面），差别只有 256-bit 魔数（magics.h）；
 *   节点布局逐字节同构，**没有**第二份树实现。读节点必须按期望种类校验魔数。
 *
 * freestanding 纪律（宪法 §3 / W3 教训）：
 *   · 不用 __builtin_memmove（init.elf 落成 libc memmove → 链接失败），
 *     叶内条目搬移一律走本文件的 `move_bytes`（字节级、按重叠方向）。
 *   · packed 节点条目不能绑非 const 引用：一律先拷贝成本地 extent_t / hint。
 */
#include "init/ravenfs/rfs_extent.h"
#include "ravenfs/magics.h"

namespace rfs {

/* ════════════════════════════════════════════════════════════════
 * W7.5：同一套轮子服务两种盘上映射面（参数化魔数/角色）
 *   节点布局逐字节同构，唯一区别是 256-bit 魔数；魔数决定节点归属，
 *   读节点必须按**期望种类**校验（两种都认 = 扫描面无法区分、也放过了串树）。
 * ════════════════════════════════════════════════════════════════ */
const uint64_t* bptree_magics(bptree_kind kind)
{
    static const uint64_t file_magics[4] = {BPTREE_MAGIC1, BPTREE_MAGIC2,
                                            BPTREE_MAGIC3, BPTREE_MAGIC4};
    static const uint64_t inode_magics[4] = {INODE_DATA_EXTENT_MAGIC1,
                                             INODE_DATA_EXTENT_MAGIC2,
                                             INODE_DATA_EXTENT_MAGIC3,
                                             INODE_DATA_EXTENT_MAGIC4};
    static const uint64_t name_magics[4] = {NAMEDATA_EXTENT_MAGIC1,
                                            NAMEDATA_EXTENT_MAGIC2,
                                            NAMEDATA_EXTENT_MAGIC3,
                                            NAMEDATA_EXTENT_MAGIC4};
    if (kind == bptree_kind::inode_data) return inode_magics;
    if (kind == bptree_kind::name_data)  return name_magics;
    return file_magics;
}

namespace {

constexpr uint64_t invalid52 = (uint64_t)PTR_INVALID & ((1ULL << 52) - 1);

inline bool is_invalid52(uint64_t v) { return v == invalid52; }

inline uint64_t ext_phys(const extent_t& e) { return RFS_PTR_ADDR(e.block_base); }

inline void ext_set_phys(extent_t& e, uint64_t phys)
{
    RFS_PTR_SET_ADDR(e.block_base, phys);
    RFS_PTR_SET_FREE(e.block_base, 0);
}

inline extent_t make_ext(uint64_t fblk, uint64_t len, uint64_t phys)
{
    extent_t e{};
    e.fblkbase = fblk;
    e.length   = len;
    ext_set_phys(e, phys);
    return e;
}

inline uint64_t min_u64(uint64_t a, uint64_t b) { return (a < b) ? a : b; }

/// 8K 节点缓冲（RAII；init 栈深度不可控 → 堆）
struct node_mem {
    uint8_t* p = nullptr;
    const heap_env_t* heap = nullptr;
    explicit node_mem(const heap_env_t* h)
        : p(static_cast<uint8_t*>(rfs_heap_alloc(h, extent_node_bytes))), heap(h) {}
    ~node_mem() { rfs_heap_free(heap, p); }
    node_mem(const node_mem&) = delete;
    node_mem& operator=(const node_mem&) = delete;
    bool ok() const { return p != nullptr; }
    uint8_t* data() const { return p; }
};

/// 重叠安全的字节搬移（替代 __builtin_memmove；见文件头纪律）
void move_bytes(void* dst, const void* src, uint64_t n)
{
    if (dst == src || n == 0) return;
    uint8_t* d = static_cast<uint8_t*>(dst);
    const uint8_t* s = static_cast<const uint8_t*>(src);
    if (d < s) {
        for (uint64_t i = 0; i < n; ++i) d[i] = s[i];
    } else {
        for (uint64_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
}

bool magics_ok(bptree_kind kind, const Bptree_meta_t& meta)
{
    const uint64_t* want = bptree_magics(kind);
    return meta.magics[0] == want[0] && meta.magics[1] == want[1] &&
           meta.magics[2] == want[2] && meta.magics[3] == want[3];
}

/// 新建节点通用初始化（god extent_node_meta_init 对位；按 kind 落魔数档）
void node_meta_init(bptree_kind kind, void* buf, uint16_t count, bool is_inner, bool is_root,
                    uint64_t parent_ptr)
{
    __builtin_memset(buf, 0, extent_node_bytes);
    Bptree_meta_t* meta = reinterpret_cast<Bptree_meta_t*>(buf);
    const uint64_t* magics = bptree_magics(kind);
    meta->magics[0] = magics[0];
    meta->magics[1] = magics[1];
    meta->magics[2] = magics[2];
    meta->magics[3] = magics[3];
    RFS_PP_SET_COUNT(meta->parent_ptr, count);
    RFS_PP_SET_IS_INNER(meta->parent_ptr, is_inner ? 1 : 0);
    RFS_PP_SET_IS_ROOT(meta->parent_ptr, is_root ? 1 : 0);
    RFS_PP_SET_PTR(meta->parent_ptr, parent_ptr);
}

/// 节点最大开边界（叶 = 末项 fblkbase+length；内 = 末 hint.key；空 → 0）
uint64_t node_max_key(const void* buf)
{
    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    const uint16_t cnt = (uint16_t)RFS_PP_COUNT(meta->parent_ptr);
    if (cnt == 0) return 0;
    if (RFS_PP_IS_INNER(meta->parent_ptr)) {
        const Bptree_extent_inner_node_t* n =
            reinterpret_cast<const Bptree_extent_inner_node_t*>(buf);
        return n->extents[cnt - 1].key;
    }
    const Bptree_extent_leaf_node_t* l = reinterpret_cast<const Bptree_extent_leaf_node_t*>(buf);
    return l->extents[cnt - 1].fblkbase + l->extents[cnt - 1].length;
}

/// 读节点并做「魔数 + 角色」校验。*is_leaf 出参。
int read_node(mount& m, bptree_kind kind, uint64_t blk, void* buf, bool* is_leaf)
{
    if ((blk & 1ULL) != 0 || is_invalid52(blk)) return RC_ERR_STATE;
    if (!m.io_.read_piece(blk, buf)) return RC_ERR_IO;
    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    if (!magics_ok(kind, *meta)) return RC_ERR_STATE;
    if (is_leaf != nullptr) *is_leaf = (RFS_PP_IS_INNER(meta->parent_ptr) == 0);
    return RC_OK;
}

/// 分配一个 8K 节点块（2 块、2 块对齐）。失败 → RC_ERR_NO_BLOCK。
int node_alloc(mount& m, uint64_t* blk)
{
    return m.blk_alloc_.alloc_aligned(extent_node_blocks, extent_node_align, blk);
}

int node_free(mount& m, uint64_t blk) { return m.blk_alloc_.free_run(blk, extent_node_blocks); }

/* ── 父链 key 刷新（god extent_refresh_key_chain 对位）── */
int refresh_key_chain(mount& m, bptree_kind kind, uint64_t blk)
{
    uint64_t cur = blk;
    node_mem cb(m.heap()), pb(m.heap());
    if (!cb.ok() || !pb.ok()) return RC_ERR_STATE;

    for (int hop = 0; hop < 64; ++hop) {
        int rc = read_node(m, kind, cur, cb.data(), nullptr);
        if (rc != RC_OK) return rc;
        const Bptree_meta_t* cm = reinterpret_cast<const Bptree_meta_t*>(cb.data());
        if (RFS_PP_IS_ROOT(cm->parent_ptr)) return RC_OK;
        const uint64_t new_key = node_max_key(cb.data());
        const uint64_t parent_blk = RFS_PP_PTR(cm->parent_ptr);
        if (is_invalid52(parent_blk)) return RC_ERR_STATE;

        rc = read_node(m, kind, parent_blk, pb.data(), nullptr);
        if (rc != RC_OK) return rc;
        Bptree_extent_inner_node_t* parent =
            reinterpret_cast<Bptree_extent_inner_node_t*>(pb.data());
        if (!RFS_PP_IS_INNER(parent->meta.parent_ptr)) return RC_ERR_STATE;
        const uint16_t pcnt = (uint16_t)RFS_PP_COUNT(parent->meta.parent_ptr);
        uint16_t i = 0;
        bool found = false;
        for (; i < pcnt; ++i) {
            if (RFS_PTR_ADDR(parent->extents[i].sub_node_ptr) == cur) {
                found = true;
                break;
            }
        }
        if (!found) return RC_ERR_STATE;
        if (parent->extents[i].key == new_key) return RC_OK;   /* 未变 → 链止 */
        parent->extents[i].key = new_key;
        if (!m.io_.write_piece(parent_blk, pb.data())) return RC_ERR_IO;
        cur = parent_blk;
    }
    return RC_ERR_STATE;
}

/* ── 分裂域 ── */

struct split_result {
    int      rc = RC_OK;
    uint64_t low  = 0;
    uint64_t high = 0;
    uint64_t low_key = 0;
};

/// 叶分裂（337 阶：左 168 / 右 count-168；不碰父层）
split_result leaf_split(mount& m, bptree_kind kind, uint64_t victim_blk, uint64_t prealloc_blk)
{
    split_result res;
    node_mem vb(m.heap()), nb(m.heap());
    if (!vb.ok() || !nb.ok()) { res.rc = RC_ERR_STATE; return res; }

    res.rc = read_node(m, kind, victim_blk, vb.data(), nullptr);
    if (res.rc != RC_OK) return res;
    Bptree_extent_leaf_node_t* victim =
        reinterpret_cast<Bptree_extent_leaf_node_t*>(vb.data());
    if (RFS_PP_IS_INNER(victim->meta.parent_ptr)) { res.rc = RC_ERR_STATE; return res; }
    const uint16_t count = (uint16_t)RFS_PP_COUNT(victim->meta.parent_ptr);
    if (count <= extent_order) { res.rc = RC_ERR_STATE; return res; }   /* 只有超满才裂 */

    const bool victim_is_root = RFS_PP_IS_ROOT(victim->meta.parent_ptr) != 0;
    const uint64_t old_next = RFS_PTR_ADDR(victim->meta.ptrs[2]);

    __builtin_memset(nb.data(), 0, extent_node_bytes);
    Bptree_extent_leaf_node_t* nl = reinterpret_cast<Bptree_extent_leaf_node_t*>(nb.data());
    node_meta_init(kind, nb.data(), (uint16_t)(count - 168), false, false,
                   RFS_PP_PTR(victim->meta.parent_ptr));
    RFS_PTR_SET_ADDR(nl->meta.ptrs[0], PTR_INVALID);
    RFS_PTR_SET_ADDR(nl->meta.ptrs[1], victim_blk);
    RFS_PTR_SET_ADDR(nl->meta.ptrs[2], victim_is_root ? invalid52 : old_next);

    __builtin_memcpy(nl->extents, &victim->extents[168],
                     (uint64_t)(count - 168) * sizeof(extent_t));

    RFS_PP_SET_COUNT(victim->meta.parent_ptr, 168);
    RFS_PTR_SET_ADDR(victim->meta.ptrs[2], prealloc_blk);
    if (victim_is_root) RFS_PTR_SET_ADDR(victim->meta.ptrs[1], PTR_INVALID);

    res.low_key = victim->extents[167].fblkbase + victim->extents[167].length;

    if (!m.io_.write_piece(prealloc_blk, nb.data())) { res.rc = RC_ERR_IO; return res; }
    if (!m.io_.write_piece(victim_blk, vb.data())) { res.rc = RC_ERR_IO; return res; }

    if (!victim_is_root && !is_invalid52(old_next)) {
        node_mem xb(m.heap());
        if (!xb.ok()) { res.rc = RC_ERR_STATE; return res; }
        res.rc = read_node(m, kind, old_next, xb.data(), nullptr);
        if (res.rc != RC_OK) return res;
        Bptree_extent_leaf_node_t* xn = reinterpret_cast<Bptree_extent_leaf_node_t*>(xb.data());
        if (RFS_PP_IS_INNER(xn->meta.parent_ptr)) { res.rc = RC_ERR_STATE; return res; }
        RFS_PTR_SET_ADDR(xn->meta.ptrs[1], prealloc_blk);
        if (!m.io_.write_piece(old_next, xb.data())) { res.rc = RC_ERR_IO; return res; }
    }

    res.low  = victim_blk;
    res.high = prealloc_blk;
    return res;
}

/// 内节点分裂（右半孩子 reparent 到新块）
split_result inner_split(mount& m, bptree_kind kind, uint64_t victim_blk, uint64_t prealloc_blk)
{
    split_result res;
    node_mem vb(m.heap()), nb(m.heap());
    if (!vb.ok() || !nb.ok()) { res.rc = RC_ERR_STATE; return res; }

    res.rc = read_node(m, kind, victim_blk, vb.data(), nullptr);
    if (res.rc != RC_OK) return res;
    Bptree_extent_inner_node_t* victim =
        reinterpret_cast<Bptree_extent_inner_node_t*>(vb.data());
    if (!RFS_PP_IS_INNER(victim->meta.parent_ptr)) { res.rc = RC_ERR_STATE; return res; }
    const uint16_t count = (uint16_t)RFS_PP_COUNT(victim->meta.parent_ptr);
    if (count <= extent_order) { res.rc = RC_ERR_STATE; return res; }

    __builtin_memset(nb.data(), 0, extent_node_bytes);
    Bptree_extent_inner_node_t* ni = reinterpret_cast<Bptree_extent_inner_node_t*>(nb.data());
    node_meta_init(kind, nb.data(), (uint16_t)(count - 168), true, false,
                   RFS_PP_PTR(victim->meta.parent_ptr));
    RFS_PTR_SET_ADDR(ni->meta.ptrs[0], PTR_INVALID);
    RFS_PTR_SET_ADDR(ni->meta.ptrs[1], PTR_INVALID);
    RFS_PTR_SET_ADDR(ni->meta.ptrs[2], PTR_INVALID);

    const uint16_t copy_count = (uint16_t)(count - 168);
    __builtin_memcpy(ni->extents, &victim->extents[168],
                     (uint64_t)copy_count * sizeof(extent_hint_t));
    RFS_PP_SET_COUNT(victim->meta.parent_ptr, 168);
    res.low_key = victim->extents[167].key;

    if (!m.io_.write_piece(prealloc_blk, nb.data())) { res.rc = RC_ERR_IO; return res; }

    /* 右半孩子 reparent（否则上溯走错父） */
    for (uint16_t i = 0; i < copy_count; ++i) {
        const uint64_t child = RFS_PTR_ADDR(ni->extents[i].sub_node_ptr);
        if (is_invalid52(child)) { res.rc = RC_ERR_STATE; return res; }
        node_mem cb(m.heap());
        if (!cb.ok()) { res.rc = RC_ERR_STATE; return res; }
        res.rc = read_node(m, kind, child, cb.data(), nullptr);
        if (res.rc != RC_OK) return res;
        Bptree_meta_t* cm = reinterpret_cast<Bptree_meta_t*>(cb.data());
        if (RFS_PP_IS_ROOT(cm->parent_ptr)) { res.rc = RC_ERR_STATE; return res; }
        RFS_PP_SET_PTR(cm->parent_ptr, prealloc_blk);
        if (!m.io_.write_piece(child, cb.data())) { res.rc = RC_ERR_IO; return res; }
    }

    if (!m.io_.write_piece(victim_blk, vb.data())) { res.rc = RC_ERR_IO; return res; }

    res.low  = victim_blk;
    res.high = prealloc_blk;
    return res;
}

/// 分裂结果应用到父层（父 count+1，超 337 标 parent_split）
int apply_parent_split(mount& m, bptree_kind kind, uint64_t parent_blk, uint16_t victim_idx,
                       uint64_t low_blk, uint64_t high_blk, uint64_t low_key,
                       bool* parent_split)
{
    if (parent_split == nullptr) return RC_ERR_STATE;
    *parent_split = false;

    node_mem pb(m.heap()), hb(m.heap());
    if (!pb.ok() || !hb.ok()) return RC_ERR_STATE;
    int rc = read_node(m, kind, parent_blk, pb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_inner_node_t* parent =
        reinterpret_cast<Bptree_extent_inner_node_t*>(pb.data());
    if (!RFS_PP_IS_INNER(parent->meta.parent_ptr)) return RC_ERR_STATE;
    const uint16_t count = (uint16_t)RFS_PP_COUNT(parent->meta.parent_ptr);
    if (victim_idx >= count) return RC_ERR_STATE;
    if (RFS_PTR_ADDR(parent->extents[victim_idx].sub_node_ptr) != low_blk)
        return RC_ERR_STATE;

    rc = read_node(m, kind, high_blk, hb.data(), nullptr);
    if (rc != RC_OK) return rc;
    const uint64_t high_key = node_max_key(hb.data());

    parent->extents[victim_idx].key = low_key;
    const uint16_t pos = (uint16_t)(victim_idx + 1);
    if (pos < count) {
        move_bytes(&parent->extents[pos + 1], &parent->extents[pos],
                   (uint64_t)(count - pos) * sizeof(extent_hint_t));
    }
    parent->extents[pos].key = high_key;
    RFS_PTR_SET_ADDR(parent->extents[pos].sub_node_ptr, high_blk);
    RFS_PTR_SET_FREE(parent->extents[pos].sub_node_ptr, 0);
    RFS_PP_SET_COUNT(parent->meta.parent_ptr, (uint16_t)(count + 1));
    if ((uint16_t)(count + 1) > extent_order) *parent_split = true;
    if (!m.io_.write_piece(parent_blk, pb.data())) return RC_ERR_IO;
    return RC_OK;
}

/// 分裂后建新根内节点（两子提为新根 hints[0]/[1]）
int new_root_inner(mount& m, bptree_kind kind, uint64_t low_blk, uint64_t low_key, uint64_t high_blk,
                   uint64_t owner_ino, uint64_t* root_blk, uint64_t prealloc_blk)
{
    if (root_blk == nullptr) return RC_ERR_STATE;
    node_mem rb(m.heap()), hb(m.heap());
    if (!rb.ok() || !hb.ok()) return RC_ERR_STATE;

    __builtin_memset(rb.data(), 0, extent_node_bytes);
    Bptree_extent_inner_node_t* nr = reinterpret_cast<Bptree_extent_inner_node_t*>(rb.data());
    node_meta_init(kind, rb.data(), 2, true, true, owner_ino);
    RFS_PTR_SET_ADDR(nr->meta.ptrs[1], PTR_INVALID);

    nr->extents[0].key = low_key;
    RFS_PTR_SET_ADDR(nr->extents[0].sub_node_ptr, low_blk);
    RFS_PTR_SET_FREE(nr->extents[0].sub_node_ptr, 0);

    int rc = read_node(m, kind, high_blk, hb.data(), nullptr);
    if (rc != RC_OK) return rc;
    nr->extents[1].key = node_max_key(hb.data());
    RFS_PTR_SET_ADDR(nr->extents[1].sub_node_ptr, high_blk);
    RFS_PTR_SET_FREE(nr->extents[1].sub_node_ptr, 0);

    /* 两子去 root 标志、父指新根 */
    node_mem cb(m.heap());
    if (!cb.ok()) return RC_ERR_STATE;
    rc = read_node(m, kind, low_blk, cb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_meta_t* lm = reinterpret_cast<Bptree_meta_t*>(cb.data());
    RFS_PP_SET_PTR(lm->parent_ptr, prealloc_blk);
    RFS_PP_SET_IS_ROOT(lm->parent_ptr, 0);
    if (!m.io_.write_piece(low_blk, cb.data())) return RC_ERR_IO;

    rc = read_node(m, kind, high_blk, cb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_meta_t* hm = reinterpret_cast<Bptree_meta_t*>(cb.data());
    RFS_PP_SET_PTR(hm->parent_ptr, prealloc_blk);
    RFS_PP_SET_IS_ROOT(hm->parent_ptr, 0);
    if (!m.io_.write_piece(high_blk, cb.data())) return RC_ERR_IO;

    if (!m.io_.write_piece(prealloc_blk, rb.data())) return RC_ERR_IO;
    *root_blk = prealloc_blk;
    return RC_OK;
}

/// 分裂级联（预算池由调用方按树高预分配）
int split_cascade(mount& m, bptree_kind kind, uint64_t leaf_blk, const extent_trace& tr,
                  uint64_t* pool, uint32_t pool_n, uint32_t* pool_used,
                  uint64_t owner_ino, uint64_t* root_blk)
{
    split_result sr = leaf_split(m, kind, leaf_blk, pool[(*pool_used)++]);
    if (sr.rc != RC_OK) return sr.rc;
    const uint64_t high_leaf = sr.high;

    int rc = RC_OK;
    if (tr.depth == 1) {
        if (*pool_used >= pool_n) return RC_ERR_STATE;
        rc = new_root_inner(m, kind, leaf_blk, sr.low_key, high_leaf, owner_ino, root_blk,
                            pool[(*pool_used)++]);
        if (rc != RC_OK) return rc;
    } else {
        const uint64_t parent = tr.blocks[tr.depth - 2];
        const uint16_t child_idx = tr.child_idx[tr.depth - 2];
        bool parent_split = false;
        rc = apply_parent_split(m, kind, parent, child_idx, leaf_blk, high_leaf, sr.low_key,
                                &parent_split);
        if (rc != RC_OK) return rc;

        uint64_t cur_parent = parent;
        int guard = 0;
        while (parent_split) {
            if (++guard > 64) return RC_ERR_STATE;
            node_mem pn(m.heap());
            if (!pn.ok()) return RC_ERR_STATE;
            rc = read_node(m, kind, cur_parent, pn.data(), nullptr);
            if (rc != RC_OK) return rc;
            Bptree_extent_inner_node_t* cp =
                reinterpret_cast<Bptree_extent_inner_node_t*>(pn.data());
            if (!RFS_PP_IS_INNER(cp->meta.parent_ptr)) return RC_ERR_STATE;
            const bool parent_is_root = RFS_PP_IS_ROOT(cp->meta.parent_ptr) != 0;
            const uint64_t grand = RFS_PP_PTR(cp->meta.parent_ptr);

            if (*pool_used >= pool_n) return RC_ERR_STATE;
            split_result ir = inner_split(m, kind, cur_parent, pool[(*pool_used)++]);
            if (ir.rc != RC_OK) return ir.rc;
            if (parent_is_root) {
                if (*pool_used >= pool_n) return RC_ERR_STATE;
                rc = new_root_inner(m, kind, cur_parent, ir.low_key, ir.high, owner_ino,
                                    root_blk, pool[(*pool_used)++]);
                if (rc != RC_OK) return rc;
                break;
            }
            if (is_invalid52(grand)) return RC_ERR_STATE;

            node_mem gb(m.heap());
            if (!gb.ok()) return RC_ERR_STATE;
            rc = read_node(m, kind, grand, gb.data(), nullptr);
            if (rc != RC_OK) return rc;
            Bptree_extent_inner_node_t* gp =
                reinterpret_cast<Bptree_extent_inner_node_t*>(gb.data());
            if (!RFS_PP_IS_INNER(gp->meta.parent_ptr)) return RC_ERR_STATE;
            const uint16_t gcnt = (uint16_t)RFS_PP_COUNT(gp->meta.parent_ptr);
            uint16_t gidx = 0;
            bool found = false;
            for (; gidx < gcnt; ++gidx) {
                if (RFS_PTR_ADDR(gp->extents[gidx].sub_node_ptr) == cur_parent) {
                    found = true;
                    break;
                }
            }
            if (!found) return RC_ERR_STATE;
            rc = apply_parent_split(m, kind, grand, gidx, cur_parent, ir.high, ir.low_key,
                                    &parent_split);
            if (rc != RC_OK) return rc;
            cur_parent = grand;
        }
    }

    rc = refresh_key_chain(m, kind, leaf_blk);
    if (rc != RC_OK) return rc;
    return refresh_key_chain(m, kind, high_leaf);
}

/* ── 平衡域（合并 / 抹匀 / 根收缩）── */

int root_shrink(mount& m, bptree_kind kind, uint64_t* root_blk, uint64_t owner_ino);

/// 父中 idx 指向的欠载子节点：合并或抹匀（god extent_node_balance 对位）
int node_balance(mount& m, bptree_kind kind, uint64_t parent_blk, uint16_t idx, bool* need_balance,
                 uint64_t owner_ino, uint64_t* root_blk)
{
    if (need_balance == nullptr) return RC_ERR_STATE;
    *need_balance = false;
    (void)owner_ino;      /* 根收缩由 balance_from 收尾，本函数不碰 inode */
    (void)root_blk;

    node_mem pb(m.heap()), cb(m.heap()), nb(m.heap());
    if (!pb.ok() || !cb.ok() || !nb.ok()) return RC_ERR_STATE;

    int rc = read_node(m, kind, parent_blk, pb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_inner_node_t* parent =
        reinterpret_cast<Bptree_extent_inner_node_t*>(pb.data());
    if (!RFS_PP_IS_INNER(parent->meta.parent_ptr)) return RC_ERR_STATE;
    const uint16_t parent_count = (uint16_t)RFS_PP_COUNT(parent->meta.parent_ptr);
    if (idx >= parent_count) return RC_ERR_STATE;

    const uint64_t child_blk = RFS_PTR_ADDR(parent->extents[idx].sub_node_ptr);
    rc = read_node(m, kind, child_blk, cb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_meta_t* child_meta = reinterpret_cast<Bptree_meta_t*>(cb.data());
    const uint16_t child_count = (uint16_t)RFS_PP_COUNT(child_meta->parent_ptr);
    const bool is_inner = RFS_PP_IS_INNER(child_meta->parent_ptr) != 0;
    if (child_count >= extent_min_fill) return RC_OK;   /* 已健康 */

    uint16_t neighbor_idx = 0;
    if (idx == 0) {
        if (parent_count == 1) return RC_ERR_STATE;     /* 根单孩 → 上层收缩 */
        neighbor_idx = 1;
    } else {
        neighbor_idx = (uint16_t)(idx - 1);
    }
    const uint64_t neighbor_blk = RFS_PTR_ADDR(parent->extents[neighbor_idx].sub_node_ptr);
    rc = read_node(m, kind, neighbor_blk, nb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_meta_t* neighbor_meta = reinterpret_cast<Bptree_meta_t*>(nb.data());
    if (RFS_PP_IS_INNER(neighbor_meta->parent_ptr) != (is_inner ? 1u : 0u))
        return RC_ERR_STATE;
    const uint16_t neighbor_count = (uint16_t)RFS_PP_COUNT(neighbor_meta->parent_ptr);
    const uint16_t total = (uint16_t)(child_count + neighbor_count);

    auto reparent_children = [&](Bptree_extent_inner_node_t* node, uint64_t node_blk,
                                 uint16_t cnt) -> int {
        for (uint16_t i = 0; i < cnt; ++i) {
            const uint64_t cblk = RFS_PTR_ADDR(node->extents[i].sub_node_ptr);
            if (is_invalid52(cblk)) return RC_ERR_STATE;
            node_mem xb(m.heap());
            if (!xb.ok()) return RC_ERR_STATE;
            int r = read_node(m, kind, cblk, xb.data(), nullptr);
            if (r != RC_OK) return r;
            Bptree_meta_t* cm = reinterpret_cast<Bptree_meta_t*>(xb.data());
            if (RFS_PP_IS_ROOT(cm->parent_ptr)) return RC_ERR_STATE;
            if (RFS_PP_PTR(cm->parent_ptr) != node_blk) {
                RFS_PP_SET_PTR(cm->parent_ptr, node_blk);
                if (!m.io_.write_piece(cblk, xb.data())) return RC_ERR_IO;
            }
        }
        return RC_OK;
    };

    /* ── total ≤ 337：合并（保留 child，free neighbor） ── */
    if (total <= extent_order) {
        if (is_inner) {
            Bptree_extent_inner_node_t* child =
                reinterpret_cast<Bptree_extent_inner_node_t*>(cb.data());
            Bptree_extent_inner_node_t* neighbor =
                reinterpret_cast<Bptree_extent_inner_node_t*>(nb.data());
            if (idx == 0) {
                __builtin_memcpy(&child->extents[child_count], neighbor->extents,
                                 (uint64_t)neighbor_count * sizeof(extent_hint_t));
            } else {
                move_bytes(&child->extents[neighbor_count], &child->extents[0],
                           (uint64_t)child_count * sizeof(extent_hint_t));
                __builtin_memcpy(&child->extents[0], neighbor->extents,
                                 (uint64_t)neighbor_count * sizeof(extent_hint_t));
            }
            __builtin_memset(&child->extents[total],
                             0, (uint64_t)(extent_order + 1 - total) * sizeof(extent_hint_t));
            RFS_PP_SET_COUNT(child->meta.parent_ptr, total);
            rc = reparent_children(child, child_blk, total);
            if (rc != RC_OK) return rc;
        } else {
            Bptree_extent_leaf_node_t* child =
                reinterpret_cast<Bptree_extent_leaf_node_t*>(cb.data());
            Bptree_extent_leaf_node_t* neighbor =
                reinterpret_cast<Bptree_extent_leaf_node_t*>(nb.data());
            if (idx == 0) {
                __builtin_memcpy(&child->extents[child_count], neighbor->extents,
                                 (uint64_t)neighbor_count * sizeof(extent_t));
                RFS_PTR_SET_ADDR(child->meta.ptrs[2], RFS_PTR_ADDR(neighbor->meta.ptrs[2]));
                const uint64_t next_blk = RFS_PTR_ADDR(neighbor->meta.ptrs[2]);
                if (!is_invalid52(next_blk)) {
                    node_mem xb(m.heap());
                    if (!xb.ok()) return RC_ERR_STATE;
                    rc = read_node(m, kind, next_blk, xb.data(), nullptr);
                    if (rc != RC_OK) return rc;
                    Bptree_extent_leaf_node_t* xn =
                        reinterpret_cast<Bptree_extent_leaf_node_t*>(xb.data());
                    RFS_PTR_SET_ADDR(xn->meta.ptrs[1], child_blk);
                    if (!m.io_.write_piece(next_blk, xb.data())) return RC_ERR_IO;
                }
            } else {
                move_bytes(&child->extents[neighbor_count], &child->extents[0],
                           (uint64_t)child_count * sizeof(extent_t));
                __builtin_memcpy(&child->extents[0], neighbor->extents,
                                 (uint64_t)neighbor_count * sizeof(extent_t));
                RFS_PTR_SET_ADDR(child->meta.ptrs[1], RFS_PTR_ADDR(neighbor->meta.ptrs[1]));
                const uint64_t prev_blk = RFS_PTR_ADDR(neighbor->meta.ptrs[1]);
                if (!is_invalid52(prev_blk)) {
                    node_mem xb(m.heap());
                    if (!xb.ok()) return RC_ERR_STATE;
                    rc = read_node(m, kind, prev_blk, xb.data(), nullptr);
                    if (rc != RC_OK) return rc;
                    Bptree_extent_leaf_node_t* xn =
                        reinterpret_cast<Bptree_extent_leaf_node_t*>(xb.data());
                    RFS_PTR_SET_ADDR(xn->meta.ptrs[2], child_blk);
                    if (!m.io_.write_piece(prev_blk, xb.data())) return RC_ERR_IO;
                }
            }
            __builtin_memset(&child->extents[total],
                             0, (uint64_t)(extent_order + 1 - total) * sizeof(extent_t));
            RFS_PP_SET_COUNT(child->meta.parent_ptr, total);
        }
        if (!m.io_.write_piece(child_blk, cb.data())) return RC_ERR_IO;

        /* 父：删邻居 hint，保留的 child hint key = 合并后 max */
        const uint16_t del_idx = (idx == 0) ? 1 : (uint16_t)(idx - 1);
        if ((uint16_t)(del_idx + 1) < parent_count) {
            move_bytes(&parent->extents[del_idx], &parent->extents[del_idx + 1],
                       (uint64_t)(parent_count - del_idx - 1) * sizeof(extent_hint_t));
        }
        RFS_PP_SET_COUNT(parent->meta.parent_ptr, (uint16_t)(parent_count - 1));
        __builtin_memset(&parent->extents[parent_count - 1], 0, sizeof(extent_hint_t));
        const uint16_t kept = (idx == 0) ? 0 : (uint16_t)(idx - 1);
        parent->extents[kept].key = node_max_key(cb.data());
        const uint16_t npc = (uint16_t)RFS_PP_COUNT(parent->meta.parent_ptr);
        const bool parent_is_root = RFS_PP_IS_ROOT(parent->meta.parent_ptr) != 0;
        if (!parent_is_root && npc < extent_min_fill) *need_balance = true;
        if (!m.io_.write_piece(parent_blk, pb.data())) return RC_ERR_IO;

        /* 邻居节点已无引用：立即归还（树节点不归 inode 直接引用，除根外） */
        (void)node_free(m, neighbor_blk);
        return RC_OK;
    }

    /* ── total > 337：抹匀（左 total/2，右余） ── */
    const uint16_t left_count  = (uint16_t)(total / 2);
    const uint16_t right_count = (uint16_t)(total - left_count);
    const uint16_t nb_idx = (idx == 0) ? 1 : (uint16_t)(idx - 1);

    if (is_inner) {
        Bptree_extent_inner_node_t* child =
            reinterpret_cast<Bptree_extent_inner_node_t*>(cb.data());
        Bptree_extent_inner_node_t* neighbor =
            reinterpret_cast<Bptree_extent_inner_node_t*>(nb.data());
        extent_hint_t* merged = static_cast<extent_hint_t*>(
            rfs_heap_alloc(m.heap(), (uint64_t)total * sizeof(extent_hint_t)));
        if (merged == nullptr) return RC_ERR_STATE;
        if (idx == 0) {
            __builtin_memcpy(merged, child->extents,
                             (uint64_t)child_count * sizeof(extent_hint_t));
            __builtin_memcpy(merged + child_count, neighbor->extents,
                             (uint64_t)neighbor_count * sizeof(extent_hint_t));
        } else {
            __builtin_memcpy(merged, neighbor->extents,
                             (uint64_t)neighbor_count * sizeof(extent_hint_t));
            __builtin_memcpy(merged + neighbor_count, child->extents,
                             (uint64_t)child_count * sizeof(extent_hint_t));
        }
        if (idx == 0) {
            __builtin_memcpy(child->extents, merged,
                             (uint64_t)left_count * sizeof(extent_hint_t));
            __builtin_memcpy(neighbor->extents, merged + left_count,
                             (uint64_t)right_count * sizeof(extent_hint_t));
            RFS_PP_SET_COUNT(child->meta.parent_ptr, left_count);
            RFS_PP_SET_COUNT(neighbor->meta.parent_ptr, right_count);
        } else {
            __builtin_memcpy(neighbor->extents, merged,
                             (uint64_t)left_count * sizeof(extent_hint_t));
            __builtin_memcpy(child->extents, merged + left_count,
                             (uint64_t)right_count * sizeof(extent_hint_t));
            RFS_PP_SET_COUNT(neighbor->meta.parent_ptr, left_count);
            RFS_PP_SET_COUNT(child->meta.parent_ptr, right_count);
        }
        rfs_heap_free(m.heap(), merged);
        rc = reparent_children(child, child_blk,
                               (uint16_t)RFS_PP_COUNT(child->meta.parent_ptr));
        if (rc != RC_OK) return rc;
        rc = reparent_children(neighbor, neighbor_blk,
                               (uint16_t)RFS_PP_COUNT(neighbor->meta.parent_ptr));
        if (rc != RC_OK) return rc;
        if (!m.io_.write_piece(child_blk, cb.data())) return RC_ERR_IO;
        if (!m.io_.write_piece(neighbor_blk, nb.data())) return RC_ERR_IO;
    } else {
        Bptree_extent_leaf_node_t* child =
            reinterpret_cast<Bptree_extent_leaf_node_t*>(cb.data());
        Bptree_extent_leaf_node_t* neighbor =
            reinterpret_cast<Bptree_extent_leaf_node_t*>(nb.data());
        extent_t* merged = static_cast<extent_t*>(
            rfs_heap_alloc(m.heap(), (uint64_t)total * sizeof(extent_t)));
        if (merged == nullptr) return RC_ERR_STATE;
        if (idx == 0) {
            __builtin_memcpy(merged, child->extents, (uint64_t)child_count * sizeof(extent_t));
            __builtin_memcpy(merged + child_count, neighbor->extents,
                             (uint64_t)neighbor_count * sizeof(extent_t));
            __builtin_memcpy(child->extents, merged, (uint64_t)left_count * sizeof(extent_t));
            __builtin_memcpy(neighbor->extents, merged + left_count,
                             (uint64_t)right_count * sizeof(extent_t));
            RFS_PP_SET_COUNT(child->meta.parent_ptr, left_count);
            RFS_PP_SET_COUNT(neighbor->meta.parent_ptr, right_count);
        } else {
            __builtin_memcpy(merged, neighbor->extents,
                             (uint64_t)neighbor_count * sizeof(extent_t));
            __builtin_memcpy(merged + neighbor_count, child->extents,
                             (uint64_t)child_count * sizeof(extent_t));
            __builtin_memcpy(neighbor->extents, merged, (uint64_t)left_count * sizeof(extent_t));
            __builtin_memcpy(child->extents, merged + left_count,
                             (uint64_t)right_count * sizeof(extent_t));
            RFS_PP_SET_COUNT(neighbor->meta.parent_ptr, left_count);
            RFS_PP_SET_COUNT(child->meta.parent_ptr, right_count);
        }
        rfs_heap_free(m.heap(), merged);
        if (!m.io_.write_piece(child_blk, cb.data())) return RC_ERR_IO;
        if (!m.io_.write_piece(neighbor_blk, nb.data())) return RC_ERR_IO;
    }

    /* 抹匀不删 hint：两个 key 就地更新为各自新 max */
    parent->extents[idx].key = node_max_key(cb.data());
    parent->extents[nb_idx].key = node_max_key(nb.data());
    *need_balance = false;
    if (!m.io_.write_piece(parent_blk, pb.data())) return RC_ERR_IO;
    return RC_OK;
}

/// 根收缩：根内部只剩 1 孩 → 提升该孩为新根；旧根块延迟到 inode 提交后释放
int root_shrink(mount& m, bptree_kind kind, uint64_t* root_blk, uint64_t owner_ino)
{
    if (root_blk == nullptr) return RC_ERR_STATE;
    const uint64_t old_root = *root_blk;

    node_mem rb(m.heap()), cb(m.heap());
    if (!rb.ok() || !cb.ok()) return RC_ERR_STATE;
    int rc = read_node(m, kind, old_root, rb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_inner_node_t* root =
        reinterpret_cast<Bptree_extent_inner_node_t*>(rb.data());
    if (!RFS_PP_IS_ROOT(root->meta.parent_ptr)) return RC_ERR_STATE;
    if (!RFS_PP_IS_INNER(root->meta.parent_ptr)) return RC_OK;
    if ((uint16_t)RFS_PP_COUNT(root->meta.parent_ptr) != 1) return RC_OK;

    const uint64_t child_blk = RFS_PTR_ADDR(root->extents[0].sub_node_ptr);
    rc = read_node(m, kind, child_blk, cb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_meta_t* cm = reinterpret_cast<Bptree_meta_t*>(cb.data());
    if (RFS_PP_IS_ROOT(cm->parent_ptr)) return RC_ERR_STATE;

    RFS_PP_SET_IS_ROOT(cm->parent_ptr, 1);
    RFS_PP_SET_PTR(cm->parent_ptr, owner_ino);
    if (!RFS_PP_IS_INNER(cm->parent_ptr)) {
        Bptree_extent_leaf_node_t* cl =
            reinterpret_cast<Bptree_extent_leaf_node_t*>(cb.data());
        RFS_PTR_SET_ADDR(cl->meta.ptrs[0], PTR_INVALID);
        RFS_PTR_SET_ADDR(cl->meta.ptrs[1], PTR_INVALID);
        RFS_PTR_SET_ADDR(cl->meta.ptrs[2], PTR_INVALID);
    } else {
        Bptree_extent_inner_node_t* ci =
            reinterpret_cast<Bptree_extent_inner_node_t*>(cb.data());
        RFS_PTR_SET_ADDR(ci->meta.ptrs[1], PTR_INVALID);
    }
    if (!m.io_.write_piece(child_blk, cb.data())) return RC_ERR_IO;

    *root_blk = child_blk;
    if (owner_ino != 0) {
        if (!m.pending_.add(owner_ino, old_root, extent_node_blocks)) return RC_ERR_STATE;
    } else {
        (void)node_free(m, old_root);   /* 无句柄身份：退回立即释放（W5 同口径） */
    }
    return RC_OK;
}

/// 欠载链修复（自下而上，父指针驱动）
int balance_from(mount& m, bptree_kind kind, uint64_t child_blk, uint64_t owner_ino, uint64_t* root_blk)
{
    uint64_t cur = child_blk;
    node_mem cb(m.heap()), pb(m.heap()), rb(m.heap());
    if (!cb.ok() || !pb.ok() || !rb.ok()) return RC_ERR_STATE;

    for (int hop = 0; hop < 64; ++hop) {
        int rc = read_node(m, kind, cur, cb.data(), nullptr);
        if (rc != RC_OK) return rc;
        const Bptree_meta_t* cm = reinterpret_cast<const Bptree_meta_t*>(cb.data());
        const uint16_t cnt = (uint16_t)RFS_PP_COUNT(cm->parent_ptr);

        if (RFS_PP_IS_ROOT(cm->parent_ptr)) {
            if (RFS_PP_IS_INNER(cm->parent_ptr) && cnt == 1)
                return root_shrink(m, kind, root_blk, owner_ino);
            return RC_OK;
        }
        if (cnt >= extent_min_fill) return RC_OK;

        const uint64_t parent_blk = RFS_PP_PTR(cm->parent_ptr);
        if (is_invalid52(parent_blk)) return RC_ERR_STATE;
        rc = read_node(m, kind, parent_blk, pb.data(), nullptr);
        if (rc != RC_OK) return rc;
        Bptree_extent_inner_node_t* parent =
            reinterpret_cast<Bptree_extent_inner_node_t*>(pb.data());
        if (!RFS_PP_IS_INNER(parent->meta.parent_ptr)) return RC_ERR_STATE;
        const uint16_t pcnt = (uint16_t)RFS_PP_COUNT(parent->meta.parent_ptr);
        uint16_t idx = 0;
        bool found = false;
        for (; idx < pcnt; ++idx) {
            if (RFS_PTR_ADDR(parent->extents[idx].sub_node_ptr) == cur) {
                found = true;
                break;
            }
        }
        if (!found) return RC_ERR_STATE;

        bool need = false;
        rc = node_balance(m, kind, parent_blk, idx, &need, owner_ino, root_blk);
        if (rc == RC_ERR_STATE) return root_shrink(m, kind, root_blk, owner_ino);
        if (rc != RC_OK) return rc;

        rc = refresh_key_chain(m, kind, parent_blk);
        if (rc != RC_OK) return rc;

        if (!need) {
            rc = read_node(m, kind, parent_blk, rb.data(), nullptr);
            if (rc != RC_OK) return rc;
            const Bptree_meta_t* rm = reinterpret_cast<const Bptree_meta_t*>(rb.data());
            if (RFS_PP_IS_ROOT(rm->parent_ptr) && RFS_PP_IS_INNER(rm->parent_ptr) &&
                (uint16_t)RFS_PP_COUNT(rm->parent_ptr) == 1)
                return root_shrink(m, kind, root_blk, owner_ino);
            return RC_OK;
        }
        cur = parent_blk;
    }
    return RC_ERR_STATE;
}

/**
 * 后继叶首项并入本叶末项（跨叶融合，god 的显式空白）：
 *   条件 = 末项 end == 后继首项 fblkbase 且 phys 连续。
 *   动作 = 末项扩长 → 删后继首项 → 后继欠载走平衡链。
 * 本叶末项写入**先于**平衡（平衡可能把后继并回本叶，不能持旧缓冲）。
 */
int merge_next_leaf_first(mount& m, bptree_kind kind, uint64_t leaf_blk, uint64_t owner_ino,
                          uint64_t* root_blk)
{
    node_mem lb(m.heap()), xb(m.heap());
    if (!lb.ok() || !xb.ok()) return RC_ERR_STATE;
    int rc = read_node(m, kind, leaf_blk, lb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_leaf_node_t* leaf = reinterpret_cast<Bptree_extent_leaf_node_t*>(lb.data());
    if (RFS_PP_IS_INNER(leaf->meta.parent_ptr)) return RC_ERR_STATE;
    if (RFS_PP_IS_ROOT(leaf->meta.parent_ptr)) return RC_OK;   /* 单叶树无后继 */
    const uint16_t count = (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr);
    if (count == 0) return RC_OK;
    const uint64_t next_blk = RFS_PTR_ADDR(leaf->meta.ptrs[2]);
    if (is_invalid52(next_blk)) return RC_OK;

    rc = read_node(m, kind, next_blk, xb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_leaf_node_t* next = reinterpret_cast<Bptree_extent_leaf_node_t*>(xb.data());
    if (RFS_PP_IS_INNER(next->meta.parent_ptr)) return RC_ERR_STATE;
    const uint16_t ncnt = (uint16_t)RFS_PP_COUNT(next->meta.parent_ptr);
    if (ncnt == 0) return RC_OK;

    const extent_t last = leaf->extents[count - 1];
    const extent_t first = next->extents[0];
    if (last.fblkbase + last.length != first.fblkbase) return RC_OK;
    if (ext_phys(last) + last.length != ext_phys(first)) return RC_OK;

    extent_t nl = last;
    nl.length += first.length;

    /* 顺序纪律：先删后继首项（此时该逻辑区间变洞 = 只泄漏），再扩本叶末项。
     * 反序会在崩溃窗口里出现「两条记录映射同一批物理块」（双引用）——不可接受。 */
    if ((uint16_t)(ncnt - 1) > 0) {
        move_bytes(&next->extents[0], &next->extents[1],
                   (uint64_t)(ncnt - 1) * sizeof(extent_t));
    }
    next->extents[ncnt - 1] = extent_t{};
    RFS_PP_SET_COUNT(next->meta.parent_ptr, (uint16_t)(ncnt - 1));
    if (!m.io_.write_piece(next_blk, xb.data())) return RC_ERR_IO;

    leaf->extents[count - 1] = nl;
    if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;

    rc = refresh_key_chain(m, kind, leaf_blk);
    if (rc != RC_OK) return rc;
    if ((uint16_t)(ncnt - 1) < extent_min_fill)
        return balance_from(m, kind, next_blk, owner_ino, root_blk);
    return RC_OK;
}

/**
 * 前驱叶末项吸收本段（跨叶左融合）：
 *   本叶插入位在 0（段起点是本叶首项之前）且前驱叶末项逻辑/物理紧贴 → 并入前驱。
 *   返回 1 = 已吸收；0 = 不适用；<0 = -RC_ERR_*。
 */
int merge_prev_leaf_last(mount& m, bptree_kind kind, uint64_t leaf_blk, const extent_t& ext,
                         uint64_t owner_ino, uint64_t* root_blk)
{
    node_mem lb(m.heap()), pb(m.heap());
    if (!lb.ok() || !pb.ok()) return RC_ERR_STATE;
    int rc = read_node(m, kind, leaf_blk, lb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_leaf_node_t* leaf = reinterpret_cast<Bptree_extent_leaf_node_t*>(lb.data());
    if (RFS_PP_IS_INNER(leaf->meta.parent_ptr)) return RC_ERR_STATE;
    if (RFS_PP_IS_ROOT(leaf->meta.parent_ptr)) return 0;
    const uint64_t prev_blk = RFS_PTR_ADDR(leaf->meta.ptrs[1]);
    if (is_invalid52(prev_blk)) return 0;

    rc = read_node(m, kind, prev_blk, pb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_leaf_node_t* prev = reinterpret_cast<Bptree_extent_leaf_node_t*>(pb.data());
    if (RFS_PP_IS_INNER(prev->meta.parent_ptr)) return RC_ERR_STATE;
    const uint16_t pcnt = (uint16_t)RFS_PP_COUNT(prev->meta.parent_ptr);
    if (pcnt == 0) return 0;

    const extent_t last = prev->extents[pcnt - 1];
    if (last.fblkbase + last.length != ext.fblkbase) return 0;
    if (ext_phys(last) + last.length != ext_phys(ext)) return 0;

    extent_t nl = last;
    nl.length += ext.length;
    prev->extents[pcnt - 1] = nl;
    if (!m.io_.write_piece(prev_blk, pb.data())) return RC_ERR_IO;

    rc = refresh_key_chain(m, kind, prev_blk);
    if (rc != RC_OK) return rc;
    /* 并入后前驱末项可能与后继叶（本叶）首项紧贴 → 收尾一次跨叶 R 融合 */
    rc = merge_next_leaf_first(m, kind, prev_blk, owner_ino, root_blk);
    return (rc == RC_OK) ? 1 : -rc;
}

/* ── 整树收集（回收 / 丢弃共用）── */
struct u64vec {
    uint64_t* v = nullptr;
    uint32_t  n = 0;
    uint32_t  cap = 0;
    const heap_env_t* heap = nullptr;
    explicit u64vec(const heap_env_t* h) : heap(h) {}
    ~u64vec() { rfs_heap_free(heap, v); }
    bool push(uint64_t x)
    {
        if (n == cap) {
            const uint32_t nc = (cap == 0) ? 16 : (cap * 2);
            uint64_t* nv = static_cast<uint64_t*>(
                rfs_heap_alloc(heap, (uint64_t)nc * sizeof(uint64_t)));
            if (nv == nullptr) return false;
            for (uint32_t i = 0; i < n; ++i) nv[i] = v[i];
            rfs_heap_free(heap, v);
            v = nv;
            cap = nc;
        }
        v[n++] = x;
        return true;
    }
    void sort_unique()
    {
        for (uint32_t i = 1; i < n; ++i) {          /* 插入排序：条目数很小（≤ 叶数） */
            const uint64_t key = v[i];
            uint32_t j = i;
            while (j > 0 && v[j - 1] > key) { v[j] = v[j - 1]; --j; }
            v[j] = key;
        }
        uint32_t w = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (w == 0 || v[w - 1] != v[i]) v[w++] = v[i];
        }
        n = w;
    }
};

/// 收集叶链与父层块（自底向上，遇根止）。数据区间由调用方按 leaves 处理。
int collect_tree(mount& m, bptree_kind kind, uint64_t root_blk, u64vec* leaves, u64vec* layers)
{
    if (leaves == nullptr || layers == nullptr) return RC_ERR_STATE;
    node_mem buf(m.heap());
    if (!buf.ok()) return RC_ERR_STATE;

    /* 最左叶：根沿 extents[0] 下钻 */
    uint64_t cur = root_blk;
    bool found_leaf = false;
    for (int d = 0; d < 64; ++d) {
        int rc = read_node(m, kind, cur, buf.data(), nullptr);
        if (rc != RC_OK) return rc;
        const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf.data());
        if (!RFS_PP_IS_INNER(meta->parent_ptr)) { found_leaf = true; break; }
        const Bptree_extent_inner_node_t* inner =
            reinterpret_cast<const Bptree_extent_inner_node_t*>(buf.data());
        const uint16_t cnt = (uint16_t)RFS_PP_COUNT(meta->parent_ptr);
        if (cnt == 0) return RC_ERR_STATE;
        cur = RFS_PTR_ADDR(inner->extents[0].sub_node_ptr);
    }
    if (!found_leaf) return RC_ERR_STATE;

    /* 叶链遍历：登记叶块 + 父层（去重后自底向上） */
    while (!is_invalid52(cur)) {
        int rc = read_node(m, kind, cur, buf.data(), nullptr);
        if (rc != RC_OK) return rc;
        const Bptree_extent_leaf_node_t* leaf =
            reinterpret_cast<const Bptree_extent_leaf_node_t*>(buf.data());
        if (RFS_PP_IS_INNER(leaf->meta.parent_ptr)) return RC_ERR_STATE;
        if (!RFS_PP_IS_ROOT(leaf->meta.parent_ptr)) {
            if (!layers->push(RFS_PP_PTR(leaf->meta.parent_ptr))) return RC_ERR_STATE;
        }
        if (!leaves->push(cur)) return RC_ERR_STATE;
        cur = RFS_PTR_ADDR(leaf->meta.ptrs[2]);
    }

    /* 逐层去重 + 展开祖先；layers 累积**每一层**的节点块（含根） */
    layers->sort_unique();

    u64vec level(m.heap());            /* 当前层 */
    for (uint32_t i = 0; i < layers->n; ++i) {
        if (!level.push(layers->v[i])) return RC_ERR_STATE;
    }
    layers->n = 0;

    bool saw_root = false;
    while (level.n > 0) {
        for (uint32_t i = 0; i < level.n; ++i) {
            if (!layers->push(level.v[i])) return RC_ERR_STATE;   /* 记本层 */
        }
        u64vec next(m.heap());
        saw_root = false;
        for (uint32_t i = 0; i < level.n; ++i) {
            int rc = read_node(m, kind, level.v[i], buf.data(), nullptr);
            if (rc != RC_OK) return rc;
            const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf.data());
            if (!RFS_PP_IS_INNER(meta->parent_ptr)) return RC_ERR_STATE;
            if (RFS_PP_IS_ROOT(meta->parent_ptr)) saw_root = true;
            else if (!next.push(RFS_PP_PTR(meta->parent_ptr))) return RC_ERR_STATE;
        }
        if (saw_root) break;
        next.sort_unique();
        level.n = 0;
        for (uint32_t i = 0; i < next.n; ++i) {
            if (!level.push(next.v[i])) return RC_ERR_STATE;
        }
    }
    return RC_OK;
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * 公开面
 * ════════════════════════════════════════════════════════════════ */

int extent_new_root_leaf(mount& m, uint64_t owner_ino, uint64_t* root_blk, bptree_kind kind)
{
    if (root_blk == nullptr) return RC_ERR_STATE;
    uint64_t blk = 0;
    int rc = node_alloc(m, &blk);
    if (rc != RC_OK) return rc;

    node_mem buf(m.heap());
    if (!buf.ok()) { (void)node_free(m, blk); return RC_ERR_STATE; }
    node_meta_init(kind, buf.data(), 0, false, true, owner_ino);
    Bptree_meta_t* meta = reinterpret_cast<Bptree_meta_t*>(buf.data());
    RFS_PTR_SET_ADDR(meta->ptrs[0], PTR_INVALID);
    RFS_PTR_SET_ADDR(meta->ptrs[1], PTR_INVALID);
    RFS_PTR_SET_ADDR(meta->ptrs[2], PTR_INVALID);
    if (!m.io_.write_piece(blk, buf.data())) {
        (void)node_free(m, blk);
        return RC_ERR_IO;
    }
    *root_blk = blk;
    return RC_OK;
}

int extent_walk(mount& m, uint64_t root_blk, uint64_t lblk, extent_trace* tr, bptree_kind kind)
{
    if (tr == nullptr) return RC_ERR_STATE;
    tr->depth = 0;
    tr->leaf_hit = false;
    node_mem buf(m.heap());
    if (!buf.ok()) return RC_ERR_STATE;

    uint64_t cur = root_blk;
    for (int d = 0; d < 64; ++d) {
        if ((cur & 1ULL) != 0 || is_invalid52(cur)) return RC_ERR_STATE;
        if (!m.io_.read_piece(cur, buf.data())) return RC_ERR_IO;
        const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf.data());
        if (!magics_ok(kind, *meta)) return RC_ERR_STATE;
        if ((d == 0) != (RFS_PP_IS_ROOT(meta->parent_ptr) != 0)) return RC_ERR_STATE;
        tr->blocks[d] = cur;

        if (!RFS_PP_IS_INNER(meta->parent_ptr)) {
            const Bptree_extent_leaf_node_t* leaf =
                reinterpret_cast<const Bptree_extent_leaf_node_t*>(buf.data());
            const uint16_t count = (uint16_t)RFS_PP_COUNT(meta->parent_ptr);
            if (count > extent_order) return RC_ERR_STATE;
            uint16_t lo = 0, hi = count;
            uint16_t glb = extent_glb_none;
            while (lo < hi) {
                const uint16_t mid = (uint16_t)(lo + (hi - lo) / 2);
                if (leaf->extents[mid].fblkbase <= lblk) { glb = mid; lo = (uint16_t)(mid + 1); }
                else hi = mid;
            }
            tr->child_idx[d] = glb;
            tr->depth = d + 1;
            if (glb != extent_glb_none) {
                const extent_t e = leaf->extents[glb];
                if (lblk - e.fblkbase < e.length) tr->leaf_hit = true;
            }
            return RC_OK;
        }

        const Bptree_extent_inner_node_t* inner =
            reinterpret_cast<const Bptree_extent_inner_node_t*>(buf.data());
        const uint16_t count = (uint16_t)RFS_PP_COUNT(meta->parent_ptr);
        if (count == 0) return RC_ERR_STATE;
        uint16_t lo = 0, hi = count;
        while (lo < hi) {   /* 第一个 key > target（严格上界；== 落右子树） */
            const uint16_t mid = (uint16_t)(lo + (hi - lo) / 2);
            if (inner->extents[mid].key <= lblk) lo = (uint16_t)(mid + 1);
            else hi = mid;
        }
        const uint16_t idx = (lo < count) ? lo : (uint16_t)(count - 1);
        tr->child_idx[d] = idx;
        cur = RFS_PTR_ADDR(inner->extents[idx].sub_node_ptr);
    }
    return RC_ERR_STATE;   /* 深度超限：树成环 / 指针损坏 */
}

int extent_lookup(mount& m, uint64_t root_blk, uint64_t lblk, uint64_t* phys, bptree_kind kind)
{
    if (phys == nullptr) return RC_ERR_STATE;
    extent_trace tr;
    int rc = extent_walk(m, root_blk, lblk, &tr, kind);
    if (rc != RC_OK) return rc;
    if (!tr.leaf_hit) return RC_ERR_NOT_FOUND;

    node_mem lb(m.heap());
    if (!lb.ok()) return RC_ERR_STATE;
    rc = read_node(m, kind, tr.blocks[tr.depth - 1], lb.data(), nullptr);
    if (rc != RC_OK) return rc;
    const Bptree_extent_leaf_node_t* leaf =
        reinterpret_cast<const Bptree_extent_leaf_node_t*>(lb.data());
    const uint16_t glb = tr.child_idx[tr.depth - 1];
    if (glb >= (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr)) return RC_ERR_STATE;
    const extent_t e = leaf->extents[glb];
    *phys = ext_phys(e) + (lblk - e.fblkbase);
    return RC_OK;
}

int extent_map(mount& m, uint64_t* root_blk, uint64_t owner_ino, const extent_t& ext,
               bptree_kind kind)
{
    if (root_blk == nullptr) return RC_ERR_STATE;
    if (ext.length == 0) return RC_OK;
    if (ext.fblkbase > ~0ULL - ext.length) return RC_ERR_STATE;

    extent_trace tr;
    int rc = extent_walk(m, *root_blk, ext.fblkbase, &tr, kind);
    if (rc != RC_OK) return rc;
    if (tr.leaf_hit) return RC_ERR_OVERLAP;     /* 起点被既有记录覆盖 */

    const uint64_t leaf_blk = tr.blocks[tr.depth - 1];
    const uint16_t glb = tr.child_idx[tr.depth - 1];

    node_mem lb(m.heap());
    if (!lb.ok()) return RC_ERR_STATE;
    rc = read_node(m, kind, leaf_blk, lb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_leaf_node_t* leaf = reinterpret_cast<Bptree_extent_leaf_node_t*>(lb.data());
    if (RFS_PP_IS_INNER(leaf->meta.parent_ptr)) return RC_ERR_STATE;
    const uint16_t count = (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr);
    if (count > extent_order) return RC_ERR_STATE;

    const uint16_t pos = (glb == extent_glb_none) ? 0 : (uint16_t)(glb + 1);
    if (pos < count) {   /* 右邻重叠防御（所有形态共用，先于融合判定） */
        const extent_t r = leaf->extents[pos];
        if (ext.fblkbase + ext.length > r.fblkbase) return RC_ERR_OVERLAP;
    }

    bool L = false, R = false;
    if (glb != extent_glb_none) {
        const extent_t g = leaf->extents[glb];
        L = (g.fblkbase + g.length == ext.fblkbase) &&
            (ext_phys(g) + g.length == ext_phys(ext));
    }
    if (pos < count) {
        const extent_t r = leaf->extents[pos];
        R = (ext.fblkbase + ext.length == r.fblkbase) &&
            (ext_phys(ext) + ext.length == ext_phys(r));
    }

    /* 跨叶左融合（本叶插入位 0）：段与前驱叶末项紧贴 → 并进前驱叶 */
    if (!L && pos == 0) {
        const int mr = merge_prev_leaf_last(m, kind, leaf_blk, ext, owner_ino, root_blk);
        if (mr < 0) return -mr;
        if (mr == 1) return RC_OK;
    }
    /* 跨叶右融合（本叶插入位 = 末尾，且叶内无左邻可并）：段与后继叶首项紧贴
     * → 并进后继叶。L 为真时走叶内左融合 + merge_next_leaf_first 收尾（三连
     * 跨叶的情形），不能在这里把段塞进后继叶。 */
    if (!L && !R && pos == count && !RFS_PP_IS_ROOT(leaf->meta.parent_ptr)) {
        const uint64_t next_blk = RFS_PTR_ADDR(leaf->meta.ptrs[2]);
        if (!is_invalid52(next_blk)) {
            node_mem xb(m.heap());
            if (!xb.ok()) return RC_ERR_STATE;
            rc = read_node(m, kind, next_blk, xb.data(), nullptr);
            if (rc != RC_OK) return rc;
            Bptree_extent_leaf_node_t* next =
                reinterpret_cast<Bptree_extent_leaf_node_t*>(xb.data());
            if (RFS_PP_IS_INNER(next->meta.parent_ptr)) return RC_ERR_STATE;
            const uint16_t ncnt = (uint16_t)RFS_PP_COUNT(next->meta.parent_ptr);
            if (ncnt > 0) {
                const extent_t f = next->extents[0];
                if (ext.fblkbase + ext.length > f.fblkbase) return RC_ERR_OVERLAP;
                if (ext.fblkbase + ext.length == f.fblkbase &&
                    ext_phys(ext) + ext.length == ext_phys(f)) {
                    extent_t nf = f;
                    nf.fblkbase -= ext.length;
                    ext_set_phys(nf, ext_phys(ext));
                    nf.length += ext.length;
                    next->extents[0] = nf;
                    if (!m.io_.write_piece(next_blk, xb.data())) return RC_ERR_IO;
                    return RC_OK;      /* 终点不变 → 父链 key 不变 */
                }
            }
        }
    }

    if (L && R) {                       /* 双融合（三合一） */
        const extent_t g = leaf->extents[glb];
        const extent_t r = leaf->extents[pos];
        extent_t ng = g;
        ng.length = (r.fblkbase + r.length) - g.fblkbase;
        leaf->extents[glb] = ng;
        if ((uint16_t)(pos + 1) < count) {
            move_bytes(&leaf->extents[pos], &leaf->extents[pos + 1],
                       (uint64_t)(count - pos - 1) * sizeof(extent_t));
        }
        leaf->extents[count - 1] = extent_t{};
        const uint16_t ncnt = (uint16_t)(count - 1);
        RFS_PP_SET_COUNT(leaf->meta.parent_ptr, ncnt);
        if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;
        if (pos + 1 == count) {         /* 吞掉的是叶末项 → max 变，需刷链 */
            rc = refresh_key_chain(m, kind, leaf_blk);
            if (rc != RC_OK) return rc;
        }
        if ((uint16_t)(pos + 1) == count) {
            const int mr = merge_next_leaf_first(m, kind, leaf_blk, owner_ino, root_blk);
            if (mr != RC_OK) return mr;
        }
        if (!RFS_PP_IS_ROOT(leaf->meta.parent_ptr) && ncnt < extent_min_fill)
            return balance_from(m, kind, leaf_blk, owner_ino, root_blk);
        return RC_OK;
    }
    if (L) {                            /* 左融合：GLB 扩尾 */
        extent_t g = leaf->extents[glb];
        g.length += ext.length;
        leaf->extents[glb] = g;
        const bool last_changed = (glb == count - 1);
        if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;
        if (last_changed) {
            const int mr = merge_next_leaf_first(m, kind, leaf_blk, owner_ino, root_blk);
            if (mr != RC_OK) return mr;
            return refresh_key_chain(m, kind, leaf_blk);
        }
        return RC_OK;
    }
    if (R) {                            /* 右融合：段并入右邻头 */
        extent_t r = leaf->extents[pos];
        r.fblkbase -= ext.length;
        ext_set_phys(r, ext_phys(r) - ext.length);
        r.length += ext.length;
        leaf->extents[pos] = r;
        if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;
        return RC_OK;                   /* 终点不变 → 父链零刷新 */
    }

    /* ── 纯插 ── */
    uint64_t pool[68];
    uint32_t pool_n = 0, pool_used = 0;
    const bool need_budget = (count == extent_order);
    if (need_budget) {
        const int want = tr.depth + 1;
        pool_n = (uint32_t)want;
        if (pool_n > 68) return RC_ERR_STATE;
        for (uint32_t i = 0; i < pool_n; ++i) {
            uint64_t b = 0;
            rc = node_alloc(m, &b);
            if (rc != RC_OK) {
                for (uint32_t k = 0; k < i; ++k) (void)node_free(m, pool[k]);
                return rc;              /* 未 dirty：树零改动 */
            }
            pool[i] = b;
        }
    }

    if (pos < count) {
        move_bytes(&leaf->extents[pos + 1], &leaf->extents[pos],
                   (uint64_t)(count - pos) * sizeof(extent_t));
    }
    leaf->extents[pos] = ext;
    const uint16_t ncnt = (uint16_t)(count + 1);
    RFS_PP_SET_COUNT(leaf->meta.parent_ptr, ncnt);
    if (!m.io_.write_piece(leaf_blk, lb.data())) {
        for (uint32_t k = 0; k < pool_n; ++k) (void)node_free(m, pool[k]);
        return RC_ERR_IO;
    }

    if (ncnt > extent_order) {
        rc = split_cascade(m, kind, leaf_blk, tr, pool, pool_n, &pool_used, owner_ino, root_blk);
        for (uint32_t k = pool_used; k < pool_n; ++k) (void)node_free(m, pool[k]);
        return rc;
    }
    for (uint32_t k = 0; k < pool_n; ++k) (void)node_free(m, pool[k]);   /* 防御：不应有 */

    if (pos == count) {                 /* 插在叶末 → 可能与后继叶首项紧贴 */
        const int mr = merge_next_leaf_first(m, kind, leaf_blk, owner_ino, root_blk);
        if (mr != RC_OK) return mr;
    }
    return refresh_key_chain(m, kind, leaf_blk);
}

int extent_unmap(mount& m, uint64_t* root_blk, uint64_t owner_ino, const extent_t& ext,
                 bptree_kind kind)
{
    if (root_blk == nullptr) return RC_ERR_STATE;
    if (ext.length == 0) return RC_OK;

    extent_trace tr;
    int rc = extent_walk(m, *root_blk, ext.fblkbase, &tr, kind);
    if (rc != RC_OK) return rc;
    if (!tr.leaf_hit) return RC_ERR_NOT_FOUND;

    const uint64_t leaf_blk = tr.blocks[tr.depth - 1];
    const uint16_t glb = tr.child_idx[tr.depth - 1];

    node_mem lb(m.heap());
    if (!lb.ok()) return RC_ERR_STATE;
    rc = read_node(m, kind, leaf_blk, lb.data(), nullptr);
    if (rc != RC_OK) return rc;
    Bptree_extent_leaf_node_t* leaf = reinterpret_cast<Bptree_extent_leaf_node_t*>(lb.data());
    if (RFS_PP_IS_INNER(leaf->meta.parent_ptr)) return RC_ERR_STATE;
    const uint16_t count = (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr);
    if (glb == extent_glb_none || glb >= count) return RC_ERR_STATE;

    const extent_t rec = leaf->extents[glb];
    const uint64_t off = ext.fblkbase - rec.fblkbase;
    if (off >= rec.length) return RC_ERR_STATE;
    if (ext.length > rec.length - off) return RC_ERR_STATE;      /* 终点越出记录 */
    if (ext_phys(rec) + off != ext_phys(ext)) return RC_ERR_STATE;  /* 账本自洽 */

    const uint64_t rem_tail = rec.length - off - ext.length;

    if (ext.length == rec.length) {
        /* ── full：整条删（欠载 → 平衡链） ── */
        if ((uint16_t)(glb + 1) < count) {
            move_bytes(&leaf->extents[glb], &leaf->extents[glb + 1],
                       (uint64_t)(count - glb - 1) * sizeof(extent_t));
        }
        leaf->extents[count - 1] = extent_t{};
        const uint16_t ncnt = (uint16_t)(count - 1);
        RFS_PP_SET_COUNT(leaf->meta.parent_ptr, ncnt);
        if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;

        if (RFS_PP_IS_ROOT(leaf->meta.parent_ptr)) return RC_OK;   /* 根叶可空 */
        if (ncnt < extent_min_fill) return balance_from(m, kind, leaf_blk, owner_ino, root_blk);
        return refresh_key_chain(m, kind, leaf_blk);
    }

    if (off == 0) {
        /* ── head：贴头缩水（起点右移，终点不变 → 父链零刷新） ── */
        extent_t nr = rec;
        nr.fblkbase += ext.length;
        nr.length -= ext.length;
        ext_set_phys(nr, ext_phys(nr) + ext.length);
        leaf->extents[glb] = nr;
        if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;
        return refresh_key_chain(m, kind, leaf_blk);
    }
    if (rem_tail == 0) {
        /* ── tail：贴尾缩水（剩头段） ── */
        extent_t nr = rec;
        nr.length = off;
        leaf->extents[glb] = nr;
        if (!m.io_.write_piece(leaf_blk, lb.data())) return RC_ERR_IO;
        return refresh_key_chain(m, kind, leaf_blk);
    }

    /* ── mid：一拆二（左段留原槽 + 右段插入 glb+1） ── */
    uint64_t pool[68];
    uint32_t pool_n = 0, pool_used = 0;
    if (count == extent_order) {
        const int want = tr.depth + 1;
        pool_n = (uint32_t)want;
        if (pool_n > 68) return RC_ERR_STATE;
        for (uint32_t i = 0; i < pool_n; ++i) {
            uint64_t b = 0;
            rc = node_alloc(m, &b);
            if (rc != RC_OK) {
                for (uint32_t k = 0; k < i; ++k) (void)node_free(m, pool[k]);
                return rc;
            }
            pool[i] = b;
        }
    }

    extent_t left = rec;
    left.length = off;
    extent_t right = rec;
    right.fblkbase += off + ext.length;
    right.length = rem_tail;
    ext_set_phys(right, ext_phys(right) + off + ext.length);

    leaf->extents[glb] = left;
    const uint16_t ipos = (uint16_t)(glb + 1);
    if (ipos < count) {
        move_bytes(&leaf->extents[ipos + 1], &leaf->extents[ipos],
                   (uint64_t)(count - ipos) * sizeof(extent_t));
    }
    leaf->extents[ipos] = right;
    const uint16_t ncnt = (uint16_t)(count + 1);
    RFS_PP_SET_COUNT(leaf->meta.parent_ptr, ncnt);
    if (!m.io_.write_piece(leaf_blk, lb.data())) {
        for (uint32_t k = 0; k < pool_n; ++k) (void)node_free(m, pool[k]);
        return RC_ERR_IO;
    }

    if (ncnt > extent_order) {
        rc = split_cascade(m, kind, leaf_blk, tr, pool, pool_n, &pool_used, owner_ino, root_blk);
        for (uint32_t k = pool_used; k < pool_n; ++k) (void)node_free(m, pool[k]);
        return rc;
    }
    for (uint32_t k = 0; k < pool_n; ++k) (void)node_free(m, pool[k]);
    return refresh_key_chain(m, kind, leaf_blk);
}

int extent_release_tree(mount& m, uint64_t root_blk, uint64_t owner_ino, bptree_kind kind)
{
    if (is_invalid52(root_blk)) return RC_ERR_STATE;
    u64vec leaves(m.heap()), layers(m.heap());
    int rc = collect_tree(m, kind, root_blk, &leaves, &layers);
    if (rc != RC_OK) return rc;

    node_mem buf(m.heap());
    if (!buf.ok()) return RC_ERR_STATE;

    /* 数据区间：逐叶逐记录挂账（inode 提交后 free） */
    for (uint32_t i = 0; i < leaves.n; ++i) {
        rc = read_node(m, kind, leaves.v[i], buf.data(), nullptr);
        if (rc != RC_OK) return rc;
        const Bptree_extent_leaf_node_t* leaf =
            reinterpret_cast<const Bptree_extent_leaf_node_t*>(buf.data());
        const uint16_t cnt = (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr);
        for (uint16_t k = 0; k < cnt; ++k) {
            const extent_t e = leaf->extents[k];
            if (e.length == 0) continue;
            if (!m.pending_.add(owner_ino, ext_phys(e), e.length)) return RC_ERR_STATE;
        }
    }
    /* 节点块：叶 + 各层父（collect_tree 的 layers 在多层树里已包含根） */
    for (uint32_t i = 0; i < leaves.n; ++i) {
        if (!m.pending_.add(owner_ino, leaves.v[i], extent_node_blocks)) return RC_ERR_STATE;
    }
    for (uint32_t i = 0; i < layers.n; ++i) {
        if (!m.pending_.add(owner_ino, layers.v[i], extent_node_blocks)) return RC_ERR_STATE;
    }
    return RC_OK;
}

int extent_release_tree_nodes(mount& m, uint64_t root_blk, uint64_t owner_ino,
                              bptree_kind kind)
{
    if (is_invalid52(root_blk)) return RC_ERR_STATE;
    u64vec leaves(m.heap()), layers(m.heap());
    int rc = collect_tree(m, kind, root_blk, &leaves, &layers);
    if (rc != RC_OK) return rc;
    for (uint32_t i = 0; i < leaves.n; ++i) {
        if (!m.pending_.add(owner_ino, leaves.v[i], extent_node_blocks)) return RC_ERR_STATE;
    }
    for (uint32_t i = 0; i < layers.n; ++i) {
        if (!m.pending_.add(owner_ino, layers.v[i], extent_node_blocks)) return RC_ERR_STATE;
    }
    return RC_OK;
}

int extent_discard_tree(mount& m, uint64_t root_blk, bptree_kind kind)
{
    if (is_invalid52(root_blk)) return RC_ERR_STATE;
    u64vec leaves(m.heap()), layers(m.heap());
    int rc = collect_tree(m, kind, root_blk, &leaves, &layers);
    if (rc != RC_OK) return rc;

    for (uint32_t i = 0; i < leaves.n; ++i) (void)node_free(m, leaves.v[i]);
    for (uint32_t i = 0; i < layers.n; ++i) (void)node_free(m, layers.v[i]);
    return RC_OK;
}

/* ════════════════════════════════════════════════════════════════
 * extent_scan
 * ════════════════════════════════════════════════════════════════ */
extent_scan::~extent_scan()
{
    rfs_heap_free(heap_, buf_);
    buf_ = nullptr;
}

int extent_scan::begin(mount& m, uint64_t root_blk, uint64_t from_lblk, bptree_kind kind)
{
    /* 复用同一个 scan 对象跨世界时，旧缓冲必须按**旧的**堆归还。 */
    if (heap_ != m.heap()) {
        rfs_heap_free(heap_, buf_);
        buf_ = nullptr;
    }
    heap_ = m.heap();
    leaf_ = root_blk;
    idx_ = 0;
    count_ = 0;
    loaded_ = false;
    end_ = false;
    kind_ = kind;                       /* next() 跨调用保持期望种类 */

    extent_trace tr;
    int rc = extent_walk(m, root_blk, from_lblk, &tr, kind);
    if (rc != RC_OK) return rc;
    leaf_ = tr.blocks[tr.depth - 1];
    const uint16_t glb = tr.child_idx[tr.depth - 1];
    if (tr.leaf_hit) idx_ = glb;
    else if (glb != extent_glb_none) idx_ = (uint16_t)(glb + 1);
    else idx_ = 0;
    return RC_OK;
}

int extent_scan::next(mount& m, extent_t* out)
{
    if (out == nullptr) return -RC_ERR_STATE;
    if (end_) return 0;

    if (buf_ == nullptr) {
        buf_ = static_cast<uint8_t*>(rfs_heap_alloc(heap_, extent_node_bytes));
        if (buf_ == nullptr) return -RC_ERR_STATE;
    }
    for (;;) {
        if (!loaded_) {
            int rc = read_node(m, kind_, leaf_, buf_, nullptr);
            if (rc != RC_OK) return -rc;
            loaded_ = true;
        }
        const Bptree_extent_leaf_node_t* leaf =
            reinterpret_cast<const Bptree_extent_leaf_node_t*>(buf_);
        if (RFS_PP_IS_INNER(leaf->meta.parent_ptr)) return -RC_ERR_STATE;
        count_ = (uint16_t)RFS_PP_COUNT(leaf->meta.parent_ptr);
        if (count_ > extent_order) return -RC_ERR_STATE;
        if (idx_ < count_) {
            *out = leaf->extents[idx_];
            ++idx_;
            return 1;
        }
        if (RFS_PP_IS_ROOT(leaf->meta.parent_ptr)) { end_ = true; return 0; }
        const uint64_t nb = RFS_PTR_ADDR(leaf->meta.ptrs[2]);
        if (is_invalid52(nb)) { end_ = true; return 0; }
        leaf_ = nb;
        idx_ = 0;
        loaded_ = false;
    }
}

} // namespace rfs
