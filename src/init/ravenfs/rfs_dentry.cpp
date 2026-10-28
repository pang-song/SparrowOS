/**
 * rfs_dentry.cpp — 裁剪版 RavenFS 目录项（W3）
 *
 * 三个部分：
 *   1. XXH64(seed=0) —— 与 god `name_hash`（ravenfs_juvenile.cpp）同算法/同种子；
 *      本实现显式按小端拼字节，x86_64 上与 god 的 memcpy 读法逐位一致。
 *   2. 根叶 lookup —— 只认根目录下的单个文件名；哈希命中后做名字逐字节比较
 *      （防 hash 碰撞），返回 inode 索引。
 *   3. 根叶 insert（不分裂）+ 建 inode 的 guard/回滚 —— 叶满 return
 *      RC_ERR_NOT_SUPPORTED，重复名 RC_ERR_EXIST，>40B RC_ERR_NAME_LEN。
 *
 * 提交顺序（draft §5.1）：fr 扣槽（内存 dirty）→ 写 inode → 写 dentry 叶。
 * 任一步失败逆序回滚：free_inode 归还槽位；叶只在最后一步落盘，此前失败
 * 不产生任何条目。叶块落盘本身若报 IO 失败（设备级故障），条目是否撕裂由
 * fsck 判定——本层不做日志，也不谎报成功。
 *
 * 零缓存：叶块 / inode 全部按需直读直写（inode 走既有 inode_read/inode_write）。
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
 * 解析「根目录下单个文件名」。允许一个前导 '/'；其余任何 '/' 都是嵌套路径
 * （trimmed 不做），按 god name_check_create 的 fs 级把关报 NAME_INVALID。
 */
int parse_root_name(const char* path, const char** name, uint32_t* name_len)
{
    if (path == nullptr || name == nullptr || name_len == nullptr) return RC_ERR_STATE;

    const char* p = path;
    if (*p == '/') ++p;
    if (*p == '\0') return RC_ERR_NAME_INVALID;          /* "" 或 "/"：空名 */

    const uint64_t n = name_length(p);
    if (n > DENTRY_INLINE_NAME_MAX) return RC_ERR_NAME_LEN;
    for (uint64_t i = 0; i < n; ++i) {
        if (p[i] == '/') return RC_ERR_NAME_INVALID;     /* 嵌套目录：不支持 */
    }

    *name = p;
    *name_len = (uint32_t)n;
    return RC_OK;
}

/**
 * 根叶结构校验 + 有效条目数。
 *   · 魔数必须是 dentry 节点（否则盘面状态异常）；
 *   · 根为内部节点 = 树已分裂 → NOT_SUPPORTED（trimmed 不遍历内节点）；
 *   · 根标志必须置位（我们读的就是 root inode 指向的树根）；
 *   · 条目数 ≤ dentry_leaf_entries_max；
 *   · 卷上若有外置长名条目（name_len > 40），trimmed 没有名字数据面可读，
 *     无法做完整名字比较 → NOT_SUPPORTED（不误判命中）。
 */
int leaf_validate(const Bptree_ddentry_leaf_node_t& leaf, uint32_t* count)
{
    if (leaf.meta.magics[0] != DENTRY_MAGIC1 || leaf.meta.magics[1] != DENTRY_MAGIC2 ||
        leaf.meta.magics[2] != DENTRY_MAGIC3 || leaf.meta.magics[3] != DENTRY_MAGIC4) {
        return RC_ERR_STATE;
    }
    if (RFS_PP_IS_INNER(leaf.meta.parent_ptr)) return RC_ERR_NOT_SUPPORTED;
    if (!RFS_PP_IS_ROOT(leaf.meta.parent_ptr)) return RC_ERR_STATE;

    const uint32_t n = (uint32_t)RFS_PP_COUNT(leaf.meta.parent_ptr);
    if (n > dentry_leaf_entries_max) return RC_ERR_STATE;

    for (uint32_t i = 0; i < n; ++i) {
        if (RFS_PTR_FREE(leaf.entries[i].inode_ptr) > DENTRY_INLINE_NAME_MAX) {
            return RC_ERR_NOT_SUPPORTED;                 /* 外置长名条目 */
        }
    }

    *count = n;
    return RC_OK;
}

/// 读根叶（8K 片）+ 校验。成功 *count = 有效条目数。
int read_root_leaf(mount& m, Bptree_ddentry_leaf_node_t* leaf, uint32_t* count)
{
    if (leaf == nullptr || count == nullptr) return RC_ERR_STATE;
    if (!m.mounted) return RC_ERR_STATE;

    const uint64_t blk = m.g.root_dentry_blk;
    if ((blk & 1ULL) != 0) return RC_ERR_STATE;          /* 8K 片必须 2 块对齐 */
    if (!m.io_.read_piece(blk, leaf)) return RC_ERR_IO;
    return leaf_validate(*leaf, count);
}

/* 叶内条目搬移（替换 __builtin_memmove：init.elf 无 libc，memmove 会落成
 * 未定义符号）。字节级、方向按重叠关系选择；叶缓冲 ≤8K，成本可忽略。 */
void move_entry_bytes(uint8_t* dst, const uint8_t* src, uint64_t bytes)
{
    if (dst == src || bytes == 0) return;
    if (dst < src) {
        for (uint64_t i = 0; i < bytes; ++i) dst[i] = src[i];
    } else {
        for (uint64_t i = bytes; i > 0; --i) dst[i - 1] = src[i - 1];
    }
}

/* 条目名 vs 目标名：先比公共前缀，再比长度（god dentry_name_cmp 的内联版；
 * trimmed 已保证双方都 ≤40B，无名字数据面分支）。 */
int entry_name_cmp(const ddentry_t& e, const char* name, uint32_t name_len)
{
    const uint32_t e_len = (uint32_t)RFS_PTR_FREE(e.inode_ptr);
    const uint32_t n = (e_len < name_len) ? e_len : name_len;
    const int c = __builtin_memcmp(e.name, name, n);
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
void leaf_locate(const Bptree_ddentry_leaf_node_t& leaf, uint32_t count,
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
        else                    c = entry_name_cmp(e, name, name_len);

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
        if (e.hash == hash && entry_name_cmp(e, name, name_len) == 0) {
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
 *     src/tests/xxh64_stream_test.cpp 用多组长度/切分点对拍）。 ── */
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
 * 根叶 lookup
 * ════════════════════════════════════════════════════════════════ */
int dentry_lookup(mount& m, const char* path, uint64_t* out_ino)
{
    if (out_ino == nullptr) return RC_ERR_STATE;

    const char* name = nullptr;
    uint32_t name_len = 0;
    int rc = parse_root_name(path, &name, &name_len);
    if (rc != RC_OK) return rc;

    Bptree_ddentry_leaf_node_t leaf;
    uint32_t count = 0;
    rc = read_root_leaf(m, &leaf, &count);
    if (rc != RC_OK) return rc;

    leaf_slot slot;
    leaf_locate(leaf, count, dentry_name_hash(name), name, name_len, &slot);
    if (!slot.hit) return RC_ERR_NOT_FOUND;

    /* 悬空条目（inum 越界）属于盘面状态异常，不把垃圾索引交出去 */
    if (slot.ino >= m.inode_count()) return RC_ERR_STATE;

    *out_ino = slot.ino;
    return RC_OK;
}

/* ════════════════════════════════════════════════════════════════
 * 根叶 insert（不分裂）+ 建 inode 的 guard/回滚
 * ════════════════════════════════════════════════════════════════ */
int dentry_create(mount& m, const char* path, uint64_t* out_ino)
{
    if (out_ino == nullptr) return RC_ERR_STATE;

    const char* name = nullptr;
    uint32_t name_len = 0;
    int rc = parse_root_name(path, &name, &name_len);
    if (rc != RC_OK) return rc;

    /* ── 1. 先读叶并做零副作用拒绝：根非叶 / 外置长名 / 重名 / 叶满 ── */
    Bptree_ddentry_leaf_node_t leaf;
    uint32_t count = 0;
    rc = read_root_leaf(m, &leaf, &count);
    if (rc != RC_OK) return rc;

    const uint64_t hash = dentry_name_hash(name);
    leaf_slot slot;
    leaf_locate(leaf, count, hash, name, name_len, &slot);
    if (slot.hit) return RC_ERR_EXIST;
    if (count >= dentry_leaf_entries_max) return RC_ERR_NOT_SUPPORTED;

    /* ── 2. 目标 inode：fr 扣槽（guard 起点）── */
    uint64_t ino = 0;
    rc = m.fr_alloc_.alloc(1, &ino);
    if (rc != RC_OK) return rc;                          /* 含 RC_ERR_NO_INODE */
    if (ino == RFS_ROOT_INODE_IDX || ino >= m.inode_count()) {
        (void)m.fr_alloc_.free_inode(ino);
        return RC_ERR_STATE;
    }

    /* ── 3. 构造并写 inode（trimmed 只建 REGULAR；空内联文件）── */
    raven_Inode_t inode{};
    RFS_INO1_SET_TYPE(inode, INODE_TYPE_REGULAR);
    inode.link_count = 1;
    RFS_MODE_XATTR_SET(inode.mode_xattr, 0744, RFS_XATTR_NONE);
    inode.size      = 0;
    inode.data_root = PTR_INVALID;                       /* inline 空文件 */
    if (!inode_write(m, ino, inode)) {
        (void)m.fr_alloc_.free_inode(ino);               /* 回滚：槽位归还 */
        return RC_ERR_IO;
    }

    /* ── 4. 叶内插入（复合序 memmove + 填条目）并整片写回 ──
     * 落盘前只在栈缓冲里改，故此处以下失败只需归还 inode 槽，dentry 不残留。 */
    if (slot.insert_at < count) {
        auto* base = reinterpret_cast<uint8_t*>(&leaf.entries[0]);
        const uint64_t ent_bytes = sizeof(ddentry_t);
        move_entry_bytes(base + (uint64_t)(slot.insert_at + 1) * ent_bytes,
                         base + (uint64_t)slot.insert_at * ent_bytes,
                         (uint64_t)(count - slot.insert_at) * ent_bytes);
    }
    /* packed 叶：条目不能以引用绑定（非 const 引用对 packed 成员非法），
     * 先在本地构造再 memcpy 进叶。 */
    ddentry_t e{};
    e.hash = hash;
    RFS_PTR_SET_ADDR(e.inode_ptr, ino);
    RFS_PTR_SET_FREE(e.inode_ptr, name_len);             /* free_to_use = 全名长度 */
    __builtin_memcpy(e.name, name, name_len);
    e.full_char_remain_offset = PTR_INVALID;             /* 内联名，无外置尾部 */
    __builtin_memcpy(&leaf.entries[slot.insert_at], &e, sizeof(e));
    RFS_PP_SET_COUNT(leaf.meta.parent_ptr, count + 1);

    if (!m.io_.write_piece(m.g.root_dentry_blk, &leaf)) {
        (void)m.fr_alloc_.free_inode(ino);               /* 回滚：槽位归还 */
        return RC_ERR_IO;
    }

    *out_ino = ino;
    return RC_OK;
}

} // namespace rfs
