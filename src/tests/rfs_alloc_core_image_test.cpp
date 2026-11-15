/**
 * rfs_alloc_core_image_test.cpp — 用真实碎片镜像做 rfs_alloc_core 的靶场（只读）
 *
 * 目的（与 rfs_alloc_core_test.cpp 分工）：
 *   · 合成单测证明「算法 = 参考模型」；
 *   · 本文件证明「实现吃真实盘面状态」：位图极性/偏移、片几何、4K 对齐、
 *     inode extent / fr 坐标、真实碎片分布下的元素区容量。
 *
 * 做法：
 *   ① 用现有 rfs::mount 只读解析镜像（不写盘；fake_device 只开 O_RDONLY，
 *      mount 的生命周期回写会失败并降级，符合其契约）；
 *   ② 读出整卷位图 / iplane extents / fr 快照，喂给 blk_group / inode_space；
 *   ③ 逐片 dump 与盘上位图逐位对拍；extent/fr/locate 与现有解析逐条对拍；
 *   ④ 在真实位图上跑随机 alloc/free/occupy，用位图 oracle 查双发；
 *   ⑤ 打印 E_blk / E_ext / E_fr / 池高水位，给 §6.4 的元素区容量标定。
 *
 * 编译（宿主；镜像只读，不需要 ASAN 才能跑，但建议开）：
 *   g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
 *       -DUSER_MODE -I src/include src/tests/rfs_alloc_core_image_test.cpp \
 *       src/init/ravenfs/rfs_io.cpp src/init/ravenfs/rfs_mount.cpp \
 *       src/init/ravenfs/rfs_iplane.cpp src/init/ravenfs/rfs_nameplane.cpp \
 *       src/init/ravenfs/rfs_alloc.cpp src/init/ravenfs/rfs_dentry.cpp \
 *       src/init/ravenfs/rfs_file.cpp src/init/ravenfs/rfs_extent.cpp \
 *       src/init/ravenfs/entity.cpp src/init/ravenfs/rfs_alloc_core.cpp \
 *       src/utils/crc32.cpp -pthread -o /tmp/opencode/rfs_alloc_core_image_test
 *
 * 运行：
 *   /tmp/opencode/rfs_alloc_core_image_test <image> [ops] [cpu_slots]
 *   建议先在 /tmp 上 mkfs 一个 256MiB 小镜像冒烟，再用 32GiB GTAV 碎片盘。
 *
 * 通过标志：##IMG_LAYOUT## ##IMG_BLK_PASS## ##IMG_INODE_PASS## ##IMG_GROW_PASS## ##IMG_ALL_PASS##
 */
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "init/core_hardwares/block_device.h"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_alloc_core.h"

namespace {

constexpr uint64_t host_lbs = 4096;

/* ── 只读 fake device：镜像文件当裸盘；O_RDONLY 保证测试绝不写盘 ── */
class fake_device : public blk::device {
public:
    explicit fake_device(const char* path)
    {
        fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) return;
        const off_t end = ::lseek(fd_, 0, SEEK_END);
        if (end < 0) { ::close(fd_); fd_ = -1; return; }
        bytes_ = (uint64_t)end;
    }
    ~fake_device() override { if (fd_ >= 0) ::close(fd_); }
    bool valid() const { return fd_ >= 0; }

    const char* name() const override { return "rfs-alloc-core-image"; }
    uint32_t logical_block_size() const override { return (uint32_t)host_lbs; }
    uint64_t block_count() const override { return bytes_ / host_lbs; }
    uint32_t dma_alignment() const override { return (uint32_t)host_lbs; }
    uint64_t max_transfer_bytes() const override { return 1ull << 20; }
    bool flush_supported() const override { return false; }
    bool discard_supported() const override { return false; }

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (lba > block_count() || count > block_count() - lba)
            return blk::result(blk::status::out_of_range);
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t got = ::pread(fd_, reinterpret_cast<void*>((uintptr_t)pa), bytes,
                                    (off_t)(lba * host_lbs));
        if (got != (ssize_t)bytes) return blk::result(blk::status::io_error);
        return blk::result{};
    }
    blk::result write(uint64_t, uint64_t, uint64_t) override
    {
        return blk::result(blk::status::io_error);   /* 只读：写必失败 */
    }
    blk::result flush() override { return blk::result{}; }
    blk::result discard(uint64_t, uint64_t) override
    { return blk::result(blk::status::unsupported); }
    blk::result write_zeroes(uint64_t, uint64_t) override
    { return blk::result(blk::status::unsupported); }

private:
    int      fd_ = -1;
    uint64_t bytes_ = 0;
};

} // namespace

/* ── 宿主平台钩子：VA 当 PA（同 ravenfs_trimmed_selftest）── */
namespace rfs {
void platform_time_now(wall_clock_point_t* out)
{
    if (out == nullptr) return;
    struct timespec ts {};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) { out->posix_s = 0; out->nanoseconds = 0; return; }
    out->posix_s = (uint64_t)ts.tv_sec;
    out->nanoseconds = (uint32_t)ts.tv_nsec;
}
bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out)
{
    if (out == nullptr || bytes == 0) return false;
    *out = dma_mem{};
    uint64_t a = align ? align : 4096;
    if (a < 4096) a = 4096;
    const uint64_t rounded = (bytes + a - 1) / a * a;
    void* p = std::aligned_alloc((size_t)a, (size_t)rounded);
    if (p == nullptr) return false;
    memset(p, 0, (size_t)rounded);
    out->va = p; out->pa = (uint64_t)(uintptr_t)p; out->bytes = rounded;
    return true;
}
void platform_dma_free(dma_mem m) { if (m.valid()) std::free(m.va); }
void platform_log(const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("[rfs] "); vprintf(fmt, ap); printf("\n");
    va_end(ap);
}
} // namespace rfs

namespace {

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
static thread_local uint32_t img_tl_cpu = 0;
static void rng_seed(uint64_t s) { g_rng = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next()
{
    g_rng ^= g_rng >> 12; g_rng ^= g_rng << 25; g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_below(uint64_t b) { return b ? (rng_next() % b) : 0; }

static inline uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

struct run { uint64_t base, len; };

static inline bool bit_get(const uint8_t* bm, uint64_t i)
{
    return ((bm[i >> 3] >> (i & 7)) & 1u) != 0;
}
static inline void bit_set(uint8_t* bm, uint64_t i)
{
    bm[i >> 3] |= (uint8_t)(1u << (i & 7));
}
static inline void bit_clear(uint8_t* bm, uint64_t i)
{
    bm[i >> 3] &= (uint8_t)~(1u << (i & 7));
}

/* 与 blk_group::init 同式（只做规划/统计，不建对象）。 */
struct plan { uint32_t n; uint64_t per; };
static plan plan_slices(uint64_t nbits, uint32_t cpu_slots, uint64_t msb)
{
    if (cpu_slots == 0) cpu_slots = 1;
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
    return plan{(uint32_t)n, per};
}

static std::vector<run> bitmap_runs(const uint8_t* bm, uint64_t nbits,
                                    uint64_t begin, uint64_t end)
{
    std::vector<run> out;
    for (uint64_t i = begin; i < end;) {
        if (bit_get(bm, i)) { ++i; continue; }
        const uint64_t b = i;
        while (i < end && !bit_get(bm, i)) ++i;
        out.push_back({b, i - b});
    }
    return out;
}

static uint64_t bitmap_free(const uint8_t* bm, uint64_t nbits, uint64_t begin, uint64_t end)
{
    uint64_t n = 0;
    for (uint64_t i = begin; i < end; ++i) if (!bit_get(bm, i)) ++n;
    return n;
}

/* ── 真实镜像上的 SMP 相位：原子位图 oracle + 每线程唯一 cpu_id ── */
struct img_mt_ctx {
    rfs::blk_group* g = nullptr;
    uint64_t nbits = 0;
    std::vector<std::atomic<uint8_t>>* bits = nullptr;
    std::atomic<uint64_t> overlap{0};
    std::atomic<uint64_t> allocs{0};
    std::atomic<uint64_t> frees{0};
    std::atomic<uint64_t> occ{0};
};

static bool img_claim(img_mt_ctx& c, uint64_t base, uint64_t len)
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
static void img_release(img_mt_ctx& c, uint64_t base, uint64_t len)
{
    for (uint64_t i = 0; i < len; ++i)
        (*c.bits)[base + i].store(0, std::memory_order_relaxed);
}

static void img_blk_worker(img_mt_ctx& c, uint32_t cpu, uint64_t ops, uint64_t seed)
{
    img_tl_cpu = cpu;
    uint64_t st = seed ? seed : 1;
    auto rnd = [&]() { st ^= st >> 12; st ^= st << 25; st ^= st >> 27;
                        return st * 0x2545F4914F6CDD1DULL; };
    std::vector<std::pair<uint64_t, uint64_t>> live;
    live.reserve(2048);
    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t roll = rnd() % 100;
        const bool must_free = !live.empty() && live.size() >= 2048;
        if ((roll < 55 && !must_free) || live.empty()) {
            const uint64_t need = 1 + rnd() % 64;
            const uint8_t align = (uint8_t)(rnd() % 4);
            uint64_t base = 0;
            const int rc = c.g->alloc_hard(need, align, &base);
            if (rc == RC_OK) {
                if (!img_claim(c, base, need)) return;
                live.push_back({base, need});
                c.allocs.fetch_add(1, std::memory_order_relaxed);
            } else if (rc != RC_ERR_NO_BLOCK) {
                die("image mt alloc rc", rc, 0);
            }
        } else if (roll < 85) {
            const uint64_t i = rnd() % live.size();
            const auto r = live[i];
            live[i] = live.back();
            live.pop_back();
            img_release(c, r.first, r.second);
            CHECK_EQ(c.g->free_run(r.first, r.second), RC_OK);
            c.frees.fetch_add(1, std::memory_order_relaxed);
        } else {
            const uint64_t base = rnd() % (c.nbits - 64);
            const uint64_t want = 1 + rnd() % 32;
            uint64_t rest = 0;
            const int rc = c.g->occupy_soft(base, want, &rest);
            if (rc == RC_OK) {
                const uint64_t got = want - rest;
                if (!img_claim(c, base, got)) return;
                live.push_back({base, got});
                c.occ.fetch_add(1, std::memory_order_relaxed);
            } else if (rc != RC_ERR_NO_BLOCK) {
                die("image mt occupy rc", rc, 0);
            }
        }
    }
    for (const auto& r : live) {
        img_release(c, r.first, r.second);
        CHECK_EQ(c.g->free_run(r.first, r.second), RC_OK);
    }
}

/* ══════════════════════════════════════════════════════════════════════
 * ① block 组：整卷位图 → 片几何 / 逐片对拍 / 随机 ops / 元素区标定
 * ══════════════════════════════════════════════════════════════════════ */
static void block_suite(const uint8_t* bm_src, uint64_t nbits, uint64_t bm_bytes,
                        uint32_t cpu_slots, uint64_t ops)
{
    const uint64_t msb = 32768;   /* 1 个盘上位图块 = 4K = 32768 bit */

    const plan p = plan_slices(nbits, cpu_slots, msb);
    uint64_t e_blk = 0;
    uint64_t max_run = 0;
    uint64_t max_runs_i = 0;
    std::vector<uint64_t> runs_i(p.n, 0);
    for (uint32_t i = 0; i < p.n; ++i) {
        const uint64_t begin = (uint64_t)i * p.per;
        const uint64_t end = std::min<uint64_t>(begin + p.per, nbits);
        const auto rs = bitmap_runs(bm_src, nbits, begin, end);
        runs_i[i] = rs.size();
        e_blk += rs.size();
        max_runs_i = std::max<uint64_t>(max_runs_i, rs.size());
        for (const auto& r : rs) max_run = std::max(max_run, r.len);
    }
    const uint64_t free_all = bitmap_free(bm_src, nbits, 0, nbits);

    /* 每片统一 slack（接口是标量）：4× 最大片 run 数 + 1024，足够测高水位。 */
    const uint64_t slack = std::max<uint64_t>(max_runs_i * 4 + 1024, ops + 4096);
    const uint64_t cap_expect = e_blk + (uint64_t)p.n * slack;

    const uint64_t region_bytes = round_up(
        bm_bytes + (uint64_t)p.n * sizeof(rfs::blk_slice) +
        (uint64_t)cpu_slots * sizeof(uint32_t) +
        cap_expect * sizeof(rfs::rfs_blk_elem) + 8u * 1024 * 1024, 4096);
    uint8_t* region_mem = static_cast<uint8_t*>(std::aligned_alloc(4096, region_bytes));
    CHECK(region_mem != nullptr);
    rfs::rfs_elem_region region;
    region.attach(region_mem, region_bytes);

    uint8_t* bm = static_cast<uint8_t*>(region.alloc(bm_bytes, 4096));
    CHECK(bm != nullptr);
    std::memcpy(bm, bm_src, bm_bytes);

    rfs::blk_group g;
    CHECK_EQ(g.init({bm, nbits, cpu_slots, msb, nullptr,
                     /*slack*/ 0}, &region), RC_OK);   /* 先按「每片 runs+0」建，随后看容量 */
    /* 上面 slack=0 只能建精确初始树；为了后续切分，实际容量会不够。
     * 因此这里只做对拍，随机 ops 用第二个带 slack 的组。 */
    CHECK_EQ(g.free_total(), free_all);
    CHECK_EQ(g.slice_count(), p.n);
    CHECK_EQ(g.per_slice_bits(), p.per);

    for (uint32_t i = 0; i < p.n; ++i) {
        const rfs::blk_slice* s = g.slice(i);
        CHECK(s != nullptr);
        const uint64_t begin = s->origin();
        const uint64_t end = begin + s->bits();
        auto want = bitmap_runs(bm, nbits, begin, end);
        std::vector<rfs::rfs_blk_run> got(s->free_count() + 1);
        const uint64_t n = s->dump(got.data(), got.size());
        CHECK_EQ(n, want.size());
        for (uint64_t k = 0; k < n; ++k) {
            CHECK_EQ(got[k].base, want[k].base);
            CHECK_EQ(got[k].len, want[k].len);
        }
        CHECK(s->check());
    }

    std::printf("##IMG_LAYOUT## nbits=%llu bitmap_bytes=%llu slices=%u per=%llu "
                "E_blk=%llu max_run=%llu free_bits=%llu\n",
                (unsigned long long)nbits, (unsigned long long)bm_bytes,
                p.n, (unsigned long long)p.per,
                (unsigned long long)e_blk, (unsigned long long)max_run,
                (unsigned long long)free_all);

    /* 随机 ops 组：带 4× slack + 1024/片；位图 oracle 检测双发。 */
    const uint64_t region2_bytes = round_up(
        bm_bytes + (uint64_t)p.n * sizeof(rfs::blk_slice) +
        (uint64_t)cpu_slots * sizeof(uint32_t) +
        cap_expect * sizeof(rfs::rfs_blk_elem) + 8u * 1024 * 1024, 4096);
    uint8_t* region2_mem = static_cast<uint8_t*>(std::aligned_alloc(4096, region2_bytes));
    CHECK(region2_mem != nullptr);
    rfs::rfs_elem_region region2;
    region2.attach(region2_mem, region2_bytes);
    uint8_t* bm2 = static_cast<uint8_t*>(region2.alloc(bm_bytes, 4096));
    CHECK(bm2 != nullptr);
    std::memcpy(bm2, bm_src, bm_bytes);

    rfs::blk_group g2;
    CHECK_EQ(g2.init({bm2, nbits, cpu_slots, msb,
                      []() -> uint32_t { return img_tl_cpu; }, slack}, &region2), RC_OK);
    std::printf("##IMG_BLK_POOL## cap_expected=%llu cap_actual=%llu "
                "elem=%llu slice=%llu\n",
                (unsigned long long)cap_expect,
                (unsigned long long)g2.elem_capacity(),
                (unsigned long long)sizeof(rfs::rfs_blk_elem),
                (unsigned long long)sizeof(rfs::blk_slice));

    /* oracle = bm_src 的可写副本（1 = used）。 */
    std::vector<uint8_t> oracle(bm_bytes);
    std::memcpy(oracle.data(), bm_src, bm_bytes);

    std::vector<std::pair<uint64_t, uint64_t>> live;
    live.reserve(8192);
    uint64_t allocs = 0, frees = 0, occ = 0, noblock = 0;

    auto oracle_all_free = [&](uint64_t b, uint64_t l) {
        for (uint64_t i = 0; i < l; ++i) if (bit_get(oracle.data(), b + i)) return false;
        return true;
    };
    auto oracle_mark = [&](uint64_t b, uint64_t l, bool used) {
        for (uint64_t i = 0; i < l; ++i) {
            if (used) bit_set(oracle.data(), b + i);
            else      bit_clear(oracle.data(), b + i);
        }
    };

    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t roll = rng_below(100);
        const bool must_free = !live.empty() && live.size() >= 4096;
        if ((roll < 50 && !must_free) || live.empty()) {
            const uint64_t need = 1 + rng_below(64);
            const uint8_t align = (uint8_t)rng_below(4);
            uint64_t base = 0;
            const int rc = g2.alloc_hard(need, align, &base);
            if (rc == RC_OK) {
                CHECK(base + need <= nbits);
                const uint64_t mask = (align == 0) ? 0 : ((1ULL << align) - 1);
                CHECK_EQ(base & mask, 0);
                if (!oracle_all_free(base, need)) die("block double alloc", base, need);
                oracle_mark(base, need, true);
                live.push_back({base, need});
                ++allocs;
            } else {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
                ++noblock;
            }
        } else if (roll < 85) {
            const uint64_t i = rng_below(live.size());
            const auto r = live[i];
            live[i] = live.back();
            live.pop_back();
            oracle_mark(r.first, r.second, false);
            CHECK_EQ(g2.free_run(r.first, r.second), RC_OK);
            ++frees;
        } else {
            const uint64_t base = rng_below(nbits - 64);
            const uint64_t want = 1 + rng_below(32);
            uint64_t rest = 0;
            const int rc = g2.occupy_soft(base, want, &rest);
            if (rc == RC_OK) {
                const uint64_t got = want - rest;
                CHECK(got > 0);
                if (!oracle_all_free(base, got)) die("block occupy overlap", base, got);
                oracle_mark(base, got, true);
                live.push_back({base, got});
                ++occ;
            } else {
                CHECK_EQ(rc, RC_ERR_NO_BLOCK);
            }
        }

        if ((op & 0x1FFF) == 0) {
            /* 周期重建：逐片 dump 必须与 oracle 的极大 free run 完全一致。 */
            for (uint32_t si = 0; si < g2.slice_count(); ++si) {
                const rfs::blk_slice* s = g2.slice(si);
                const uint64_t begin = s->origin();
                const uint64_t end = begin + s->bits();
                auto want = bitmap_runs(oracle.data(), nbits, begin, end);
                std::vector<rfs::rfs_blk_run> got(s->free_count() + 1);
                const uint64_t n = s->dump(got.data(), got.size());
                CHECK_EQ(n, want.size());
                for (uint64_t k = 0; k < n; ++k) {
                    CHECK_EQ(got[k].base, want[k].base);
                    CHECK_EQ(got[k].len, want[k].len);
                }
            }
        }
    }

    for (const auto& r : live) {
        oracle_mark(r.first, r.second, false);
        CHECK_EQ(g2.free_run(r.first, r.second), RC_OK);
    }
    CHECK_EQ(std::memcmp(oracle.data(), bm_src, bm_bytes), 0);
    CHECK_EQ(g2.free_total(), free_all);

    /* ── SMP 相位：同一张真实位图，4 线程唯一 cpu_id 并发 ── */
    {
        std::vector<std::atomic<uint8_t>> abits(nbits);
        for (uint64_t i = 0; i < nbits; ++i)
            abits[i].store(bit_get(bm_src, i) ? 1 : 0, std::memory_order_relaxed);
        img_mt_ctx mc;
        mc.g = &g2;
        mc.nbits = nbits;
        mc.bits = &abits;
        const uint64_t mt_ops = std::max<uint64_t>(ops / 2, 10000);
        std::vector<std::thread> th;
        for (uint32_t i = 0; i < cpu_slots && i < 8; ++i)
            th.emplace_back(img_blk_worker, std::ref(mc), i, mt_ops, 0xA11C0000ULL + i);
        for (auto& t : th) t.join();
        CHECK_EQ(mc.overlap.load(), 0);
        CHECK(mc.allocs.load() > 0 && mc.frees.load() > 0);
        for (uint64_t i = 0; i < nbits; ++i) {
            const uint8_t want = bit_get(bm_src, i) ? 1 : 0;
            if (abits[i].load(std::memory_order_relaxed) != want)
                die("image mt bit mismatch", i, 0);
        }
        CHECK_EQ(g2.free_total(), free_all);
        std::printf("##IMG_BLK_MT_STATE## threads=%u ops=%llu alloc=%llu free=%llu "
                    "occ=%llu pool_peak=%llu\n",
                    cpu_slots, (unsigned long long)mt_ops,
                    (unsigned long long)mc.allocs.load(),
                    (unsigned long long)mc.frees.load(),
                    (unsigned long long)mc.occ.load(),
                    (unsigned long long)g2.elem_used());
    }

    const uint64_t peak = g2.elem_used();
    const uint64_t elem_budget = (uint64_t)e_blk * 3 / 2 + (uint64_t)p.n * 16;
    std::printf("##IMG_BLK_STATE## alloc=%llu free=%llu occupy=%llu noblock=%llu "
                "pool_peak=%llu cap=%llu 1.5x_E_blk_initial=%llu "
                "fits_initial_1.5x=%d\n",
                (unsigned long long)allocs, (unsigned long long)frees,
                (unsigned long long)occ, (unsigned long long)noblock,
                (unsigned long long)peak, (unsigned long long)g2.elem_capacity(),
                (unsigned long long)elem_budget, peak <= elem_budget ? 1 : 0);

    std::free(region_mem);
    std::free(region2_mem);
    std::printf("##IMG_BLK_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② inode 面：extent / fr / locate 对拍 + 真实碎片随机差分
 * ══════════════════════════════════════════════════════════════════════ */
struct fr_model {
    std::map<uint64_t, uint64_t> pos;
    std::set<std::pair<uint64_t, uint64_t>> size;
    uint64_t total = 0;
    void add(uint64_t b, uint64_t l) { pos[b] = l; size.insert({l, b}); }
    void del(uint64_t b, uint64_t l) { pos.erase(b); size.erase({l, b}); }
    bool contains(uint64_t u) const
    {
        auto it = pos.upper_bound(u);
        if (it == pos.begin()) return false;
        --it;
        return u < it->first + it->second;
    }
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
    void free(uint64_t u)
    {
        if (u == 0 || u >= total || contains(u)) return;
        add(u, 1);
    }
};

static void inode_suite(const rfs::mount& m, uint64_t ops)
{
    const rfs::iplane& ip_src = m.inode_plane_;
    const uint64_t pieces = ip_src.pieces();
    const uint64_t total_inodes = pieces * 32;
    const uint32_t n_ext = ip_src.extent_count();
    CHECK(n_ext > 0);

    std::vector<rfs::rfs_inode_extent> ext(n_ext);
    for (uint32_t i = 0; i < n_ext; ++i) {
        const rfs::ip_extent* e = ip_src.extent_at(i);
        CHECK(e != nullptr);
        ext[i] = {e->lblk, e->phys, e->length};
    }

    const uint64_t n_fr = m.fr_alloc_.entry_count();
    std::vector<rfs::rfs_fr_range> fr(n_fr + 8);
    {
        std::vector<inode_dataplane_coordinate_free_range_t> raw(n_fr + 8);
        const uint64_t fr_dumped = m.fr_alloc_.dump(raw.data(), raw.size());
        CHECK_EQ(fr_dumped, n_fr);
        for (uint64_t i = 0; i < n_fr; ++i) fr[i] = {raw[i].base, raw[i].len};
    }

    const uint64_t fr_cap = n_fr * 3 / 2 + 65536;   /* 大余量：测高水位，不靠它证明 1.5x */
    const uint64_t ext_cap = (uint64_t)n_ext * 2 + 64;
    const uint64_t region_bytes = round_up(
        fr_cap * sizeof(rfs::rfs_fr_elem) +
        ext_cap * sizeof(rfs::rfs_extent_tree::Node) + 4u * 1024 * 1024, 4096);
    uint8_t* region_mem = static_cast<uint8_t*>(std::aligned_alloc(4096, region_bytes));
    CHECK(region_mem != nullptr);
    rfs::rfs_elem_region region;
    region.attach(region_mem, region_bytes);

    rfs::rfs_inode_space_cfg cfg{};
    cfg.pieces = pieces;
    cfg.extents = ext.data();
    cfg.extent_count = n_ext;
    cfg.fr = fr.data();
    cfg.fr_count = n_fr;
    cfg.fr_capacity = fr_cap;
    cfg.ext_capacity = ext_cap;
    cfg.grow_batch_pieces = 4;

    rfs::inode_space ip;
    CHECK_EQ(ip.init(cfg, &region, nullptr), RC_OK);
    CHECK_EQ(ip.pieces(), pieces);
    CHECK_EQ(ip.extent_count(), n_ext);
    CHECK_EQ(ip.fr_entry_count(), n_fr);
    CHECK_EQ(ip.free_total(), m.fr_alloc_.free_inodes());
    CHECK(ip.extent_ok());
    CHECK(ip.fr_check());

    /* extent 逐条对拍 */
    {
        std::vector<rfs::rfs_inode_extent> got(n_ext + 8);
        CHECK_EQ(ip.dump_extents(got.data(), got.size()), n_ext);
        for (uint32_t i = 0; i < n_ext; ++i) {
            CHECK_EQ(got[i].lblk, ext[i].lblk);
            CHECK_EQ(got[i].phys, ext[i].phys);
            CHECK_EQ(got[i].length, ext[i].length);
        }
    }
    /* fr 逐条对拍 */
    {
        std::vector<rfs::rfs_fr_range> got(n_fr + 8);
        CHECK_EQ(ip.dump_fr(got.data(), got.size()), n_fr);
        for (uint64_t i = 0; i < n_fr; ++i) {
            CHECK_EQ(got[i].base, fr[i].base);
            CHECK_EQ(got[i].len, fr[i].len);
        }
    }

    /* 全量 locate 对拍（core vs 现有 iplane） */
    for (uint64_t ino = 0; ino < total_inodes; ++ino) {
        rfs::rfs_inode_loc loc{};
        CHECK_EQ(ip.locate(ino, &loc), RC_OK);
        uint64_t blk = 0, off = 0;
        CHECK(m.inode_plane_.locate(m, ino, &blk, &off));
        CHECK_EQ(loc.blkbase, blk);
        CHECK_EQ(loc.inblk_offset, off);
    }
    std::printf("##IMG_INODE_LAYOUT## pieces=%llu inodes=%llu extents=%u fr_entries=%llu "
                "fr_free=%llu region_bytes=%llu\n",
                (unsigned long long)pieces, (unsigned long long)total_inodes,
                n_ext, (unsigned long long)n_fr,
                (unsigned long long)ip.free_total(),
                (unsigned long long)region_bytes);

    /* 真实碎片下的 fr 随机差分 */
    fr_model model;
    model.total = total_inodes;
    for (uint64_t i = 0; i < n_fr; ++i) model.add(fr[i].base, fr[i].len);

    auto compare_dump = [&](uint64_t line) {
        std::vector<rfs::rfs_fr_range> got(model.pos.size() + 16);
        const uint64_t n = ip.dump_fr(got.data(), got.size());
        if (n != model.pos.size()) die("image fr entry count", line, n);
        uint64_t k = 0;
        for (const auto& kv : model.pos) {
            if (got[k].base != kv.first || got[k].len != kv.second)
                die("image fr diff", line, k);
            ++k;
        }
        if (!ip.fr_check()) die("image fr check", line, 0);
    };

    uint64_t n_alloc = 0, n_free = 0, n_idem = 0;
    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t roll = rng_below(100);
        if (roll < 55) {
            uint64_t got = 0, want = 0;
            const int rc = ip.alloc(&got);
            const bool ok = model.alloc(&want);
            if (ok) {
                CHECK_EQ(rc, RC_OK);
                CHECK_EQ(got, want);
                ++n_alloc;
            } else {
                CHECK_EQ(rc, RC_ERR_NO_INODE);
            }
        } else if (roll < 95) {
            const uint64_t ino = rng_below(total_inodes);
            const bool was_free = model.contains(ino);
            CHECK_EQ(ip.free_inode(ino), RC_OK);
            model.free(ino);
            if (was_free) ++n_idem; else ++n_free;
        } else {
            const uint64_t ino = rng_below(total_inodes);
            CHECK(ip.test_inode(ino) == !model.contains(ino));
        }
        if ((op & 0xFFF) == 0) compare_dump(op);
    }
    compare_dump(0xFFFFFFFF);
    CHECK_EQ(ip.free_total(), [&] {
        uint64_t s = 0; for (auto& kv : model.pos) s += kv.second; return s;
    }());
    std::printf("##IMG_INODE_STATE## alloc=%llu free=%llu idem=%llu entries=%llu "
                "pool_peak=%llu pool_cap=%llu\n",
                (unsigned long long)n_alloc, (unsigned long long)n_free,
                (unsigned long long)n_idem, (unsigned long long)ip.fr_entry_count(),
                (unsigned long long)ip.fr_pool_used(),
                (unsigned long long)ip.fr_pool_capacity());

    ip.shutdown();          /* 先拆树，再释放元素区页组（析构顺序） */
    std::free(region_mem);
    std::printf("##IMG_INODE_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ②b inode_space 读写争用（真实 fr 55k 条目）
 * ══════════════════════════════════════════════════════════════════════ */
namespace {

struct img_ino_mt_ctx {
    rfs::inode_space* ip = nullptr;
    const rfs::mount* m = nullptr;
    std::vector<std::atomic<uint8_t>>* used = nullptr;
    uint64_t total = 0;
    const std::vector<rfs::rfs_inode_extent>* ext = nullptr;
    std::atomic<uint64_t> overlap{0};
    std::atomic<uint64_t> allocs{0};
    std::atomic<uint64_t> frees{0};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> bad_locate{0};
    std::atomic<uint64_t> bad_ext{0};
};

static void img_ino_writer(img_ino_mt_ctx& c, uint64_t ops, uint64_t seed)
{
    uint64_t st = seed ? seed : 1;
    auto rnd = [&]() { st ^= st >> 12; st ^= st << 25; st ^= st >> 27;
                        return st * 0x2545F4914F6CDD1DULL; };
    std::vector<uint64_t> live;
    live.reserve(512);
    for (uint64_t op = 0; op < ops; ++op) {
        const bool must_free = !live.empty() && live.size() >= 256;
        if ((rnd() % 100 < 55 && !must_free) || live.empty()) {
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
                die("image inode mt alloc rc", rc, 0);
            }
        } else {
            const uint64_t i = rnd() % live.size();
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

static void img_ino_reader(img_ino_mt_ctx& c, uint64_t ops, uint64_t seed)
{
    uint64_t st = seed ? seed : 1;
    auto rnd = [&]() { st ^= st >> 12; st ^= st << 25; st ^= st >> 27;
                        return st * 0x2545F4914F6CDD1DULL; };
    std::vector<rfs::rfs_inode_extent> got(c.ext->size() + 8);
    std::vector<rfs::rfs_fr_range> fr(120000);
    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t ino = rnd() % c.total;
        rfs::rfs_inode_loc loc{};
        CHECK_EQ(c.ip->locate(ino, &loc), RC_OK);
        uint64_t blk = 0, off = 0;
        if (!c.m->inode_plane_.locate(*c.m, ino, &blk, &off) ||
            loc.blkbase != blk || loc.inblk_offset != off) {
            c.bad_locate.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t ne = c.ip->dump_extents(got.data(), got.size());
        if (ne != c.ext->size() || std::memcmp(got.data(), c.ext->data(),
                                               (size_t)ne * sizeof(rfs::rfs_inode_extent)) != 0) {
            c.bad_ext.fetch_add(1, std::memory_order_relaxed);
        }
        (void)c.ip->dump_fr(fr.data(), fr.size());
        (void)c.ip->test_inode(ino);
        c.reads.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

static void inode_mt_suite(const rfs::mount& m, uint64_t ops)
{
    const rfs::iplane& ip_src = m.inode_plane_;
    const uint64_t pieces = ip_src.pieces();
    const uint64_t total = pieces * 32;
    const uint32_t n_ext = ip_src.extent_count();
    std::vector<rfs::rfs_inode_extent> ext(n_ext);
    for (uint32_t i = 0; i < n_ext; ++i) {
        const rfs::ip_extent* e = ip_src.extent_at(i);
        ext[i] = {e->lblk, e->phys, e->length};
    }
    const uint64_t n_fr = m.fr_alloc_.entry_count();
    std::vector<rfs::rfs_fr_range> fr(n_fr + 8);
    {
        std::vector<inode_dataplane_coordinate_free_range_t> raw(n_fr + 8);
        CHECK_EQ(m.fr_alloc_.dump(raw.data(), raw.size()), n_fr);
        for (uint64_t i = 0; i < n_fr; ++i) fr[i] = {raw[i].base, raw[i].len};
    }

    const uint64_t mt_ops = std::max<uint64_t>(ops / 4, 8000);
    const uint64_t fr_cap = n_fr + mt_ops * 6 + 4096;
    const uint64_t ext_cap = (uint64_t)n_ext + 16;
    const uint64_t region_bytes = round_up(
        fr_cap * sizeof(rfs::rfs_fr_elem) +
        ext_cap * sizeof(rfs::rfs_extent_tree::Node) + 4u * 1024 * 1024, 4096);
    uint8_t* region_mem = static_cast<uint8_t*>(std::aligned_alloc(4096, region_bytes));
    CHECK(region_mem != nullptr);
    rfs::rfs_elem_region region;
    region.attach(region_mem, region_bytes);

    rfs::rfs_inode_space_cfg cfg{};
    cfg.pieces = pieces;
    cfg.extents = ext.data();
    cfg.extent_count = n_ext;
    cfg.fr = fr.data();
    cfg.fr_count = n_fr;
    cfg.fr_capacity = fr_cap;
    cfg.ext_capacity = ext_cap;
    cfg.grow_batch_pieces = 1;

    rfs::inode_space ip;
    CHECK_EQ(ip.init(cfg, &region, nullptr), RC_OK);
    const uint64_t free0 = ip.free_total();

    std::vector<uint8_t> init_used(total, 1);
    for (uint64_t i = 0; i < n_fr; ++i)
        for (uint64_t u = fr[i].base; u < fr[i].base + fr[i].len; ++u)
            init_used[u] = 0;
    init_used[0] = 1;
    std::vector<std::atomic<uint8_t>> used(total);
    for (uint64_t i = 0; i < total; ++i)
        used[i].store(init_used[i], std::memory_order_relaxed);

    img_ino_mt_ctx c;
    c.ip = &ip;
    c.m = &m;
    c.used = &used;
    c.total = total;
    c.ext = &ext;

    std::vector<std::thread> th;
    for (uint32_t i = 0; i < 4; ++i)
        th.emplace_back(img_ino_writer, std::ref(c), mt_ops, 0xB00C0000ULL + i);
    for (uint32_t i = 0; i < 2; ++i)
        th.emplace_back(img_ino_reader, std::ref(c), mt_ops * 2, 0xB10C0000ULL + i);
    for (auto& t : th) t.join();

    CHECK_EQ(c.overlap.load(), 0);
    CHECK_EQ(c.bad_locate.load(), 0);
    CHECK_EQ(c.bad_ext.load(), 0);
    CHECK(c.allocs.load() > 0 && c.reads.load() > 0);

    for (uint64_t i = 1; i < total; ++i) {
        if (used[i].load(std::memory_order_relaxed) != init_used[i])
            die("image inode mt state mismatch", i, init_used[i]);
    }
    CHECK_EQ(ip.free_total(), free0);
    CHECK(ip.fr_check());
    CHECK(ip.extent_ok());

    std::printf("##IMG_INODE_MT_STATE## threads=4w+2r ops=%llu alloc=%llu free=%llu "
                "reads=%llu free_inodes=%llu fr_entries=%llu pool=%llu/%llu\n",
                (unsigned long long)mt_ops,
                (unsigned long long)c.allocs.load(),
                (unsigned long long)c.frees.load(),
                (unsigned long long)c.reads.load(),
                (unsigned long long)ip.free_total(),
                (unsigned long long)ip.fr_entry_count(),
                (unsigned long long)ip.fr_pool_used(),
                (unsigned long long)ip.fr_pool_capacity());

    ip.shutdown();
    std::free(region_mem);
    std::printf("##IMG_INODE_MT_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ grow：用真实位图取片，验证追加/扩尾 + 新片 locate
 * ══════════════════════════════════════════════════════════════════════ */
static void grow_suite(const uint8_t* bm_src, uint64_t nbits, uint64_t bm_bytes,
                       uint32_t cpu_slots, const rfs::mount& m, uint32_t rounds)
{
    const uint64_t msb = 32768;
    const plan p = plan_slices(nbits, cpu_slots, msb);
    uint64_t e_blk = 0;
    for (uint32_t i = 0; i < p.n; ++i) {
        const uint64_t begin = (uint64_t)i * p.per;
        const uint64_t end = std::min<uint64_t>(begin + p.per, nbits);
        e_blk += bitmap_runs(bm_src, nbits, begin, end).size();
    }
    const uint64_t slack = 4096;      /* grow 8 块/次，留足切分元素 */
    const uint64_t cap = e_blk + (uint64_t)p.n * slack;
    const uint64_t region_bytes = round_up(
        bm_bytes + (uint64_t)p.n * sizeof(rfs::blk_slice) +
        (uint64_t)cpu_slots * sizeof(uint32_t) +
        cap * sizeof(rfs::rfs_blk_elem) + 8u * 1024 * 1024, 4096);
    uint8_t* region_mem = static_cast<uint8_t*>(std::aligned_alloc(4096, region_bytes));
    CHECK(region_mem != nullptr);
    rfs::rfs_elem_region region;
    region.attach(region_mem, region_bytes);
    uint8_t* bm = static_cast<uint8_t*>(region.alloc(bm_bytes, 4096));
    CHECK(bm != nullptr);
    std::memcpy(bm, bm_src, bm_bytes);

    rfs::blk_group g;
    CHECK_EQ(g.init({bm, nbits, cpu_slots, msb, nullptr, slack}, &region), RC_OK);

    const rfs::iplane& ip_src = m.inode_plane_;
    const uint32_t n_ext = ip_src.extent_count();
    std::vector<rfs::rfs_inode_extent> ext(n_ext);
    for (uint32_t i = 0; i < n_ext; ++i) {
        const rfs::ip_extent* e = ip_src.extent_at(i);
        ext[i] = {e->lblk, e->phys, e->length};
    }
    const uint64_t n_fr = m.fr_alloc_.entry_count();
    std::vector<rfs::rfs_fr_range> fr(n_fr + 8);
    {
        std::vector<inode_dataplane_coordinate_free_range_t> raw(n_fr + 8);
        CHECK_EQ(m.fr_alloc_.dump(raw.data(), raw.size()), n_fr);
        for (uint64_t i = 0; i < n_fr; ++i) fr[i] = {raw[i].base, raw[i].len};
    }

    rfs::rfs_inode_space_cfg cfg{};
    cfg.pieces = ip_src.pieces();
    cfg.extents = ext.data();
    cfg.extent_count = n_ext;
    cfg.fr = fr.data();
    cfg.fr_count = n_fr;
    cfg.fr_capacity = n_fr + rounds + 64;
    cfg.ext_capacity = n_ext + rounds + 8;
    cfg.grow_batch_pieces = 4;

    rfs::inode_space ip;
    CHECK_EQ(ip.init(cfg, &region, &g), RC_OK);

    const uint64_t free_before = g.free_total();
    uint64_t pieces = ip.pieces();
    uint32_t last_ext = ip.extent_count();

    for (uint32_t r = 0; r < rounds; ++r) {
        CHECK_EQ(ip.grow(), RC_OK);
        CHECK_EQ(ip.pieces(), pieces + 4);
        const uint32_t ec = ip.extent_count();
        if (ec != last_ext && ec != last_ext + 1) die("grow extent count", ec, last_ext);
        last_ext = ec;
        pieces += 4;
        CHECK(ip.extent_ok());
        CHECK(ip.fr_check());
        CHECK_EQ(g.free_total(), free_before - (uint64_t)(r + 1) * 8);

        /* 新片首 inum = old_pieces*32；locate 必须落在新 extent 内。 */
        rfs::rfs_inode_loc loc{};
        CHECK_EQ(ip.locate((pieces - 4) * 32, &loc), RC_OK);
        CHECK_EQ(loc.blkbase & 1ULL, 0);
        CHECK_EQ(loc.inblk_offset, 0);
    }
    std::printf("##IMG_GROW_STATE## rounds=%u pieces=%llu extents=%u free_blocks=%llu "
                "-> %llu\n",
                rounds, (unsigned long long)ip.pieces(), last_ext,
                (unsigned long long)free_before,
                (unsigned long long)g.free_total());

    ip.shutdown();
    std::free(region_mem);
    std::printf("##IMG_GROW_PASS##\n");
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("用法: %s <ravenfs.img> [ops=50000] [cpu_slots=4]\n", argv[0]);
        return 2;
    }
    const char* img = argv[1];
    const uint64_t ops = (argc > 2) ? std::strtoull(argv[2], nullptr, 0) : 50000ULL;
    const uint32_t cpu_slots = (argc > 3) ? (uint32_t)std::strtoul(argv[3], nullptr, 0) : 4;
    rng_seed(0x1A6E2026ULL);

    struct stat st0 {};
    if (::stat(img, &st0) != 0) { std::printf("stat 失败: %s\n", img); return 2; }

    fake_device dev(img);
    if (!dev.valid()) { std::printf("打开镜像失败: %s\n", img); return 2; }

    rfs::mount m;
    int res = -1;
    if (!m.boot(&dev, &res)) {
        std::printf("挂载失败 res=%d\n", res);
        return 2;
    }

    const uint64_t bm_bytes = m.g.bitmap_blocks * 4096;
    const uint64_t nbits = m.g.bitmap_blocks * 32768;
    uint8_t* bm_src = static_cast<uint8_t*>(
        std::aligned_alloc(4096, (size_t)round_up(bm_bytes, 4096)));
    CHECK(bm_src != nullptr);
    std::memset(bm_src, 0, (size_t)round_up(bm_bytes, 4096));
    CHECK(m.io_.read_blocks(m.g.bitmap_start, m.g.bitmap_blocks, bm_src));

    rfs::blk_allocator::space sp{};
    const int sp_rc = m.blk_alloc_.space_scan(&sp);

    const uint64_t free_all = bitmap_free(bm_src, nbits, 0, nbits);
    uint64_t free_data = 0;
    if (sp_rc == RC_OK) free_data = bitmap_free(bm_src, nbits, sp.data_start, sp.data_end);

    std::printf("##IMG_HEADER## file=%s total_blocks=%llu bitmap=[%llu,%llu) "
                "bits=%llu free_all=%llu\n",
                img, (unsigned long long)m.g.total_blocks,
                (unsigned long long)m.g.bitmap_start,
                (unsigned long long)(m.g.bitmap_start + m.g.bitmap_blocks),
                (unsigned long long)nbits, (unsigned long long)free_all);
    if (sp_rc == RC_OK) {
        std::printf("##IMG_SPACE_SCAN## data=[%llu,%llu) free=%llu largest=%llu "
                    "free_below_data_start=%llu\n",
                    (unsigned long long)sp.data_start, (unsigned long long)sp.data_end,
                    (unsigned long long)sp.free_blocks, (unsigned long long)sp.largest_run,
                    (unsigned long long)(free_all - free_data));
    } else {
        std::printf("##IMG_SPACE_SCAN_FAIL## rc=%d\n", sp_rc);
    }

    block_suite(bm_src, nbits, bm_bytes, cpu_slots, ops);
    inode_suite(m, ops);
    inode_mt_suite(m, ops);
    grow_suite(bm_src, nbits, bm_bytes, cpu_slots, m, 8);

    struct stat st1 {};
    CHECK_EQ(::stat(img, &st1), 0);
    CHECK_EQ(st1.st_size, st0.st_size);
    CHECK_EQ(st1.st_mtime, st0.st_mtime);   /* 只读靶场：镜像 mtime 不得变 */

    std::free(bm_src);
    std::printf("##IMG_READONLY_OK## size=%llu mtime=%lld\n",
                (unsigned long long)st1.st_size, (long long)st1.st_mtime);
    std::printf("##IMG_ALL_PASS##\n");
    return 0;
}
