/**
 * xarray_test.cpp — Ktemplats::XArray 宿主单测 + 百万级混沌
 *
 * 编译（宿主；ASAN+UBSAN 是判据的一部分）：
 *   g++ -std=c++23 -O2 -g -fno-omit-frame-pointer \
 *       -fsanitize=address,undefined -I src/include \
 *       tests/host/xarray_test.cpp -o /tmp/opencode/xarray_test
 *
 * 运行：
 *   /tmp/opencode/xarray_test [seed]
 *
 * 通过判据：退出码 0，stdout 出现
 *   ##XARRAY_UNIT_PASS## ##XARRAY_RANGE_PASS## ##XARRAY_PRUNE_PASS##
 *   ##XARRAY_CHAOS_PASS## ops=1000000
 */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <map>
#include <vector>

#include "lib/xarray.h"

[[noreturn]] static void die(const char* what, uint64_t a = 0, uint64_t b = 0)
{
    std::printf("##FAIL## %s (a=%llu b=%llu)\n", what,
                (unsigned long long)a, (unsigned long long)b);
    std::fflush(stdout);
    std::exit(1);
}
#define CHECK(cond) do { if (!(cond)) die(#cond, __LINE__, 0); } while (0)

struct rec {
    uint64_t key;
    uint64_t order;
    uint64_t tag;
};

using XA = Ktemplats::XArray<rec>;

struct oracle_entry {
    uint64_t start;
    unsigned order;
    rec*     r;
};

static uint64_t span_of(unsigned order) { return 1ull << order; }

/* 无重叠区间：按 start 排序。 */
using Oracle = std::map<uint64_t, oracle_entry>;

static oracle_entry* oracle_find(Oracle& o, uint64_t idx)
{
    auto it = o.upper_bound(idx);
    if (it == o.begin()) return nullptr;
    --it;
    const uint64_t end = it->second.start + span_of(it->second.order) - 1;
    if (idx >= it->second.start && idx <= end) return &it->second;
    return nullptr;
}

static bool oracle_conflict(const Oracle& o, uint64_t start, unsigned order)
{
    const uint64_t end = start + span_of(order) - 1;

    auto it = o.upper_bound(start);
    if (it != o.begin()) {
        --it;
        const uint64_t prev_end =
            it->second.start + span_of(it->second.order) - 1;
        if (prev_end >= start) return true;
    }

    auto jt = o.lower_bound(start);
    if (jt != o.end() && jt->first <= end) return true;
    return false;
}

static void collect_all(XA& xa, std::vector<rec*>& out)
{
    out.clear();
    xa.for_each([&](uint64_t key, rec& r) { (void)key; out.push_back(&r); return true; });
}

static void check_all_order(XA& xa, const Oracle& o)
{
    std::vector<rec*> got;
    collect_all(xa, got);
    CHECK(got.size() == o.size());

    size_t i = 0;
    for (const auto& kv : o) {
        CHECK(got[i] == kv.second.r);
        ++i;
    }
}

static void check_range(XA& xa, const Oracle& o, uint64_t start, uint64_t len)
{
    std::vector<rec*> got;
    xa.for_each_range(start, len, [&](uint64_t key, rec& r) { (void)key; got.push_back(&r); return true; });

    std::vector<rec*> exp;
    const uint64_t end = (len == 0) ? start : start + len - 1;
    for (const auto& kv : o) {
        const uint64_t e = kv.second.start + span_of(kv.second.order) - 1;
        if (kv.second.start <= end && e >= start) exp.push_back(kv.second.r);
    }

    CHECK(got.size() == exp.size());
    for (size_t i = 0; i < got.size(); ++i) CHECK(got[i] == exp[i]);
}

static void unit_tests()
{
    XA xa;
    CHECK(xa.empty());
    CHECK(xa.nr_entries() == 0);
    CHECK(xa.height() == 0);
    CHECK(xa.find(0) == nullptr);
    CHECK(xa.erase(0) == nullptr);

    /* 边界索引与扩展/收缩。 */
    rec a{0, 0, 1};
    rec b{63, 0, 2};
    rec c{64, 0, 3};
    rec d{4095, 0, 4};
    rec e{4096, 0, 5};
    rec f{1ull << 32, 0, 6};

    CHECK(xa.insert(&a, a.key, 0));
    CHECK(xa.insert(&b, b.key, 0));
    CHECK(xa.insert(&c, c.key, 0));
    CHECK(xa.insert(&d, d.key, 0));
    CHECK(xa.insert(&e, e.key, 0));
    CHECK(xa.insert(&f, f.key, 0));
    CHECK(xa.nr_entries() == 6);

    /* 提前停止：回调返回 false 后不得再访问后续 entry。 */
    size_t seen = 0;
    xa.for_each([&](uint64_t, rec&) { ++seen; return false; });
    CHECK(seen == 1);

    CHECK(xa.find(0) == &a);
    CHECK(xa.find(1) == nullptr);
    CHECK(xa.find(63) == &b);
    CHECK(xa.find(64) == &c);
    CHECK(xa.find(4095) == &d);
    CHECK(xa.find(4096) == &e);
    CHECK(xa.find(1ull << 32) == &f);
    CHECK(xa.find((1ull << 32) + 1) == nullptr);

    CHECK(!xa.insert(&a, a.key, 0));      /* 重复 */
    CHECK(xa.erase(64) == &c);
    CHECK(xa.find(64) == nullptr);
    CHECK(xa.nr_entries() == 5);

    /* 多 index：order 3 覆盖 8 页。 */
    rec g{8, 3, 7};
    CHECK(xa.insert(&g, g.key, 3));
    for (uint64_t i = 8; i < 16; ++i) CHECK(xa.find(i) == &g);
    CHECK(xa.find(7) == nullptr);
    CHECK(xa.find(16) == nullptr);
    CHECK(!xa.insert(&a, a.key, 3));      /* 与已有 g 重叠 */

    rec h{16, 3, 8};
    CHECK(xa.insert(&h, h.key, 3));       /* 紧邻，不冲突 */
    CHECK(xa.erase(10) == &g);      /* 从中间擦除整块 */
    for (uint64_t i = 8; i < 16; ++i) CHECK(xa.find(i) == nullptr);
    CHECK(xa.find(16) == &h);

    xa.clear();
    CHECK(xa.empty());
    CHECK(xa.height() == 0);
}

static void multi_order_tests()
{
    XA xa;
    Oracle o;

    struct item { uint64_t start; unsigned order; rec r; };
    std::vector<item> items;
    items.reserve(16);

    const unsigned orders[] = {0, 3, 5, 6, 9, 11, 12, 18};
    uint64_t key = 0;
    for (unsigned order : orders) {
        const uint64_t size = span_of(order);
        key = (key + size - 1) & ~(size - 1);   /* 对齐 */
        items.push_back(item{key, order, rec{key, order, order}});
        key += size;
    }

    for (auto& it : items) {
        CHECK(!oracle_conflict(o, it.start, it.order));
        CHECK(xa.insert(&it.r, it.start, it.order));
        o[it.start] = oracle_entry{it.start, it.order, &it.r};
    }

    for (const auto& it : items) {
        const uint64_t end = it.start + span_of(it.order) - 1;
        CHECK(xa.find(it.start) == &it.r);
        CHECK(xa.find(end) == &it.r);
        if (it.start > 0) CHECK(xa.find(it.start - 1) != &it.r);
    }

    check_all_order(xa, o);
    check_range(xa, o, 0, 1);
    check_range(xa, o, 0, UINT64_MAX);
    check_range(xa, o, items[3].start, span_of(items[3].order));
    check_range(xa, o, items[6].start + 1, 8);

    /* 从中间擦除多 index，整块消失。 */
    for (auto& it : items) {
        const uint64_t mid = it.start + span_of(it.order) / 2;
        CHECK(xa.erase(mid) == &it.r);
        o.erase(it.start);
        CHECK(xa.find(it.start) == nullptr);
        CHECK(xa.find(mid) == nullptr);
    }
    CHECK(xa.empty());
}

static void prune_tests()
{
    XA xa;

    rec a{1ull << 40, 0, 1};
    rec b{1ull << 48, 0, 2};
    CHECK(xa.insert(&a, a.key, 0));
    CHECK(xa.insert(&b, b.key, 0));
    CHECK(xa.height() >= 2);

    CHECK(xa.erase(1ull << 48) == &b);
    CHECK(xa.erase(1ull << 40) == &a);
    CHECK(xa.empty());
    CHECK(xa.height() == 0);

    /* 根收缩：只留 slot 0 子树时，根应下沉。 */
    rec c{0, 0, 3};
    rec d{64, 0, 4};
    CHECK(xa.insert(&d, d.key, 0));
    CHECK(xa.insert(&c, c.key, 0));
    const unsigned before = xa.height();
    CHECK(xa.erase(64) == &d);
    CHECK(xa.find(0) == &c);
    CHECK(xa.height() < before);
}

static uint64_t rng_next(uint64_t& s)
{
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
}

static void chaos(uint64_t seed)
{
    XA xa;
    Oracle o;
    std::vector<rec*> allocated;
    allocated.reserve(40000);

    const uint64_t key_space = 1ull << 40;
    const unsigned order_choices[] = {0, 0, 0, 0, 0, 0, 0, 0,
                                      3, 3, 3, 6, 9, 11, 12, 18};

    uint64_t s = seed ? seed : 0x9e3779b97f4a7c15ull;
    uint64_t ops = 1000000;

    for (uint64_t n = 0; n < ops; ++n) {
        const uint64_t r = rng_next(s);
        const unsigned kind = static_cast<unsigned>(r % 100);

        if (kind < 35) {
            const unsigned order =
                order_choices[rng_next(s) % (sizeof(order_choices) / sizeof(order_choices[0]))];
            const uint64_t mask = span_of(order) - 1;
            const uint64_t key =
                (rng_next(s) % key_space) & ~mask;

            rec* p = new rec{key, order, n};
            const bool expect = !oracle_conflict(o, key, order);
            const bool ok = xa.insert(p, p->key, order);
            CHECK(ok == expect);
            if (ok) {
                o[key] = oracle_entry{key, order, p};
                allocated.push_back(p);
            } else {
                delete p;
            }
        } else if (kind < 65) {
            const uint64_t idx = rng_next(s) % key_space;
            oracle_entry* exp = oracle_find(o, idx);
            CHECK(xa.find(idx) == (exp ? exp->r : nullptr));
        } else if (kind < 90) {
            const uint64_t idx = rng_next(s) % key_space;
            oracle_entry* exp = oracle_find(o, idx);
            rec* got = xa.erase(idx);
            CHECK(got == (exp ? exp->r : nullptr));
            if (exp) o.erase(exp->start);
        } else {
            /* 冲突检测：轻量 O(log N)，每 op 都可做。 */
            const unsigned order = order_choices[rng_next(s) %
                (sizeof(order_choices) / sizeof(order_choices[0]))];
            const uint64_t key = (rng_next(s) % key_space) & ~(span_of(order) - 1);
            const bool wc = xa.find_conflict(key, order);
            const bool oc = oracle_conflict(o, key, order);
            if (wc != oc) {
                std::printf("##CONFLICT_DEBUG## n=%llu key=%llu order=%u wc=%d oc=%d "
                            "tree_n=%llu height=%u\n",
                            (unsigned long long)n, (unsigned long long)key, order,
                            (int)wc, (int)oc,
                            (unsigned long long)xa.nr_entries(), xa.height());
                oracle_entry* cov = oracle_find(o, key);
                if (cov != nullptr) {
                    std::printf("  covering start=%llu order=%u end=%llu r=%p\n",
                                (unsigned long long)cov->start, cov->order,
                                (unsigned long long)(cov->start +
                                    span_of(cov->order) - 1),
                                (void*)cov->r);
                }
                std::printf("  wheel_find=%p\n", (void*)xa.find(key));
                for (const auto& kv : o) {
                    const uint64_t e = kv.first + span_of(kv.second.order) - 1;
                    if (e >= key && kv.first <= key) {
                        std::printf("  hit start=%llu order=%u end=%llu\n",
                                    (unsigned long long)kv.first, kv.second.order,
                                    (unsigned long long)e);
                    }
                }
                die("find_conflict mismatch", key, order);
            }
        }

        /* 全表/范围对拍是 O(N)，只周期性做，避免把混沌测试变成 O(N²)。 */
        if ((n % 50000) == 0) {
            check_all_order(xa, o);
            CHECK(xa.nr_entries() == o.size());

            const uint64_t start = rng_next(s) % key_space;
            const uint64_t len = 1 + (rng_next(s) % (1ull << 20));
            check_range(xa, o, start, len);
        }
    }

    check_all_order(xa, o);
    CHECK(xa.nr_entries() == o.size());

    xa.clear();
    CHECK(xa.empty());
    CHECK(xa.height() == 0);
    for (rec* p : allocated) delete p;
}

int main(int argc, char** argv)
{
    const uint64_t seed = (argc > 1)
        ? static_cast<uint64_t>(std::strtoull(argv[1], nullptr, 0))
        : 0;

    unit_tests();
    std::printf("##XARRAY_UNIT_PASS##\n");

    multi_order_tests();
    std::printf("##XARRAY_RANGE_PASS##\n");

    prune_tests();
    std::printf("##XARRAY_PRUNE_PASS##\n");

    chaos(seed);
    std::printf("##XARRAY_CHAOS_PASS## ops=1000000\n");

    return 0;
}
