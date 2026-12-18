// ════════════════════════════════════════════════════════════════
// BCB_fold_stress.cpp — BCB_fnd_V5::fold_up_from_leaves() 宿主压测
//
// 被测对象只有一件事：把「被狗啃成任意形状的叶子位图」折叠成规范的
// 伙伴二叉树（父=1 ⇒ 子全 0；兄弟不同时为 1），并维护各阶 free_count。
//
// 测试面（N = max_order）：
//   1. 穷举：N=0..11 的每一张叶位图（2^N 种）都折一遍。
//      · N<3  ：叶子与非叶共用首字节，走按位清内区的分支；
//      · N=3..5：走 __builtin_memset 清内区、全单级折叠；
//      · N=6..11：走叶区 u64 整字投机（全 0 跳过 / 全 1 折 6 层 /
//        混合字 6 轮单级）；
//      · N=12+：内部层也会出现 rem>=6 的整字投机，交由结构化用例覆盖。
//   2. 结构化：N=0..22，全空 / 全满 / 棋盘 / 半区 / 单点 / 周期 /
//      按 64-bit 字构造的「满字缺一孔」「每字一页」「奇偶满字」等。
//   3. 随机：N=0..22，多轮随机叶子形状（密度 6%/12%/25%/50%/75%/
//      88%/94%、随机 run、随机周期、随机稀疏空洞）。
//   4. 状态机：pure_init 后的成年态拒绝折叠且不改位图；折叠后再折也拒绝；
//      init_from_leaves 与 inherit_init 同义。
//
// 判定（每个用例都做，不抽样）：
//   · fold_up_from_leaves() 返回 0，状态从 JUVENILE 变 ADULT；
//   · btree_validation() 报 SUCCESS；
//   · 独立 oracle：直接从叶子重新算「每个节点该不该为 1」——
//       node(order,off) = block_free(order,off)
//                         && (order==max_order || !block_free(order+1,off/2))
//     逐节点比对实际位图与各阶 free_count（不借用被测算法的任何结果）；
//   · Σ free_count[o]·2^o == 原始空闲叶子数；
//   · 折叠前后不越界写：位图尾部（N<6 时同一 u64 字的高位）保持 0。
//
// 用法：
//   ./BCB_fold_stress [seed] [random_scale]
//   默认 seed=0x9e3779b97f4a7c15, random_scale=1
// ════════════════════════════════════════════════════════════════

#include "memory/BCB_fnd_V5.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>

namespace {

// ── 随机数：xorshift64* ─────────────────────────────────────────
uint64_t g_rng = 0x9e3779b97f4a7c15ull;

inline uint64_t rng_next()
{
    uint64_t x = g_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng = x;
    return x * 0x2545f4914f6cdd1dull;
}

// ── 失败记账 ────────────────────────────────────────────────────
uint64_t g_cases   = 0;
uint64_t g_checks  = 0;
uint64_t g_fails   = 0;
uint64_t g_printed = 0;

void fail(const char* tag, uint8_t N, uint64_t a, uint64_t b,
          const char* what)
{
    ++g_fails;
    if (g_printed < 40) {
        ++g_printed;
        std::fprintf(stderr,
                     "[FAIL] %-18s N=%-2u a=0x%llx b=0x%llx  %s\n",
                     tag, (unsigned)N,
                     (unsigned long long)a, (unsigned long long)b, what);
    }
}

// ── 一个用例的位图容器 ─────────────────────────────────────────
struct Case {
    uint8_t  N;
    uint64_t total_bits;
    uint64_t leaf_cnt;
    uint64_t leaf_base;      // 叶子区起始 bit
    uint64_t word_cnt;
    std::vector<uint64_t> bm;

    explicit Case(uint8_t n)
        : N(n),
          total_bits(2ull << n),
          leaf_cnt(1ull << n),
          leaf_base(1ull << n),
          word_cnt((total_bits + 63) >> 6),
          bm(word_cnt, 0)
    {}

    inline bool get(uint64_t idx) const
    {
        return (bm[idx >> 6] >> (idx & 63)) & 1ull;
    }
    inline void set(uint64_t idx, bool v)
    {
        uint64_t& w = bm[idx >> 6];
        const uint64_t m = 1ull << (idx & 63);
        if (v) w |= m; else w &= ~m;
    }
    inline void set_leaf(uint64_t off, bool v) { set(leaf_base + off, v); }
    inline bool get_leaf(uint64_t off) const { return get(leaf_base + off); }
};

// ── 把非叶半区涂成全 1：模拟「父节点残留 1、子节点被啃洞」的最坏前置 ──
void dirty_internal(Case& c)
{
    if (c.N >= 3) {
        std::memset(c.bm.data(), 0xFF, c.leaf_base >> 3);
    } else {
        // N<3：内区与叶区共用一个字节，只能按位涂。
        c.bm[0] |= (1ull << c.leaf_base) - 1ull;
    }
}

// ── 全清 / 全满叶子 ────────────────────────────────────────────
void leaves_fill(Case& c, bool v)
{
    if (c.N >= 6) {
        const uint64_t wb = c.leaf_base >> 6;
        const uint64_t wc = c.leaf_cnt >> 6;
        for (uint64_t w = 0; w < wc; ++w)
            c.bm[wb + w] = v ? ~0ull : 0ull;
    } else {
        for (uint64_t i = 0; i < c.leaf_cnt; ++i)
            c.set_leaf(i, v);
    }
}

// ── 连续 run：从 start 起 len 个叶子置 v ───────────────────────
void leaves_run(Case& c, uint64_t start, uint64_t len, bool v)
{
    if (start >= c.leaf_cnt) return;
    if (len > c.leaf_cnt - start) len = c.leaf_cnt - start;
    for (uint64_t i = 0; i < len; ++i)
        c.set_leaf(start + i, v);
}

// ── 周期：i % k == phase 的叶子置 free ────────────────────────
void leaves_periodic(Case& c, uint64_t k, uint64_t phase)
{
    for (uint64_t i = 0; i < c.leaf_cnt; ++i)
        c.set_leaf(i, (i % k) == phase);
}

// ── 按 64-bit 叶字构造（仅 N>=6） ─────────────────────────────
void leaves_words(Case& c, int mode)
{
    const uint64_t wb = c.leaf_base >> 6;
    const uint64_t wc = c.leaf_cnt >> 6;
    for (uint64_t w = 0; w < wc; ++w) {
        uint64_t v = 0;
        switch (mode) {
        case 0:   // 满字 / 空字交替
            v = (w & 1) ? ~0ull : 0ull;
            break;
        case 1:   // 每个满字挖一个孔，孔位逐字旋转
            v = ~0ull & ~(1ull << ((w * 7) & 63));
            break;
        case 2:   // 每个空字放一页，页位逐字旋转
            v = 1ull << ((w * 13) & 63);
            break;
        case 3:   // 棋盘按字：0x5555... / 0xAAAA...
            v = (w & 1) ? 0xAAAAAAAAAAAAAAAAull : 0x5555555555555555ull;
            break;
        case 4:   // 满字，但每 4 个里空 1 个
            v = ((w & 3) == 3) ? 0ull : ~0ull;
            break;
        default:
            v = 0;
            break;
        }
        c.bm[wb + w] = v;
    }
}

// ── 随机密度字：用位运算组合出近似密度（避免逐 bit 调用 RNG） ──
uint64_t random_word_pct(int pct)
{
    const uint64_t a = rng_next();
    const uint64_t b = rng_next();
    const uint64_t d = rng_next();
    switch (pct) {
    case 0:   return 0ull;
    case 100: return ~0ull;
    case 6:   return a & b & d & rng_next();
    case 12:  return a & b & d;
    case 25:  return a & b;
    case 50:  return a;
    case 75:  return a | b;
    case 88:  return a | b | d;
    case 94:  return a | b | d | rng_next();
    default:  return a;
    }
}

void leaves_random(Case& c, int pct)
{
    if (c.N >= 6) {
        const uint64_t wb = c.leaf_base >> 6;
        const uint64_t wc = c.leaf_cnt >> 6;
        for (uint64_t w = 0; w < wc; ++w)
            c.bm[wb + w] = random_word_pct(pct);
    } else {
        for (uint64_t i = 0; i < c.leaf_cnt; ++i)
            c.set_leaf(i, (rng_next() % 100) < (uint64_t)pct);
    }
}

// ── 稀疏：先全 busy，再随机点亮少量叶子；或先全 free 再挖洞 ──
void leaves_sparse(Case& c, bool free_base, uint64_t count)
{
    leaves_fill(c, free_base);
    if (count > c.leaf_cnt) count = c.leaf_cnt;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t pos = rng_next() % c.leaf_cnt;
        c.set_leaf(pos, !free_base);
    }
}

// ════════════════════════════════════════════════════════════════
// 独立 oracle：从叶子重算规范位图与各阶计数
// ════════════════════════════════════════════════════════════════
struct Oracle {
    std::vector<std::vector<uint8_t>> block;   // block[o][j] = 整块全 free
    uint64_t cnt[BCB_fnd_V5::ORDER_COUNT] = {};

    // 必须传「折叠前的叶子快照」：折叠会把可合并的叶子位清掉，
    // 用折叠后的位图反推原始空闲块会把整块误判成已占用。
    void build(const Case& c, const std::vector<uint8_t>& leaves0)
    {
        block.clear();
        block.reserve((size_t)c.N + 1);

        block.emplace_back((size_t)c.leaf_cnt);
        for (uint64_t i = 0; i < c.leaf_cnt; ++i)
            block[0][(size_t)i] = leaves0[(size_t)i];

        for (uint8_t o = 1; o <= c.N; ++o) {
            const uint64_t n = 1ull << (c.N - o);
            block.emplace_back((size_t)n);
            const std::vector<uint8_t>& prev = block[o - 1];
            std::vector<uint8_t>& cur = block[o];
            for (uint64_t j = 0; j < n; ++j)
                cur[(size_t)j] = (prev[(size_t)(j << 1)] &&
                                  prev[(size_t)((j << 1) + 1)]) ? 1 : 0;
        }
    }

    // 规范态：node(o,j)=1 ⇔ 本块全 free 且父块不全 free（根无父）
    bool expected(const Case& c, uint8_t o, uint64_t j) const
    {
        if (!block[o][(size_t)j]) return false;
        if (o == c.N) return true;
        return block[(size_t)o + 1][(size_t)(j >> 1)] == 0;
    }

    uint64_t capacity_pages(const Case& c) const
    {
        uint64_t pages = 0;
        for (uint8_t o = 0; o <= c.N; ++o)
            pages += cnt[o] << o;
        return pages;
    }
};

// ════════════════════════════════════════════════════════════════
// 单个用例：折叠 + validation + oracle 对账
// ════════════════════════════════════════════════════════════════
void run_case(Case& c, const char* tag, bool use_alias)
{
    ++g_cases;

    // 记录「涂完内区、写实叶子」后的原始空闲页数，并留一份折叠前叶子快照。
    std::vector<uint8_t> leaves0((size_t)c.leaf_cnt);
    uint64_t raw_free = 0;
    for (uint64_t i = 0; i < c.leaf_cnt; ++i) {
        leaves0[(size_t)i] = c.get_leaf(i) ? 1 : 0;
        raw_free += leaves0[(size_t)i];
    }

    BCB_fnd_V5 f;
    const vaddr_t va = reinterpret_cast<vaddr_t>(c.bm.data());
    if (use_alias)
        f.init_from_leaves(va, c.N);
    else
        f.inherit_init(va, c.N);

    if (!f.is_juvenile()) {
        fail(tag, c.N, 0, 0, "inherit 后不是 JUVENILE");
        return;
    }
    if (f.get_free_count(0) != raw_free) {
        fail(tag, c.N, f.get_free_count(0), raw_free,
             "inherit 的 free_count[0] != popcount(leaves)");
    }

    const tmp_error_locator e = f.fold_up_from_leaves();
    ++g_checks;
    if (e != 0) {
        fail(tag, c.N, e, 0, "fold_up_from_leaves 返回非 0");
        return;
    }
    if (!f.is_adult()) {
        fail(tag, c.N, 0, 0, "fold 后不是 ADULT");
    }

    const KURD_t v = f.btree_validation();
    ++g_checks;
    if (v.result != result_code::SUCCESS) {
        fail(tag, c.N, (uint64_t)v.result, (uint64_t)v.reason,
             "btree_validation 失败");
        // validation 已经坏了，继续逐节点对账也会刷屏，直接返回。
        return;
    }

    Oracle orc;
    orc.build(c, leaves0);

    // 逐节点比对（含叶区）：所有 2^(N+1) 个节点
    for (uint8_t o = 0; o <= c.N; ++o) {
        const uint64_t n = 1ull << (c.N - o);
        const uint64_t idx_base = 1ull << (c.N - o);
        for (uint64_t j = 0; j < n; ++j) {
            const bool exp = orc.expected(c, o, j);
            const bool act = c.get(idx_base + j);
            ++g_checks;
            if (exp != act) {
                fail(tag, c.N, (uint64_t)o, j,
                     exp ? "节点应为 1 实际为 0"
                         : "节点应为 0 实际为 1");
                return;
            }
            if (exp) ++orc.cnt[o];
        }
    }

    // 各阶 free_count 与 oracle 计数一致
    for (uint8_t o = 0; o <= c.N; ++o) {
        ++g_checks;
        if (f.get_free_count(o) != orc.cnt[o]) {
            fail(tag, c.N, f.get_free_count(o), orc.cnt[o],
                 "free_count 与 oracle 不一致");
            return;
        }
    }

    // 容量守恒：折叠不产生/吞掉空闲页
    ++g_checks;
    if (orc.capacity_pages(c) != raw_free) {
        fail(tag, c.N, orc.capacity_pages(c), raw_free,
             "Σ free_count·2^o != 原始空闲叶子数");
    }

    // N<6 时，位图尾部同一 u64 字的高位必须仍为 0（不越界写）。
    // N=5 的 total_bits 正好 64，没有尾部；不能写 1ull<<64。
    if (c.N < 5) {
        const uint64_t tail_mask = ~((1ull << c.total_bits) - 1ull);
        ++g_checks;
        if (c.bm[0] & tail_mask) {
            fail(tag, c.N, c.bm[0] & tail_mask, 0,
                 "N<6 时高位尾部被写脏");
        }
    }

    // 成年后再折：必须拒绝，且位图一个 bit 都不许动
    const std::vector<uint64_t> snap = c.bm;
    const tmp_error_locator e2 = f.fold_up_from_leaves();
    ++g_checks;
    if (e2 == 0) {
        fail(tag, c.N, 0, 0, "成年态重复 fold 未被拒绝");
    }
    ++g_checks;
    if (c.bm != snap) {
        fail(tag, c.N, 0, 0, "被拒绝的 fold 改动了位图");
    }
}

// ════════════════════════════════════════════════════════════════
// pure_init 成年态拒绝折叠
// ════════════════════════════════════════════════════════════════
void run_adult_reject(uint8_t N)
{
    Case c(N);
    BCB_fnd_V5 f;
    f.pure_init(reinterpret_cast<vaddr_t>(c.bm.data()), N);
    if (!f.is_adult()) {
        fail("adult_reject", N, 0, 0, "pure_init 后不是 ADULT");
        return;
    }
    const KURD_t v = f.btree_validation();
    if (v.result != result_code::SUCCESS) {
        fail("adult_reject", N, (uint64_t)v.result, (uint64_t)v.reason,
             "pure_init 后 validation 失败");
    }
    const std::vector<uint64_t> snap = c.bm;
    const tmp_error_locator e = f.fold_up_from_leaves();
    ++g_checks;
    if (e == 0) {
        fail("adult_reject", N, 0, 0, "成年态 fold 未被拒绝");
    }
    ++g_checks;
    if (c.bm != snap) {
        fail("adult_reject", N, 0, 0, "被拒绝的 fold 改动了位图");
    }
}

// ════════════════════════════════════════════════════════════════
// 穷举 N=0..EXHAUSTIVE_MAX 的所有叶位图
// ════════════════════════════════════════════════════════════════
void run_exhaustive()
{
    constexpr uint8_t EXHAUSTIVE_MAX = 11;
    std::printf("── 穷举 N=0..%u 的全部叶位图 ──\n",
                (unsigned)EXHAUSTIVE_MAX);

    for (uint8_t N = 0; N <= EXHAUSTIVE_MAX; ++N) {
        const uint64_t patterns = 1ull << N;
        for (uint64_t mask = 0; mask < patterns; ++mask) {
            Case c(N);
            dirty_internal(c);
            for (uint64_t i = 0; i < c.leaf_cnt; ++i)
                c.set_leaf(i, ((mask >> i) & 1ull) != 0);
            run_case(c, "exhaustive", (mask & 1ull) != 0);
        }
        std::printf("   N=%-2u  %llu 张叶位图完成\n", (unsigned)N,
                    (unsigned long long)patterns);
    }
}

// ════════════════════════════════════════════════════════════════
// 结构化用例 N=0..22
// ════════════════════════════════════════════════════════════════
void run_structured()
{
    constexpr uint8_t MAX_N = 22;
    std::printf("── 结构化模式 N=0..%u ──\n", (unsigned)MAX_N);

    for (uint8_t N = 0; N <= MAX_N; ++N) {
        Case c(N);
        const uint64_t L = c.leaf_cnt;

        auto one = [&](const char* tag, bool alias) {
            run_case(c, tag, alias);
        };

        // 全满 / 全空
        dirty_internal(c); leaves_fill(c, true);
        one("all_free", false);
        dirty_internal(c); leaves_fill(c, false);
        one("all_busy", true);

        // 棋盘
        dirty_internal(c); leaves_periodic(c, 2, 0);
        one("alt_even", true);
        dirty_internal(c); leaves_periodic(c, 2, 1);
        one("alt_odd", false);

        // 半区 run（前 / 后 / 中），对齐与错位
        dirty_internal(c); leaves_fill(c, false);
        leaves_run(c, 0, L / 2, true);
        one("run_prefix_half", true);

        dirty_internal(c); leaves_fill(c, false);
        leaves_run(c, L - L / 2, L / 2, true);
        one("run_suffix_half", false);

        dirty_internal(c); leaves_fill(c, false);
        leaves_run(c, L / 4, L / 2, true);
        one("run_mid_half", true);

        if (L > 4) {
            dirty_internal(c); leaves_fill(c, false);
            leaves_run(c, 1, L / 2, true);
            one("run_prefix_odd", false);
        }

        // 单点 / 单孔
        dirty_internal(c); leaves_fill(c, false);
        c.set_leaf(0, true);
        one("single_free_first", true);

        dirty_internal(c); leaves_fill(c, false);
        c.set_leaf(L / 2, true);
        one("single_free_mid", false);

        dirty_internal(c); leaves_fill(c, false);
        c.set_leaf(L - 1, true);
        one("single_free_last", true);

        dirty_internal(c); leaves_fill(c, true);
        c.set_leaf(0, false);
        one("single_hole_first", false);

        dirty_internal(c); leaves_fill(c, true);
        c.set_leaf(L / 2, false);
        one("single_hole_mid", true);

        dirty_internal(c); leaves_fill(c, true);
        c.set_leaf(L - 1, false);
        one("single_hole_last", false);

        // 周期
        for (uint64_t k = 2; k <= 9; ++k) {
            dirty_internal(c);
            leaves_periodic(c, k, 0);
            one("periodic_0", (k & 1) != 0);
            if (k > 2) {
                dirty_internal(c);
                leaves_periodic(c, k, 1);
                one("periodic_1", (k & 1) == 0);
            }
        }

        // 64-bit 叶字 pattern（仅 N>=6）
        if (N >= 6) {
            for (int m = 0; m < 5; ++m) {
                dirty_internal(c);
                leaves_words(c, m);
                one("leaf_words", (m & 1) != 0);
            }
        }

        // 多种密度的随机形状
        const int densities[] = {6, 12, 25, 50, 75, 88, 94};
        for (int d : densities) {
            dirty_internal(c);
            leaves_random(c, d);
            one("random_density", (d & 8) != 0);
        }

        // 稀疏：少量空闲页 / 少量空洞
        dirty_internal(c);
        leaves_sparse(c, false, 1 + (N / 2));
        one("sparse_free", (N & 1) != 0);

        dirty_internal(c);
        leaves_sparse(c, true, 1 + (N / 2));
        one("sparse_hole", (N & 1) == 0);

        std::printf("   N=%-2u 结构化完成\n", (unsigned)N);
    }
}

// ════════════════════════════════════════════════════════════════
// 随机压测 N=0..22
// ════════════════════════════════════════════════════════════════
void run_random(uint64_t scale)
{
    constexpr uint8_t MAX_N = 22;
    std::printf("── 随机压测 N=0..%u（scale=%llu）──\n",
                (unsigned)MAX_N, (unsigned long long)scale);

    for (uint8_t N = 0; N <= MAX_N; ++N) {
        uint64_t iters;
        if (N <= 10)       iters = 400;
        else if (N <= 14)  iters = 160;
        else if (N <= 18)  iters = 64;
        else if (N == 19)  iters = 40;
        else if (N == 20)  iters = 28;
        else if (N == 21)  iters = 18;
        else               iters = 12;
        iters *= scale;
        if (iters > 2000) iters = 2000;

        for (uint64_t t = 0; t < iters; ++t) {
            Case c(N);
            dirty_internal(c);

            switch (rng_next() % 8) {
            case 0:
                leaves_fill(c, (rng_next() & 1) != 0);
                break;
            case 1:
                leaves_random(c, (int)(rng_next() % 101));
                break;
            case 2: {
                const uint64_t start = c.leaf_cnt ? rng_next() % c.leaf_cnt : 0;
                const uint64_t len = c.leaf_cnt ? rng_next() % c.leaf_cnt : 0;
                leaves_fill(c, (rng_next() & 1) != 0);
                leaves_run(c, start, len, (rng_next() & 1) != 0);
                break;
            }
            case 3: {
                const uint64_t k = 2 + rng_next() % 31;
                leaves_periodic(c, k, rng_next() % k);
                break;
            }
            case 4:
                if (N >= 6)
                    leaves_words(c, (int)(rng_next() % 5));
                else
                    leaves_periodic(c, 2 + rng_next() % 7, rng_next() % 2);
                break;
            case 5:
                leaves_sparse(c, (rng_next() & 1) != 0,
                              1 + rng_next() % (1 + c.leaf_cnt / 8));
                break;
            case 6:
                leaves_random(c, (int)(rng_next() % 101));
                // 叠加一段连续 run
                if (c.leaf_cnt) {
                    const uint64_t start = rng_next() % c.leaf_cnt;
                    const uint64_t len = 1 + rng_next() % (c.leaf_cnt - start);
                    leaves_run(c, start, len, (rng_next() & 1) != 0);
                }
                break;
            default:
                leaves_random(c, 50);
                break;
            }

            run_case(c, "random", (rng_next() & 1) != 0);
        }
        std::printf("   N=%-2u  %llu 轮随机完成\n", (unsigned)N,
                    (unsigned long long)iters);
    }
}

// ════════════════════════════════════════════════════════════════
// 状态机 / 接口边界
// ════════════════════════════════════════════════════════════════
void run_api_edges()
{
    constexpr uint8_t MAX_N = 22;
    std::printf("── 状态机 / 接口边界 N=0..%u ──\n", (unsigned)MAX_N);
    for (uint8_t N = 0; N <= MAX_N; ++N)
        run_adult_reject(N);
}

} // namespace

int main(int argc, char** argv)
{
    uint64_t scale = 1;
    if (argc >= 2) {
        char* end = nullptr;
        const unsigned long long s = std::strtoull(argv[1], &end, 0);
        if (end && *end == '\0') g_rng = (uint64_t)s;
    }
    if (argc >= 3) {
        char* end = nullptr;
        const unsigned long long s = std::strtoull(argv[2], &end, 0);
        if (end && *end == '\0' && s > 0) scale = (uint64_t)s;
    }

    std::printf("BCB_fnd_V5::fold_up_from_leaves stress — seed=0x%llx\n",
                (unsigned long long)g_rng);

    run_api_edges();
    run_exhaustive();
    run_structured();
    run_random(scale);

    std::printf("\n══════════════════════════════════════════════════\n");
    std::printf("用例 %llu 个，断言 %llu 条，失败 %llu 条\n",
                (unsigned long long)g_cases,
                (unsigned long long)g_checks,
                (unsigned long long)g_fails);
    if (g_fails == 0) {
        std::printf("RESULT=PASS\n");
        return 0;
    }
    std::printf("RESULT=FAIL\n");
    return 1;
}
