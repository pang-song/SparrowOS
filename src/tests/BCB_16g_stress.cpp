// ════════════════════════════════════════════════════════════════
// BCB_16g_stress.cpp — 16 GiB / order-22 单 BCB 压测（宿主，用户态）
//
// 被测对象：FreePagesAllocator::BuddyControlBlock
//   · allocate_buddy_way / free_buddy_way          （整块 2^order 占用）
//   · allocate_exact_pages / free_exact_pages      （前缀精确占用，尾部保持 FREE）
//
// 实验设计（写死在下面常量里，命令行可覆盖 ops/seed）：
//   · 一个 BCB = 2^22 页 = 16 GiB，基址 4 GiB（避开 0 作为失败哨兵）。
//   · 流量：恰好一半的 op 走 buddy 家族，另一半走 exact 家族；家族调度表
//     先按 50/50 填好再 Fisher-Yates 洗牌 —— 顺序随机且比例精确。
//   · 尺寸：按页抽取（88% 1..16 页，10% 17..128 页，2% 129..512 页）；
//     两个家族同一分布，故字节流量也大致对半。buddy 侧 size 允许非 2 的幂，
//     由 size_to_order 上取整，释放时传同一 size。
//   · 水位：ramp 段只分配，直到 outstanding ≥ 75% 容量；带宽内在
//     [75%, 80%] 之间随机走，硬上限 84%（每次分配前按最大请求量预留），
//     因此物理上不可能 OOM。
//   · 随机分配顺序：xorshift64* 定种，可复现。
//
// 正确性（每个分配/释放都做，不抽样）：
//   · 影子页表 owner[]（1B/页）逐页标记：分配时断言未占用，释放时断言已占用
//     —— 重复分配 / 交叉重叠 / 双重释放当场暴露。
//   · 已分配页数账本 outstanding 与 allocator 的 free_bytes() 交叉核对
//     （每 250k op）；btree_validation 同时校验树不变量与各阶 free_count。
//   · 结束时全量释放 → owner 全零、free_bytes == 16 GiB、validation 通过。
//
// 用法：
//   ./BCB_16g_stress [ops] [seed]    默认 3000000 ops, seed=0x9e3779b97f4a7c15
// ════════════════════════════════════════════════════════════════

#include "memory/FreePagesAllocator.h"

#include <vector>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>

// ── 实验常量 ─────────────────────────────────────────────────────
static constexpr uint64_t PAGE        = 4096ull;
static constexpr uint8_t  BCB_ORDER   = 22;
static constexpr uint64_t BCB_BASE    = 0x100000000ull;      // 4 GiB
static constexpr uint64_t TOTAL_PAGES = 1ull << BCB_ORDER;   // 4,194,304 页 = 16 GiB
static constexpr uint64_t TOTAL_BYTES = TOTAL_PAGES * PAGE;

// 水位：ramp 冲到 78%，带内 [78%, 82%] 随机走，硬上限 86%。
// 75% 是题目要求的下限，这里抬到 ~80% 以留出更明显的余量证明。
static constexpr uint64_t LOW_WATER_PAGES  = TOTAL_PAGES * 78 / 100;
static constexpr uint64_t HIGH_WATER_PAGES = TOTAL_PAGES * 82 / 100;
static constexpr uint64_t HARD_CAP_PAGES   = TOTAL_PAGES * 86 / 100;
static constexpr uint64_t MAX_REQ_PAGES    = 512;            // 单次请求上限（用于预留）

extern void host_pfsm_set_region(uint64_t base, uint64_t pages);

// ── 随机数：xorshift64* ─────────────────────────────────────────
static uint64_t g_rng_state = 0x9e3779b97f4a7c15ull;

static inline uint64_t rng_next()
{
    uint64_t x = g_rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng_state = x;
    return x * 0x2545f4914f6cdd1dull;
}

// ── 统计 ─────────────────────────────────────────────────────────
enum Kind : uint8_t { K_BUDDY = 0, K_EXACT = 1 };

struct stress_stats {
    uint64_t ops                 = 0;
    uint64_t alloc_call[2]       = {0, 0};
    uint64_t free_call[2]        = {0, 0};
    uint64_t alloc_ok[2]         = {0, 0};
    uint64_t free_ok[2]          = {0, 0};
    uint64_t alloc_fail[2]       = {0, 0};
    uint64_t free_fail[2]        = {0, 0};
    uint64_t degraded[2]         = {0, 0};   // 因碎片降级成更小请求
    uint64_t budget_reject       = 0;        // 预留检查拒绝分配（转成释放）
    uint64_t alloc_refused       = 0;        // do_alloc 最终未拿到块
    uint64_t alloc_bytes[2]      = {0, 0};
    uint64_t free_bytes_traffic[2] = {0, 0};
    uint64_t hard_fail           = 0;        // 降到 1 页仍失败（不应发生）
    uint64_t overlap_hits        = 0;        // 影子页表发现重叠/双重释放
    uint64_t peak_pages          = 0;
    uint64_t low_hit_ops         = 0;        // 首次达到 75% 的 op 序号
    // 中间段（首次触达 LOW 水位之后）的逐 op 墙钟耗时：
    // [家族][动作] 动作 0=alloc 1=free
    uint64_t timed_ops[2][2]     = {};
    uint64_t timed_ns[2][2]      = {};
};

struct live_alloc {
    uint64_t base;
    uint64_t size;
};

// ── 全局状态 ─────────────────────────────────────────────────────
static FreePagesAllocator::BuddyControlBlock* g_bcb = nullptr;
static std::vector<uint8_t> g_owner;               // 影子页表（1 = 已占用）
static std::vector<live_alloc> g_live[2];          // 每家族的在用分配
static uint64_t g_outstanding_pages = 0;
static bool     g_in_churn = false;   // 已首次触达 LOW 水位，开始统计中间段耗时
static stress_stats g_st;

// ── 尺寸抽取：按页 ──────────────────────────────────────────────
static uint64_t draw_pages()
{
    const uint64_t r = rng_next() % 100;
    if (r < 88) return 1 + (rng_next() % 16);       // 1..16  页
    if (r < 98) return 17 + (rng_next() % 112);     // 17..128 页
    return 129 + (rng_next() % 384);                // 129..512 页
}

static inline uint8_t ceil_log2_u64(uint64_t v)
{
    if (v <= 1) return 0;
    return static_cast<uint8_t>(64 - __builtin_clzll(v - 1));
}

// 该次分配在 buddy 图上实际吃掉的页数
static inline uint64_t consumed_pages(Kind kind, uint64_t size)
{
    const uint64_t pages = (size + PAGE - 1) / PAGE;
    if (kind == K_BUDDY) return 1ull << ceil_log2_u64(pages);
    return pages;
}

static inline void mark_pages(uint64_t base, uint64_t pages, uint8_t val)
{
    const uint64_t first = (base - BCB_BASE) / PAGE;
    for (uint64_t i = 0; i < pages; ++i) {
        if (g_owner[first + i] != (val ? 0 : 1)) {
            g_st.overlap_hits++;
            if (g_st.overlap_hits <= 8)
                std::fprintf(stderr,
                             "  [OWNER] op=%llu page=%llu val=%u old=%u\n",
                             (unsigned long long)g_st.ops,
                             (unsigned long long)(first + i),
                             (unsigned)val, (unsigned)g_owner[first + i]);
        }
        g_owner[first + i] = val;
    }
}

// ── 分配（带降级重试） ──────────────────────────────────────────
static bool do_alloc(Kind kind)
{
    uint64_t pages = draw_pages();
    g_st.alloc_call[kind]++;

    for (int attempt = 0; attempt < 16; ++attempt) {
        const uint64_t size = pages * PAGE;
        const uint64_t upper = consumed_pages(kind, size);
        if (g_outstanding_pages + upper > HARD_CAP_PAGES) {
            g_st.budget_reject++;
            return false;               // 预算拒绝，调用方改走 free
        }

        KURD_t k;
        const phyaddr_t addr = (kind == K_BUDDY)
                                   ? g_bcb->allocate_buddy_way(size, k)
                                   : g_bcb->allocate_exact_pages(size, k);
        if (success_all_kurd(k) && addr != 0) {
            const uint64_t used = consumed_pages(kind, size);
            mark_pages(addr, used, 1);
            g_live[kind].push_back({addr, size});
            g_outstanding_pages += used;
            g_st.alloc_ok[kind]++;
            g_st.alloc_bytes[kind] += size;
            if (attempt > 0) g_st.degraded[kind]++;
            if (g_outstanding_pages > g_st.peak_pages)
                g_st.peak_pages = g_outstanding_pages;
            return true;
        }

        g_st.alloc_fail[kind]++;
        if (pages <= 1) {
            g_st.hard_fail++;
            std::fprintf(stderr,
                         "  [HARD FAIL] kind=%u op=%llu leftover_pages=%llu\n",
                         (unsigned)kind, (unsigned long long)g_st.ops,
                         (unsigned long long)(TOTAL_PAGES - g_outstanding_pages));
            return false;
        }
        pages = pages > 1 ? pages / 2 : 1;  // 碎片降级
    }
    return false;
}

// ── 释放（随机挑同一家族的在用分配） ───────────────────────────
static bool do_free(Kind kind)
{
    auto& pool = g_live[kind];
    if (pool.empty()) return false;

    g_st.free_call[kind]++;
    const uint64_t idx = rng_next() % pool.size();
    const live_alloc a = pool[idx];
    pool[idx] = pool.back();
    pool.pop_back();

    const KURD_t k = (kind == K_BUDDY)
                         ? g_bcb->free_buddy_way(a.base, a.size)
                         : g_bcb->free_exact_pages(a.base, a.size);
    if (!success_all_kurd(k)) {
        g_st.free_fail[kind]++;
        std::fprintf(stderr,
                     "  [FREE FAIL] kind=%u op=%llu base=0x%llx size=%llu result=%u reason=%u\n",
                     (unsigned)kind, (unsigned long long)g_st.ops,
                     (unsigned long long)a.base,
                     (unsigned long long)a.size,
                     (unsigned)k.result, (unsigned)k.reason);
        return false;
    }

    const uint64_t used = consumed_pages(kind, a.size);
    mark_pages(a.base, used, 0);
    g_outstanding_pages -= used;
    g_st.free_ok[kind]++;
    g_st.free_bytes_traffic[kind] += a.size;
    return true;
}

// ── 一致性检查点 ────────────────────────────────────────────────
static int checkpoint(const char* tag)
{
    int bad = 0;

    const KURD_t vk = g_bcb->free_pages_flush();
    if (!success_all_kurd(vk)) {
        std::fprintf(stderr, "  [%s] btree_validation FAIL result=%u reason=%u\n",
                     tag, (unsigned)vk.result, (unsigned)vk.reason);
        bad++;
    }

    const uint64_t expect_free = (TOTAL_PAGES - g_outstanding_pages) * PAGE;
    const uint64_t real_free   = g_bcb->free_bytes();
    if (expect_free != real_free) {
        std::fprintf(stderr,
                     "  [%s] free_bytes mismatch: ledger=%llu allocator=%llu (diff=%lld bytes)\n",
                     tag, (unsigned long long)expect_free,
                     (unsigned long long)real_free,
                     (long long)real_free - (long long)expect_free);
        bad++;
    }

    if (g_st.overlap_hits != 0) {
        std::fprintf(stderr, "  [%s] shadow overlap hits=%llu\n", tag,
                     (unsigned long long)g_st.overlap_hits);
        bad++;
    }
    return bad;
}

static void print_progress(uint64_t elapsed_ms)
{
    const double used_pct = 100.0 * (double)g_outstanding_pages / (double)TOTAL_PAGES;
    std::printf("op=%8llu  used=%5.2f%% (%6.2f GiB)  peak=%5.2f%%  "
                "B[a=%llu f=%llu ok=%llu/%llu dg=%llu]  "
                "E[a=%llu f=%llu ok=%llu/%llu dg=%llu]  t=%llums\n",
                (unsigned long long)g_st.ops, used_pct,
                (double)g_outstanding_pages * PAGE / (double)(1ull << 30),
                100.0 * (double)g_st.peak_pages / (double)TOTAL_PAGES,
                (unsigned long long)g_st.alloc_call[K_BUDDY],
                (unsigned long long)g_st.free_call[K_BUDDY],
                (unsigned long long)g_st.alloc_ok[K_BUDDY],
                (unsigned long long)g_st.free_ok[K_BUDDY],
                (unsigned long long)g_st.degraded[K_BUDDY],
                (unsigned long long)g_st.alloc_call[K_EXACT],
                (unsigned long long)g_st.free_call[K_EXACT],
                (unsigned long long)g_st.alloc_ok[K_EXACT],
                (unsigned long long)g_st.free_ok[K_EXACT],
                (unsigned long long)g_st.degraded[K_EXACT],
                (unsigned long long)elapsed_ms);
}

int main(int argc, char** argv)
{
    uint64_t ops  = (argc > 1) ? std::strtoull(argv[1], nullptr, 0) : 3000000ull;
    g_rng_state   = (argc > 2) ? std::strtoull(argv[2], nullptr, 0) : 0x9e3779b97f4a7c15ull;

    std::printf("=== BCB 16 GiB / order-%u stress ===\n", (unsigned)BCB_ORDER);
    std::printf("ops=%llu seed=0x%llx\n", (unsigned long long)ops,
                (unsigned long long)g_rng_state);

    // ── 1. 位图 + BCB ──
    const uint64_t total_bits  = 3ull << BCB_ORDER;
    const uint64_t bitmap_u64  = (total_bits + 63) / 64;
    const uint64_t bitmap_bytes = bitmap_u64 * sizeof(uint64_t);

    void* bitmap_mem = std::malloc(bitmap_bytes);
    if (!bitmap_mem) { std::fprintf(stderr, "bitmap malloc failed\n"); return 1; }
    std::memset(bitmap_mem, 0, bitmap_bytes);
    std::printf("bitmap = %llu bytes (%.2f MiB)\n",
                (unsigned long long)bitmap_bytes,
                (double)bitmap_bytes / (1024.0 * 1024.0));

    host_pfsm_set_region(BCB_BASE, TOTAL_PAGES);
    g_bcb = new FreePagesAllocator::BuddyControlBlock(
        BCB_BASE, (vaddr_t)bitmap_mem, BCB_ORDER);

    if (g_bcb->free_bytes() != TOTAL_BYTES) {
        std::fprintf(stderr,
                     "init free_bytes mismatch: got %llu expect %llu\n",
                     (unsigned long long)g_bcb->free_bytes(),
                     (unsigned long long)TOTAL_BYTES);
        return 1;
    }
    std::printf("init OK: free=%.3f GiB\n",
                (double)g_bcb->free_bytes() / (double)(1ull << 30));

    g_owner.assign(TOTAL_PAGES, 0);
    g_live[K_BUDDY].reserve(400000);
    g_live[K_EXACT].reserve(400000);

    // ── 2. 家族调度表：精确 50/50，顺序随机 ──
    std::vector<uint8_t> schedule(ops);
    for (uint64_t i = 0; i < ops; ++i)
        schedule[i] = (i < ops / 2) ? K_BUDDY : K_EXACT;
    for (uint64_t i = ops; i > 1; --i)
        std::swap(schedule[i - 1], schedule[rng_next() % i]);

    // ── 3. 主循环 ──
    using clk = std::chrono::steady_clock;
    const auto t0 = clk::now();
    uint64_t next_report = 250000;
    int bad = 0;

    for (uint64_t i = 0; i < ops; ++i) {
        g_st.ops = i + 1;
        const Kind kind = (Kind)schedule[i];

        // 动作：水位驱动；带内随机游走
        bool want_alloc;
        if (g_outstanding_pages < LOW_WATER_PAGES) {
            want_alloc = true;
        } else if (g_outstanding_pages >= HIGH_WATER_PAGES) {
            want_alloc = false;
        } else {
            want_alloc = (rng_next() & 1) != 0;
        }
        // 预留：硬上限按单次最大请求量保守判断
        if (want_alloc && g_outstanding_pages + MAX_REQ_PAGES > HARD_CAP_PAGES)
            want_alloc = false;
        // 该家族没有可释放对象 → 只能分配
        if (!want_alloc && g_live[kind].empty())
            want_alloc = true;

        const auto op_t0 = clk::now();
        if (want_alloc) {
            if (!do_alloc(kind)) {
                g_st.alloc_refused++;
                // 预算/碎片拒绝：退化为释放（若可）
                if (!g_live[kind].empty()) do_free(kind);
            }
        } else {
            do_free(kind);
        }
        const auto op_t1 = clk::now();

        if (g_in_churn) {
            const uint8_t act = want_alloc ? 0 : 1;
            g_st.timed_ops[kind][act]++;
            g_st.timed_ns[kind][act] += (uint64_t)std::chrono::duration_cast<
                std::chrono::nanoseconds>(op_t1 - op_t0).count();
        }

        if (g_st.low_hit_ops == 0 && g_outstanding_pages >= LOW_WATER_PAGES) {
            g_st.low_hit_ops = g_st.ops;
            g_in_churn = true;      // 从下一个 op 起计入中间段耗时
        }

        if ((i + 1) % 250000 == 0) {
            const uint64_t ms = (uint64_t)std::chrono::duration_cast<
                std::chrono::milliseconds>(clk::now() - t0).count();
            print_progress(ms);
            char tag[48];
            std::snprintf(tag, sizeof(tag), "check@%llu", (unsigned long long)(i + 1));
            bad += checkpoint(tag);
            next_report += 250000;
        }
        (void)next_report;
    }

    const uint64_t ms = (uint64_t)std::chrono::duration_cast<
        std::chrono::milliseconds>(clk::now() - t0).count();
    std::printf("\n-- main loop done in %llu ms --\n", (unsigned long long)ms);
    print_progress(ms);
    bad += checkpoint("main-end");

    // ── 4. 全量释放，回到初始态 ──
    std::printf("draining %zu + %zu live allocations...\n",
                g_live[K_BUDDY].size(), g_live[K_EXACT].size());
    for (int k = 0; k < 2; ++k) {
        auto& pool = g_live[k];
        while (!pool.empty()) {
            const live_alloc a = pool.back();
            pool.pop_back();
            const KURD_t r = (k == K_BUDDY)
                                 ? g_bcb->free_buddy_way(a.base, a.size)
                                 : g_bcb->free_exact_pages(a.base, a.size);
            if (!success_all_kurd(r)) {
                g_st.free_fail[k]++;
                std::fprintf(stderr,
                             "  [DRAIN FAIL] kind=%d base=0x%llx size=%llu\n",
                             k, (unsigned long long)a.base,
                             (unsigned long long)a.size);
            }
            mark_pages(a.base, consumed_pages((Kind)k, a.size), 0);
            g_outstanding_pages -= consumed_pages((Kind)k, a.size);
            g_st.free_ok[k]++;
        }
    }
    bad += checkpoint("drained");

    const bool owner_clean = std::all_of(g_owner.begin(), g_owner.end(),
                                         [](uint8_t v) { return v == 0; });
    if (!owner_clean) {
        std::fprintf(stderr, "  [FINAL] shadow page table not clean\n");
        bad++;
    }
    if (g_bcb->free_bytes() != TOTAL_BYTES) {
        std::fprintf(stderr, "  [FINAL] free_bytes=%llu expect=%llu\n",
                     (unsigned long long)g_bcb->free_bytes(),
                     (unsigned long long)TOTAL_BYTES);
        bad++;
    }

    // ── 5. 报告 ──
    std::printf("\n================ RESULT ================\n");
    std::printf("ops                 : %llu\n", (unsigned long long)ops);
    std::printf("peak occupancy      : %.2f%% (%llu / %llu pages, %.3f GiB)\n",
                100.0 * (double)g_st.peak_pages / (double)TOTAL_PAGES,
                (unsigned long long)g_st.peak_pages,
                (unsigned long long)TOTAL_PAGES,
                (double)g_st.peak_pages * PAGE / (double)(1ull << 30));
    std::printf("first touch 75%%     : op %llu\n", (unsigned long long)g_st.low_hit_ops);

    for (int k = 0; k < 2; ++k) {
        const char* name = (k == K_BUDDY) ? "buddy_way" : "exact_pages";
        std::printf("[%-11s] ops=%-9llu alloc=%llu ok=%llu fail=%llu dg=%llu  "
                    "free=%llu ok=%llu fail=%llu  bytes=%.2f GiB / %.2f GiB freed\n",
                    name,
                    (unsigned long long)(g_st.alloc_call[k] + g_st.free_call[k]),
                    (unsigned long long)g_st.alloc_call[k],
                    (unsigned long long)g_st.alloc_ok[k],
                    (unsigned long long)g_st.alloc_fail[k],
                    (unsigned long long)g_st.degraded[k],
                    (unsigned long long)g_st.free_call[k],
                    (unsigned long long)g_st.free_ok[k],
                    (unsigned long long)g_st.free_fail[k],
                    (double)g_st.alloc_bytes[k] / (double)(1ull << 30),
                    (double)g_st.free_bytes_traffic[k] / (double)(1ull << 30));
    }
    const double share = (double)g_st.alloc_bytes[K_BUDDY] /
                         (double)(g_st.alloc_bytes[K_BUDDY] + g_st.alloc_bytes[K_EXACT]);
    std::printf("buddy byte share    : %.2f%% (exact %.2f%%)\n",
                100.0 * share, 100.0 * (1.0 - share));

    // 中间段（首次触达 78% 之后）的逐 op 平均墙钟耗时
    std::printf("\n-- churn-phase latency (wall clock, end-to-end per op) --\n");
    for (int k = 0; k < 2; ++k) {
        const char* name = (k == K_BUDDY) ? "buddy_way" : "exact_pages";
        for (int a = 0; a < 2; ++a) {
            const char* an = (a == 0) ? "alloc" : "free ";
            if (g_st.timed_ops[k][a] == 0) continue;
            const double avg_ns = (double)g_st.timed_ns[k][a] /
                                  (double)g_st.timed_ops[k][a];
            std::printf("  %-11s %s : n=%-9llu avg=%9.1f ns  (%.3f Mops/s)\n",
                        name, an,
                        (unsigned long long)g_st.timed_ops[k][a],
                        avg_ns, 1000.0 / avg_ns);
        }
    }

    std::printf("hard_fail=%llu overlap=%llu budget_reject=%llu alloc_refused=%llu  "
                "consistency_errors=%d\n",
                (unsigned long long)g_st.hard_fail,
                (unsigned long long)g_st.overlap_hits,
                (unsigned long long)g_st.budget_reject,
                (unsigned long long)g_st.alloc_refused, bad);
    std::printf("final free           : %.3f GiB (expect 16.000 GiB)\n",
                (double)g_bcb->free_bytes() / (double)(1ull << 30));
    std::printf("verdict              : %s\n",
                (bad == 0 && g_st.hard_fail == 0 && g_st.overlap_hits == 0 &&
                 g_st.free_fail[0] == 0 && g_st.free_fail[1] == 0)
                    ? "PASS"
                    : "FAIL");
    std::printf("=======================================\n");

    delete g_bcb;
    std::free(bitmap_mem);
    return (bad == 0) ? 0 : 1;
}
