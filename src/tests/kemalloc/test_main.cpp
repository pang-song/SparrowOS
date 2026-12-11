// kemalloc Phase 1 + Phase 2 + Phase 3 宿主测试。
//
// 覆盖：边界 size / 每 class 往返 / 对齐 / realloc / 非法输入 /
// slab+extent 混合 / 侧表对账 / page->slab 哈希扩容 /
// per-CPU cache 快路径 / 多线程并发冒烟 / 固定种子 10 万次随机扰动。
//
// 参数：--small-max=N（默认 4096，可 8192）、--max-cpus=N（默认 16）。

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <new>

#include "memory/kemalloc/bins.h"
#include "memory/kemalloc/cache.h"
#include "memory/kemalloc/extent.h"
#include "memory/kemalloc/guard.h"
#include "memory/kemalloc/kemalloc.h"
#include "memory/kemalloc/pagemap.h"
#include "memory/kemalloc/port.h"
#include "memory/kemalloc/sc.h"
#include "memory/kemalloc/sweeper.h"

using namespace kemalloc;

namespace {

int g_fail = 0;
int g_checks = 0;
uint32_t g_small = 4096;
bool g_quick = false;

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

void fill_pattern(void* p, size_t n, uint8_t pat) { memset(p, pat, n); }

bool pattern_ok(const void* p, size_t n, uint8_t pat) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        if (b[i] != pat) {
            return false;
        }
    }
    return true;
}

snapshot_t snapshot() {
    snapshot_t s{};
    CHECK(debug_snapshot(&s) == status::ok);
    return s;
}

// 单线程对账：清空 cache 后，存活指针数 == 已分配 region + 已分配 extent，
// 且元数据槽数 == slab + extent（live + free）。
void check_invariants(uint32_t expected_live) {
    CHECK_STATUS(debug_drain_caches(), status::ok);
    CHECK_STATUS(validate(), status::ok);
    snapshot_t s = snapshot();
    CHECK(s.slab_allocated + s.extent_live == expected_live);
    CHECK(s.meta_slots_used == s.slab_count + s.extent_live + s.extent_free);
}

// ── guard.h 语义（宿主假 IF）─────────────────────────────────────────────
void test_guard_semantics() {
    CHECK(!os::irq_disabled());
    {
        os::irq_guard a;
        CHECK(os::irq_disabled());
        {
            os::irq_guard b;
            CHECK(os::irq_disabled());
        }
        CHECK(os::irq_disabled());  // 内层 restore 回 IF=0
    }
    CHECK(!os::irq_disabled());  // 外层 restore 回初始值

    static os::lock_t lock;
    static bool lock_ready = false;
    if (!lock_ready) {
        os::lock_init(lock);
        lock_ready = true;
    }
    {
        os::irq_lock_guard g(lock);
        CHECK(os::irq_disabled());
        {
            os::irq_trylock_guard t(lock);
            CHECK(!t.locked());
            CHECK(os::irq_disabled());  // 外层临界区仍然关中断
        }
        CHECK(os::irq_disabled());
    }
    CHECK(!os::irq_disabled());

    // 未持有外层 irq 时试锁失败，不得留下关中断状态。
    os::lock_acquire(lock);
    CHECK(!os::irq_disabled());
    {
        os::irq_trylock_guard t(lock);
        CHECK(!t.locked());
        CHECK(!os::irq_disabled());
    }
    os::lock_release(lock);

    {
        os::irq_trylock_guard t(lock);
        CHECK(t.locked());
        CHECK(os::irq_disabled());
    }
    CHECK(!os::irq_disabled());
}

void test_before_enable() {
    CHECK(!is_enabled());
    void* p = reinterpret_cast<void*>(0x1);
    CHECK_STATUS(alloc_impl(16, alloc_flags{}, &p), status::not_enabled);
    CHECK(p == reinterpret_cast<void*>(0x1));
    CHECK_STATUS(per_cpu_init(0), status::not_enabled);
    int stack_obj = 0;
    CHECK_STATUS(kemalloc::free(&stack_obj), status::not_enabled);
}

void test_sc_table() {
    uint32_t n = sc::class_count();
    CHECK(n >= 20);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const sc::class_info& ci = sc::info(i);
        CHECK(ci.region_size > prev);
        CHECK(ci.region_size % 8 == 0);
        CHECK(ci.region_size <= sc::KEMALLOC_SMALL_MAX_LIMIT);
        CHECK(ci.nregions > 0);
        CHECK(ci.nregions <= sc::KEMALLOC_MAX_REGIONS);
        CHECK(ci.slab_data_bytes % ci.region_size == 0);
        CHECK(ci.nregions == ci.slab_data_bytes / ci.region_size);
        prev = ci.region_size;
    }
    CHECK(sc::info(0).region_size == 8);
    CHECK(sc::lookup(1, 3) == 0);
    CHECK(sc::lookup(8, 3) == 0);
    CHECK(sc::lookup(9, 3) == 1);
    CHECK(sc::lookup(g_small, 3) == static_cast<int>(n - 1));
    int a16 = sc::lookup(80, 4);
    int a32 = sc::lookup(80, 5);
    CHECK(sc::info(a16).region_size % 16 == 0);
    CHECK(sc::info(a32).region_size % 32 == 0);
    CHECK(sc::info(a32).region_size >= 96);
    int a12 = sc::lookup(1, 12);
    CHECK(a12 >= 0 && sc::info(a12).region_size == 4096);
    if (g_small == 8192) {
        int e = sc::lookup(8192, 3);
        CHECK(e >= 0 && sc::info(e).region_size == 8192);
        CHECK(sc::info(e).slab_data_pages == 2);
        CHECK(sc::info(e).nregions == 1);
    }
}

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
        CHECK_STATUS(kemalloc::free(p), status::ok);
    }
    check_invariants(0);

    const size_t bounds[] = {1, 7, 8, g_small - 1, g_small};
    for (size_t s : bounds) {
        void* p = alloc(s);
        CHECK(p != nullptr);
        fill_pattern(p, s, 0x5A);
        CHECK(pattern_ok(p, s, 0x5A));
        CHECK_STATUS(kemalloc::free(p), status::ok);
    }
    check_invariants(0);

    void* p = nullptr;
    CHECK_STATUS(alloc_impl(0, alloc_flags{}, &p), status::invalid_argument);
    CHECK_STATUS(alloc_impl(max_allocation() + 1, alloc_flags{}, &p),
                 status::size_too_large);
    alloc_flags bad{};
    bad.align_log2 = 13;
    CHECK_STATUS(alloc_impl(16, bad, &p), status::invalid_argument);
    CHECK_STATUS(alloc_impl(g_small + 1, bad, &p), status::invalid_argument);
}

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
            CHECK_STATUS(kemalloc::free(p), status::ok);
        }
    }
    check_invariants(0);
}

void test_realloc() {
    void* p = kemalloc::realloc(nullptr, 100);
    CHECK(p != nullptr);
    fill_pattern(p, 100, 0x11);

    int ci = sc::lookup(40, 3);
    size_t same_lo = 33;
    size_t same_hi = sc::info(ci).region_size;
    void* q = alloc(same_lo);
    CHECK(q != nullptr);
    fill_pattern(q, same_lo, 0x22);
    void* q2 = kemalloc::realloc(q, same_hi);
    CHECK(q2 == q);
    if (q2 == q) {
        CHECK(pattern_ok(q, same_lo, 0x22));
    }
    void* q3 = kemalloc::realloc(q2, same_lo);
    CHECK(q3 == q2);
    kemalloc::free(q3);

    void* r = alloc(40);
    CHECK(r != nullptr);
    fill_pattern(r, 40, 0x33);
    void* r2 = kemalloc::realloc(r, 1000);
    CHECK(r2 != nullptr);
    CHECK(r2 != r);
    CHECK(pattern_ok(r2, 40, 0x33));
    kemalloc::free(r2);

    void* t = alloc(2000);
    CHECK(t != nullptr);
    fill_pattern(t, 2000, 0x44);
    void* t2 = kemalloc::realloc(t, 50);
    CHECK(t2 != nullptr);
    CHECK(t2 != t);
    CHECK(pattern_ok(t2, 50, 0x44));
    kemalloc::free(t2);

    void* u = nullptr;
    CHECK_STATUS(realloc_impl(p, 0, alloc_flags{}, &u), status::ok);
    CHECK(u == nullptr);

    check_invariants(0);
}

void test_invalid() {
    void* p = alloc(64);
    CHECK(p != nullptr);
    CHECK_STATUS(kemalloc::free(static_cast<unsigned char*>(p) + 8), status::invalid_pointer);
    CHECK_STATUS(kemalloc::free(p), status::ok);
    CHECK_STATUS(kemalloc::free(p), status::double_free);
    int stack_obj = 0;
    CHECK_STATUS(kemalloc::free(&stack_obj), status::invalid_pointer);
    static unsigned char g_static[128];
    CHECK_STATUS(kemalloc::free(g_static), status::invalid_pointer);
    CHECK_STATUS(kemalloc::free(nullptr), status::ok);
    void* out = nullptr;
    CHECK_STATUS(realloc_impl(&stack_obj, 32, alloc_flags{}, &out),
                 status::invalid_pointer);
    CHECK_STATUS(realloc_impl(p, 32, alloc_flags{}, &out), status::double_free);
    check_invariants(0);
}

// ── sweeper（真实时间阈值）──────────────────────────────────────────────
void test_sweeper() {
    // 冷判边界：活跃 cache 不回收，超过 idle 后回收。
    sweeper::set_sweep_period_us(1000);
    sweeper::set_low_watermark_bytes(1234);
    CHECK(sweeper::low_watermark_bytes() == 1234);
    sweeper::set_cold_idle_us(1000000);  // 1s，远大于测试时长
    uint32_t cpu = os::cpu_id();
    cache::cpu_cache_t* c = cache::get(cpu);
    CHECK(c != nullptr);

    // 制造缓存对象：分配一批再释放（free 压栈）。
    void* warm[32];
    for (uint32_t i = 0; i < 32; ++i) {
        warm[i] = alloc(200);
        CHECK(warm[i] != nullptr);
    }
    for (uint32_t i = 0; i < 32; ++i) {
        CHECK_STATUS(kemalloc::free(warm[i]), status::ok);
    }
    uint64_t last = cache::last_use(c);
    sweeper::step_result r1 = sweeper::sweep_step(last + 10);
    CHECK(r1.reclaimed == 0);  // 仍热，不回收

    // 阈值调小，喂一个超过 idle 的时间戳 -> 应回收。
    sweeper::set_cold_idle_us(100);
    uint64_t last2 = cache::last_use(c);
    sweeper::step_result r2 = sweeper::sweep_step(last2 + 1000);
    CHECK(r2.reclaimed > 0);

    sweeper::stats_t st = sweeper::stats();
    CHECK(st.reclaimed >= r2.reclaimed);
    CHECK(st.reclaimed > 0);
    // duration 在极快机器上可能为 0us；用三元和判定至少有一项非零。
    CHECK(st.duration_total_us + st.lock_wait_total_us + st.reclaimed > 0);
    CHECK(st.alloc_fail_after_sweep == 0);  // 正常路径不人为制造 OOM

    // start/stop 可重复。
    CHECK_STATUS(sweeper::start_background(), status::ok);
    CHECK(sweeper::background_active());
    CHECK_STATUS(sweeper::start_background(), status::ok);
    CHECK_STATUS(sweeper::stop_background(), status::ok);
    CHECK(!sweeper::background_active());
    CHECK_STATUS(sweeper::stop_background(), status::ok);
    CHECK_STATUS(sweeper::start_background(), status::ok);
    CHECK_STATUS(sweeper::stop_background(), status::ok);

    sweeper::set_cold_idle_us(50000);
    check_invariants(0);
}

// ── extent ───────────────────────────────────────────────────────────────
void test_extent() {
    size_t sizes[] = {g_small + 1, g_small + 4096, 16384, 65536, 1048576};
    for (size_t s : sizes) {
        if (s > max_allocation()) {
            continue;
        }
        void* p = alloc(s);
        CHECK(p != nullptr);
        if (p == nullptr) {
            continue;
        }
        CHECK(reinterpret_cast<uintptr_t>(p) % 4096 == 0);
        fill_pattern(p, s, 0x77);
        CHECK(pattern_ok(p, s, 0x77));
        CHECK_STATUS(kemalloc::free(p), status::ok);
    }
    check_invariants(0);

    // extent 双 free / interior。
    void* e = alloc(8192);
    CHECK(e != nullptr);
    CHECK_STATUS(kemalloc::free(static_cast<unsigned char*>(e) + 1), status::invalid_pointer);
    CHECK_STATUS(kemalloc::free(e), status::ok);
    CHECK_STATUS(kemalloc::free(e), status::double_free);

    // 小 -> 大（跨到 extent）再缩回（跨回 slab）。
    void* m = alloc(100);
    CHECK(m != nullptr);
    fill_pattern(m, 100, 0x88);
    void* big = kemalloc::realloc(m, 10000);
    CHECK(big != nullptr);
    CHECK(pattern_ok(big, 100, 0x88));
    void* small = kemalloc::realloc(big, 200);
    CHECK(small != nullptr);
    CHECK(pattern_ok(small, 100, 0x88));
    CHECK_STATUS(kemalloc::free(small), status::ok);

    // extent 原地缩/扩（同一 extent 足够大时返回同地址）。
    void* x = alloc(20000);
    CHECK(x != nullptr);
    fill_pattern(x, 20000, 0x99);
    void* x2 = kemalloc::realloc(x, 12000);
    CHECK(x2 == x);
    CHECK(pattern_ok(x2, 12000, 0x99));
    CHECK_STATUS(kemalloc::free(x2), status::ok);

    // extent 对齐（页）。
    alloc_flags f{};
    f.align_log2 = 12;
    void* a = nullptr;
    CHECK_STATUS(alloc_impl(g_small + 1, f, &a), status::ok);
    CHECK(a != nullptr);
    CHECK(reinterpret_cast<uintptr_t>(a) % 4096 == 0);
    CHECK_STATUS(kemalloc::free(a), status::ok);
    check_invariants(0);
}

// ── extent 空闲老化 ───────────────────────────────────────────────────────
void test_extent_aging() {
    size_t size = g_small + 4096;  // 至少 2 页
    void* e = alloc(size);
    CHECK(e != nullptr);
    CHECK_STATUS(kemalloc::free(e), status::ok);
    extent::stats_t s0 = extent::stats();
    CHECK(s0.free_count > 0);
    CHECK(s0.free_pages > 0);

    // 阈值未到：不动。
    sweeper::set_extent_idle_us(1000000);
    (void)sweeper::sweep_step(os::now_us());
    extent::stats_t s1 = extent::stats();
    CHECK(s1.free_count == s0.free_count);
    CHECK(s1.free_pages == s0.free_pages);

    // 喂超过阈值的时间戳：归还后 free_count/free_pages 下降。
    sweeper::set_extent_idle_us(10);
    uint64_t future = os::now_us() + 1000;
    (void)sweeper::sweep_step(future);
    extent::stats_t s2 = extent::stats();
    CHECK(s2.free_count < s1.free_count);
    CHECK(s2.free_pages < s1.free_pages);
    sweeper::set_extent_idle_us(1000000);
    check_invariants(0);
}

// ── pagemap 扩容 ─────────────────────────────────────────────────────────
void test_pagemap_growth() {
    const uint32_t kCount = g_quick ? 600 : 1200;
    static void* ptrs[1200];
    snapshot_t before = snapshot();
    size_t size = g_small + 1;  // 至少 2 页/个
    for (uint32_t i = 0; i < kCount; ++i) {
        ptrs[i] = alloc(size);
        CHECK(ptrs[i] != nullptr);
    }
    snapshot_t mid = snapshot();
    CHECK(mid.pagemap_capacity > before.pagemap_capacity);
    for (uint32_t i = 0; i < kCount; ++i) {
        CHECK_STATUS(kemalloc::free(ptrs[i]), status::ok);
    }
    check_invariants(0);
}

// ── 多线程冒烟 ───────────────────────────────────────────────────────────
struct thread_arg {
    uint32_t id;
    uint32_t iters;
    int failures;
};

void* thread_worker(void* raw) {
    auto* a = static_cast<thread_arg*>(raw);
    uint32_t slot = os::cpu_id();
    if (per_cpu_init(slot) != status::ok) {
        ++a->failures;
        return nullptr;
    }
    const size_t sizes[] = {16, 64, 200, 1000, 4000};
    constexpr uint32_t kLive = 64;
    void* live[kLive];
    for (uint32_t i = 0; i < kLive; ++i) {
        live[i] = nullptr;
    }
    uint32_t seed = 0x12345678u + a->id * 2654435761u;
    for (uint32_t it = 0; it < a->iters; ++it) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        uint32_t idx = seed % kLive;
        if (live[idx] != nullptr) {
            if (kemalloc::free(live[idx]) != status::ok) {
                ++a->failures;
            }
            live[idx] = nullptr;
        } else {
            size_t s = sizes[seed % (sizeof(sizes) / sizeof(sizes[0]))];
            void* p = alloc(s);
            if (p == nullptr) {
                ++a->failures;
            } else {
                memset(p, static_cast<int>(a->id), s < 64 ? s : 64);
                live[idx] = p;
            }
        }
    }
    for (uint32_t i = 0; i < kLive; ++i) {
        if (live[i] != nullptr) {
            if (kemalloc::free(live[i]) != status::ok) {
                ++a->failures;
            }
        }
    }
    return nullptr;
}

void test_concurrent(uint32_t threads) {
    pthread_t tids[8];
    thread_arg args[8];
    CHECK(threads <= 8);
    for (uint32_t i = 0; i < threads; ++i) {
        args[i] = thread_arg{i, g_quick ? 2000u : 20000u, 0};
        CHECK(pthread_create(&tids[i], nullptr, thread_worker, &args[i]) == 0);
    }
    for (uint32_t i = 0; i < threads; ++i) {
        pthread_join(tids[i], nullptr);
        CHECK(args[i].failures == 0);
    }
    check_invariants(0);
}

// ── 随机扰动（slab + extent 混合）────────────────────────────────────────
struct live_entry {
    void* p;
    size_t size;
    uint8_t pat;
    bool extent;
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
    size_t big_max = static_cast<size_t>(g_small) * 4;
    if (big_max > 65536) {
        big_max = 65536;
    }

    const uint32_t ops = g_quick ? 3000u : 100000u;
    for (uint32_t op = 0; op < ops; ++op) {
        uint32_t r = rnd();
        bool do_alloc = (n == 0) || ((r % 100) < 45);
        bool do_realloc = !do_alloc && ((r % 100) < 72);
        if (do_alloc) {
            if (n >= kSlots) {
                continue;
            }
            size_t size;
            if ((rnd() % 10) < 7) {
                size = 1 + (rnd() % g_small);
            } else {
                size = g_small + 1 + (rnd() % (big_max - g_small));
            }
            alloc_flags f{};
            uint32_t pick = rnd() % 20;
            f.align_log2 = (pick < 14) ? 3 : (pick < 17 ? 4 : (pick < 19 ? 6 : 12));
            void* p = nullptr;
            status s = alloc_impl(size, f, &p);
            if (s == status::ok) {
                uint8_t pat = pat_counter++;
                fill_pattern(p, size, pat);
                live[n++] = live_entry{p, size, pat, size > g_small};
            }
        } else if (do_realloc) {
            size_t i = rnd() % n;
            live_entry& e = live[i];
            size_t nsize;
            if ((rnd() % 10) < 7) {
                nsize = 1 + (rnd() % g_small);
            } else {
                nsize = g_small + 1 + (rnd() % (big_max - g_small));
            }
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
                e.extent = nsize > g_small;
            }
        } else {
            size_t i = rnd() % n;
            live_entry e = live[i];
            size_t verify = e.size < 64 ? e.size : 64;
            CHECK(pattern_ok(e.p, verify, e.pat));
            CHECK_STATUS(kemalloc::free(e.p), status::ok);
            live[i] = live[n - 1];
            --n;
        }
        if ((op % (g_quick ? 500u : 2000u)) == ((g_quick ? 500u : 2000u) - 1)) {
            check_invariants(static_cast<uint32_t>(n));
        }
    }
    for (size_t i = 0; i < n; ++i) {
        size_t verify = live[i].size < 64 ? live[i].size : 64;
        CHECK(pattern_ok(live[i].p, verify, live[i].pat));
        CHECK_STATUS(kemalloc::free(live[i].p), status::ok);
    }
    check_invariants(0);
}

}  // namespace

int main(int argc, char** argv) {
    uint32_t max_cpus = 16;
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--small-max=", 12) == 0) {
            g_small = static_cast<uint32_t>(atoi(argv[i] + 12));
        } else if (strncmp(argv[i], "--max-cpus=", 11) == 0) {
            max_cpus = static_cast<uint32_t>(atoi(argv[i] + 11));
        } else if (strcmp(argv[i], "--quick") == 0) {
            g_quick = true;
        }
    }
    fprintf(stderr, "== kemalloc host test (small_max=%u, max_cpus=%u) ==\n",
            g_small, max_cpus);

    set_small_max(g_small);
    set_max(8u * 1024u * 1024u);  // 要求钳制到 extent 上限
    CHECK(max_allocation() == KEMALLOC_EXTENT_MAX_BYTES);
    set_max(4u * 1024u * 1024u);
    set_max_cpus(max_cpus);

    test_before_enable();
    CHECK_STATUS(enable(), status::ok);
    CHECK(is_enabled());
    CHECK_STATUS(enable(), status::already_enabled);
    set_max(1024u * 1024u);
    CHECK(max_allocation() == 4u * 1024u * 1024u);
    uint32_t slot = os::cpu_id();
    CHECK_STATUS(per_cpu_init(slot), status::ok);

    test_guard_semantics();
    test_sc_table();
    test_classes_and_bounds();
    test_alignment();
    test_realloc();
    test_invalid();
    test_extent();
    test_sweeper();
    test_extent_aging();
    test_pagemap_growth();
    test_concurrent(2);
    test_concurrent(4);
    test_random();

    check_invariants(0);

    cache_stats_t cs = debug_cache_stats();
    fprintf(stderr, "cache: alloc_hit=%llu alloc_miss=%llu free_hit=%llu free_miss=%llu\n",
            (unsigned long long)cs.alloc_hit, (unsigned long long)cs.alloc_miss,
            (unsigned long long)cs.free_hit, (unsigned long long)cs.free_miss);

    if (g_fail == 0) {
        fprintf(stderr, "== PASS (%d checks) ==\n", g_checks);
        return 0;
    }
    fprintf(stderr, "== FAIL: %d / %d checks ==\n", g_fail, g_checks);
    return 1;
}
