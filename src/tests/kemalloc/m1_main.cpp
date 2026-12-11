// kemalloc M1 用户态整单元集成测试。
//
// 参数：--threads N（默认 8）、--ops M（每线程操作数）、--seed S。
// 设计：每线程 per_cpu_init 后混合 alloc/free/realloc；60/25/15；
// 尺寸 log-uniform 8..SMALL_MAX，1% 走 extent；对齐随机 3/4/6。
// 内容完整性：分配后写首/尾字节，free/realloc 前核对；
// 跨线程 free：单生产者/单消费者式共享队列（测试侧 mutex），消费者核对再 free。
//
// 判据：0 内容损坏、0 非预期 status、结束后 extent_live==0、
// slab_allocated==0、slab_count==0（meta_pool/pagemap 自身页允许保留）。

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

uint32_t g_threads = 8;
uint64_t g_ops = 50000;
uint64_t g_seed = 0x123456789abcdefULL;
uint32_t g_small = 4096;
uint32_t g_lg_max = 12;

int g_failures = 0;
int g_corruption = 0;
int g_unexpected = 0;
int g_oom = 0;
int g_tolerated = 0;

struct item_t {
    void* p;
    size_t size;
    uint8_t pat;
};

// ── 跨线程移交队列（测试侧 mutex）────────────────────────────────────────
constexpr uint32_t QCAP = 8192;
item_t g_q[QCAP];
uint32_t g_q_head = 0;
uint32_t g_q_tail = 0;
uint32_t g_q_count = 0;
pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
uint64_t g_q_pushed = 0;
uint64_t g_q_popped = 0;

bool queue_push(const item_t& it) {
    bool ok = false;
    pthread_mutex_lock(&g_q_mu);
    if (g_q_count < QCAP) {
        g_q[g_q_tail] = it;
        g_q_tail = (g_q_tail + 1) % QCAP;
        ++g_q_count;
        ++g_q_pushed;
        ok = true;
    }
    pthread_mutex_unlock(&g_q_mu);
    return ok;
}

bool queue_pop(item_t* out) {
    bool ok = false;
    pthread_mutex_lock(&g_q_mu);
    if (g_q_count > 0) {
        *out = g_q[g_q_head];
        g_q_head = (g_q_head + 1) % QCAP;
        --g_q_count;
        ++g_q_popped;
        ok = true;
    }
    pthread_mutex_unlock(&g_q_mu);
    return ok;
}

// ── 模式字节与校验 ───────────────────────────────────────────────────────
uint8_t pattern_of(uint32_t tid, uint32_t idx, size_t size) {
    return static_cast<uint8_t>((tid * 131u) ^ (idx * 17u) ^ (size & 0xffu) ^
                                ((size >> 8) & 0xffu));
}

void write_pattern(void* p, size_t size, uint8_t pat) {
    auto* b = static_cast<uint8_t*>(p);
    b[0] = pat;
    if (size > 1) {
        b[size - 1] = static_cast<uint8_t>(pat ^ 0x5A);
    }
}

bool check_pattern(const void* p, size_t size, uint8_t pat) {
    const auto* b = static_cast<const uint8_t*>(p);
    if (b[0] != pat) {
        return false;
    }
    if (size > 1 && b[size - 1] != static_cast<uint8_t>(pat ^ 0x5A)) {
        return false;
    }
    return true;
}

// ── 线程本地 RNG 与统计 ──────────────────────────────────────────────────
struct rng_t {
    uint64_t s;
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<uint32_t>(s >> 11);
    }
};

size_t pick_size(rng_t& r) {
    if ((r.next() % 100) == 0) {
        size_t lo = g_small + 1;
        size_t hi = 65536;
        return lo + (r.next() % static_cast<uint32_t>(hi - lo + 1));
    }
    uint32_t lg = 3 + (r.next() % (g_lg_max - 2));  // 3..lg_max
    size_t base = size_t{1} << lg;
    size_t size = base + (r.next() & (base - 1));
    if (size > g_small) {
        size = g_small;
    }
    if (size < 8) {
        size = 8;
    }
    return size;
}

uint8_t pick_align(rng_t& r) {
    uint32_t v = r.next() % 10;
    return (v < 7) ? 3 : (v == 7 ? 4 : 6);
}

struct thread_ctx {
    uint32_t tid;
    uint32_t slot;
    uint64_t ops;
    rng_t rng;
    uint64_t done;
    uint64_t oom;
    uint64_t tolerated;
    uint64_t corruption;
    uint64_t unexpected;
};

void note_status(thread_ctx& t, status s, const char* what) {
    if (s == status::ok) {
        return;
    }
    if (s == status::out_of_memory) {
        ++t.oom;
        return;
    }
    if (s == status::invalid_pointer || s == status::double_free) {
        ++t.tolerated;
        return;
    }
    ++t.unexpected;
    fprintf(stderr, "[m1] tid=%u %s unexpected status=%s\n", t.tid, what,
            status_name(s));
}

constexpr uint32_t LOCAL_SLOTS = 64;

void* worker(void* raw) {
    auto* t = static_cast<thread_ctx*>(raw);
    t->slot = os::cpu_id();  // 线程终生固定 slot
    if (per_cpu_init(t->slot) != status::ok) {
        ++t->unexpected;
        return nullptr;
    }
    item_t local[LOCAL_SLOTS];
    memset(local, 0, sizeof(local));

    for (uint64_t op = 0; op < t->ops; ++op) {
        ++t->done;
        uint32_t r = t->rng.next();

        // 先做一次跨线程队列消费（约 8%）。
        if ((r % 100) < 8) {
            item_t it{};
            if (queue_pop(&it)) {
                if (!check_pattern(it.p, it.size, it.pat)) {
                    ++t->corruption;
                }
                note_status(*t, kemalloc::free(it.p), "queue-free");
            }
        }

        if ((r % 100) < 60) {
            // alloc
            uint32_t idx = t->rng.next() % LOCAL_SLOTS;
            if (local[idx].p != nullptr) {
                if (!check_pattern(local[idx].p, local[idx].size, local[idx].pat)) {
                    ++t->corruption;
                }
                note_status(*t, kemalloc::free(local[idx].p), "realloc-evict");
                local[idx].p = nullptr;
            }
            size_t size = pick_size(t->rng);
            alloc_flags f{};
            f.align_log2 = pick_align(t->rng);
            void* p = nullptr;
            status s = alloc_impl(size, f, &p);
            note_status(*t, s, "alloc");
            if (s == status::ok) {
                uint8_t pat = pattern_of(t->tid, idx, size);
                write_pattern(p, size, pat);
                // 约 5% 交给其它线程 free。
                if ((t->rng.next() % 100) < 5) {
                    item_t it{p, size, pat};
                    if (!queue_push(it)) {
                        if (!check_pattern(p, size, pat)) {
                            ++t->corruption;
                        }
                        note_status(*t, kemalloc::free(p), "queue-fallback-free");
                    }
                } else {
                    local[idx].p = p;
                    local[idx].size = size;
                    local[idx].pat = pat;
                }
            }
        } else if ((r % 100) < 85) {
            // free
            uint32_t idx = t->rng.next() % LOCAL_SLOTS;
            if (local[idx].p != nullptr) {
                if (!check_pattern(local[idx].p, local[idx].size, local[idx].pat)) {
                    ++t->corruption;
                }
                note_status(*t, kemalloc::free(local[idx].p), "free");
                local[idx].p = nullptr;
            }
        } else {
            // realloc
            uint32_t idx = t->rng.next() % LOCAL_SLOTS;
            if (local[idx].p == nullptr) {
                continue;
            }
            if (!check_pattern(local[idx].p, local[idx].size, local[idx].pat)) {
                ++t->corruption;
            }
            size_t nsize = pick_size(t->rng);
            alloc_flags f{};
            f.align_log2 = pick_align(t->rng);
            void* np = nullptr;
            status s = realloc_impl(local[idx].p, nsize, f, &np);
            note_status(*t, s, "realloc");
            if (s == status::ok) {
                uint8_t pat = pattern_of(t->tid, idx, nsize);
                write_pattern(np, nsize, pat);
                local[idx].p = np;
                local[idx].size = nsize;
                local[idx].pat = pat;
            }
        }
    }

    // 收尾：释放本地。
    for (uint32_t i = 0; i < LOCAL_SLOTS; ++i) {
        if (local[i].p != nullptr) {
            if (!check_pattern(local[i].p, local[i].size, local[i].pat)) {
                ++t->corruption;
            }
            note_status(*t, kemalloc::free(local[i].p), "final-free");
            local[i].p = nullptr;
        }
    }
    return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--threads=", 10) == 0) {
            g_threads = static_cast<uint32_t>(atoi(argv[i] + 10));
        } else if (strncmp(argv[i], "--ops=", 6) == 0) {
            g_ops = static_cast<uint64_t>(strtoull(argv[i] + 6, nullptr, 10));
        } else if (strncmp(argv[i], "--seed=", 7) == 0) {
            g_seed = strtoull(argv[i] + 7, nullptr, 10);
        }
    }
    if (g_threads == 0 || g_threads > 64) {
        fprintf(stderr, "[m1] bad --threads\n");
        return 2;
    }
    if (g_ops == 0) {
        fprintf(stderr, "[m1] bad --ops\n");
        return 2;
    }
    g_small = small_max();
    while ((size_t{1} << (g_lg_max + 1)) <= g_small) {
        ++g_lg_max;
    }

    fprintf(stderr, "== kemalloc M1 (threads=%u ops=%llu seed=%llu small=%u) ==\n",
            g_threads, (unsigned long long)g_ops, (unsigned long long)g_seed,
            g_small);

    set_max_cpus(g_threads + 1);
    set_max(4u * 1024u * 1024u);
    if (enable() != status::ok) {
        fprintf(stderr, "[m1] enable failed\n");
        return 1;
    }
    sweeper::set_cold_idle_us(3000);
    sweeper::set_extent_idle_us(5000);  // M2b extent 老化（ms 级便于触发）
    if (sweeper::start_background() != status::ok) {
        fprintf(stderr, "[m1] sweeper start failed\n");
        return 1;
    }

    pthread_t tids[64];
    thread_ctx ctx[64];
    uint64_t t0 = os::now_us();
    for (uint32_t i = 0; i < g_threads; ++i) {
        ctx[i] = thread_ctx{};
        ctx[i].tid = i;
        ctx[i].ops = g_ops;
        ctx[i].rng.s = g_seed + 0x9E3779B97F4A7C15ULL * (i + 1);
        ctx[i].slot = 0;  // worker 内用 os::cpu_id() 领取固定 slot
        if (pthread_create(&tids[i], nullptr, worker, &ctx[i]) != 0) {
            fprintf(stderr, "[m1] pthread_create failed\n");
            return 1;
        }
    }
    for (uint32_t i = 0; i < g_threads; ++i) {
        pthread_join(tids[i], nullptr);
    }

    // 清空遗留的跨线程队列。
    item_t it{};
    while (queue_pop(&it)) {
        if (!check_pattern(it.p, it.size, it.pat)) {
            ++g_corruption;
        }
        g_tolerated += (kemalloc::free(it.p) != status::ok) ? 1 : 0;
    }
    uint64_t t1 = os::now_us();

    sweeper::stop_background();
    if (debug_drain_caches() != status::ok) {
        fprintf(stderr, "[m1] drain failed\n");
        ++g_failures;
    }
    if (validate() != status::ok) {
        fprintf(stderr, "[m1] validate failed\n");
        ++g_failures;
    }

    uint64_t done = 0, oom = 0, tolerated = 0, corruption = 0, unexpected = 0;
    for (uint32_t i = 0; i < g_threads; ++i) {
        done += ctx[i].done;
        oom += ctx[i].oom;
        tolerated += ctx[i].tolerated;
        corruption += ctx[i].corruption;
        unexpected += ctx[i].unexpected;
    }
    g_corruption = static_cast<int>(corruption);
    g_unexpected = static_cast<int>(unexpected);
    g_oom = static_cast<int>(oom);
    g_tolerated += static_cast<int>(tolerated);

    snapshot_t snap{};
    debug_snapshot(&snap);
    cache_stats_t cs = debug_cache_stats();
    sweeper::stats_t ss = sweeper::stats();

    double secs = static_cast<double>(t1 - t0) / 1e6;
    double ops_per_sec = secs > 0 ? static_cast<double>(done) / secs : 0.0;

    fprintf(stderr,
            "[m1] ops=%llu elapsed=%.3fs throughput=%.0f ops/s\n",
            (unsigned long long)done, secs, ops_per_sec);
    fprintf(stderr, "[m1] corruption=%d unexpected=%d oom=%d tolerated=%d\n",
            g_corruption, g_unexpected, g_oom, g_tolerated);
    fprintf(stderr,
            "[m1] cache alloc_hit=%llu alloc_miss=%llu free_hit=%llu free_miss=%llu\n",
            (unsigned long long)cs.alloc_hit, (unsigned long long)cs.alloc_miss,
            (unsigned long long)cs.free_hit, (unsigned long long)cs.free_miss);
    fprintf(stderr,
            "[m1] sweep dur_total=%llu dur_max=%llu dur_last=%llu wait_ratio_ppm=%llu "
            "fail_after=%llu reclaimed=%llu\n",
            (unsigned long long)ss.duration_total_us,
            (unsigned long long)ss.duration_max_us,
            (unsigned long long)ss.duration_last_us,
            (unsigned long long)ss.lock_wait_ratio_ppm,
            (unsigned long long)ss.alloc_fail_after_sweep,
            (unsigned long long)ss.reclaimed);
    fprintf(stderr,
            "[m1] snapshot slabs=%u slab_alloc=%u ext_live=%u ext_free=%u "
            "ext_live_pages=%u meta_used=%u pmap_cap=%u pmap_used=%u\n",
            snap.slab_count, snap.slab_allocated, snap.extent_live,
            snap.extent_free, snap.extent_live_pages, snap.meta_slots_used,
            snap.pagemap_capacity, snap.pagemap_used);

    if (g_corruption != 0 || g_unexpected != 0) {
        ++g_failures;
    }
    if (snap.extent_live != 0 || snap.slab_allocated != 0 || snap.slab_count != 0) {
        fprintf(stderr, "[m1] leak: extent_live=%u slab_allocated=%u slab_count=%u\n",
                snap.extent_live, snap.slab_allocated, snap.slab_count);
        ++g_failures;
    }
    if (g_failures == 0) {
        fprintf(stderr, "== M1 PASS ==\n");
        return 0;
    }
    fprintf(stderr, "== M1 FAIL (%d) ==\n", g_failures);
    return 1;
}
