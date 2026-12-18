/**
 * rfs_dentry.cpp — 裁剪版 RavenFS 目录项（W3 根叶 + 多级 B+tree）
 *
 * 四个部分：
 *   1. XXH64(seed=0) —— 与 god `name_hash`（ravenfs_juvenile.cpp）同算法/同种子；
 *      本实现显式按小端拼字节，x86_64 上与 god 的 memcpy 读法逐位一致。
 *   2. 树导航 —— 从根 inode 的 data_root 起按 inner 标志下钻到叶（不再假设根是叶）；
 *      内节点路由 = 第一个 hash_max ≥ target 的子树（击穿走最右子树）。
 *   3. 叶内复合序查找 —— hash 命中后做名字逐字节比较（防 hash 碰撞）。
 *   4. 插入 + 分裂 + 根生长 —— 叶满（126 有效 + 瞬时槽 = 127）分裂为左 63 / 右 64；
 *      父满继续向上；根分裂时建新根内节点并更新根 inode 的 data_root。
 *
 * 与 god 的逐行对位（关键函数/行号，2026-10-28 核对）：
 *   · dentry_Bptree_walk      — juvenile_god/dentry_walk_lookup.cpp:44-90
 *       每层读节点、depth==0 必须是根（:61）、inner 则路由（:76-87）；
 *       击穿（target > 全部 hash_max）直取最后一个 hint（:80-85）。
 *   · dentry_inner_node_lookup — 同文件 :187-200（lower_bound；全部 < target → 0xFFFF）
 *   · dentry_leaf_node_lookup  — 同文件 :145-182（GLB 语义，命中只查 GLB）
 *   · node_max_hash            — 同文件 :25-36
 *   · dentry_leaf_split        — juvenile_god/dentry_split.cpp:50-133
 *       count 必须 127（:66）；alloc 2 块（:68）；左 63 右 64（:100-111）；
 *       low_node_maxhash = entries[62].hash（:131）；叶链 ptrs[1]/[2]（:93-107）；
 *       根叶 ptrs[1] 原为 ".."，分裂后写 INVALID（:104-107）。
 *   · dentry_inner_split       — 同文件 :142-207
 *       左 63 右 64（:177-181）；右半孩子 parent_ptr 改指新块（:186-197）；
 *       low_node_maxhash = hints[62].hash_max（:205）。
 *   · dentry_spilt_parent_apply — 同文件 :228-291
 *       更新左 hint 的 hash_max（:271）、idx+1 处插入右 hint = 子树的真实最大 hash
 *       （:251-281）、父 count+1 > 126 → 继续上裂（:285-287）。
 *   · dentry_new_root_inner    — 同文件 :303-358
 *       新根 2 hint（:324-331）、继承旧根 '..'（:322）、两子去 root 标志并指回新根
 *       （:333-345）、最后写 inode 的 ddentry_Bptree_root（:349-355）。
 *   · 父层 hash_max 刷新（未分裂但叶最大 hash 变化）— root_dir.cpp:96-120。
 *   · 插入位置 idx = (glb == NONE) ? 0 : glb+1 — root_dir.cpp:88-90。
 *
 * 提交顺序与失败原子性（本实现比 god 更严：god 分裂中途失败不回滚）：
 *   · 先分配本次分裂需要的全部新节点（最多 树高+1 个），分配失败 → 归还已分配的
 *     → 返回 -RC_ERR_NO_BLOCK，树零改动；
 *   · 再按「新节点 → 收缩后的 victim → 父 hint → 新根 → inode → 旧根去 root 标志」
 *     顺序落盘；
 *   · 任何一次写失败 → 逆序回滚：inode（若已提交）→ 已改父指针的孩子 → 被改节点
 *     的原貌（journal）→ 归还本次分配的新节点块 → 调用方归还 inode 槽。
 *
 * 零缓存：节点 / inode 全部按需直读直写（inode 走既有 inode_read/inode_write）。
 */
#include "init/ravenfs/rfs_dentry.h"

#include "ravenfs/magics.h"

namespace rfs {

namespace {

/* ── xxHash PRIME64 常量（xxhash.c 原值）── */
constexpr uint64_t prime64_1 = 11400714785074694791ULL;
constexpr uint64_t prime64_2 = 14029467366897019727ULL;
constexpr uint64_t prime64_3 = 1609587929392839161ULL;
constexpr uint64_t prime64_4 = 9650029242287828579ULL;
constexpr uint64_t prime64_5 = 2870177450012600261ULL;

inline uint64_t rotl64(uint64_t x, uint32_t r)
{
    return (x << r) | (x >> (64 - r));
}

/* 小端序读：与 god 的 memcpy 读法在 x86_64 上等值，且不依赖宿主 endian。 */
inline uint64_t load_le64(const uint8_t* p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

inline uint32_t load_le32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

inline uint64_t xxh_round(uint64_t acc, uint64_t input)
{
    acc += input * prime64_2;
    acc = rotl64(acc, 31);
    acc *= prime64_1;
    return acc;
}

inline uint64_t xxh_merge(uint64_t acc, uint64_t val)
{
    val = xxh_round(0, val);
    acc ^= val;
    acc = acc * prime64_1 + prime64_4;
    return acc;
}

/* 本层不带 <string.h>（freestanding 纪律）：名字长度自己数。 */
uint64_t name_length(const char* s)
{
    uint64_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

/**
 * 路径解析：最多两级 —— [/]<dir>/<name> 或 [/]<name>。
 *
 * 为什么要放开一级子目录（2026-11-02）：designer 要求 init 日志落到卷内
 * `sparrowOS_logs/` 而不是污染卷根。trimmed 移植此前只认根目录（路径里出现
 * 第二个 '/' 直接 RC_ERR_NAME_INVALID）；现在允许**一个**中间目录，更深的
 * 嵌套仍然拒绝——多级解析要连带移植父目录链的名字数据面，不在本轮范围。
 *
 * 名字长度：读路径接受 RAVENFS_MAX_NAME_LEN(552)；写路径（create）另外限制到
 * 内联上限 40B（trimmed 不实现名字数据面分配端）。
 */
struct parsed_path {
    const char* dir;        ///< nullptr = 根目录
    uint32_t    dir_len;
    const char* name;
    uint32_t    name_len;
};

int parse_path(const char* path, parsed_path* out)
{
    if (path == nullptr || out == nullptr) return RC_ERR_STATE;

    const char* p = path;
    if (*p == '/') ++p;
    if (*p == '\0') return RC_ERR_NAME_INVALID;          /* "" 或 "/"：空名 */

    /* 找第一个 '/'：有 = 一级子目录；其后再有 '/' = 更深的嵌套，拒绝 */
    const char* slash = nullptr;
    for (const char* q = p; *q != '\0'; ++q) {
        if (*q == '/') { slash = q; break; }
    }

    if (slash == nullptr) {
        const uint64_t n = name_length(p);
        if (n > RAVENFS_MAX_NAME_LEN) return RC_ERR_NAME_LEN;
        out->dir = nullptr;
        out->dir_len = 0;
        out->name = p;
        out->name_len = (uint32_t)n;
        return RC_OK;
    }

    const uint64_t dlen = (uint64_t)(slash - p);
    if (dlen == 0) return RC_ERR_NAME_INVALID;           /* "//x" / "/x" 之外的空段 */
    if (dlen > RAVENFS_MAX_NAME_LEN) return RC_ERR_NAME_LEN;

    const char* q = slash + 1;
    if (*q == '\0') return RC_ERR_NAME_INVALID;          /* "dir/" 空尾 */
    const uint64_t nlen = name_length(q);
    if (nlen > RAVENFS_MAX_NAME_LEN) return RC_ERR_NAME_LEN;
    for (uint64_t i = 0; i < nlen; ++i) {
        if (q[i] == '/') return RC_ERR_NAME_INVALID;     /* 二级以上嵌套：不支持 */
    }

    out->dir = p;
    out->dir_len = (uint32_t)dlen;
    out->name = q;
    out->name_len = (uint32_t)nlen;
    return RC_OK;
}

/**
 * 一个目录的定位结果：它的 inode 编号 + 它自己那棵 dentry 树的根块号。
 * 根目录 = {RFS_ROOT_INODE_IDX, g.root_dentry_blk}，与放开子目录前的行为等价。
 *
 * 子目录的前置条件（不满足就明确拒绝，绝不猜）：
 *   · 该条目必须指向 DIR 型 inode，且 data_root（= ddentry_Bptree_root）有效；
 *   · 该目录的名字数据面必须是**空态**（RFS_ND_CTL_INACTIVE）——trimmed 只把
 *     root 的 name_plane 装进了 mount，子目录里的 >40B 长名没有数据面可读，
 *     强行解析会读到 root 的面（错目录）。空态则所有条目都是 ≤40B 内联名，
 *     比较逻辑不碰数据面。
 */
struct dir_ref {
    uint64_t ino;
    uint64_t tree_root;
};

int resolve_dir(mount& m, const parsed_path& pp, dir_ref* dir);

/* 条目名 vs 目标名：先比公共前缀，再比长度（god dentry_name_cmp 对位）。
 *
 * W7.6：条目名 = 内联 name[0..min(40,len)) +（len>40 时）名字数据面外置尾部。
 * 读尾部失败时**保守返回 1**（视为条目 > 目标），与 god 同款——不误判命中；
 * 真出错会在调用方的 leaf_validate 阶段就暴露（offset/边界校验）。
 * 缓冲 552B，栈上临时；单线程世界，无重入问题。 */
int entry_name_cmp(mount& m, const ddentry_t& e, const char* name, uint32_t name_len)
{
    const uint32_t e_len = (uint32_t)RFS_PTR_FREE(e.inode_ptr);
    if (e_len > RAVENFS_MAX_NAME_LEN) return 1;          /* 盘面异常：保守 */

    char e_buf[RAVENFS_MAX_NAME_LEN];
    const uint32_t inline_n =
        (e_len < DENTRY_INLINE_NAME_MAX) ? e_len : DENTRY_INLINE_NAME_MAX;
    __builtin_memcpy(e_buf, e.name, inline_n);
    if (e_len > DENTRY_INLINE_NAME_MAX) {
        const uint32_t tail = e_len - DENTRY_INLINE_NAME_MAX;
        if (!m.name_plane_.read(m, e.full_char_remain_offset, tail,
                                e_buf + DENTRY_INLINE_NAME_MAX)) {
            return 1;                                     /* god：保守判大 */
        }
    }

    const uint32_t n = (e_len < name_len) ? e_len : name_len;
    const int c = __builtin_memcmp(e_buf, name, n);
    if (c != 0) return c;
    if (e_len < name_len) return -1;
    if (e_len > name_len) return 1;
    return 0;
}

struct leaf_slot {
    uint32_t insert_at;   ///< 复合序 (hash, name) 的插入位置：GLB + 1（无 GLB 则 0）
    bool     hit;         ///< hash 与名字均相等
    uint64_t ino;         ///< 命中条目的 inode 索引
};

/* 叶内复合序二分（对照 god dentry_leaf_node_lookup 的 GLB 语义）：
 * entries 按 (hash, name) 严格递增；同 hash 才降级比名字。 */
void leaf_locate(mount& m, const Bptree_ddentry_leaf_node_t& leaf, uint32_t count,
                 uint64_t hash, const char* name, uint32_t name_len, leaf_slot* out)
{
    uint32_t lo = 0;
    uint32_t hi = count;
    int64_t glb = -1;                                    /* -1 = 无下界 */

    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const ddentry_t& e = leaf.entries[mid];
        int c;
        if (e.hash < hash)      c = -1;
        else if (e.hash > hash) c = 1;
        else                    c = entry_name_cmp(m, e, name, name_len);

        if (c <= 0) {
            glb = (int64_t)mid;                          /* 候选下界，继续向右找 */
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    out->hit = false;
    out->ino = 0;
    out->insert_at = (glb < 0) ? 0u : (uint32_t)(glb + 1);
    if (glb >= 0) {
        const ddentry_t& e = leaf.entries[glb];
        if (e.hash == hash && entry_name_cmp(m, e, name, name_len) == 0) {
            out->hit = true;
            out->ino = RFS_PTR_ADDR(e.inode_ptr);
        }
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * XXH64（seed = 0）
 * ════════════════════════════════════════════════════════════════ */
uint64_t xxh64_seed0(const void* data, uint64_t len)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    const uint8_t* const end = p + len;
    uint64_t h64;

    if (len >= 32) {
        const uint8_t* const limit = end - 32;
        uint64_t v1 = prime64_1 + prime64_2;             /* seed(0) + P1 + P2 */
        uint64_t v2 = prime64_2;
        uint64_t v3 = 0;
        uint64_t v4 = 0 - prime64_1;
        do {
            v1 = xxh_round(v1, load_le64(p)); p += 8;
            v2 = xxh_round(v2, load_le64(p)); p += 8;
            v3 = xxh_round(v3, load_le64(p)); p += 8;
            v4 = xxh_round(v4, load_le64(p)); p += 8;
        } while (p <= limit);

        h64 = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        h64 = xxh_merge(h64, v1);
        h64 = xxh_merge(h64, v2);
        h64 = xxh_merge(h64, v3);
        h64 = xxh_merge(h64, v4);
    } else {
        h64 = prime64_5;                                 /* seed(0) + P5 */
    }

    h64 += len;

    while (p + 8 <= end) {
        uint64_t k1 = load_le64(p);
        k1 *= prime64_2;
        k1 = rotl64(k1, 31);
        k1 *= prime64_1;
        h64 ^= k1;
        h64 = rotl64(h64, 27) * prime64_1 + prime64_4;
        p += 8;
    }
    if (p + 4 <= end) {
        h64 ^= (uint64_t)load_le32(p) * prime64_1;
        h64 = rotl64(h64, 23) * prime64_2 + prime64_3;
        p += 4;
    }
    while (p < end) {
        h64 ^= (uint64_t)(*p) * prime64_5;
        h64 = rotl64(h64, 11) * prime64_1;
        ++p;
    }

    h64 ^= h64 >> 33;
    h64 *= prime64_2;
    h64 ^= h64 >> 29;
    h64 *= prime64_3;
    h64 ^= h64 >> 32;
    return h64;
}

uint64_t dentry_name_hash(const char* name)
{
    if (name == nullptr) return 0;
    return xxh64_seed0(name, name_length(name));
}

/* ── 流式 XXH64：与 xxh64_seed0 同一套 round/merge/tail，只是把「一次算完」
 *     拆成「累加 32B 条带 + 尾块暂存」。分段喂入与整段一次算逐位等价（宿主
 *     tests/host/xxh64_stream_test.cpp 用多组长度/切分点对拍）。 ── */
namespace {

inline void xxh64_stripe(xxh64_state* st, const uint8_t* p)
{
    st->v[0] = xxh_round(st->v[0], load_le64(p));
    st->v[1] = xxh_round(st->v[1], load_le64(p + 8));
    st->v[2] = xxh_round(st->v[2], load_le64(p + 16));
    st->v[3] = xxh_round(st->v[3], load_le64(p + 24));
}

inline void xxh64_tail_copy(xxh64_state* st, const uint8_t* p, uint64_t n)
{
    for (uint64_t i = 0; i < n; ++i) st->mem[i] = p[i];
    st->memsize = (uint32_t)n;
}

} // namespace

void xxh64_reset(xxh64_state* st)
{
    if (st == nullptr) return;
    st->total_len = 0;
    st->v[0] = prime64_1 + prime64_2;   /* seed(0) + P1 + P2，与 one-shot 同起点 */
    st->v[1] = prime64_2;
    st->v[2] = 0;
    st->v[3] = 0 - prime64_1;
    st->memsize = 0;
    for (uint32_t i = 0; i < 32; ++i) st->mem[i] = 0;
}

void xxh64_update(xxh64_state* st, const void* data, uint64_t len)
{
    if (st == nullptr || len == 0) return;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    if (p == nullptr) return;

    st->total_len += len;

    /* 尾块还没攒满 32B：继续攒（严格小于，等于 32B 时要走条带） */
    if ((uint64_t)st->memsize + len < 32) {
        for (uint64_t i = 0; i < len; ++i) st->mem[st->memsize + i] = p[i];
        st->memsize += (uint32_t)len;
        return;
    }

    /* 先补齐上一个尾块并算掉 */
    if (st->memsize != 0) {
        const uint32_t fill = 32 - st->memsize;
        for (uint32_t i = 0; i < fill; ++i) st->mem[st->memsize + i] = p[i];
        xxh64_stripe(st, st->mem);
        p += fill;
        len -= fill;
        st->memsize = 0;
    }

    /* 剩下的不足一条带 → 全部进尾块 */
    if (len < 32) {
        xxh64_tail_copy(st, p, len);
        return;
    }

    /* 整条带批量消耗；末段 < 32B 留作尾块 */
    const uint8_t* const limit = p + len - 32;
    while (p <= limit) {
        xxh64_stripe(st, p);
        p += 32;
    }
    xxh64_tail_copy(st, p, (uint64_t)(limit + 32 - p));
}

uint64_t xxh64_digest(const xxh64_state* st)
{
    if (st == nullptr) return 0;

    uint64_t h64;
    if (st->total_len >= 32) {
        h64 = rotl64(st->v[0], 1) + rotl64(st->v[1], 7) + rotl64(st->v[2], 12) +
              rotl64(st->v[3], 18);
        h64 = xxh_merge(h64, st->v[0]);
        h64 = xxh_merge(h64, st->v[1]);
        h64 = xxh_merge(h64, st->v[2]);
        h64 = xxh_merge(h64, st->v[3]);
    } else {
        h64 = prime64_5;                       /* seed(0) + P5 */
    }

    h64 += st->total_len;

    const uint8_t* p   = st->mem;
    const uint8_t* end = p + st->memsize;

    while (p + 8 <= end) {
        uint64_t k1 = load_le64(p);
        k1 *= prime64_2;
        k1 = rotl64(k1, 31);
        k1 *= prime64_1;
        h64 ^= k1;
        h64 = rotl64(h64, 27) * prime64_1 + prime64_4;
        p += 8;
    }
    if (p + 4 <= end) {
        h64 ^= (uint64_t)load_le32(p) * prime64_1;
        h64 = rotl64(h64, 23) * prime64_2 + prime64_3;
        p += 4;
    }
    while (p < end) {
        h64 ^= (uint64_t)(*p) * prime64_5;
        h64 = rotl64(h64, 11) * prime64_1;
        ++p;
    }

    h64 ^= h64 >> 33;
    h64 *= prime64_2;
    h64 ^= h64 >> 29;
    h64 *= prime64_3;
    h64 ^= h64 >> 32;
    return h64;
}

/* ════════════════════════════════════════════════════════════════
 * B+tree 节点机械（多级：路由 / 分裂 / 根生长 / 回滚）
 * ════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t dentry_node_bytes = piece_bytes;   ///< 一个节点 = 8K = 2 FS_block
constexpr uint64_t dentry_node_blocks = 2;
constexpr uint64_t dentry_node_align  = 2;            ///< 起点 2 块（8K）对齐
constexpr uint32_t dentry_max_levels  = 8;            ///< 路径栈 / 分裂预算上限
constexpr uint16_t dentry_hint_none   = 0xFFFF;       ///< 内节点路由「击穿」哨兵

constexpr uint64_t invalid52 = (uint64_t)PTR_INVALID & ((1ULL << 52) - 1);

inline bool is_invalid52(uint64_t v) { return v == invalid52; }

/// 8K 节点缓冲（RAII；init 栈深度不可控 → 堆；惰性分配）
struct node_slot {
    uint8_t* p = nullptr;
    const heap_env_t* heap = nullptr;
    explicit node_slot(const heap_env_t* h = nullptr) : heap(h) {}
    ~node_slot() { rfs_heap_free(heap, p); }
    node_slot(const node_slot&) = delete;
    node_slot& operator=(const node_slot&) = delete;

    uint8_t* get()
    {
        if (p == nullptr)
            p = static_cast<uint8_t*>(rfs_heap_alloc(heap, dentry_node_bytes));
        return p;
    }
};

bool magics_ok(const Bptree_meta_t& meta)
{
    return meta.magics[0] == DENTRY_MAGIC1 && meta.magics[1] == DENTRY_MAGIC2 &&
           meta.magics[2] == DENTRY_MAGIC3 && meta.magics[3] == DENTRY_MAGIC4;
}

/// 新建节点通用初始化（god dentry_node_meta_init，dentry_split.cpp:24-36）
void node_meta_init(void* buf, uint16_t count, bool is_inner, bool is_root,
                    uint64_t parent_ptr)
{
    __builtin_memset(buf, 0, dentry_node_bytes);
    Bptree_meta_t* meta = reinterpret_cast<Bptree_meta_t*>(buf);
    meta->magics[0] = DENTRY_MAGIC1;
    meta->magics[1] = DENTRY_MAGIC2;
    meta->magics[2] = DENTRY_MAGIC3;
    meta->magics[3] = DENTRY_MAGIC4;
    RFS_PP_SET_COUNT(meta->parent_ptr, count);
    RFS_PP_SET_IS_INNER(meta->parent_ptr, is_inner ? 1 : 0);
    RFS_PP_SET_IS_ROOT(meta->parent_ptr, is_root ? 1 : 0);
    RFS_PP_SET_PTR(meta->parent_ptr, parent_ptr);
}

inline uint16_t node_count(const Bptree_meta_t& meta)
{
    return (uint16_t)RFS_PP_COUNT(meta.parent_ptr);
}

/// 子树最大 hash（god node_max_hash，dentry_walk_lookup.cpp:25-36）
uint64_t node_max_hash(const void* buf)
{
    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    const uint16_t cnt = node_count(*meta);
    if (cnt == 0) return 0;
    if (RFS_PP_IS_INNER(meta->parent_ptr)) {
        const Bptree_ddentry_inner_node_t* n =
            reinterpret_cast<const Bptree_ddentry_inner_node_t*>(buf);
        return n->hints[cnt - 1].hash_max;
    }
    const Bptree_ddentry_leaf_node_t* l =
        reinterpret_cast<const Bptree_ddentry_leaf_node_t*>(buf);
    return l->entries[cnt - 1].hash;
}

/// 读节点并做「8K 对齐 + 魔数」校验。*is_leaf 出参（可为空）。
int read_node(mount& m, uint64_t blk, void* buf, bool* is_leaf)
{
    if (buf == nullptr) return RC_ERR_STATE;
    /* 块号 0 是合法 FS_block（mkfs 的根 dentry 叶就在 0）——只挡非 2 块对齐 */
    if (is_invalid52(blk) || (blk & 1ULL) != 0) return RC_ERR_STATE;
    if (!m.io_.read_piece(blk, buf)) return RC_ERR_IO;
    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    if (!magics_ok(*meta)) return RC_ERR_STATE;
    if (is_leaf != nullptr) *is_leaf = (RFS_PP_IS_INNER(meta->parent_ptr) == 0);
    return RC_OK;
}

/// 分配一个 8K 节点块（2 块、2 块对齐）。
int node_alloc(mount& m, uint64_t* blk)
{
    return m.blk_alloc(dentry_node_blocks, 1, blk);   /* 2 块对齐 = align_log2 1 */
}

/**
 * 叶结构校验 + 有效条目数。
 *   · 魔数必须是 dentry 节点、角色必须是叶；条目数 ≤ dentry_leaf_entries_max；
 *   · 条目名长度 ∈ [1, RAVENFS_MAX_NAME_LEN(552)]；
 *   · >40B 的外置长名条目必须带合法 full_char_remain_offset，且尾部完整落在
 *     本目录名字数据面逻辑空间内（W7.6；真实 god 卷会命中这一支）。
 *     不满足 = RC_ERR_STATE（盘面自相矛盾），不再一刀切 NOT_SUPPORTED。
 */
int leaf_validate(mount& m, const Bptree_ddentry_leaf_node_t& leaf, uint32_t* count)
{
    if (count == nullptr) return RC_ERR_STATE;
    if (!magics_ok(leaf.meta)) return RC_ERR_STATE;
    if (RFS_PP_IS_INNER(leaf.meta.parent_ptr)) return RC_ERR_STATE;

    const uint32_t n = (uint32_t)RFS_PP_COUNT(leaf.meta.parent_ptr);
    if (n > dentry_leaf_entries_max) return RC_ERR_STATE;

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t nl = (uint32_t)RFS_PTR_FREE(leaf.entries[i].inode_ptr);
        if (nl == 0 || nl > RAVENFS_MAX_NAME_LEN) return RC_ERR_STATE;
        if (nl > DENTRY_INLINE_NAME_MAX) {
            const uint64_t off = leaf.entries[i].full_char_remain_offset;
            if (off == PTR_INVALID) return RC_ERR_STATE;
            if (!m.name_plane_.contains(off, nl - DENTRY_INLINE_NAME_MAX)) {
                return RC_ERR_STATE;
            }
        }
    }

    *count = n;
    return RC_OK;
}

/* 内节点上界路由（god dentry_inner_node_lookup，dentry_walk_lookup.cpp:187-200）：
 * hints 按 hash_max 递增，找第一个 hash_max ≥ hash 的 hint；全部 < hash → 击穿。 */
uint16_t inner_node_lookup(const Bptree_ddentry_inner_node_t& node, uint64_t hash)
{
    const uint16_t cnt = node_count(node.meta);
    uint16_t lo = 0;
    uint16_t hi = cnt;
    while (lo < hi) {
        const uint16_t mid = (uint16_t)(lo + (hi - lo) / 2);
        if (node.hints[mid].hash_max < hash) lo = (uint16_t)(mid + 1);
        else                                 hi = mid;
    }
    return (lo < cnt) ? lo : dentry_hint_none;
}

/// 路径轨迹（god bptree_path_t 的裁剪版）
struct dentry_trace {
    uint64_t blocks[dentry_max_levels]    = {};  ///< [0] = 根 … [depth-1] = 叶
    uint16_t child_idx[dentry_max_levels] = {};  ///< 内层 = hint 索引；叶层 = 插入位置
    uint32_t depth     = 0;                      ///< 层数（叶层 = depth-1）
    bool     leaf_hit  = false;
    uint64_t leaf_ino  = 0;
};

/**
 * 从根下钻到叶（god dentry_Bptree_walk，dentry_walk_lookup.cpp:44-90）。
 * 成功时 leaf_buf 里是叶节点内容、*leaf_count = 有效条目数、tr 记录整条路径。
 */
int tree_walk(mount& m, uint64_t root_blk, uint64_t hash, const char* name,
              uint32_t name_len, dentry_trace* tr, uint8_t* leaf_buf, uint32_t* leaf_count)
{
    if (tr == nullptr || leaf_buf == nullptr || leaf_count == nullptr) return RC_ERR_STATE;
    if (!m.mounted) return RC_ERR_STATE;

    tr->depth = 0;
    tr->leaf_hit = false;
    tr->leaf_ino = 0;

    uint64_t cur = root_blk;
    for (uint32_t level = 0; level < dentry_max_levels; ++level) {
        bool is_leaf = false;
        const int rc = read_node(m, cur, leaf_buf, &is_leaf);
        if (rc != RC_OK) return rc;

        const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(leaf_buf);
        /* 第 0 层必须是根，后续层必须非根（god :61 同语义；树损坏即报） */
        if ((level == 0) != (RFS_PP_IS_ROOT(meta->parent_ptr) != 0)) return RC_ERR_STATE;
        tr->blocks[level] = cur;

        if (is_leaf) {
            Bptree_ddentry_leaf_node_t* leaf =
                reinterpret_cast<Bptree_ddentry_leaf_node_t*>(leaf_buf);
            uint32_t cnt = 0;
            const int lrc = leaf_validate(m, *leaf, &cnt);
            if (lrc != RC_OK) return lrc;
            *leaf_count = cnt;

            leaf_slot slot{};
            leaf_locate(m, *leaf, cnt, hash, name, name_len, &slot);
            tr->child_idx[level] = (slot.insert_at > 0xFFFFu) ? 0xFFFFu
                                                             : (uint16_t)slot.insert_at;
            tr->leaf_hit = slot.hit;
            tr->leaf_ino = slot.ino;
            tr->depth    = level + 1;
            return RC_OK;
        }

        Bptree_ddentry_inner_node_t* inner =
            reinterpret_cast<Bptree_ddentry_inner_node_t*>(leaf_buf);
        const uint16_t cnt = node_count(inner->meta);
        if (cnt == 0 || cnt > dentry_leaf_entries_max) return RC_ERR_STATE;

        uint16_t idx = inner_node_lookup(*inner, hash);
        if (idx == dentry_hint_none) {
            /* 击穿：target > 全部子树 hash_max ⇒ 目标（若存在）是全局最大，
             * 归宿 = 最右叶子（god :80-85 的特化：直取最后一个 hint）。 */
            idx = (uint16_t)(cnt - 1);
        }
        tr->child_idx[level] = idx;

        const uint64_t next = RFS_PTR_ADDR(inner->hints[idx].sub_ptr);
        if (is_invalid52(next) || (next & 1ULL) != 0) return RC_ERR_STATE;
        cur = next;
    }
    return RC_ERR_STATE;   /* 超深：树成环 / 指针损坏 */
}

/**
 * 回滚日志：记录被「原地修改」的既有节点的原貌（每块 8K 一份）。
 * 新节点（本次分配的块）不进日志——回滚时直接归还块即可。
 * 容量 = 2×树高 + 4（每层一个 victim + 一个父 + 叶链旧后继 + 余量）。
 */
struct dend_journal {
    static constexpr uint32_t cap = 2 * dentry_max_levels + 4;

    struct ent {
        uint64_t blk  = 0;
        uint8_t* data = nullptr;
    };

    ent      e[cap];
    uint32_t n = 0;

    ~dend_journal() { release(); }
    const heap_env_t* heap = nullptr;
    explicit dend_journal(const heap_env_t* h = nullptr) : heap(h) {}
    dend_journal(const dend_journal&) = delete;
    dend_journal& operator=(const dend_journal&) = delete;

    /// 记录 blk 的原貌；同块重复记录是 no-op。容量/堆不足 → false（调用方须放弃）。
    bool record(uint64_t blk, const void* original)
    {
        for (uint32_t i = 0; i < n; ++i) {
            if (e[i].blk == blk) return true;
        }
        if (n >= cap || original == nullptr) return false;
        uint8_t* p = static_cast<uint8_t*>(rfs_heap_alloc(heap, dentry_node_bytes));
        if (p == nullptr) return false;
        __builtin_memcpy(p, original, dentry_node_bytes);
        e[n].blk  = blk;
        e[n].data = p;
        ++n;
        return true;
    }

    /// 逆序写回原貌（best-effort；失败只可能来自设备级故障，不回传以免掩盖首错）。
    void rollback(mount& m)
    {
        for (uint32_t i = n; i > 0; --i) {
            (void)m.io_.write_piece(e[i - 1].blk, e[i - 1].data);
        }
    }

    void release()
    {
        for (uint32_t i = 0; i < n; ++i) rfs_heap_free(heap, e[i].data);
        n = 0;
    }
};

/// 分裂所需新节点块预算池（先全部分配成功才允许动树）
struct dend_pool {
    uint64_t blk[dentry_max_levels + 1] = {};
    uint32_t n = 0;

    int arm(mount& m, uint32_t need)
    {
        if (need > dentry_max_levels + 1) return RC_ERR_STATE;
        for (uint32_t i = 0; i < need; ++i) {
            uint64_t b = 0;
            const int rc = node_alloc(m, &b);
            if (rc != RC_OK) {
                free_all(m);
                return rc;
            }
            blk[n++] = b;
        }
        return RC_OK;
    }

    void free_all(mount& m)
    {
        for (uint32_t i = 0; i < n; ++i) (void)m.blk_free(blk[i], dentry_node_blocks);
        n = 0;
    }

    /// 只归还「本次没用上」的尾部预算块（分裂链提前结束时必须调，否则漏块）
    void free_tail(mount& m, uint32_t from)
    {
        if (from >= n) return;
        for (uint32_t i = from; i < n; ++i)
            (void)m.blk_free(blk[i], dentry_node_blocks);
        n = from;
    }
};

/**
 * 内节点分裂后，把新兄弟接管的右半孩子的 parent_ptr 改指新兄弟
 * （god dentry_inner_split:186-197）。失败返回 RC_ERR_*。
 */
int reparent_children(mount& m, const uint8_t* sib_buf, uint64_t sib_blk)
{
    const auto* sib = reinterpret_cast<const Bptree_ddentry_inner_node_t*>(sib_buf);
    const uint16_t cnt = node_count(sib->meta);
    node_slot cb(m.heap());
    uint8_t* cbuf = cb.get();
    if (cbuf == nullptr) return RC_ERR_STATE;

    for (uint16_t i = 0; i < cnt; ++i) {
        const uint64_t child = RFS_PTR_ADDR(sib->hints[i].sub_ptr);
        if (is_invalid52(child)) return RC_ERR_STATE;
        const int rc = read_node(m, child, cbuf, nullptr);
        if (rc != RC_OK) return rc;
        Bptree_meta_t* cm = reinterpret_cast<Bptree_meta_t*>(cbuf);
        if (RFS_PP_IS_ROOT(cm->parent_ptr)) return RC_ERR_STATE;
        RFS_PP_SET_PTR(cm->parent_ptr, sib_blk);
        if (!m.io_.write_piece(child, cbuf)) return RC_ERR_IO;
    }
    return RC_OK;
}

/**
 * reparent_children 的逆操作（回滚）：读回已落盘的新兄弟，把它的孩子
 * 父指针改回 victim。幂等——对尚未改过去的孩子重新写同一值是安全的。
 */
void reparent_undo(mount& m, uint64_t sib_blk, uint64_t victim_blk)
{
    node_slot sb(m.heap()), cb(m.heap());
    uint8_t* sbuf = sb.get();
    uint8_t* cbuf = cb.get();
    if (sbuf == nullptr || cbuf == nullptr) return;
    if (read_node(m, sib_blk, sbuf, nullptr) != RC_OK) return;
    const auto* sib = reinterpret_cast<const Bptree_ddentry_inner_node_t*>(sbuf);
    const uint16_t cnt = node_count(sib->meta);
    for (uint16_t i = 0; i < cnt; ++i) {
        const uint64_t child = RFS_PTR_ADDR(sib->hints[i].sub_ptr);
        if (is_invalid52(child)) continue;
        if (read_node(m, child, cbuf, nullptr) != RC_OK) continue;
        Bptree_meta_t* cm = reinterpret_cast<Bptree_meta_t*>(cbuf);
        RFS_PP_SET_PTR(cm->parent_ptr, victim_blk);
        (void)m.io_.write_piece(child, cbuf);
    }
}

/**
 * 叶内插入（复合序 memmove + 填条目）。count 为插入前有效条目数。
 * packed 叶：条目不能以引用绑定（非 const 引用对 packed 成员非法），
 * 先在本地构造 ddentry_t 再 memcpy 进叶。
 */
void leaf_insert_entry(Bptree_ddentry_leaf_node_t* leaf, uint32_t count, uint32_t at,
                       uint64_t hash, uint64_t ino, const char* name, uint32_t name_len)
{
    if (at < count) {
        auto* base = reinterpret_cast<uint8_t*>(&leaf->entries[0]);
        const uint64_t ent_bytes = sizeof(ddentry_t);
        __builtin_memmove(base + (uint64_t)(at + 1) * ent_bytes,
                         base + (uint64_t)at * ent_bytes,
                         (uint64_t)(count - at) * ent_bytes);
    }
    ddentry_t e{};
    e.hash = hash;
    RFS_PTR_SET_ADDR(e.inode_ptr, ino);
    RFS_PTR_SET_FREE(e.inode_ptr, name_len);             /* free_to_use = 全名长度 */
    __builtin_memcpy(e.name, name, name_len);
    e.full_char_remain_offset = PTR_INVALID;             /* 内联名，无外置尾部 */
    __builtin_memcpy(&leaf->entries[at], &e, sizeof(e));
    RFS_PP_SET_COUNT(leaf->meta.parent_ptr, count + 1);
}

/**
 * 分裂后沿路径向上刷新 hint.hash_max（未分裂但叶最大 hash 变了的场景，
 * god root_dir.cpp:96-120）。任何一步失败 → 返回 rc，调用方 journal 回滚。
 */
int refresh_hint_chain(mount& m, dend_journal& jr, const dentry_trace& tr, const uint8_t* leaf_buf)
{
    uint64_t cur_blk = tr.blocks[tr.depth - 1];
    uint64_t cur_max = node_max_hash(leaf_buf);

    node_slot pb(m.heap());
    for (int level = (int)tr.depth - 2; level >= 0; --level) {
        uint8_t* pbuf = pb.get();
        if (pbuf == nullptr) return RC_ERR_STATE;
        const int rc = read_node(m, tr.blocks[level], pbuf, nullptr);
        if (rc != RC_OK) return rc;
        auto* p = reinterpret_cast<Bptree_ddentry_inner_node_t*>(pbuf);
        if (!RFS_PP_IS_INNER(p->meta.parent_ptr)) return RC_ERR_STATE;

        const uint16_t pcnt = node_count(p->meta);
        const uint16_t idx  = tr.child_idx[level];
        if (idx >= pcnt || RFS_PTR_ADDR(p->hints[idx].sub_ptr) != cur_blk)
            return RC_ERR_STATE;
        if (p->hints[idx].hash_max == cur_max) return RC_OK;   /* 未变 → 链止 */

        if (!jr.record(tr.blocks[level], pbuf)) return RC_ERR_STATE;
        p->hints[idx].hash_max = cur_max;
        if (!m.io_.write_piece(tr.blocks[level], pbuf)) return RC_ERR_IO;

        cur_max = node_max_hash(pbuf);
        cur_blk = tr.blocks[level];
    }
    return RC_OK;
}

/**
 * 分裂级联 + 根生长 + 提交。
 *
 * 前置：leaf_buf 里已有 127 条（= 126 有效 + 本次插入的瞬时槽）；
 *       jr 已记录叶的原貌（调用方在插入前记的）。
 *
 * 提交顺序：新节点 → 收缩后的 victim → 父 hint → 新根 → 根 inode → 旧根去 root。
 * 失败：本函数负责归还预算池、撤销父指针、恢复（若已提交的）inode；
 *       节点原貌的回滚由调用方 jr.rollback() 统一做。
 */
int split_cascade(mount& m, dend_journal& jr, const dentry_trace& tr,
                  uint8_t* leaf_buf, uint32_t leaf_count, uint64_t* new_root_out,
                  const dir_ref& dir)
{
    const uint32_t leaf_level = tr.depth - 1;

    /* 前置断言：进分裂时叶里应是 127 条（126 有效 + 本次插入的瞬时槽） */
    if (leaf_count != dentry_leaf_entries_max + 1) return RC_ERR_STATE;
    {
        const auto* lf = reinterpret_cast<const Bptree_ddentry_leaf_node_t*>(leaf_buf);
        if (RFS_PP_IS_INNER(lf->meta.parent_ptr)) return RC_ERR_STATE;
        if ((uint32_t)RFS_PP_COUNT(lf->meta.parent_ptr) != leaf_count) return RC_ERR_STATE;
    }

    dend_pool pool;
    int rc = pool.arm(m, tr.depth + 1);          /* 叶兄弟 + 每层内层兄弟 + 新根 */
    if (rc != RC_OK) return rc;

    /* 新根块号先知道：根层分裂出的兄弟要直接指向它（避免二次改写） */
    const uint64_t root_reserved = pool.blk[tr.depth];

    node_slot inner_bufs[dentry_max_levels];     /* 内层 victim 缓冲（叶层复用 leaf_buf） */
    for (uint32_t i = 0; i < dentry_max_levels; ++i) inner_bufs[i].heap = m.heap();
    node_slot sib_slot(m.heap());
    node_slot root_slot(m.heap());
    struct rep_pair {
        uint64_t sib;
        uint64_t victim;
    } reps[dentry_max_levels];
    uint32_t nrep = 0;

    const uint64_t saved_root = dir.tree_root;

    /* 失败收尾：inode（若已提交）→ 子节点父指针 → 归还预算池 */
    auto fail = [&](int err, bool inode_committed) -> int {
        if (inode_committed) {
            raven_Inode_t in{};
            if (inode_read(m, dir.ino, &in)) {
                in.data_root = saved_root;
                (void)inode_write(m, dir.ino, in);
            }
            /* 根目录的树根在 mount 里也有一份内存镜像；子目录只在盘上 */
            if (dir.ino == RFS_ROOT_INODE_IDX) m.g.root_dentry_blk = saved_root;
        }
        for (uint32_t i = nrep; i > 0; --i)
            reparent_undo(m, reps[i - 1].sib, reps[i - 1].victim);
        pool.free_all(m);
        return err;
    };

    uint32_t used     = 0;
    uint32_t level    = leaf_level;
    bool cur_is_leaf  = true;
    uint64_t cur_blk  = tr.blocks[leaf_level];
    uint8_t* cur_buf  = leaf_buf;
    uint64_t dotdot   = 0;         /* 旧根 '..'（dir 根节点 ptrs[1]） */
    uint64_t sib_blk  = 0;
    uint64_t low_max  = 0;
    uint64_t high_max = 0;

    for (uint32_t guard = 0; guard <= dentry_max_levels; ++guard) {
        if (used >= tr.depth + 1) return fail(RC_ERR_STATE, false);

        /* ① 记录 victim 原貌（叶层调用方已记过 → no-op） */
        if (!jr.record(cur_blk, cur_buf)) return fail(RC_ERR_STATE, false);

        /* ② 根层：先捕获 '..'（根叶分裂会把 ptrs[1] 改写成前驱） */
        if (level == 0) dotdot = reinterpret_cast<const Bptree_meta_t*>(cur_buf)->ptrs[1].v;

        uint8_t* sib_buf = sib_slot.get();
        if (sib_buf == nullptr) return fail(RC_ERR_STATE, false);
        const uint64_t sib = pool.blk[used++];
        const uint32_t copy_n = (dentry_leaf_entries_max + 1) - dentry_split_left;  /* 64 */

        if (cur_is_leaf) {
            auto* v = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(cur_buf);
            auto* s = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(sib_buf);
            const bool victim_is_root = RFS_PP_IS_ROOT(v->meta.parent_ptr) != 0;
            const uint64_t old_next = RFS_PTR_ADDR(v->meta.ptrs[2]);

            /* 新兄弟的父 = 原父块；根层分裂时 = 将来的新根 */
            const uint64_t sib_parent = (level == 0) ? root_reserved
                                                    : RFS_PP_PTR(v->meta.parent_ptr);
            node_meta_init(sib_buf, (uint16_t)copy_n, false, false, sib_parent);
            RFS_PTR_SET_ADDR(s->meta.ptrs[0], PTR_INVALID);
            RFS_PTR_SET_ADDR(s->meta.ptrs[1], cur_blk);              /* prev = victim */
            RFS_PTR_SET_ADDR(s->meta.ptrs[2],
                             victim_is_root ? PTR_INVALID : old_next);
            __builtin_memcpy(s->entries, &v->entries[dentry_split_left],
                             (uint64_t)copy_n * sizeof(ddentry_t));

            /* 收缩 victim（左半 63 项）+ 叶链 */
            RFS_PP_SET_COUNT(v->meta.parent_ptr, dentry_split_left);
            RFS_PTR_SET_ADDR(v->meta.ptrs[2], sib);
            if (victim_is_root) RFS_PTR_SET_ADDR(v->meta.ptrs[1], PTR_INVALID);

            low_max  = v->entries[dentry_split_left - 1].hash;       /* god :131 */
            high_max = s->entries[copy_n - 1].hash;

            if (!m.io_.write_piece(sib, sib_buf)) return fail(RC_ERR_IO, false);
            if (!m.io_.write_piece(cur_blk, cur_buf)) return fail(RC_ERR_IO, false);

            /* 真旧后继的 prev 改指新叶（根叶无真后继，god :114 同语义） */
            if (!victim_is_root && !is_invalid52(old_next) && old_next != 0) {
                node_slot xb(m.heap());
                uint8_t* xbuf = xb.get();
                if (xbuf == nullptr) return fail(RC_ERR_STATE, false);
                const int xrc = read_node(m, old_next, xbuf, nullptr);
                if (xrc != RC_OK) return fail(xrc, false);
                auto* xn = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(xbuf);
                if (RFS_PP_IS_INNER(xn->meta.parent_ptr)) return fail(RC_ERR_STATE, false);
                if (!jr.record(old_next, xbuf)) return fail(RC_ERR_STATE, false);
                RFS_PTR_SET_ADDR(xn->meta.ptrs[1], sib);
                if (!m.io_.write_piece(old_next, xbuf)) return fail(RC_ERR_IO, false);
            }
        } else {
            auto* v = reinterpret_cast<Bptree_ddentry_inner_node_t*>(cur_buf);
            auto* s = reinterpret_cast<Bptree_ddentry_inner_node_t*>(sib_buf);

            const uint64_t sib_parent = (level == 0) ? root_reserved
                                                    : RFS_PP_PTR(v->meta.parent_ptr);
            node_meta_init(sib_buf, (uint16_t)copy_n, true, false, sib_parent);
            RFS_PTR_SET_ADDR(s->meta.ptrs[0], PTR_INVALID);
            RFS_PTR_SET_ADDR(s->meta.ptrs[1], PTR_INVALID);
            RFS_PTR_SET_ADDR(s->meta.ptrs[2], PTR_INVALID);
            __builtin_memcpy(s->hints, &v->hints[dentry_split_left],
                             (uint64_t)copy_n * sizeof(ddentry_hint_t));

            RFS_PP_SET_COUNT(v->meta.parent_ptr, dentry_split_left);
            low_max  = v->hints[dentry_split_left - 1].hash_max;      /* god :205 */
            high_max = s->hints[copy_n - 1].hash_max;

            if (!m.io_.write_piece(sib, sib_buf)) return fail(RC_ERR_IO, false);

            /* 右半孩子改父（先登记撤销账，覆盖「改到一半失败」） */
            reps[nrep].sib    = sib;
            reps[nrep].victim = cur_blk;
            ++nrep;
            const int prc = reparent_children(m, sib_buf, sib);
            if (prc != RC_OK) return fail(prc, false);

            if (!m.io_.write_piece(cur_blk, cur_buf)) return fail(RC_ERR_IO, false);
        }

        sib_blk = sib;

        if (level == 0) break;        /* 根分裂 → 建新根 */

        /* ③ 父层：更新左 hint + idx+1 插入右 hint（god dentry_spilt_parent_apply） */
        uint8_t* pbuf = inner_bufs[level - 1].get();
        if (pbuf == nullptr) return fail(RC_ERR_STATE, false);
        rc = read_node(m, tr.blocks[level - 1], pbuf, nullptr);
        if (rc != RC_OK) return fail(rc, false);
        auto* p = reinterpret_cast<Bptree_ddentry_inner_node_t*>(pbuf);
        if (!RFS_PP_IS_INNER(p->meta.parent_ptr)) return fail(RC_ERR_STATE, false);

        const uint16_t pcnt = node_count(p->meta);
        const uint16_t idx  = tr.child_idx[level - 1];
        if (idx >= pcnt || RFS_PTR_ADDR(p->hints[idx].sub_ptr) != cur_blk)
            return fail(RC_ERR_STATE, false);
        if (!jr.record(tr.blocks[level - 1], pbuf)) return fail(RC_ERR_STATE, false);

        p->hints[idx].hash_max = low_max;
        if ((uint32_t)idx + 1 < pcnt) {
            __builtin_memmove(reinterpret_cast<uint8_t*>(&p->hints[idx + 2]),
                             reinterpret_cast<uint8_t*>(&p->hints[idx + 1]),
                             (uint64_t)(pcnt - idx - 1) * sizeof(ddentry_hint_t));
        }
        p->hints[idx + 1].hash_max = high_max;
        RFS_PTR_SET_ADDR(p->hints[idx + 1].sub_ptr, sib);
        RFS_PTR_SET_FREE(p->hints[idx + 1].sub_ptr, 0);
        RFS_PP_SET_COUNT(p->meta.parent_ptr, (uint16_t)(pcnt + 1));

        if ((uint32_t)pcnt + 1 <= dentry_leaf_entries_max) {
            if (!m.io_.write_piece(tr.blocks[level - 1], pbuf)) return fail(RC_ERR_IO, false);
            pool.free_tail(m, used);            /* 预算没用完的部分归还，不漏块 */
            return RC_OK;                       /* 分裂链结束 */
        }

        /* 父溢出（127）→ 它成为下一轮 victim，继续向上 */
        cur_blk     = tr.blocks[level - 1];
        cur_buf     = pbuf;
        cur_is_leaf = false;
        --level;
    }

    /* ④ 新根（内节点，root=1，ptr = 目录 inode 编号）+ 继承旧根 '..' */
    uint8_t* root_buf = root_slot.get();
    if (root_buf == nullptr) return fail(RC_ERR_STATE, false);
    if (used >= tr.depth + 1 || pool.blk[used] != root_reserved)
        return fail(RC_ERR_STATE, false);
    ++used;

    node_meta_init(root_buf, 2, true, true, dir.ino);
    auto* nr = reinterpret_cast<Bptree_ddentry_inner_node_t*>(root_buf);
    nr->meta.ptrs[1].v = dotdot;
    nr->hints[0].hash_max = low_max;
    RFS_PTR_SET_ADDR(nr->hints[0].sub_ptr, cur_blk);
    nr->hints[1].hash_max = high_max;
    RFS_PTR_SET_ADDR(nr->hints[1].sub_ptr, sib_blk);
    if (!m.io_.write_piece(root_reserved, root_buf)) return fail(RC_ERR_IO, false);

    /* ⑤ 提交：目录 inode 的 data_root = 新根（dir 视图的 ddentry_Bptree_root 同址） */
    raven_Inode_t ri{};
    if (!inode_read(m, dir.ino, &ri)) return fail(RC_ERR_IO, false);
    raven_Inode_t ri_new = ri;
    ri_new.data_root = root_reserved;
    if (!inode_write(m, dir.ino, ri_new)) return fail(RC_ERR_IO, false);
    if (dir.ino == RFS_ROOT_INODE_IDX) m.g.root_dentry_blk = root_reserved;

    /* ⑥ 旧根标记清理：去 root 标志、parent_ptr 指回新根 */
    {
        Bptree_meta_t* meta = reinterpret_cast<Bptree_meta_t*>(cur_buf);
        RFS_PP_SET_IS_ROOT(meta->parent_ptr, 0);
        RFS_PP_SET_PTR(meta->parent_ptr, root_reserved);
        if (!m.io_.write_piece(cur_blk, cur_buf)) return fail(RC_ERR_IO, true);
    }

    pool.free_tail(m, used);                    /* 根生长用满预算，此处是 no-op */
    if (new_root_out != nullptr) *new_root_out = root_reserved;
    return RC_OK;
}

/**
 * 解析 pp.dir 指向的子目录（pp.dir == nullptr 时就是根目录）。
 * 位置要求：必须在 tree_walk 定义之后（本函数用到它）。
 */
int resolve_dir(mount& m, const parsed_path& pp, dir_ref* dir)
{
    if (dir == nullptr) return RC_ERR_STATE;

    dir->ino = RFS_ROOT_INODE_IDX;
    dir->tree_root = m.g.root_dentry_blk;
    if (pp.dir == nullptr) return RC_OK;

    /* dentry_name_hash 只收 NUL 结尾的名字；路径分量不是，先拷进定长缓冲 */
    char comp[RAVENFS_MAX_NAME_LEN + 1];
    for (uint32_t i = 0; i < pp.dir_len; ++i) comp[i] = pp.dir[i];
    comp[pp.dir_len] = '\0';

    node_slot nb(m.heap());
    uint8_t* buf = nb.get();
    if (buf == nullptr) return RC_ERR_STATE;

    dentry_trace tr;
    uint32_t count = 0;
    int rc = tree_walk(m, m.g.root_dentry_blk, dentry_name_hash(comp), comp, pp.dir_len,
                       &tr, buf, &count);
    if (rc != RC_OK) return rc;
    if (!tr.leaf_hit) return RC_ERR_NOT_FOUND;
    if (tr.leaf_ino >= m.inode_count()) return RC_ERR_STATE;

    raven_Inode_t in{};
    if (!inode_read(m, tr.leaf_ino, &in)) return RC_ERR_IO;
    if (RFS_INO1_GET_TYPE(in.word1) != INODE_TYPE_DIR) return RC_ERR_STATE;

    const auto* din = reinterpret_cast<const raven_dir_Inode_t*>(&in);
    if (din->name_data_ctl != RFS_ND_CTL_INACTIVE) {
        rfs_log(m.env, LOG_LEVEL_WARNING,
                "rfs_dentry: 子目录 %s 带名字数据面，trimmed 不支持在其下解析长名", comp);
        return RC_ERR_NOT_SUPPORTED;
    }
    if (in.data_root == PTR_INVALID) return RC_ERR_STATE;

    dir->ino = tr.leaf_ino;
    dir->tree_root = in.data_root;
    return RC_OK;
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * 目录 lookup（根目录 / 一级子目录）
 * ════════════════════════════════════════════════════════════════ */
int dentry_lookup(mount& m, const char* path, uint64_t* out_ino)
{
    if (out_ino == nullptr) return RC_ERR_STATE;

    parsed_path pp{};
    int rc = parse_path(path, &pp);
    if (rc != RC_OK) return rc;

    dir_ref dir{};
    rc = resolve_dir(m, pp, &dir);
    if (rc != RC_OK) return rc;

    node_slot nb(m.heap());
    uint8_t* buf = nb.get();
    if (buf == nullptr) return RC_ERR_STATE;

    dentry_trace tr;
    uint32_t count = 0;
    rc = tree_walk(m, dir.tree_root, dentry_name_hash(pp.name), pp.name, pp.name_len,
                   &tr, buf, &count);
    if (rc != RC_OK) return rc;
    if (!tr.leaf_hit) return RC_ERR_NOT_FOUND;

    /* 悬空条目（inum 越界）属于盘面状态异常，不把垃圾索引交出去 */
    if (tr.leaf_ino >= m.inode_count()) return RC_ERR_STATE;

    *out_ino = tr.leaf_ino;
    return RC_OK;
}

/* ════════════════════════════════════════════════════════════════
 * 目录 insert（含分裂 / 根生长）+ 建 inode 的 guard/回滚
 *
 * 支持两级路径：[/]<name>（根目录）与 [/]<dir>/<name>（一级子目录）。
 * 子目录的 dir_ref 由 resolve_dir 给出，剩下的全部逻辑与根目录一致 ——
 * 唯一的差别是「目录 inode」和「树根块号」来自 dir_ref，而不是 mount 里的
 * 根目录镜像。
 * ════════════════════════════════════════════════════════════════ */
int dentry_create(mount& m, const char* path, uint64_t* out_ino)
{
    if (out_ino == nullptr) return RC_ERR_STATE;

    parsed_path pp{};
    int rc = parse_path(path, &pp);
    if (rc != RC_OK) return rc;
    const char* name = pp.name;
    const uint32_t name_len = pp.name_len;

    /* 写路径：trimmed 只造内联名（≤40B）。>40B 需要名字数据面**分配**（fr 树 /
     * grow / 尾部写入），不在本轮范围——显式 NAME_LEN，绝不写坏既有长名卷。 */
    if (name_len > DENTRY_INLINE_NAME_MAX) return RC_ERR_NAME_LEN;

    /* 父目录：根目录或一级子目录。子目录不存在 → NOT_FOUND（本层不造目录，
     * 见 dentry_mkdir）。 */
    dir_ref dir{};
    rc = resolve_dir(m, pp, &dir);
    if (rc != RC_OK) return rc;

    /* ── 1. 走到目标叶并做零副作用拒绝：重名 ── */
    node_slot nb(m.heap());
    uint8_t* buf = nb.get();
    if (buf == nullptr) return RC_ERR_STATE;

    dentry_trace tr;
    uint32_t count = 0;
    rc = tree_walk(m, dir.tree_root, dentry_name_hash(name), name, name_len, &tr, buf,
                   &count);
    if (rc != RC_OK) return rc;
    if (tr.leaf_hit) return RC_ERR_EXIST;

    const uint32_t leaf_level = tr.depth - 1;
    auto* leaf = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(buf);

    /* ── 2. 目标 inode：fr 扣槽（guard 起点）；fr 用尽由 mount 统一 grow（W7.5）── */
    uint64_t ino = 0;
    rc = m.alloc_inode(&ino);
    if (rc != RC_OK) return rc;
    if (ino == RFS_ROOT_INODE_IDX || ino >= m.inode_count()) {
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_STATE;
    }

    /* ── 3. 构造并写 inode（trimmed 只建 REGULAR；空内联文件）──
     * 属性按公共契约固定：uid = gid = 0（root）、mode = 0744、link_count = 1。
     * uid/gid 是 raven_Inode_t 的独立字段，必须显式赋值（结构体已零初始化，
     * 但显式写死让"权限固定"这件事在代码里可读、可审计）。 */
    raven_Inode_t inode{};
    RFS_INO1_SET_TYPE(inode, INODE_TYPE_REGULAR);
    inode.uid        = 0;                                /* 固定 root */
    inode.gid        = 0;                                /* 固定 root */
    inode.link_count = 1;
    RFS_MODE_XATTR_SET(inode.mode_xattr, 0744, RFS_XATTR_NONE);   /* 固定 0744 */
    inode.size      = 0;
    inode.data_root = PTR_INVALID;                       /* inline 空文件 */
    /* 创建时间戳：三者同刻（POSIX 惯例）。不写就是 1970-01-01，
     * 宿主打捞日志时无法区分哪份是哪次——见 rfs_internal.h 的 inode_touch_*。 */
    inode_touch_create(inode, m.env);
    if (!inode_write(m, ino, inode)) {
        (void)m.fr_alloc_.free_inode(ino);               /* 回滚：槽位归还 */
        return RC_ERR_IO;
    }

    /* ── 4. 叶内插入（先在栈/堆缓冲改，落盘前失败无残留）+ 提交 ── */
    const uint64_t hash = dentry_name_hash(name);
    dend_journal jr(m.heap());
    if (!jr.record(tr.blocks[leaf_level], buf)) {        /* 原貌先入账（回滚用） */
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_STATE;
    }
    leaf_insert_entry(leaf, count, tr.child_idx[leaf_level], hash, ino, name, name_len);

    /* ── 5. owner（目标目录）计数 guard：size++ **先于**条目提交 ──
     * god dentry_insert_delete.cpp:203-214 对位（size 覆盖全部条目；只有 DIR 型
     * 条目才 link_count++，trimmed 只建 REGULAR ⇒ 只动 size）。
     * 为什么先写：条目一旦落盘就是可见事实；若计数写失败再回头撤条目，分裂路径
     * 已经提交了新节点/新根，无法干净撤销。故按 guard 纪律：计数先落、失败即
     * 归还 inode 槽且树零改动；后续任何失败都把计数写回原值。 */
    raven_Inode_t dir0{};
    if (!inode_read(m, dir.ino, &dir0)) {
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_IO;
    }
    {
        raven_Inode_t d1 = dir0;
        ++d1.size;
        if (!inode_write(m, dir.ino, d1)) {
            (void)m.fr_alloc_.free_inode(ino);
            return RC_ERR_IO;
        }
    }

    /* 条目提交失败：树回滚 + 计数复位 + inode 槽归还（顺序与建树相反） */
    auto fail_after_dir = [&](int code) -> int {
        jr.rollback(m);                                            /* 叶/父恢复原貌 */
        if (!inode_write(m, dir.ino, dir0)) return RC_ERR_IO;
        (void)m.fr_alloc_.free_inode(ino);
        return code;
    };

    if (count + 1 <= dentry_leaf_entries_max) {
        if (!m.io_.write_piece(tr.blocks[leaf_level], buf)) return fail_after_dir(RC_ERR_IO);
        rc = refresh_hint_chain(m, jr, tr, buf);
        if (rc != RC_OK) return fail_after_dir(rc);
    } else {
        /* 叶满：127 条瞬时态 → 分裂级联（新节点先分配、失败树零改动） */
        rc = split_cascade(m, jr, tr, buf, count + 1, nullptr, dir);
        if (rc != RC_OK) return fail_after_dir(rc);
    }

    *out_ino = ino;
    return RC_OK;
}

/* ════════════════════════════════════════════════════════════════
 * 建目录（根下或一级子目录里）：mkdir 的最小实现
 *
 * 为什么需要：init 日志要落到卷内子目录（`sparrowOS_logs/`），而卷上未必
 * 已经有它 —— 换块盘、用 mkfs 重做卷之后都没有。不做 mkdir 就得让人先挂载
 * 建目录，等于把「一步到位」推回给运维。
 *
 * 形态对齐 god `ravenfs_mkdir`（linux/dentry.c:300-430）：
 *   · 新目录 inode：TYPE=DIR、link_count=2（空目录，POSIX）、size=0、
 *     ddentry_Bptree_root = 新根叶；
 *   · 名字数据面两棵树**空态**（ctl = INACTIVE、piece_count = PACK(0)、区间表清零）
 *     —— memset 0 在这里是雷：0 是合法块号；
 *   · 空根叶：count=0、root=1、ptr=自身 inum（"."）、ptrs[1]=".."=父目录 inum、
 *     ptrs[0]/[2]=MASK52；
 *   · 父目录计数：size++（条目数）；新条目指向 DIR ⇒ link_count++（D-12）。
 *
 * 提交顺序（失败逆序回滚，绝不留半形）：
 *   fr 扣槽 → 新根叶块（2×4K，8K 对齐）→ 写根叶 → 写新 inode → 父计数 → 插条目。
 */
int dentry_mkdir(mount& m, const char* path, uint64_t* out_ino)
{
    if (out_ino == nullptr) return RC_ERR_STATE;

    parsed_path pp{};
    int rc = parse_path(path, &pp);
    if (rc != RC_OK) return rc;
    const char* name = pp.name;
    const uint32_t name_len = pp.name_len;

    /* 名字数据面分配端未移植 ⇒ 只支持内联名（与 create 同一道闸） */
    if (name_len > DENTRY_INLINE_NAME_MAX) return RC_ERR_NAME_LEN;

    dir_ref parent{};
    rc = resolve_dir(m, pp, &parent);
    if (rc != RC_OK) return rc;

    /* ── 1. 走叶 + 重名拒绝（零副作用） ── */
    node_slot nb(m.heap());
    uint8_t* buf = nb.get();
    if (buf == nullptr) return RC_ERR_STATE;

    dentry_trace tr;
    uint32_t count = 0;
    rc = tree_walk(m, parent.tree_root, dentry_name_hash(name), name, name_len,
                   &tr, buf, &count);
    if (rc != RC_OK) return rc;
    if (tr.leaf_hit) return RC_ERR_EXIST;
    const uint32_t leaf_level = tr.depth - 1;

    /* ── 2. inode 槽 ── */
    uint64_t ino = 0;
    rc = m.alloc_inode(&ino);
    if (rc != RC_OK) return rc;
    if (ino == RFS_ROOT_INODE_IDX || ino >= m.inode_count()) {
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_STATE;
    }

    /* ── 3. 新目录的空根叶（先落盘，inode 才能引用它） ── */
    uint64_t root_blk = 0;
    rc = node_alloc(m, &root_blk);
    if (rc != RC_OK) {
        (void)m.fr_alloc_.free_inode(ino);
        return rc;
    }

    node_slot leaf_slot(m.heap());
    uint8_t* lbuf = leaf_slot.get();
    if (lbuf == nullptr) {
        (void)m.blk_free(root_blk, dentry_node_blocks);
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_STATE;
    }
    node_meta_init(lbuf, 0, false, true, ino);            /* count=0 / 叶 / 根 / "."=自身 */
    {
        auto* lf = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(lbuf);
        RFS_PTR_SET_ADDR(lf->meta.ptrs[0], RFS_MASK52);
        lf->meta.ptrs[1].v = RFS_PTR_PACK(0, parent.ino);  /* ".." = 父目录 inum */
        RFS_PTR_SET_ADDR(lf->meta.ptrs[2], RFS_MASK52);
    }
    if (!m.io_.write_piece(root_blk, lbuf)) {
        (void)m.blk_free(root_blk, dentry_node_blocks);
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_IO;
    }

    /* ── 4. 新目录 inode（DIR 视图：名字数据面空态） ── */
    raven_Inode_t in{};
    RFS_INO1_SET_TYPE(in, INODE_TYPE_DIR);
    in.uid        = 0;
    in.gid        = 0;
    in.link_count = 2;                                    /* 空目录 = 2（POSIX） */
    RFS_MODE_XATTR_SET(in.mode_xattr, 0744, RFS_XATTR_NONE);
    in.size      = 0;
    in.data_root = root_blk;                              /* dir 视图：ddentry 树根 */
    inode_touch_create(in, m.env);
    {
        auto* d = reinterpret_cast<raven_dir_Inode_t*>(&in);
        d->name_data_ctl               = RFS_ND_CTL_INACTIVE;
        d->name_data_piece_count       = RFS_ND_PIECE_PACK(0);
        d->name_data_free_ranges_ctl   = RFS_ND_FR_CTL_INACTIVE;
        d->name_data_free_ranges_count = 0;
        __builtin_memset(d->possible_inline_free_ranges, 0,
                         sizeof(d->possible_inline_free_ranges));
    }
    if (!inode_write(m, ino, in)) {
        (void)m.blk_free(root_blk, dentry_node_blocks);
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_IO;
    }

    /* ── 5. 父目录计数 guard：size++ 且 link_count++（新条目是 DIR） ── */
    raven_Inode_t p0{};
    if (!inode_read(m, parent.ino, &p0)) {
        (void)m.blk_free(root_blk, dentry_node_blocks);
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_IO;
    }
    {
        raven_Inode_t p1 = p0;
        ++p1.size;
        ++p1.link_count;
        if (!inode_write(m, parent.ino, p1)) {
            (void)m.blk_free(root_blk, dentry_node_blocks);
            (void)m.fr_alloc_.free_inode(ino);
            return RC_ERR_IO;
        }
    }

    /* ── 6. 条目插入（叶满则分裂）+ 任何失败逆序回滚 ── */
    auto fail_after_dir = [&](int code) -> int {
        if (!inode_write(m, parent.ino, p0)) return RC_ERR_IO;
        (void)m.blk_free(root_blk, dentry_node_blocks);
        (void)m.fr_alloc_.free_inode(ino);
        return code;
    };

    auto* leaf = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(buf);
    const uint64_t hash = dentry_name_hash(name);
    dend_journal jr(m.heap());
    if (!jr.record(tr.blocks[leaf_level], buf)) return fail_after_dir(RC_ERR_STATE);

    leaf_insert_entry(leaf, count, tr.child_idx[leaf_level], hash, ino, name, name_len);

    if (count + 1 <= dentry_leaf_entries_max) {
        if (!m.io_.write_piece(tr.blocks[leaf_level], buf)) return fail_after_dir(RC_ERR_IO);
        rc = refresh_hint_chain(m, jr, tr, buf);
        if (rc != RC_OK) {
            jr.rollback(m);
            return fail_after_dir(rc);
        }
    } else {
        rc = split_cascade(m, jr, tr, buf, count + 1, nullptr, parent);
        if (rc != RC_OK) return fail_after_dir(rc);
    }

    *out_ino = ino;
    return RC_OK;
}
int dentry_tree_depth(mount& m, uint32_t* out_depth)
{
    if (out_depth == nullptr) return RC_ERR_STATE;
    if (!m.mounted) return RC_ERR_STATE;

    uint64_t cur = m.g.root_dentry_blk;
    node_slot nb(m.heap());
    for (uint32_t level = 1; level <= dentry_max_levels; ++level) {
        uint8_t* buf = nb.get();
        if (buf == nullptr) return RC_ERR_STATE;
        bool is_leaf = false;
        const int rc = read_node(m, cur, buf, &is_leaf);
        if (rc != RC_OK) return rc;
        const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
        if ((level == 1) != (RFS_PP_IS_ROOT(meta->parent_ptr) != 0)) return RC_ERR_STATE;
        if (is_leaf) {
            *out_depth = level;
            return RC_OK;
        }
        const auto* inner = reinterpret_cast<const Bptree_ddentry_inner_node_t*>(buf);
        const uint16_t cnt = node_count(inner->meta);
        if (cnt == 0) return RC_ERR_STATE;
        const uint64_t next = RFS_PTR_ADDR(inner->hints[0].sub_ptr);
        if (is_invalid52(next)) return RC_ERR_STATE;
        cur = next;
    }
    return RC_ERR_STATE;
}

namespace {

/// 全树遍历的累积态（含跨叶复合序校验）
struct walk_state {
    dentry_stats st;
    uint64_t visited = 0;
    uint64_t prev_leaf = 0;
    bool     have_prev_leaf = false;
    bool     have_last_key = false;
    uint64_t last_hash = 0;
    char     last_name[RAVENFS_MAX_NAME_LEN] = {};
    uint32_t last_len = 0;
};

/// 条目全名（内联 + 必要时名字数据面尾部）。失败 = 盘面异常 / I/O。
bool full_entry_name(mount& m, const ddentry_t& e, char* out, uint32_t* out_len)
{
    if (out == nullptr || out_len == nullptr) return false;
    const uint32_t nl = (uint32_t)RFS_PTR_FREE(e.inode_ptr);
    if (nl == 0 || nl > RAVENFS_MAX_NAME_LEN) return false;
    const uint32_t inline_n =
        (nl < DENTRY_INLINE_NAME_MAX) ? nl : DENTRY_INLINE_NAME_MAX;
    __builtin_memcpy(out, e.name, inline_n);
    if (nl > DENTRY_INLINE_NAME_MAX) {
        const uint32_t tail = nl - DENTRY_INLINE_NAME_MAX;
        if (!m.name_plane_.read(m, e.full_char_remain_offset, tail,
                                out + DENTRY_INLINE_NAME_MAX)) return false;
    }
    *out_len = nl;
    return true;
}

/// (hash, name) 严格递增校验：返回 false = 顺序破坏
bool key_after_last(const walk_state& ws, uint64_t hash, const char* name, uint32_t name_len)
{
    if (!ws.have_last_key) return true;
    if (hash != ws.last_hash) return hash > ws.last_hash;
    const uint32_t n = (name_len < ws.last_len) ? name_len : ws.last_len;
    const int c = __builtin_memcmp(name, ws.last_name, n);
    if (c != 0) return c > 0;
    return name_len > ws.last_len;
}

int stats_node(mount& m, uint64_t blk, uint32_t level, uint64_t parent, bool is_root,
               walk_state* ws, uint64_t* out_max);

int stats_inner(mount& m, const Bptree_ddentry_inner_node_t* inner, uint64_t blk,
                uint32_t level, bool is_root, walk_state* ws, uint64_t* out_max)
{
    const uint16_t cnt = node_count(inner->meta);
    if (cnt == 0) return RC_ERR_STATE;
    if (!is_root && cnt < 2) return RC_ERR_STATE;

    ++ws->st.inner_nodes;
    uint64_t prev = 0;
    for (uint16_t i = 0; i < cnt; ++i) {
        const uint64_t child = RFS_PTR_ADDR(inner->hints[i].sub_ptr);
        if (is_invalid52(child)) return RC_ERR_STATE;
        if (i > 0 && inner->hints[i].hash_max < prev) return RC_ERR_STATE;   /* 不减 */
        prev = inner->hints[i].hash_max;

        uint64_t child_max = 0;
        const int rc = stats_node(m, child, level + 1, blk, false, ws, &child_max);
        if (rc != RC_OK) return rc;
        /* 路由表必须等于子树的真实最大 hash（否则 lookup 会落错子树） */
        if (inner->hints[i].hash_max != child_max) return RC_ERR_STATE;
    }
    *out_max = cnt > 0 ? inner->hints[cnt - 1].hash_max : 0;
    return RC_OK;
}

int stats_node(mount& m, uint64_t blk, uint32_t level, uint64_t parent, bool is_root,
               walk_state* ws, uint64_t* out_max)
{
    if (level >= dentry_max_levels) return RC_ERR_STATE;
    if (++ws->visited > 20000) return RC_ERR_STATE;

    node_slot nb(m.heap());
    uint8_t* buf = nb.get();
    if (buf == nullptr) return RC_ERR_STATE;

    bool is_leaf = false;
    int rc = read_node(m, blk, buf, &is_leaf);
    if (rc != RC_OK) return rc;

    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    if ((RFS_PP_IS_ROOT(meta->parent_ptr) != 0) != is_root) return RC_ERR_STATE;
    if (!is_root && RFS_PP_PTR(meta->parent_ptr) != parent) return RC_ERR_STATE;

    if (level + 1 > ws->st.depth) ws->st.depth = level + 1;

    if (!is_leaf) {
        return stats_inner(m, reinterpret_cast<const Bptree_ddentry_inner_node_t*>(buf), blk,
                           level, is_root, ws, out_max);
    }

    const auto* leaf = reinterpret_cast<const Bptree_ddentry_leaf_node_t*>(buf);
    uint32_t cnt = 0;
    rc = leaf_validate(m, *leaf, &cnt);
    if (rc != RC_OK) return rc;
    if (!is_root && cnt == 0) return RC_ERR_STATE;

    /* 叶链：中序遍历下 ptrs[1] 必须等于上一片叶（根叶 ptrs[1] 是 ".."，不参与） */
    if (!is_root) {
        const uint64_t prev_ptr = RFS_PTR_ADDR(leaf->meta.ptrs[1]);
        if (ws->have_prev_leaf && prev_ptr != ws->prev_leaf) return RC_ERR_STATE;
        ws->prev_leaf = blk;
        ws->have_prev_leaf = true;
    }

    ++ws->st.leaves;
    ws->st.entries += cnt;

    for (uint32_t i = 0; i < cnt; ++i) {
        char full[RAVENFS_MAX_NAME_LEN];
        uint32_t nl = 0;
        if (!full_entry_name(m, leaf->entries[i], full, &nl)) return RC_ERR_STATE;
        const uint64_t h = leaf->entries[i].hash;
        if (!key_after_last(*ws, h, full, nl)) return RC_ERR_STATE;
        ws->have_last_key = true;
        ws->last_hash = h;
        __builtin_memcpy(ws->last_name, full, nl);
        ws->last_len = nl;
    }

    *out_max = (cnt == 0) ? 0 : leaf->entries[cnt - 1].hash;
    return RC_OK;
}

} // namespace

int dentry_tree_stats(mount& m, dentry_stats* out)
{
    if (out == nullptr) return RC_ERR_STATE;
    if (!m.mounted) return RC_ERR_STATE;

    walk_state ws;
    uint64_t max_hash = 0;
    const int rc = stats_node(m, m.g.root_dentry_blk, 0, 0, true, &ws, &max_hash);
    if (rc != RC_OK) return rc;
    *out = ws.st;
    return RC_OK;
}

namespace {

/**
 * 恢复用的轻量全树枚举：只做「magic / 角色 / 计数 / 子指针 / inode 越界」校验。
 *
 * 为什么不用 stats_node：它还为 `dentry_tree_stats` 校验叶链与 hash_max 路由
 * 一致性 —— 这些是**活卷自检**的强不变量，恢复不该因为它们之一不满足就
 * 全盘放弃（崩溃后的中间态可能刚好破坏其中一条，但节点本身仍可安全遍历）。
 * 这里保留的校验足以防止走进垃圾块 / 成环（层数 8、访问 20000 上限）。
 */
int enum_node(mount& m, uint64_t blk, uint32_t level, uint32_t* visited,
              int (*visit)(void*, uint64_t), int (*visit_node)(void*, uint64_t),
              void* ctx, uint8_t* buf)
{
    if (level >= dentry_max_levels) return RC_ERR_STATE;
    if (++(*visited) > 20000) return RC_ERR_STATE;

    bool is_leaf = false;
    const int rc = read_node(m, blk, buf, &is_leaf);
    if (rc != RC_OK) return rc;

    /* 先钉块再枚举：即使后面某条目异常，已读到的结构块也不会被新分配踩掉。 */
    if (visit_node != nullptr) {
        const int nrc = visit_node(ctx, blk);
        if (nrc != RC_OK) return nrc;
    }

    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    const uint16_t cnt = node_count(*meta);
    if (cnt > dentry_leaf_entries_max) return RC_ERR_STATE;

    if (is_leaf) {
        const auto* leaf = reinterpret_cast<const Bptree_ddentry_leaf_node_t*>(buf);
        for (uint16_t i = 0; i < cnt; ++i) {
            const uint64_t ino = RFS_PTR_ADDR(leaf->entries[i].inode_ptr);
            if (is_invalid52(ino) || ino >= m.inode_count()) return RC_ERR_STATE;
            if (visit != nullptr) {
                const int vrc = visit(ctx, ino);
                if (vrc != RC_OK) return vrc;
            }
        }
        return RC_OK;
    }

    const auto* inner = reinterpret_cast<const Bptree_ddentry_inner_node_t*>(buf);
    if (cnt == 0) return RC_ERR_STATE;
    for (uint16_t i = 0; i < cnt; ++i) {
        const uint64_t child = RFS_PTR_ADDR(inner->hints[i].sub_ptr);
        if (is_invalid52(child) || (child & 1ULL) != 0) return RC_ERR_STATE;
        const int crc = enum_node(m, child, level + 1, visited, visit, visit_node,
                                  ctx, buf);
        if (crc != RC_OK) return crc;
    }
    return RC_OK;
}

} // namespace

int dentry_for_each_entry(mount& m, uint64_t tree_root,
                          int (*visit)(void* ctx, uint64_t ino),
                          int (*visit_node)(void* ctx, uint64_t blk),
                          void* ctx)
{
    if (visit == nullptr || !m.mounted) return RC_ERR_STATE;
    node_slot nb(m.heap());
    uint8_t* buf = nb.get();
    if (buf == nullptr) return RC_ERR_STATE;
    uint32_t visited = 0;
    return enum_node(m, tree_root, 0, &visited, visit, visit_node, ctx, buf);
}

} // namespace rfs
