// ════════════════════════════════════════════════════════════════
// BCB_ctor_stress.cpp — BuddyControlBlock 构造期「批量写叶子位图」专项压测
//
// 被测对象：BuddyControlBlock(base, bitmap, N) 构造函数里
//   「page_frame_state_mgr 账本 → order-0 叶子位图」这一段。
// 2026-12-09 第三修把这段从「逐页 state_query」改成「region_of 一次定位 +
// 8 页一个 u64 批量打包」，本测试证明改写前后对外行为等价：
//
//   1. 构造后 free_bytes() == 账本中 free 页数 << 12；
//   2. free_pages_flush()（btree_validation）SUCCESS；
//   3. 逐页 allocate_exact_pages(4096) 直到分配失败：
//        · 每一次返回的物理页在账本里必须是 free（不能把脏页放出去）；
//        · 不能重复返回同一页；
//        · 分配成功的页数必须恰好等于账本 free 页数（不能漏放）。
//
// 图样（每个 N 都跑）：
//   · 全 free / 全脏；
//   · 随机密度 1% / 5% / 25% / 50% / 90% / 99%（脏 = 非 free）；
//   · 脏页成簇：随机起点的连续 run（长度 1..65），模拟内核段/位图池；
//   · 每 64 页挖一个脏页（叶字混合、不能整字跳过）；
//   · 全 free 叶字与全脏叶字交错（run 落块边界）。
//
// 用法：
//   ./BCB_ctor_stress [seed] [max_order]
//   默认 seed=0x9e3779b97f4a7c15，max_order=14
// ════════════════════════════════════════════════════════════════

#include "memory/FreePagesAllocator.h"
#include "memory/page_frame_state_mgr.h"
#include "abi/os_error_definitions.h"

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <vector>

extern void host_pfsm_set_region(uint64_t base, uint64_t pages);
extern void host_pfsm_fill_state(uint64_t idx, uint64_t count, page_state_t st);

namespace {

constexpr uint64_t PAGE     = 4096ull;
constexpr uint64_t BCB_BASE = 0x100000000ull;

uint64_t g_rng;

inline uint64_t rng_next()
{
    uint64_t x = g_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng = x;
    return x * 0x2545f4914f6cdd1dull;
}

uint64_t g_cases = 0;
uint64_t g_fails = 0;

void report(const char* tag, uint8_t N, uint64_t a, uint64_t b, const char* what)
{
    ++g_fails;
    std::fprintf(stderr, "[FAIL] %-22s N=%-2u a=0x%llx b=0x%llx  %s\n",
                 tag, (unsigned)N, (unsigned long long)a,
                 (unsigned long long)b, what);
}

// ── 一个图样：把账本刷成 dirty 后构造 BCB，再全量分配对账 ────────
bool run_case(uint8_t N, const char* tag,
              const std::vector<uint8_t>& dirty)
{
    ++g_cases;
    const uint64_t pages = 1ull << N;

    host_pfsm_set_region(BCB_BASE, pages);
    uint64_t expect_free_pages = 0;
    for (uint64_t i = 0; i < pages; ++i) {
        if (dirty[i]) {
            host_pfsm_fill_state(i, 1, page_state_t::kernel_persisit);
        } else {
            ++expect_free_pages;
        }
    }

    // 位图：V5 全布局 2·2^N bits
    const uint64_t total_bits   = 2ull << N;
    const uint64_t bitmap_bytes = (total_bits + 63) / 64 * sizeof(uint64_t);
    std::vector<uint64_t> bitmap(bitmap_bytes / sizeof(uint64_t), 0);

    FreePagesAllocator::BuddyControlBlock* bcb =
        new FreePagesAllocator::BuddyControlBlock(
            BCB_BASE, (vaddr_t)bitmap.data(), N);

    bool ok = true;
    const uint64_t expect_bytes = expect_free_pages << 12;

    if (bcb->free_bytes() != expect_bytes) {
        report(tag, N, bcb->free_bytes(), expect_bytes,
               "free_bytes != 账本 free 页数");
        ok = false;
    }
    if (!success_all_kurd(bcb->free_pages_flush())) {
        report(tag, N, 0, 0, "btree_validation FAIL");
        ok = false;
    }

    // 逐页精确分配：页集合必须恰好等于账本 free 集合
    std::vector<uint8_t> got(pages, 0);
    uint64_t got_cnt = 0;
    while (true) {
        KURD_t k;
        const phyaddr_t addr = bcb->allocate_exact_pages(PAGE, k);
        if (addr == 0 || !success_all_kurd(k)) break;
        if (addr < BCB_BASE || ((addr - BCB_BASE) & 0xfffull) != 0) {
            report(tag, N, addr, 0, "返回地址越界/未对齐");
            ok = false;
            break;
        }
        const uint64_t idx = (addr - BCB_BASE) >> 12;
        if (idx >= pages) {
            report(tag, N, idx, pages, "返回下标越界");
            ok = false;
            break;
        }
        if (dirty[idx]) {
            report(tag, N, idx, 0, "把脏页当 free 放出去了");
            ok = false;
            break;
        }
        if (got[idx]) {
            report(tag, N, idx, 0, "重复分配同一页");
            ok = false;
            break;
        }
        got[idx] = 1;
        ++got_cnt;
    }
    if (ok && got_cnt != expect_free_pages) {
        report(tag, N, got_cnt, expect_free_pages, "可分配页数 != 账本 free 页数");
        ok = false;
    }
    if (ok && bcb->free_bytes() != 0) {
        report(tag, N, bcb->free_bytes(), 0, "全部分配后 free_bytes != 0");
        ok = false;
    }
    if (ok && !success_all_kurd(bcb->free_pages_flush())) {
        report(tag, N, 0, 0, "全部分配后 validation FAIL");
        ok = false;
    }

    delete bcb;
    return ok;
}

// ── 图样生成 ────────────────────────────────────────────────────
enum Pattern {
    P_ALL_FREE = 0,
    P_ALL_DIRTY,
    P_DENSITY_1, P_DENSITY_5, P_DENSITY_25,
    P_DENSITY_50, P_DENSITY_90, P_DENSITY_99,
    P_RUNS,
    P_ONE_PER_WORD,
    P_WORD_ALTERNATE,
    P_COUNT
};

const char* pattern_name(Pattern p)
{
    switch (p) {
    case P_ALL_FREE:     return "all_free";
    case P_ALL_DIRTY:    return "all_dirty";
    case P_DENSITY_1:    return "density_1%";
    case P_DENSITY_5:    return "density_5%";
    case P_DENSITY_25:   return "density_25%";
    case P_DENSITY_50:   return "density_50%";
    case P_DENSITY_90:   return "density_90%";
    case P_DENSITY_99:   return "density_99%";
    case P_RUNS:         return "dirty_runs";
    case P_ONE_PER_WORD: return "one_per_word";
    case P_WORD_ALTERNATE: return "word_alternate";
    default:             return "?";
    }
}

void build_dirty(Pattern p, uint64_t pages, std::vector<uint8_t>& dirty)
{
    dirty.assign(pages, 0);
    switch (p) {
    case P_ALL_FREE:
        break;
    case P_ALL_DIRTY:
        for (uint64_t i = 0; i < pages; ++i) dirty[i] = 1;
        break;
    case P_DENSITY_1: case P_DENSITY_5: case P_DENSITY_25:
    case P_DENSITY_50: case P_DENSITY_90: case P_DENSITY_99: {
        uint64_t permille = 10;
        if (p == P_DENSITY_5)  permille = 50;
        if (p == P_DENSITY_25) permille = 250;
        if (p == P_DENSITY_50) permille = 500;
        if (p == P_DENSITY_90) permille = 900;
        if (p == P_DENSITY_99) permille = 990;
        for (uint64_t i = 0; i < pages; ++i)
            dirty[i] = (rng_next() % 1000) < permille;
        break;
    }
    case P_RUNS: {
        uint64_t i = 0;
        while (i < pages) {
            const uint64_t run = 1 + rng_next() % 65;
            const bool mark = (rng_next() & 1) != 0;
            const uint64_t end = (i + run > pages) ? pages : i + run;
            for (uint64_t j = i; j < end; ++j) dirty[j] = mark;
            i = end;
        }
        break;
    }
    case P_ONE_PER_WORD:
        for (uint64_t i = 0; i < pages; i += 64)
            dirty[i + (rng_next() % 64)] = 1;
        break;
    case P_WORD_ALTERNATE:
        for (uint64_t i = 0; i < pages; ++i) {
            const uint64_t w = i >> 6;
            dirty[i] = (w & 1) ? 1 : 0;
        }
        break;
    default:
        break;
    }
}

} // namespace

int main(int argc, char** argv)
{
    g_rng = (argc > 1) ? std::strtoull(argv[1], nullptr, 0)
                       : 0x9e3779b97f4a7c15ull;
    const uint8_t max_order =
        (argc > 2) ? (uint8_t)std::strtoul(argv[2], nullptr, 0) : 14;

    std::printf("=== BCB ctor (batched leaf bitmap) stress ===\n");
    std::printf("seed=0x%llx max_order=%u\n",
                (unsigned long long)g_rng, (unsigned)max_order);

    std::vector<uint8_t> dirty;
    for (uint8_t N = 6; N <= max_order; ++N) {
        const uint64_t pages = 1ull << N;
        std::printf("-- N=%u (%llu pages) --\n",
                    (unsigned)N, (unsigned long long)pages);
        for (uint8_t pi = 0; pi < (uint8_t)P_COUNT; ++pi) {
            const Pattern p = (Pattern)pi;
            build_dirty(p, pages, dirty);
            const bool ok = run_case(N, pattern_name(p), dirty);
            std::printf("   %-16s %s\n", pattern_name(p),
                        ok ? "PASS" : "FAIL");
        }
    }

    std::printf("=== cases=%llu fails=%llu ===\n",
                (unsigned long long)g_cases, (unsigned long long)g_fails);
    return g_fails == 0 ? 0 : 1;
}
