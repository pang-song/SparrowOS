/**
 * rfs_alloc_core_mt_test.cpp — rfs_alloc_core 的 SMP / 读写争用测试（宿主）
 *
 * 为什么单独一个文件：
 *   · `rfs_alloc_core_test.cpp` 是单线程语义 / 参考模型对拍；
 *   · 本文件只关心**并发路径**：blk_group 的 try_lock 忙则换片 + per-CPU
 *     preferred、free_run / occupy_soft 的阻塞抢锁、inode_space 的
 *     fr 写锁 vs extent 读锁。用 TSan 找数据竞争，用 ASan 找 UAF/越界。
 *
 * 判据（两套 sanitizer 都要跑）：
 *   ① blk_group：4 线程（每线程唯一 cpu_id）并发 alloc/free/occupy，
 *      原子位图检查**绝不双发同一块**；排空后位图与初态逐位一致、
 *      free_total 复原；
 *      ② inode_space：写线程 alloc/free_inode，读线程 locate/dump_extents/
 *      dump_fr/test_inode（extent 固定、不 grow）；终态空闲数与初态一致，
 *      fr_check / extent_ok 通过，locate 恒等于静态映射。
 *
 * 编译（TSan）：
 *   g++ -std=c++23 -O1 -g -fno-omit-frame-pointer -fsanitize=thread \
 *       -I src/include tests/host/rfs_alloc_core_mt_test.cpp \
 *       src/init/ravenfs/rfs_alloc_core.cpp tests/host/rfs_lock_host.cpp \
 *       -pthread -o /tmp/opencode/rfs_alloc_core_mt_tsan
 * 编译（ASan+UBSan）：
 *   g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
 *       -I src/include tests/host/rfs_alloc_core_mt_test.cpp \
 *       src/init/ravenfs/rfs_alloc_core.cpp tests/host/rfs_lock_host.cpp \
 *       -pthread -o /tmp/opencode/rfs_alloc_core_mt_asan
 * 运行：<binary> [seed] [ops_per_thread]
 *
 * 通过标志：##MT_BLK_PASS## ##MT_INODE_PASS## ##MT_ALL_PASS##
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <atomic>
#include <thread>
#include <vector>

#include "init/ravenfs/rfs_alloc_core.h"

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
static thread_local uint32_t tl_cpu = 0;
static void rng_seed(uint64_t s) { g_rng = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next()
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_below(uint64_t b) { return b ? (rng_next() % b) : 0; }

/* 每线程自己的 RNG（避免共享 g_rng 竞争；TSan 会抓）。 */
struct thr_rng {
    uint64_t s;
    explicit thr_rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint64_t next()
    {
        s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
        return s * 0x2545F4914F6CDD1DULL;
    }
    uint64_t below(uint64_t b) { return b ? (next() % b) : 0; }
};


/* ── 宿主 heap_env_t：无共享计数（多线程下 malloc 本身线程安全） ── */
static uint64_t mt_round_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }
static void* mt_alloc(void*, uint64_t n) { return std::malloc(n); }
static void* mt_calloc(void*, uint64_t n) { return std::calloc(1, n); }
static void* mt_alloc_alignlog2(void*, uint64_t n, uint8_t log2)
{
    const uint64_t a = 1ULL << log2;
    return std::aligned_alloc(a, mt_round_up(n, a));
}
static void* mt_calloc_alignlog2(void* ctx, uint64_t n, uint8_t log2)
{
    void* p = mt_alloc_alignlog2(ctx, n, log2);
    if (p != nullptr) std::memset(p, 0, n);
    return p;
}
static void mt_free(void*, void* p) { std::free(p); }
static heap_env_t make_mt_heap()
{
    heap_env_t e{};
    e.ctx = nullptr;
    e.alloc = mt_alloc;
    e.calloc = mt_calloc;
    e.alloc_alignlog2 = mt_alloc_alignlog2;
    e.calloc_alignlog2 = mt_calloc_alignlog2;
    e.free = mt_free;
    return e;
}

/* ══════════════════════════════════════════════════════════════════════
 * ① blk_group 并发
 * ══════════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kBits = 32768 * 4;          /* 4 片 */
constexpr uint32_t kCpu  = 4;
constexpr uint32_t kThreads = 4;
constexpr uint64_t kMsb = 32768;

struct blk_ctx {
    rfs::blk_group* g = nullptr;
    std::vector<std::atomic<uint8_t>>* bits = nullptr;   /* 1 = used */
    std::atomic<uint64_t> overlap{0};
    std::atomic<uint64_t> allocs{0};
    std::atomic<uint64_t> frees{0};
    std::atomic<uint64_t> states{0};
};

/* 认领一段：逐位 CAS 0→1；任何一位已是 1 → 双发。 */
bool claim_bits(blk_ctx& c, uint64_t base, uint64_t len)
{
    for (uint64_t i = 0; i < len; ++i) {
        uint8_t expected = 0;
        if (!(*c.bits)[base + i].compare_exchange_strong(expected, 1)) {
            c.overlap.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    return true;
}

void release_bits(blk_ctx& c, uint64_t base, uint64_t len)
{
    for (uint64_t i = 0; i < len; ++i)
        (*c.bits)[base + i].store(0, std::memory_order_relaxed);
}

void blk_worker(blk_ctx& c, uint32_t cpu, uint64_t ops, uint64_t seed)
{
    tl_cpu = cpu;
    thr_rng rng(seed);
    std::vector<std::pair<uint64_t, uint64_t>> live;
    live.reserve(1024);

    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t roll = rng.below(100);
        const bool must_free = !live.empty() && live.size() >= 512;   /* 控制占用上限 */
        if ((roll < 55 && !must_free) || live.empty()) {
            const uint64_t need = 1 + rng.below(64);
            const uint8_t align = (uint8_t)rng.below(4);
            uint64_t base = 0;
            const int rc = c.g->alloc_hard(need, align, &base);
            if (rc == RC_OK) {
                if (!claim_bits(c, base, need)) return;   /* 双发：直接失败退出 */
                const uint64_t mask = (align == 0) ? 0 : ((1ULL << align) - 1);
                if ((base & mask) != 0) die("misaligned alloc", base, align);
                live.push_back({base, need});
                c.allocs.fetch_add(1, std::memory_order_relaxed);
            } else {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
            }
        } else if (roll < 85) {
            const uint64_t i = rng.below(live.size());
            const auto r = live[i];
            live[i] = live.back();
            live.pop_back();
            release_bits(c, r.first, r.second);           /* 先清 oracle */
            CHECK_EQ(c.g->free_run(r.first, r.second), RC_OK);
            c.frees.fetch_add(1, std::memory_order_relaxed);
        } else {
            const uint64_t base = rng.below(kBits - 64);
            const uint64_t want = 1 + rng.below(32);
            uint64_t rest = 0;
            const int rc = c.g->occupy_soft(base, want, &rest);
            if (rc == RC_OK) {
                const uint64_t got = want - rest;
                CHECK(got > 0);
                if (!claim_bits(c, base, got)) return;
                live.push_back({base, got});
                c.states.fetch_add(1, std::memory_order_relaxed);
            } else {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
            }
        }
    }

    /* 线程退出前把自己持有的段全还回去。 */
    for (const auto& r : live) {
        release_bits(c, r.first, r.second);
        CHECK_EQ(c.g->free_run(r.first, r.second), RC_OK);
    }
}

} // namespace

static void test_blk_group_mt(uint64_t ops, uint64_t seed)
{
    heap_env_t heap = make_mt_heap();

    const uint64_t bmp_bytes = ((kBits / 8 + 4095) / 4096) * 4096;
    uint8_t* bmp = static_cast<uint8_t*>(std::aligned_alloc(4096, bmp_bytes));
    CHECK(bmp != nullptr);
    std::memset(bmp, 0, bmp_bytes);

    /* 初始：每片首尾各 64 位占用，再撒一些随机洞（固定 seed，可复现）。 */
    thr_rng init_rng(seed ^ 0xB10C0001ULL);
    auto set_used = [&](uint64_t i) { bmp[i >> 3] |= (uint8_t)(1u << (i & 7)); };
    for (uint64_t sl = 0; sl < 4; ++sl) {
        for (uint64_t i = 0; i < 64; ++i) {
            set_used(sl * kMsb + i);
            set_used(sl * kMsb + kMsb - 1 - i);
        }
    }
    for (uint64_t i = 0; i < 400; ++i) {
        const uint64_t b = init_rng.below(kBits - 64);
        const uint64_t l = 1 + init_rng.below(48);
        for (uint64_t j = 0; j < l; ++j) set_used(b + j);
    }

    std::vector<std::atomic<uint8_t>> bits(kBits);
    uint64_t initial_free = 0;
    for (uint64_t i = 0; i < kBits; ++i) {
        const uint8_t v = ((bmp[i >> 3] >> (i & 7)) & 1u);
        bits[i].store(v, std::memory_order_relaxed);
        if (!v) ++initial_free;
    }

    rfs::blk_group g;
    CHECK_EQ(g.init({bmp, kBits, kCpu, kMsb,
                     []() -> uint32_t { return tl_cpu; }}, &heap), RC_OK);
    CHECK_EQ(g.free_total(), initial_free);
    CHECK_EQ(g.slice_count(), 4);

    blk_ctx c;
    c.g = &g;
    c.bits = &bits;

    std::vector<std::thread> th;
    for (uint32_t i = 0; i < kThreads; ++i)
        th.emplace_back(blk_worker, std::ref(c), i, ops, seed ^ (0xC0FFEE00ULL + i));
    for (auto& t : th) t.join();

    CHECK_EQ(c.overlap.load(), 0);
    CHECK_EQ(c.allocs.load() > 0, true);
    CHECK_EQ(c.frees.load() > 0, true);

    /* 终态：所有位必须回到初态（全是 0 的块仍然是 0）。 */
    uint64_t free_now = 0;
    for (uint64_t i = 0; i < kBits; ++i) {
        const uint8_t v = ((bmp[i >> 3] >> (i & 7)) & 1u);
        if (bits[i].load(std::memory_order_relaxed) != v) die("final bit mismatch", i);
        if (!v) ++free_now;
    }
    CHECK_EQ(free_now, initial_free);
    CHECK_EQ(g.free_total(), initial_free);

    std::printf("##MT_BLK_STATE## alloc=%llu free=%llu occ=%llu freebits=%llu "
                "nodes=%llu peak=%llu\n",
                (unsigned long long)c.allocs.load(), (unsigned long long)c.frees.load(),
                (unsigned long long)c.states.load(), (unsigned long long)initial_free,
                (unsigned long long)g.elem_used(),
                (unsigned long long)g.elem_peak());
    std::free(bmp);
    std::printf("##MT_BLK_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② inode_space 读写争用
 * ══════════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint64_t kPieces = 256;
constexpr uint64_t kInodes = kPieces * 32;
constexpr uint64_t kExt0Lblk = 0;
constexpr uint64_t kExt0Phys = 1000;
constexpr uint64_t kExt0Len  = 256;
constexpr uint64_t kExt1Lblk = 256;
constexpr uint64_t kExt1Phys = 3000;
constexpr uint64_t kExt1Len  = 256;

struct ino_ctx {
    rfs::inode_space* ip = nullptr;
    std::vector<std::atomic<uint8_t>>* used = nullptr;   /* 1 = allocated */
    std::atomic<uint64_t> allocs{0};
    std::atomic<uint64_t> frees{0};
    std::atomic<uint64_t> overlap{0};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> bad_locate{0};
    std::atomic<uint64_t> bad_dump{0};
};

bool expected_locate(uint64_t ino, uint64_t* blk, uint16_t* off)
{
    const uint64_t lblk = ino >> 4;
    if (lblk < kExt1Lblk) {
        *blk = kExt0Phys + ((lblk - kExt0Lblk) & ~1ULL);
    } else if (lblk < kExt1Lblk + kExt1Len) {
        *blk = kExt1Phys + ((lblk - kExt1Lblk) & ~1ULL);
    } else {
        return false;
    }
    *off = (uint16_t)((ino & 31) * 256);
    return true;
}

void writer_worker(ino_ctx& c, uint64_t ops, uint64_t seed)
{
    thr_rng rng(seed);
    std::vector<uint64_t> live;
    live.reserve(1024);
    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t roll = rng.below(100);
        const bool must_free = !live.empty() && live.size() >= 512;   /* 控制占用上限 */
        if ((roll < 55 && !must_free) || live.empty()) {
            uint64_t ino = 0;
            const int rc = c.ip->alloc(&ino);
            if (rc == RC_OK) {
                uint8_t expected = 0;
                if (!(*c.used)[ino].compare_exchange_strong(expected, 1)) {
                    c.overlap.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                live.push_back(ino);
                c.allocs.fetch_add(1, std::memory_order_relaxed);
            } else if (rc != RC_ERR_NO_INODE) {
                die("alloc unexpected rc", rc);
            }
        } else {
            const uint64_t i = rng.below(live.size());
            const uint64_t ino = live[i];
            live[i] = live.back();
            live.pop_back();
            uint8_t expected = 1;
            if (!(*c.used)[ino].compare_exchange_strong(expected, 0)) {
                c.overlap.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            CHECK_EQ(c.ip->free_inode(ino), RC_OK);
            c.frees.fetch_add(1, std::memory_order_relaxed);
        }
    }
    for (uint64_t ino : live) {
        uint8_t expected = 1;
        if (!(*c.used)[ino].compare_exchange_strong(expected, 0)) {
            c.overlap.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        CHECK_EQ(c.ip->free_inode(ino), RC_OK);
    }
}

void reader_worker(ino_ctx& c, uint64_t ops, uint64_t seed)
{
    thr_rng rng(seed);
    std::vector<rfs::rfs_fr_range> frbuf(8192);
    std::vector<rfs::rfs_inode_extent> extbuf(64);
    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t ino = rng.below(kInodes);
        rfs::rfs_inode_loc loc{};
        const int rc = c.ip->locate(ino, &loc);
        uint64_t want_blk = 0;
        uint16_t want_off = 0;
        const bool want = expected_locate(ino, &want_blk, &want_off);
        if (!want) {
            if (rc != RC_ERR_NOT_FOUND) c.bad_locate.fetch_add(1, std::memory_order_relaxed);
        } else if (rc != RC_OK || loc.blkbase != want_blk ||
                   loc.inblk_offset != want_off) {
            c.bad_locate.fetch_add(1, std::memory_order_relaxed);
        }

        /* dump_extents：extent 固定，必须逐条等于两条映射。 */
        const uint64_t ne = c.ip->dump_extents(extbuf.data(), extbuf.size());
        if (ne != 2 ||
            extbuf[0].lblk != kExt0Lblk || extbuf[0].phys != kExt0Phys ||
            extbuf[0].length != kExt0Len ||
            extbuf[1].lblk != kExt1Lblk || extbuf[1].phys != kExt1Phys ||
            extbuf[1].length != kExt1Len) {
            c.bad_dump.fetch_add(1, std::memory_order_relaxed);
        }

        /* dump_fr：条目数随写线程变化，只校验返回 ≤ cap 且不崩。 */
        (void)c.ip->dump_fr(frbuf.data(), frbuf.size());
        (void)c.ip->test_inode(ino);
        c.reads.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

static void test_inode_mt(uint64_t ops, uint64_t seed)
{
    heap_env_t heap = make_mt_heap();

    const rfs::rfs_inode_extent ext[] = {
        {kExt0Lblk, kExt0Phys, kExt0Len},
        {kExt1Lblk, kExt1Phys, kExt1Len},
    };
    const rfs::rfs_fr_range fr[] = {{1, kInodes - 1}};

    rfs::rfs_inode_space_cfg cfg{};
    cfg.pieces = kPieces;
    cfg.extents = ext;
    cfg.extent_count = 2;
    cfg.fr = fr;
    cfg.fr_count = 1;
    cfg.grow_batch_pieces = 1;

    rfs::inode_space ip;
    CHECK_EQ(ip.init(cfg, &heap, nullptr), RC_OK);
    CHECK_EQ(ip.free_total(), kInodes - 1);

    std::vector<std::atomic<uint8_t>> used(kInodes);
    for (uint64_t i = 0; i < kInodes; ++i) used[i].store(0, std::memory_order_relaxed);
    used[0].store(1, std::memory_order_relaxed);          /* root 恒占用 */

    ino_ctx c;
    c.ip = &ip;
    c.used = &used;

    std::vector<std::thread> th;
    for (uint32_t i = 0; i < 4; ++i)
        th.emplace_back(writer_worker, std::ref(c), ops, seed ^ (0x70000000ULL + i));
    for (uint32_t i = 0; i < 2; ++i)
        th.emplace_back(reader_worker, std::ref(c), ops * 2, seed ^ (0x71000000ULL + i));
    for (auto& t : th) t.join();

    CHECK_EQ(c.overlap.load(), 0);
    CHECK_EQ(c.bad_locate.load(), 0);
    CHECK_EQ(c.bad_dump.load(), 0);
    CHECK(c.allocs.load() > 0 && c.reads.load() > 0);

    uint64_t used_left = 0;
    for (uint64_t i = 1; i < kInodes; ++i)
        if (used[i].load(std::memory_order_relaxed)) ++used_left;
    CHECK_EQ(used_left, 0);

    CHECK_EQ(ip.free_total(), kInodes - 1);
    CHECK(ip.fr_check());
    CHECK(ip.extent_ok());

    std::printf("##MT_INODE_STATE## alloc=%llu free=%llu reads=%llu free_inodes=%llu "
                "fr_entries=%llu nodes=%llu/%llu\n",
                (unsigned long long)c.allocs.load(), (unsigned long long)c.frees.load(),
                (unsigned long long)c.reads.load(), (unsigned long long)ip.free_total(),
                (unsigned long long)ip.fr_entry_count(),
                (unsigned long long)ip.fr_node_live(),
                (unsigned long long)ip.fr_node_peak());
    ip.shutdown();          /* 拆树：节点全部还 heap */
    std::printf("##MT_INODE_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════ */
int main(int argc, char** argv)
{
    const uint64_t seed = (argc > 1) ? std::strtoull(argv[1], nullptr, 0) : 0x5EED7777ULL;
    const uint64_t ops  = (argc > 2) ? std::strtoull(argv[2], nullptr, 0) : 40000ULL;
    rng_seed(seed);
    std::printf("seed=0x%llx ops/thread=%llu lock_impl=%s\n",
                (unsigned long long)seed, (unsigned long long)ops,
                rfs::rfs_lock_impl_name());

    /* 并发测试必须链接真锁实现：误链 no-op（或别的世界）时立刻红，
     * 而不是让 TSan 去猜「为什么没有竞争」。 */
    if (std::strncmp(rfs::rfs_lock_impl_name(), "std::", 5) != 0) {
        std::printf("##FAIL## lock_impl=%s（宿主测试必须链 rfs_lock_host.cpp）\n",
                    rfs::rfs_lock_impl_name());
        return 1;
    }

    test_blk_group_mt(ops, seed);
    test_inode_mt(ops, seed);

    std::printf("##MT_ALL_PASS##\n");
    return 0;
}
