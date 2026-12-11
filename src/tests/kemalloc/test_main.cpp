// kemalloc Phase 0 + Phase 1 单线程宿主测试。
//
// 覆盖：未 enable 拒绝 / 每个 size class 往返 / 边界 size / 对齐 /
// realloc（原地、跨档、NULL、0）/ 非法输入 / slab 元数据巡检 / 固定种子
// 10 万次随机扰动。
//
// 构建与运行见同目录 Makefile（make run / make asan / make compile-kernel-flags）。

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "memory/kemalloc/kemalloc.h"
#include "memory/kemalloc/sc.h"

using namespace kemalloc;

namespace {

int g_fail = 0;
int g_checks = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_fail;                                                      \
        }                                                                  \
    } while (0)

#define CHECK_STATUS(expr, want)                                           \
    do {                                                                   \
        status _s = (expr);                                                \
        ++g_checks;                                                        \
        if (_s != (want)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s => %s (want %s)\n", __FILE__,  \
                    __LINE__, #expr, status_name(_s), status_name(want));  \
            ++g_fail;                                                      \
        }                                                                  \
    } while (0)

void fill_pattern(void* p, size_t n, uint8_t pat) {
    memset(p, pat, n);
}

bool pattern_ok(const void* p, size_t n, uint8_t pat) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        if (b[i] != pat) {
            return false;
        }
    }
    return true;
}

uint32_t total_allocated() {
    uint32_t slabs = 0, allocated = 0;
    status s = debug_stats(&slabs, &allocated);
    CHECK(s == status::ok);
    return allocated;
}

void check_invariants(uint32_t expected_live) {
    CHECK_STATUS(validate(), status::ok);
    CHECK(total_allocated() == expected_live);
}

// ── 未 enable 行为 ───────────────────────────────────────────────────────
void test_before_enable() {
    CHECK(!is_enabled());
    void* p = reinterpret_cast<void*>(0x1);
    CHECK_STATUS(alloc_impl(16, alloc_flags{}, &p), status::not_enabled);
    CHECK(p == reinterpret_cast<void*>(0x1));
    CHECK_STATUS(per_cpu_init(0), status::not_enabled);
    int stack_obj = 0;
    CHECK_STATUS(free(&stack_obj), status::not_enabled);
}

// ── sc 表自洽 ────────────────────────────────────────────────────────────
void test_sc_table() {
    CHECK_STATUS(validate(), status::ok);
    uint32_t n = sc::class_count();
    CHECK(n >= 20);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const sc::class_info& ci = sc::info(i);
        CHECK(ci.region_size > prev);
        CHECK(ci.region_size % 8 == 0);
        CHECK(ci.nregions > 0);
        CHECK(ci.nregions <= sc::KEMALLOC_MAX_REGIONS);
        CHECK(ci.region_size <= 4096);
        CHECK((ci.slab_data_pages * 4096u) % ci.region_size == 0);
        CHECK(ci.nregions == (ci.slab_data_pages * 4096u) / ci.region_size);
        prev = ci.region_size;
    }
    CHECK(sc::info(0).region_size == 8);
    // 查表：最小可容纳。
    int c = sc::lookup(1, 3);
    CHECK(c == 0);
    CHECK(sc::lookup(8, 3) == 0);
    CHECK(sc::lookup(9, 3) == 1);
    CHECK(sc::lookup(4096, 3) == static_cast<int>(n - 1));
    // 对齐跳跃：96 是 16 对齐类但非 32 对齐类。
    int a16 = sc::lookup(80, 4);
    int a32 = sc::lookup(80, 5);
    CHECK(sc::info(a16).region_size % 16 == 0);
    CHECK(sc::info(a32).region_size % 32 == 0);
    CHECK(sc::info(a32).region_size >= 96);
    // 一页对齐只能落在 4096 类。
    int a12 = sc::lookup(1, 12);
    CHECK(a12 >= 0 && sc::info(a12).region_size == 4096);
}

// ── 每档往返 + 边界 size ─────────────────────────────────────────────────
void test_classes_and_bounds() {
    uint32_t n = sc::class_count();
    for (uint32_t i = 0; i < n; ++i) {
        size_t size = sc::info(i).region_size;
        void* p = nullptr;
        CHECK_STATUS(alloc_impl(size, alloc_flags{}, &p), status::ok);
        CHECK(p != nullptr);
        CHECK(reinterpret_cast<uintptr_t>(p) % 8 == 0);
        fill_pattern(p, size, static_cast<uint8_t>(i + 1));
        CHECK(pattern_ok(p, size, static_cast<uint8_t>(i + 1)));
        CHECK_STATUS(free(p), status::ok);
    }
    check_invariants(0);

    const size_t bounds[] = {1, 7, 8, 4095, 4096};
    for (size_t s : bounds) {
        void* p = alloc(s);
        CHECK(p != nullptr);
        fill_pattern(p, s, 0x5A);
        CHECK(pattern_ok(p, s, 0x5A));
        CHECK_STATUS(free(p), status::ok);
    }
    check_invariants(0);

    // 零 / 超小对象分界 / 超上限。
    void* p = nullptr;
    CHECK_STATUS(alloc_impl(0, alloc_flags{}, &p), status::invalid_argument);
    CHECK_STATUS(alloc_impl(4097, alloc_flags{}, &p), status::unsupported);
    CHECK_STATUS(alloc_impl(5000, alloc_flags{}, &p), status::unsupported);
    CHECK_STATUS(alloc_impl(max_allocation() + 1, alloc_flags{}, &p),
                 status::size_too_large);
    CHECK_STATUS(alloc_impl(static_cast<size_t>(max_allocation()), alloc_flags{}, &p),
                 status::unsupported);
    // 对齐超出页：拒绝。
    alloc_flags bad{};
    bad.align_log2 = 13;
    CHECK_STATUS(alloc_impl(16, bad, &p), status::invalid_argument);
}

// ── 对齐 ─────────────────────────────────────────────────────────────────
void test_alignment() {
    const uint8_t aligns[] = {3, 4, 6, 12};
    for (uint8_t al : aligns) {
        alloc_flags f{};
        f.align_log2 = al;
        const size_t sizes[] = {1, 40, 100, 1000};
        for (size_t s : sizes) {
            void* p = nullptr;
            status st = alloc_impl(s, f, &p);
            CHECK(st == status::ok);
            if (st != status::ok) {
                continue;
            }
            CHECK(reinterpret_cast<uintptr_t>(p) % (size_t{1} << al) == 0);
            fill_pattern(p, s, 0xA5);
            CHECK_STATUS(free(p), status::ok);
        }
    }
    check_invariants(0);
}

// ── realloc ──────────────────────────────────────────────────────────────
void test_realloc() {
    // realloc(NULL, n) == alloc
    void* p = realloc(nullptr, 100);
    CHECK(p != nullptr);
    fill_pattern(p, 100, 0x11);

    // 同一档变大：32 和 50 都落在 64 类（具体值随表定，选两个同档 size）。
    int ci = sc::lookup(40, 3);
    size_t same_lo = 33;
    size_t same_hi = sc::info(ci).region_size;
    void* q = alloc(same_lo);
    CHECK(q != nullptr);
    fill_pattern(q, same_lo, 0x22);
    void* q2 = realloc(q, same_hi);
    CHECK(q2 == q);  // 原地扩
    if (q2 == q) {
        CHECK(pattern_ok(q, same_lo, 0x22));
    }
    // 同一档变小（仍原地）。
    void* q3 = realloc(q2, same_lo);
    CHECK(q3 == q2);
    free(q3);

    // 跨档变大：数据前缀保持。
    void* r = alloc(40);
    CHECK(r != nullptr);
    fill_pattern(r, 40, 0x33);
    void* r2 = realloc(r, 1000);
    CHECK(r2 != nullptr);
    CHECK(r2 != r);  // 不同档 => 搬迁
    CHECK(pattern_ok(r2, 40, 0x33));
    free(r2);

    // 跨档变小：数据前缀保持。
    void* t = alloc(2000);
    CHECK(t != nullptr);
    fill_pattern(t, 2000, 0x44);
    void* t2 = realloc(t, 50);
    CHECK(t2 != nullptr);
    CHECK(t2 != t);
    CHECK(pattern_ok(t2, 50, 0x44));
    free(t2);

    // realloc(ptr, 0) == free，返回 null，ok。
    void* u = nullptr;
    CHECK_STATUS(realloc_impl(p, 0, alloc_flags{}, &u), status::ok);
    CHECK(u == nullptr);

    check_invariants(0);
}

// ── 非法输入 ─────────────────────────────────────────────────────────────
void test_invalid() {
    void* p = alloc(64);
    CHECK(p != nullptr);
    // interior pointer
    CHECK_STATUS(free(static_cast<unsigned char*>(p) + 8), status::invalid_pointer);
    CHECK_STATUS(free(p), status::ok);
    // double free
    CHECK_STATUS(free(p), status::double_free);
    // 野指针
    int stack_obj = 0;
    CHECK_STATUS(free(&stack_obj), status::invalid_pointer);
    static unsigned char g_static[128];
    CHECK_STATUS(free(g_static), status::invalid_pointer);
    // free(NULL)
    CHECK_STATUS(free(nullptr), status::ok);
    // 非法 realloc 指针
    void* out = nullptr;
    CHECK_STATUS(realloc_impl(&stack_obj, 32, alloc_flags{}, &out),
                 status::invalid_pointer);
    CHECK_STATUS(realloc_impl(p, 32, alloc_flags{}, &out), status::double_free);
    check_invariants(0);
}

// ── 随机扰动 ─────────────────────────────────────────────────────────────
struct live_entry {
    void* p;
    size_t size;
    uint8_t pat;
};

uint64_t g_rng = 0x9E3779B97F4A7C15ULL;

uint32_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return static_cast<uint32_t>(g_rng >> 11);
}

void test_random() {
    constexpr size_t kSlots = 400;
    static live_entry live[kSlots];
    size_t n = 0;
    uint8_t pat_counter = 1;

    for (uint32_t op = 0; op < 100000; ++op) {
        uint32_t r = rnd();
        bool do_alloc = (n == 0) || ((r % 100) < 45);
        bool do_realloc = !do_alloc && ((r % 100) < 72);
        if (do_alloc) {
            if (n >= kSlots) {
                continue;
            }
            size_t size = 1 + (rnd() % 4096);
            alloc_flags f{};
            uint32_t pick = rnd() % 10;
            f.align_log2 = (pick < 7) ? 3 : (pick == 7 ? 4 : (pick == 8 ? 6 : 12));
            void* p = nullptr;
            status s = alloc_impl(size, f, &p);
            if (s == status::ok) {
                uint8_t pat = pat_counter++;
                fill_pattern(p, size, pat);
                live[n++] = live_entry{p, size, pat};
            }
        } else if (do_realloc) {
            size_t i = rnd() % n;
            live_entry& e = live[i];
            size_t nsize = 1 + (rnd() % 4096);
            size_t verify = e.size < 64 ? e.size : 64;
            CHECK(pattern_ok(e.p, verify, e.pat));
            alloc_flags f{};
            f.align_log2 = 3;
            void* np = nullptr;
            status s = realloc_impl(e.p, nsize, f, &np);
            if (s == status::ok) {
                size_t keep = e.size < nsize ? e.size : nsize;
                if (keep > 64) {
                    keep = 64;
                }
                CHECK(pattern_ok(np, keep, e.pat));
                uint8_t pat = pat_counter++;
                fill_pattern(np, nsize, pat);
                e.p = np;
                e.size = nsize;
                e.pat = pat;
            }
        } else {
            size_t i = rnd() % n;
            live_entry e = live[i];
            size_t verify = e.size < 64 ? e.size : 64;
            CHECK(pattern_ok(e.p, verify, e.pat));
            CHECK_STATUS(free(e.p), status::ok);
            live[i] = live[n - 1];
            --n;
        }
        if ((op % 2000) == 1999) {
            check_invariants(static_cast<uint32_t>(n));
        }
    }
    for (size_t i = 0; i < n; ++i) {
        size_t verify = live[i].size < 64 ? live[i].size : 64;
        CHECK(pattern_ok(live[i].p, verify, live[i].pat));
        CHECK_STATUS(free(live[i].p), status::ok);
    }
    check_invariants(0);
}

}  // namespace

int main() {
    fprintf(stderr, "== kemalloc Phase 0/1 host test ==\n");

    set_small_max(4096);
    set_max(4u * 1024u * 1024u);

    test_before_enable();
    CHECK_STATUS(enable(), status::ok);
    CHECK(is_enabled());
    CHECK_STATUS(enable(), status::already_enabled);
    CHECK_STATUS(per_cpu_init(0), status::ok);

    test_sc_table();
    test_classes_and_bounds();
    test_alignment();
    test_realloc();
    test_invalid();
    test_random();

    check_invariants(0);

    if (g_fail == 0) {
        fprintf(stderr, "== PASS (%d checks) ==\n", g_checks);
        return 0;
    }
    fprintf(stderr, "== FAIL: %d / %d checks ==\n", g_fail, g_checks);
    return 1;
}
