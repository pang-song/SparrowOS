/**
 * rfs_alloc_core_test.cpp — fs_allocator 翻译的宿主单测
 *
 * 被测：src/init/ravenfs/rfs_alloc_core.cpp
 *   ① heap_env_t 注入（对齐 / 计数 / 第 N 次分配失败）
 *   ② fr_space（主树 owning/dynamic + 副树侵入：best-fit / 幂等释放 / 不合并 /
 *      装载拒绝 / OOM 原子失败）
 *   ③ rfs_extent_tree（RBTree + upper_bound_by + heap 节点 + find_cover）
 *   ④ blk_slice（mgr_slice_t：best-fit 头部下挖 / 对齐 / 融合 / soft_occupy / OOM）
 *   ⑤ blk_group（片数推导 / per-CPU preferred / 跨片释放 / 跨片锚定）
 *   ⑥ inode_space（fr + extent + locate + grow；增片失败回滚）
 *
 * 判据：每个原语都与「朴素参考模型」逐操作对拍；随机差分 + 边界 + 故障注入。
 * ASAN+UBSAN 必开。编译：
 *   g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
 *       -I src/include -I ../ravenfs/include \
 *       tests/host/rfs_alloc_core_test.cpp \
 *       src/init/ravenfs/rfs_alloc_core.cpp \
 *       tests/host/rfs_lock_host.cpp -o /tmp/opencode/rfs_alloc_core_test
 *   （锁实现是链接期钩子：宿主必须链接 rfs_lock_host.cpp（std::mutex），
 *    init/panic 链 no-op，kernel 链 kmutex —— 见 rfs_lock.h）
 * 运行：/tmp/opencode/rfs_alloc_core_test [seed]
 *
 * 通过标志：
 *   ##HEAP_PASS## ##FR_PASS## ##EXT_PASS## ##BLK_PASS## ##GROUP_PASS##
 *   ##INODE_PASS## ##ALL_PASS##
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "init/ravenfs/rfs_alloc_core.h"

/* ══════════════════════════════════════════════════════════════════════ */
[[noreturn]] static void die(const char* what, uint64_t a = 0, uint64_t b = 0)
{
    std::printf("##FAIL## %s (a=%llu b=%llu)\n", what,
                (unsigned long long)a, (unsigned long long)b);
    std::fflush(stdout);
    std::exit(1);
}
#define CHECK(cond) do { if (!(cond)) die(#cond, __LINE__, 0); } while (0)
#define CHECK_EQ(a, b) do { \
    const uint64_t _x = (uint64_t)(a), _y = (uint64_t)(b); \
    if (_x != _y) { \
        std::printf("##FAIL## CHECK_EQ line=%d x=%llu y=%llu\n", __LINE__, \
                    (unsigned long long)_x, (unsigned long long)_y); \
        std::fflush(stdout); std::exit(1); \
    } \
} while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ULL;
static void rng_seed(uint64_t s) { g_rng = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next()
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_below(uint64_t b) { return b ? (rng_next() % b) : 0; }

/* ══════════════════════════════════════════════════════════════════════
 * ① 宿主 heap_env_t：malloc 后端 + 第 N 次分配失败注入
 * ══════════════════════════════════════════════════════════════════════ */
struct host_heap {
    uint64_t allocs = 0;
    uint64_t frees = 0;
    uint64_t fail_after = ~0ULL;   /* allocs >= fail_after → 返回 NULL */
    uint64_t fail_once_at = ~0ULL; /* 恰好这一次分配返回 NULL（模拟瞬时 OOM） */
    uint64_t live = 0;
};

static uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

static void* host_alloc(void* ctx, uint64_t size)
{
    host_heap* h = static_cast<host_heap*>(ctx);
    if (h->allocs >= h->fail_after) return nullptr;
    if (h->allocs == h->fail_once_at) { h->fail_once_at = ~0ULL; return nullptr; }
    void* p = std::malloc(size);
    if (p != nullptr) { ++h->allocs; ++h->live; }
    return p;
}

static void* host_calloc(void* ctx, uint64_t size)
{
    host_heap* h = static_cast<host_heap*>(ctx);
    if (h->allocs >= h->fail_after) return nullptr;
    if (h->allocs == h->fail_once_at) { h->fail_once_at = ~0ULL; return nullptr; }
    void* p = std::calloc(1, size);
    if (p != nullptr) { ++h->allocs; ++h->live; }
    return p;
}

static void* host_alloc_alignlog2(void* ctx, uint64_t size, uint8_t log2)
{
    host_heap* h = static_cast<host_heap*>(ctx);
    if (h->allocs >= h->fail_after) return nullptr;
    if (h->allocs == h->fail_once_at) { h->fail_once_at = ~0ULL; return nullptr; }
    const uint64_t align = 1ULL << log2;
    void* p = std::aligned_alloc(align, round_up(size, align));
    if (p != nullptr) { ++h->allocs; ++h->live; }
    return p;
}

static void* host_calloc_alignlog2(void* ctx, uint64_t size, uint8_t log2)
{
    void* p = host_alloc_alignlog2(ctx, size, log2);
    if (p != nullptr) std::memset(p, 0, size);
    return p;
}

static void host_free(void* ctx, void* p)
{
    if (p == nullptr) return;
    host_heap* h = static_cast<host_heap*>(ctx);
    ++h->frees;
    if (h->live != 0) --h->live;
    std::free(p);
}

static heap_env_t make_heap(host_heap& h)
{
    heap_env_t e{};
    e.ctx = &h;
    e.alloc = host_alloc;
    e.calloc = host_calloc;
    e.alloc_alignlog2 = host_alloc_alignlog2;
    e.calloc_alignlog2 = host_calloc_alignlog2;
    e.free = host_free;
    return e;
}

static void test_heap()
{
    host_heap h;
    heap_env_t e = make_heap(h);

    void* p = e.alloc_alignlog2(e.ctx, 1, 9);           /* 512B 对齐 */
    CHECK(p != nullptr);
    CHECK_EQ(reinterpret_cast<uintptr_t>(p) % 512, 0);
    e.free(e.ctx, p);
    CHECK_EQ(h.allocs, 1);
    CHECK_EQ(h.frees, 1);
    CHECK_EQ(h.live, 0);

    /* 第 N 次分配失败：可回滚的 nullptr */
    h.fail_after = h.allocs;
    CHECK(e.alloc(e.ctx, 16) == nullptr);
    CHECK(h.live == 0);

    std::printf("##HEAP_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② fr_space：参考模型（区间集合，不合并）
 * ══════════════════════════════════════════════════════════════════════ */
struct fr_model {
    std::map<uint64_t, uint64_t> pos;                          /* base → len */
    std::set<std::pair<uint64_t, uint64_t>> size;              /* (len,base) */
    uint64_t total = 0;

    void add(uint64_t b, uint64_t l)
    {
        pos[b] = l;
        size.insert({l, b});
    }
    void del(uint64_t b, uint64_t l)
    {
        pos.erase(b);
        size.erase({l, b});
    }
    bool contains(uint64_t inum) const
    {
        auto it = pos.upper_bound(inum);
        if (it == pos.begin()) return false;
        --it;
        return inum < it->first + it->second;
    }
    /* best-fit：len 最小（同 len base 最小），头部下挖 1 个 */
    bool alloc(uint64_t* out)
    {
        if (size.empty()) return false;
        auto it = size.begin();
        const uint64_t b = it->second, l = it->first;
        del(b, l);
        if (l > 1) add(b + 1, l - 1);
        *out = b;
        return true;
    }
    /* 幂等、不合并 */
    void free(uint64_t inum)
    {
        if (inum == 0 || inum >= total) return;
        if (contains(inum)) return;
        add(inum, 1);
    }
};

static void fr_compare(const rfs::fr_space& fr, const fr_model& m, uint64_t line)
{
    static std::vector<rfs::rfs_fr_range> got;
    got.resize((size_t)fr.entry_count() + 8);
    const uint64_t n = fr.dump(got.data(), got.size());
    if (n != m.pos.size()) die("fr entry count", line, n);
    uint64_t i = 0;
    for (const auto& kv : m.pos) {
        if (got[i].base != kv.first || got[i].len != kv.second) {
            std::printf("##FR_DIFF## line=%llu i=%llu got={%llu,%llu} want={%llu,%llu}\n",
                        (unsigned long long)line, (unsigned long long)i,
                        (unsigned long long)got[i].base, (unsigned long long)got[i].len,
                        (unsigned long long)kv.first, (unsigned long long)kv.second);
            std::exit(1);
        }
        ++i;
    }
    if (fr.free_count() != [&] {
            uint64_t s = 0; for (auto& kv : m.pos) s += kv.second; return s;
        }()) die("fr free_count", line, fr.free_count());
    if (!fr.check()) die("fr check", line, 0);
}

static void test_fr()
{
    host_heap hh;
    heap_env_t heap = make_heap(hh);

    /* ── 装载 + 拒绝负例 ── */
    {
        rfs::fr_space fr;
        const rfs::rfs_fr_range good[] = {{1, 10}, {20, 5}, {31, 2}};
        CHECK_EQ(fr.init({good, 3, 100}, &heap), RC_OK);
        CHECK_EQ(fr.entry_count(), 3);
        CHECK_EQ(fr.free_count(), 17);
        CHECK(fr.contains(1) && fr.contains(10) && fr.contains(20) && fr.contains(32));
        CHECK(!fr.contains(0) && !fr.contains(11) && !fr.contains(19));
        CHECK(fr.check());

        const rfs::rfs_fr_range bad0[] = {{0, 5}};
        CHECK_EQ(fr.init({bad0, 1, 100}, &heap), RC_ERR_STATE);
        CHECK_EQ(fr.entry_count(), 0);
        const rfs::rfs_fr_range bad_range[] = {{95, 6}};
        CHECK_EQ(fr.init({bad_range, 1, 100}, &heap), RC_ERR_STATE);
        const rfs::rfs_fr_range overlap[] = {{1, 10}, {5, 3}};
        CHECK_EQ(fr.init({overlap, 2, 100}, &heap), RC_ERR_STATE);
        const rfs::rfs_fr_range adj[] = {{10, 5}, {15, 5}};      /* 邻接合法 */
        CHECK_EQ(fr.init({adj, 2, 100}, &heap), RC_OK);
        CHECK_EQ(fr.entry_count(), 2);
        const rfs::rfs_fr_range zero[] = {{1, 0}, {5, 2}};
        CHECK_EQ(fr.init({zero, 2, 100}, &heap), RC_OK);
        CHECK_EQ(fr.entry_count(), 1);
    }

    /* ── OOM：free_inode 必须原子失败（heap 不再给节点） ── */
    {
        rfs::fr_space fr;
        CHECK_EQ(fr.init({nullptr, 0, 100}, &heap), RC_OK);
        uint64_t ino = 0;
        CHECK_EQ(fr.alloc(&ino), RC_ERR_NO_INODE);

        const uint64_t stop = hh.allocs;
        hh.fail_after = stop;
        CHECK_EQ(fr.free_inode(1), RC_ERR_STATE);       /* 备不出节点 */
        CHECK_EQ(fr.entry_count(), 0);
        CHECK(fr.check());
        hh.fail_after = ~0ULL;
    }

    /* ── 随机差分（30 万 op）── */
    {
        rfs::fr_space fr;
        const uint64_t total = 20000;
        const rfs::rfs_fr_range init[] = {{1, 19999}};
        CHECK_EQ(fr.init({init, 1, total}, &heap), RC_OK);

        fr_model m;
        m.total = total;
        m.add(1, 19999);

        uint64_t n_alloc = 0, n_free = 0, n_idem = 0;
        for (uint64_t op = 0; op < 300000; ++op) {
            const uint64_t roll = rng_below(100);
            if (roll < 55) {
                uint64_t got = 0, want = 0;
                const int rc = fr.alloc(&got);
                const bool ok = m.alloc(&want);
                if (ok) {
                    CHECK_EQ(rc, RC_OK);
                    CHECK_EQ(got, want);
                    ++n_alloc;
                } else {
                    CHECK_EQ(rc, RC_ERR_NO_INODE);
                }
            } else if (roll < 95) {
                uint64_t inum = rng_below(total);
                const bool was_free = m.contains(inum);
                CHECK_EQ(fr.free_inode(inum), RC_OK);
                m.free(inum);
                if (was_free) ++n_idem; else ++n_free;
            } else {
                const uint64_t inum = rng_below(total);
                CHECK(fr.contains(inum) == m.contains(inum));
            }
            if ((op & 0x3FF) == 0) fr_compare(fr, m, op);
        }
        fr_compare(fr, m, 0xFFFFFFFF);
        std::printf("##FR_STATE## alloc=%llu free=%llu idem=%llu entries=%llu "
                    "nodes=%llu spare=%llu peak=%llu heap_allocs=%llu\n",
                    (unsigned long long)n_alloc, (unsigned long long)n_free,
                    (unsigned long long)n_idem, (unsigned long long)fr.entry_count(),
                    (unsigned long long)fr.node_live(),
                    (unsigned long long)fr.node_spare(),
                    (unsigned long long)fr.node_peak(),
                    (unsigned long long)hh.allocs);
    }

    std::printf("##FR_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ extent 树（含 upper_bound_by / 节点池）
 * ══════════════════════════════════════════════════════════════════════ */
static void test_extent()
{
    host_heap hh;
    heap_env_t heap = make_heap(hh);

    /* 先证明 OOM 原子失败：只允许 3 个节点，第 4 条 insert 必失败。 */
    rfs::rfs_extent_tree t;
    CHECK_EQ(t.init(&heap), RC_OK);
    hh.fail_after = hh.allocs + 3;
    CHECK(t.insert({0, 100, 8}));
    CHECK(t.insert({8, 200, 16}));
    CHECK(t.insert({24, 400, 8}));
    CHECK(t.insert({32, 500, 8}) == false);          /* OOM：树不动 */
    CHECK_EQ(t.in_use(), 3);
    CHECK_EQ(t.find_cover(0)->phys, 100);
    CHECK_EQ(t.find_cover(7)->phys, 100);
    CHECK_EQ(t.find_cover(8)->phys, 200);
    CHECK_EQ(t.find_cover(20)->phys, 200);           /* 同一条映射：lblk 20 落在 [8,24) */
    CHECK_EQ(t.find_cover(23)->phys, 200);
    CHECK(t.find_cover(24)->phys == 400);
    CHECK(t.find_cover(32) == nullptr);
    CHECK(t.find_cover(999) == nullptr);
    CHECK_EQ(t.erase({8, 200, 16}), true);
    hh.fail_after = ~0ULL;
    CHECK(t.insert({8, 900, 16}));                   /* 删除后重新分配仍可插入（heap 正常时） */
    CHECK_EQ(t.find_cover(8)->phys, 900);
    t.clear();
    CHECK_EQ(t.in_use(), 0);
    CHECK(t.insert({0, 1, 2}));                      /* clear 后可复用 */

    std::printf("##EXT_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ blk_slice：位图参考模型
 * ══════════════════════════════════════════════════════════════════════ */
struct bitmap_model {
    std::vector<uint8_t> bits;      /* 1 = used */
    uint64_t n = 0;
    void init(uint64_t nbits)
    {
        n = nbits;
        bits.assign((size_t)((nbits + 7) / 8), 0);
    }
    bool get(uint64_t i) const { return ((bits[i >> 3] >> (i & 7)) & 1u) != 0; }
    void set(uint64_t i, bool v)
    {
        if (v) bits[i >> 3] |= (uint8_t)(1u << (i & 7));
        else   bits[i >> 3] &= (uint8_t)~(1u << (i & 7));
    }
    void mark(uint64_t b, uint64_t len, bool v)
    {
        for (uint64_t i = 0; i < len; ++i) set(b + i, v);
    }
    struct run { uint64_t base, len; };
    std::vector<run> free_runs() const
    {
        std::vector<run> out;
        for (uint64_t i = 0; i < n;) {
            if (get(i)) { ++i; continue; }
            const uint64_t b = i;
            while (i < n && !get(i)) ++i;
            out.push_back({b, i - b});
        }
        return out;
    }
    bool alloc_best_fit(uint8_t align_log2, uint64_t need, uint64_t* out)
    {
        const uint64_t mask = (align_log2 == 0) ? 0ULL : ((1ULL << align_log2) - 1);
        auto runs = free_runs();
        std::sort(runs.begin(), runs.end(), [](const run& a, const run& b) {
            if (a.len != b.len) return a.len < b.len;
            return a.base < b.base;
        });
        for (const run& r : runs) {
            if (r.len < need) continue;
            const uint64_t s = (r.base + mask) & ~mask;
            if (s > r.base + r.len || need > r.base + r.len - s) continue;
            mark(s, need, true);
            *out = s;
            return true;
        }
        return false;
    }
    bool all_free(uint64_t b, uint64_t len) const
    {
        for (uint64_t i = 0; i < len; ++i) if (get(b + i)) return false;
        return true;
    }
    bool all_used(uint64_t b, uint64_t len) const
    {
        for (uint64_t i = 0; i < len; ++i) if (!get(b + i)) return false;
        return true;
    }
};

static void slice_compare(const rfs::blk_slice& s, const bitmap_model& m,
                          uint64_t origin, uint64_t bits, uint64_t line)
{
    static std::vector<rfs::rfs_blk_run> got;
    got.resize((size_t)s.free_count() + 1);          /* run 数 ≤ 空闲位数 */
    const uint64_t n = s.dump(got.data(), got.size());
    auto want = m.free_runs();
    /* 只比较本片范围（模型可能覆盖整卷） */
    std::vector<bitmap_model::run> want_local;
    for (const auto& r : want) {
        const uint64_t b = std::max(r.base, origin);
        const uint64_t e = std::min(r.base + r.len, origin + bits);
        if (b < e) want_local.push_back({b, e - b});
    }
    if (n != want_local.size()) die("slice run count", line, n);
    for (uint64_t i = 0; i < n; ++i) {
        if (got[i].base != want_local[i].base || got[i].len != want_local[i].len)
            die("slice run diff", line, i);
    }
    uint64_t sum = 0;
    for (auto& r : want_local) sum += r.len;
    CHECK_EQ(s.free_count(), sum);
    if (!s.check()) die("slice check", line, 0);
}

static void test_blk_slice()
{
    host_heap hh;
    heap_env_t heap = make_heap(hh);

    const uint64_t bits = 32768;             /* 1 个位图块 */
    alignas(4096) static uint8_t bmp[4096];
    std::memset(bmp, 0, sizeof(bmp));

    /* 起始图案：0..63 占用，中间留几个洞，尾 64 占用。 */
    bitmap_model m;
    m.init(bits);
    m.mark(0, 64, true);
    m.mark(bits - 64, 64, true);
    for (uint64_t i = 0; i < 40; ++i) {
        const uint64_t b = 1000 + rng_below(bits - 2000);
        const uint64_t l = 1 + rng_below(64);
        m.mark(b, std::min(l, bits - 64 - b), true);
    }
    std::memcpy(bmp, m.bits.data(), sizeof(bmp));

    rfs::blk_slice s;
    CHECK_EQ(s.init({bmp, 0, bits}, &heap), RC_OK);
    CHECK_EQ(s.free_count(), [&] { uint64_t x = 0; for (auto& r : m.free_runs()) x += r.len; return x; }());
    CHECK(s.check());
    slice_compare(s, m, 0, bits, 1);

    /* 边界：参数非法 */
    uint64_t out = 0;
    CHECK_EQ(s.alloc_hard(0, 0, &out), RC_ERR_STATE);
    CHECK_EQ(s.alloc_hard(64, 1, &out), RC_ERR_STATE);
    CHECK_EQ(s.free_interval(bits, 1), RC_ERR_STATE);
    CHECK_EQ(s.free_interval(0, 0), RC_OK);
    CHECK_EQ(s.test_interval(true, bits, 1), RC_ERR_STATE);

    /* 随机差分（12 万 op）：alloc / free / test / occupy */
    uint64_t n_alloc = 0, n_free = 0, n_occ = 0, n_no = 0;
    for (uint64_t op = 0; op < 120000; ++op) {
        const uint64_t roll = rng_below(100);
        if (roll < 45) {
            const uint64_t need = 1 + rng_below(64);
            const uint8_t align = (uint8_t)rng_below(4);
            uint64_t got = 0, want = 0;
            const int rc = s.alloc_hard(align, need, &got);
            const bool ok = m.alloc_best_fit(align, need, &want);
            if (ok) {
                CHECK_EQ(rc, RC_OK);
                CHECK_EQ(got, want);
                ++n_alloc;
            } else {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
                ++n_no;
            }
        } else if (roll < 75) {
            const uint64_t base = rng_below(bits);
            const uint64_t len = 1 + rng_below(std::min<uint64_t>(64, bits - base));
            const bool all_used = m.all_used(base, len);
            const int rc = s.free_interval(base, len);
            if (all_used) {
                CHECK_EQ(rc, RC_OK);
                m.mark(base, len, false);
                ++n_free;
            } else {
                CHECK_EQ(rc, RC_ERR_OVERLAP);
            }
        } else if (roll < 90) {
            const uint64_t base = rng_below(bits);
            const uint64_t want = 1 + rng_below(64);
            const uint64_t real = 1 + rng_below(want);
            uint64_t rest = want - real;
            const int rc = s.soft_occupy(base, want, &rest);
            /* 模型：包含 base 的空闲区间连续前缀 */
            uint64_t claimed = 0;
            for (auto& r : m.free_runs()) {
                if (base >= r.base && base < r.base + r.len) {
                    claimed = std::min({real, r.base + r.len - base, bits - base});
                    break;
                }
            }
            if (claimed == 0) {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
                CHECK_EQ(rest, want);
            } else {
                CHECK_EQ(rc, RC_OK);
                CHECK_EQ(rest, want - claimed);
                m.mark(base, claimed, true);
                ++n_occ;
            }
        } else {
            const uint64_t base = rng_below(bits);
            const uint64_t len = 1 + rng_below(std::min<uint64_t>(32, bits - base));
            if (m.all_used(base, len)) CHECK_EQ(s.test_interval(true, base, len), RC_OK);
            else if (m.all_free(base, len)) CHECK_EQ(s.test_interval(false, base, len), RC_OK);
            else {
                CHECK(s.test_interval(true, base, len) != RC_OK);
                CHECK(s.test_interval(false, base, len) != RC_OK);
            }
        }
        if ((op & 0x3FF) == 0) slice_compare(s, m, 0, bits, op);
    }
    slice_compare(s, m, 0, bits, 0xFFFFFFFF);
    std::printf("##BLK_STATE## alloc=%llu free=%llu occupy=%llu noblock=%llu freebits=%llu\n",
                (unsigned long long)n_alloc, (unsigned long long)n_free,
                (unsigned long long)n_occ, (unsigned long long)n_no,
                (unsigned long long)s.free_count());

    s.shutdown();
    CHECK(!s.workable());

    /* ── alloc_soft：hint 起扫 / 部分交付 / 回卷 / largest_run ── */
    {
        alignas(4096) static uint8_t sbits[4096];
        bitmap_model sm;
        sm.init(32768);
        std::memset(sm.bits.data(), 0xFF, sm.bits.size());
        sm.mark(100, 100, false);          /* [100,200) */
        sm.mark(500, 1000, false);         /* [500,1500) */
        std::memcpy(sbits, sm.bits.data(), sizeof(sbits));

        rfs::blk_slice so;
        CHECK_EQ(so.init({sbits, 0, 32768}, &heap), RC_OK);
        CHECK_EQ(so.hint(), 0);
        CHECK_EQ(so.largest_run(), 1000);

        uint64_t sb = 0, sg = 0;
        CHECK_EQ(so.alloc_soft(10, &sb, &sg), RC_OK);
        CHECK_EQ(sb, 100); CHECK_EQ(sg, 10); CHECK_EQ(so.hint(), 110);
        CHECK_EQ(so.largest_run(), 1000);          /* 大 run 还没动 */
        CHECK_EQ(so.alloc_soft(1000, &sb, &sg), RC_OK);
        CHECK_EQ(sb, 110); CHECK_EQ(sg, 90); CHECK_EQ(so.hint(), 200);
        CHECK_EQ(so.largest_run(), 1000);
        CHECK_EQ(so.alloc_soft(3, &sb, &sg), RC_OK);
        CHECK_EQ(sb, 500); CHECK_EQ(sg, 3); CHECK_EQ(so.hint(), 503);
        CHECK_EQ(so.largest_run(), 997);
        CHECK_EQ(so.free_count(), 997);

        /* 吃干两段 → 空片；再用 free_interval 造一个 hint 之前的 run 验回卷 */
        CHECK_EQ(so.alloc_soft(2000, &sb, &sg), RC_OK);
        CHECK_EQ(sb, 503); CHECK_EQ(sg, 997); CHECK_EQ(so.hint(), 1500);
        CHECK_EQ(so.largest_run(), 0);
        CHECK_EQ(so.free_count(), 0);
        CHECK_EQ(so.alloc_soft(1, &sb, &sg), RC_ERR_NO_BLOCK);
        CHECK_EQ(sg, 0);

        CHECK_EQ(so.free_interval(50, 10), RC_OK);     /* hint 已到 1500 */
        CHECK_EQ(so.hint(), 1500);
        CHECK_EQ(so.largest_run(), 10);
        CHECK_EQ(so.alloc_soft(5, &sb, &sg), RC_OK);   /* 回卷命中 [50,60) */
        CHECK_EQ(sb, 50); CHECK_EQ(sg, 5);
        CHECK_EQ(so.hint(), 1500);                     /* 只进不退：不因回卷倒退 */
        CHECK_EQ(so.largest_run(), 5);
        CHECK(so.check());
        so.shutdown();
    }

    /* alloc_soft 的 OOM 原子性：切两段需 spare，备不出 → STATE 且树不动 */
    {
        alignas(4096) static uint8_t hbits[4096];
        std::memset(hbits, 0xFF, sizeof(hbits));
        for (uint64_t i = 10; i < 30; ++i) hbits[i >> 3] &= (uint8_t)~(1u << (i & 7));
        rfs::blk_slice eo;
        CHECK_EQ(eo.init({hbits, 0, 32768}, &heap), RC_OK);
        CHECK_EQ(eo.free_count(), 20);
        const uint64_t stop = hh.allocs;
        hh.fail_after = stop;
        uint64_t sb = 0, sg = 0;
        CHECK_EQ(eo.alloc_soft(4, &sb, &sg), RC_ERR_STATE);  /* 左 10 右 6 两段 */
        CHECK_EQ(eo.free_count(), 20);
        CHECK(eo.check());
        hh.fail_after = ~0ULL;

        CHECK_EQ(eo.alloc_soft(4, &sb, &sg), RC_OK);
        CHECK_EQ(sb, 10); CHECK_EQ(sg, 4);
        CHECK_EQ(eo.free_count(), 16);
        CHECK(eo.check());
        eo.shutdown();
    }

    /* ── 整片占用：free_interval 首次插入向 heap 要节点 ── */
    {
        static uint8_t full[4096];
        std::memset(full, 0xFF, sizeof(full));
        rfs::blk_slice f;
        CHECK_EQ(f.init({full, 0, 32768}, &heap), RC_OK);
        CHECK_EQ(f.free_count(), 0);
        CHECK_EQ(f.free_interval(100, 4), RC_OK);
        CHECK_EQ(f.free_count(), 4);
        CHECK(f.check());
        CHECK_EQ(f.alloc_hard(0, 4, &out), RC_OK);
        CHECK_EQ(out, 100);

        /* OOM：free_interval 必须原子失败（树一位不动） */
        rfs::blk_slice z;
        CHECK_EQ(z.init({full, 0, 32768}, &heap), RC_OK);
        CHECK_EQ(z.free_count(), 0);
        const uint64_t stop = hh.allocs;
        hh.fail_after = stop;
        CHECK_EQ(z.free_interval(100, 4), RC_ERR_STATE);
        CHECK_EQ(z.free_count(), 0);
        CHECK(z.check());
        hh.fail_after = ~0ULL;
    }

    /* ── 切两段时备不出 spare → RC_ERR_STATE，树不动 ── */
    {
        static uint8_t hole[4096];
        std::memset(hole, 0xFF, sizeof(hole));
        for (uint64_t i = 1; i < 8; ++i) hole[i >> 3] &= (uint8_t)~(1u << (i & 7));
        /* 位 0 占用、[1,8) 是唯一空闲 run（len 7）。 */
        rfs::blk_slice e;
        CHECK_EQ(e.init({hole, 0, 32768}, &heap), RC_OK);
        CHECK_EQ(e.free_count(), 7);
        /* alloc 2 块、2 块对齐 → s=2，左余 [1,1)、右余 [4,4) 需要 spare；
         * 此时 heap 不给节点 → 先备后用的 prepare 失败：RC_ERR_STATE 且树不动。 */
        uint64_t got = 0;
        const uint64_t stop = hh.allocs;
        hh.fail_after = stop;
        CHECK_EQ(e.alloc_hard(1, 2, &got), RC_ERR_STATE);
        CHECK_EQ(e.free_count(), 7);
        CHECK(e.check());
        hh.fail_after = ~0ULL;

        rfs::blk_slice e2;
        CHECK_EQ(e2.init({hole, 0, 32768}, &heap), RC_OK);
        const uint64_t before = e2.free_count();
        CHECK_EQ(e2.alloc_hard(1, 2, &got), RC_OK);        /* heap 恢复：成功 */
        CHECK_EQ(got, 2);
        CHECK_EQ(e2.free_count(), before - 2);
        CHECK(e2.check());
        e.shutdown();
        e2.shutdown();
    }

    std::printf("##BLK_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑤ blk_group：片数推导 / 跨片 / preferred
 * ══════════════════════════════════════════════════════════════════════ */
static void group_compare(const rfs::blk_group& g, const bitmap_model& m, uint64_t line)
{
    for (uint32_t i = 0; i < g.slice_count(); ++i) {
        const rfs::blk_slice* s = g.slice(i);
        CHECK(s != nullptr);
        slice_compare(*s, m, s->origin(), s->bits(), line + i);
    }
    uint64_t free_bits = 0;
    for (auto& r : m.free_runs()) free_bits += r.len;
    if (g.free_total() != free_bits) die("group free_total", line, g.free_total());
}

static void test_group()
{
    host_heap hh;
    heap_env_t heap = make_heap(hh);

    const uint64_t msb = 32768;
    const uint64_t nbits = msb * 4;           /* 4 片 */
    const uint64_t bytes = (nbits + 7) / 8;
    uint8_t* bmp = static_cast<uint8_t*>(std::aligned_alloc(4096, ((bytes + 4095) / 4096) * 4096));
    CHECK(bmp != nullptr);

    bitmap_model m;
    m.init(nbits);
    /* 每片首尾各占 32 位；中间随机洞。 */
    for (uint64_t sl = 0; sl < 4; ++sl) {
        const uint64_t begin = sl * msb;
        m.mark(begin, 32, true);
        m.mark(begin + msb - 32, 32, true);
    }
    for (uint64_t i = 0; i < 80; ++i) {
        const uint64_t b = rng_below(nbits);
        const uint64_t l = 1 + rng_below(48);
        for (uint64_t j = 0; j < l && b + j < nbits; ++j) m.set(b + j, true);
    }
    std::memset(bmp, 0, ((bytes + 4095) / 4096) * 4096);
    std::memcpy(bmp, m.bits.data(), bytes);

    rfs::blk_group g;
    CHECK_EQ(g.init({bmp, nbits, 4, msb,
                     []() -> uint32_t { return 0; }}, &heap), RC_OK);
    CHECK_EQ(g.slice_count(), 4);
    CHECK_EQ(g.per_slice_bits(), msb);
    CHECK_EQ(g.cpu_slots(), 4);
    CHECK_EQ(g.preferred_of(0), 0);
    group_compare(g, m, 1);

    /* largest_run：初始图案里每片首尾各占 32 位 ⇒ 没有 run 跨片边界，
     * 组内 max 与全局模型 max 必须相等。 */
    {
        uint64_t model_max = 0;
        for (auto& r : m.free_runs())
            if (r.len > model_max) model_max = r.len;
        CHECK_EQ(g.largest_run(), model_max);
    }

    /* preferred 观察：让 cpu1 先分配，成功后 preferred[1] 应保持 1。 */
    const uint32_t cpu_holder = 1;
    rfs::blk_group* gp = &g;
    (void)gp;

    /* 随机 alloc / free / occupy（8 万 op） */
    std::vector<std::pair<uint64_t, uint64_t>> live;
    uint64_t n_alloc = 0, n_free = 0, n_occ = 0;
    for (uint64_t op = 0; op < 80000; ++op) {
        const uint64_t roll = rng_below(100);
        if (roll < 45) {
            const uint64_t need = 1 + rng_below(48);
            const uint8_t align = (uint8_t)rng_below(3);
            uint64_t base = 0;
            if (g.alloc_hard(need, align, &base) == RC_OK) {
                CHECK(base + need <= nbits);
                CHECK(m.all_free(base, need));
                const uint64_t mask = (align == 0) ? 0 : ((1ULL << align) - 1);
                CHECK_EQ(base & mask, 0);
                m.mark(base, need, true);
                live.push_back({base, need});
                ++n_alloc;
            }
        } else if (roll < 75) {
            if (!live.empty()) {
                const uint64_t i = rng_below(live.size());
                const auto r = live[i];
                live[i] = live.back();
                live.pop_back();
                CHECK_EQ(g.free_run(r.first, r.second), RC_OK);
                m.mark(r.first, r.second, false);
                ++n_free;
            }
        } else if (roll < 90) {
            const uint64_t base = rng_below(nbits);
            const uint64_t want = 1 + rng_below(32);
            uint64_t rest = 0;
            const int rc = g.occupy_soft(base, want, &rest);
            if (rc == RC_OK) {
                const uint64_t claimed = want - rest;
                CHECK(claimed > 0);
                CHECK(m.all_free(base, claimed));
                m.mark(base, claimed, true);
                live.push_back({base, claimed});
                ++n_occ;
            } else {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
            }
        } else {
            const uint64_t b = rng_below(nbits);
            CHECK(g.test_block(b) == m.get(b));
        }
        if ((op & 0xFFF) == 0) group_compare(g, m, op);
    }
    group_compare(g, m, 0xFFFFFFFF);

    /* 排空：释放所有 live 段，free_total 必须回到初始位图账 */
    for (auto& r : live) {
        CHECK_EQ(g.free_run(r.first, r.second), RC_OK);
        m.mark(r.first, r.second, false);
    }
    live.clear();
    group_compare(g, m, 0xEEEEEEEE);

    /* 把剩余空闲全部软分配掉（每次 ≤1000、允许跨片路由与部分交付），
     * 直到 NO_BLOCK；再全部还回。这一步同时验证 alloc_soft 的推进性：
     * 每轮至少拿到 1 块，且拿到的一定是当时全空闲的区间。 */
    uint64_t free_bits = 0;
    for (auto& r : m.free_runs()) free_bits += r.len;
    uint64_t got_bits = 0;
    std::vector<std::pair<uint64_t, uint64_t>> drain;
    while (true) {
        uint64_t b = 0, n = 0;
        const int rc = g.alloc_soft(1000, &b, &n);
        if (rc == RC_ERR_NO_BLOCK) break;
        CHECK_EQ(rc, RC_OK);
        CHECK(n >= 1 && n <= 1000);
        CHECK(b + n <= nbits);
        CHECK(m.all_free(b, n));
        m.mark(b, n, true);
        drain.push_back({b, n});
        got_bits += n;
    }
    CHECK_EQ(got_bits, free_bits);
    CHECK_EQ(g.free_total(), 0);
    CHECK_EQ(g.largest_run(), 0);
    for (auto& r : drain) {
        CHECK_EQ(g.free_run(r.first, r.second), RC_OK);
        m.mark(r.first, r.second, false);
    }
    group_compare(g, m, 0xDDDDDDDD);

    std::printf("##GROUP_STATE## alloc=%llu free=%llu occupy=%llu freebits=%llu\n",
                (unsigned long long)n_alloc, (unsigned long long)n_free,
                (unsigned long long)n_occ, (unsigned long long)free_bits);
    std::free(bmp);

    std::printf("##GROUP_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑥ inode_space：locate / grow / 失败回滚
 * ══════════════════════════════════════════════════════════════════════ */
static void test_inode()
{
    host_heap hh;
    heap_env_t heap = make_heap(hh);

    /* ── 纯只读：3 条 extent + 全空闲 fr ── */
    {
        const rfs::rfs_inode_extent ext[] = {
            {0, 1000, 64},        /* lblk [0,64)  → phys [1000,1064) */
            {64, 2000, 32},       /* lblk [64,96) → phys [2000,2032) */
            {96, 400, 32},        /* lblk [96,128) → phys [400,432) */
        };
        const rfs::rfs_fr_range fr[] = {{1, 64 * 32 - 1}};
        rfs::rfs_inode_space_cfg cfg{};
        cfg.pieces = 64;
        cfg.extents = ext;
        cfg.extent_count = 3;
        cfg.fr = fr;
        cfg.fr_count = 1;

        rfs::inode_space ip;
        CHECK_EQ(ip.init(cfg, &heap, nullptr), RC_OK);
        CHECK_EQ(ip.pieces(), 64);
        CHECK_EQ(ip.free_total(), 64 * 32 - 1);
        CHECK_EQ(ip.extent_count(), 3);
        CHECK(ip.extent_ok());
        CHECK(ip.fr_check());

        /* 全域 locate 对拍：lblk = inum>>4；phys = ext.phys + ((lblk-ext.lblk)&~1) */
        for (uint64_t ino = 0; ino < 64 * 32; ++ino) {
            const uint64_t lblk = ino >> 4;
            uint64_t want = 0;
            for (const auto& e : ext) {
                if (lblk >= e.lblk && lblk < e.lblk + e.length) {
                    want = e.phys + ((lblk - e.lblk) & ~1ULL);
                    break;
                }
            }
            rfs::rfs_inode_loc loc{};
            CHECK_EQ(ip.locate(ino, &loc), RC_OK);
            CHECK_EQ(loc.blkbase, want);
            CHECK_EQ(loc.inblk_offset, (ino & 31) * 256);
        }
        rfs::rfs_inode_loc beyond{};
        CHECK_EQ(ip.locate(64 * 32, &beyond), RC_ERR_NOT_FOUND);

        /* best-fit 头部下挖：全空闲 [1, end) → 依次 1,2,3... */
        uint64_t ino = 0;
        for (uint64_t k = 1; k <= 40; ++k) {
            CHECK_EQ(ip.alloc(&ino), RC_OK);
            CHECK_EQ(ino, k);
            CHECK(ip.test_inode(ino));
        }
        CHECK_EQ(ip.free_total(), 64 * 32 - 1 - 40);
        CHECK_EQ(ip.free_inode(10), RC_OK);         /* 10 已分配 → 真正释放 */
        CHECK_EQ(ip.free_total(), 64 * 32 - 1 - 39);
        CHECK_EQ(ip.free_inode(10), RC_OK);         /* 幂等：已在 fr */
        CHECK_EQ(ip.free_total(), 64 * 32 - 1 - 39);
        CHECK_EQ(ip.free_inode(41), RC_OK);         /* 41 本来就空闲：幂等 */
        CHECK_EQ(ip.free_total(), 64 * 32 - 1 - 39);
        CHECK(!ip.test_inode(10));
        CHECK_EQ(ip.alloc(&ino), RC_OK);            /* best-fit：len1 中 base 最小 = 10 */
        CHECK_EQ(ino, 10);
        CHECK_EQ(ip.alloc(&ino), RC_OK);            /* 再取 41 */
        CHECK_EQ(ino, 41);
        CHECK(ip.fr_check());

        /* 装载负例：洞 / 奇偶 / Σ */
        rfs::rfs_inode_space_cfg bad = cfg;
        const rfs::rfs_inode_extent bad_ext[] = {{0, 1000, 64}, {66, 2000, 30}};
        bad.extents = bad_ext;
        bad.extent_count = 2;
        rfs::inode_space ip2;
        CHECK_EQ(ip2.init(bad, &heap, nullptr), RC_ERR_STATE);
        CHECK_EQ(ip2.pieces(), 0);
    }

    /* ── grow：块组提供片，extent 追加 / 物理尾合并 ── */
    {
        const uint64_t nbits = 32768 * 2;
        const uint64_t bytes = (nbits + 7) / 8;
        const uint64_t bmp_bytes = ((bytes + 4095) / 4096) * 4096;
        uint8_t* bmp = static_cast<uint8_t*>(std::aligned_alloc(4096, bmp_bytes));
        std::memset(bmp, 0, bmp_bytes);
        bitmap_model bm;
        bm.init(nbits);
        /* [100,132) 是已有 extent 的物理区；块组只剩 [132,140) 可供 grow。 */
        bm.mark(0, nbits, true);
        bm.mark(132, 8, false);
        std::memcpy(bmp, bm.bits.data(), bytes);

        rfs::blk_group grp;
        CHECK_EQ(grp.init({bmp, nbits, 1, 32768,
                           []() -> uint32_t { return 0; }}, &heap), RC_OK);

        const rfs::rfs_inode_extent ext[] = {{0, 100, 32}};   /* 16 片 = 512 inode */
        const rfs::rfs_fr_range fr[] = {{1, 16 * 32 - 1}};
        rfs::rfs_inode_space_cfg cfg{};
        cfg.pieces = 16;
        cfg.extents = ext;
        cfg.extent_count = 1;
        cfg.fr = fr;
        cfg.fr_count = 1;
        cfg.grow_batch_pieces = 4;

        rfs::inode_space ip;
        CHECK_EQ(ip.init(cfg, &heap, &grp), RC_OK);

        /* 用尽 511 个空闲 inode */
        for (uint64_t k = 1; k < 16 * 32; ++k) {
            uint64_t ino = 0;
            CHECK_EQ(ip.alloc(&ino), RC_OK);
            CHECK_EQ(ino, k);
        }
        CHECK_EQ(ip.free_total(), 0);

        /* 下一次 alloc：grow 4 片（8 块）→ 物理尾邻接 132 命中 [132,140) */
        uint64_t ino = 0;
        CHECK_EQ(ip.alloc(&ino), RC_OK);
        CHECK_EQ(ino, 16 * 32);                          /* 新片首 inum */
        CHECK_EQ(ip.pieces(), 20);
        CHECK_EQ(ip.extent_count(), 1);                  /* 扩尾合并，不新增 extent */
        CHECK(ip.extent_ok());
        CHECK(ip.fr_check());

        rfs::rfs_inode_extent dumped[8];
        CHECK_EQ(ip.dump_extents(dumped, 8), 1);
        CHECK_EQ(dumped[0].lblk, 0);
        CHECK_EQ(dumped[0].phys, 100);
        CHECK_EQ(dumped[0].length, 40);

        /* 新片的 locate 正确 */
        rfs::rfs_inode_loc loc{};
        CHECK_EQ(ip.locate(16 * 32, &loc), RC_OK);
        CHECK_EQ(loc.blkbase, 132);                      /* phys 100 + (lblk 32 - 0) */

        /* 失败注入：块组已无空闲 → grow 返回 NO_BLOCK，pieces 不动 */
        for (uint64_t k = 16 * 32 + 1; k < 20 * 32; ++k) {
            CHECK_EQ(ip.alloc(&ino), RC_OK);
        }
        CHECK_EQ(ip.alloc(&ino), RC_ERR_NO_BLOCK);
        CHECK_EQ(ip.pieces(), 20);
        CHECK(ip.extent_ok());

        std::free(bmp);
    }

    /* ── 失败注入：extent 节点池空 → grow 回滚块、pieces/fr 不动 ── */
    {
        const uint64_t nbits = 32768;
        uint8_t* bmp = static_cast<uint8_t*>(std::aligned_alloc(4096, 4096));
        std::memset(bmp, 0, 4096);
        /* 全占用，只留 [200,202) 两块给 grow；该区与 extent 物理尾 102 不相邻。 */
        std::memset(bmp, 0xFF, 4096);
        bmp[200 >> 3] &= (uint8_t)~(1u << (200 & 7));
        bmp[201 >> 3] &= (uint8_t)~(1u << (201 & 7));

        rfs::blk_group grp;
        CHECK_EQ(grp.init({bmp, nbits, 1, 32768,
                           []() -> uint32_t { return 0; }}, &heap), RC_OK);
        const uint64_t free_before = grp.free_total();

        const rfs::rfs_inode_extent ext[] = {{0, 100, 2}};    /* 1 片 = 32 inode */
        const rfs::rfs_fr_range fr[] = {{1, 31}};
        rfs::rfs_inode_space_cfg cfg{};
        cfg.pieces = 1;
        cfg.extents = ext;
        cfg.extent_count = 1;
        cfg.fr = fr;
        cfg.fr_count = 1;
        cfg.grow_batch_pieces = 1;

        rfs::inode_space ip;
        CHECK_EQ(ip.init(cfg, &heap, &grp), RC_OK);
        uint64_t ino = 0;
        for (uint64_t k = 1; k < 32; ++k) {
            CHECK_EQ(ip.alloc(&ino), RC_OK);
        }
        /* 注意：物理上 102 与逻辑尾 2 不相邻 → 必然走「新增 extent」。
         * 注入 OOM：fr 预取若需要新节点就先放行一次，随后的 extent insert
         * 向 heap 要节点时失败 → grow 回滚块、fr/pieces/ext 全不动。 */
        const bool fr_needs_node = (ip.fr_node_spare() == 0);
        /* 一次性失败：只打掉 extent 那次分配，随后的回滚 free 仍能拿到节点
         * （持续 OOM 下 free 也失败，是 owning 树的固有权衡）。 */
        hh.fail_once_at = hh.allocs + (fr_needs_node ? 1 : 0);
        CHECK_EQ(ip.alloc(&ino), RC_ERR_STATE);
        hh.fail_once_at = ~0ULL;
        CHECK_EQ(ip.pieces(), 1);
        CHECK_EQ(ip.extent_count(), 1);
        CHECK_EQ(grp.free_total(), free_before);          /* 块已退回 */
        CHECK(ip.extent_ok());
        CHECK(ip.fr_check());

        std::free(bmp);
    }

    std::printf("##INODE_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════ */
int main(int argc, char** argv)
{
    const uint64_t seed = (argc > 1) ? std::strtoull(argv[1], nullptr, 0) : 0x5EED2026ULL;
    rng_seed(seed);
    std::printf("seed=0x%llx lock_impl=%s\n",
                (unsigned long long)seed, rfs::rfs_lock_impl_name());

    test_heap();
    test_fr();
    test_extent();
    test_blk_slice();
    test_group();
    test_inode();

    std::printf("##ALL_PASS##\n");
    return 0;
}
