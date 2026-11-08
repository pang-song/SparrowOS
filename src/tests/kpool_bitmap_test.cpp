/**
 * kpool_bitmap_test.cpp — kpool 位图"整段置位/清位"的宿主回归
 *
 * 被测：`../memory/kpoolmemmgr_HCBv2.cpp`（与 kernel.elf 同一份源，`-DTEST_MODE`）。
 *
 * 盯的是一条**已经出过事**的不变量：
 *   `bitmap_set(bit_idx, count)` 必须把 [bit_idx, bit_idx+count) 每一位都置 1，
 *   `bitmap_clear` 必须全部清 0 —— 包括夹在中间的、64 位对齐的整字。
 *
 * 历史：2026-11-08 的 M2c 事故里，`batch == 64` 走了 `1ULL << 64`（UB；x86 上
 * 位移按 64 取模 = 不移）→ mask 归零 → 整字被静默跳过。180 KB 的画板分配在
 * 位图里只剩首 2 位 + 尾 50 位，中段 22,578 位全是"空闲"，随后 allocator 把
 * 同一段内存又发了一次 → TX 等待队列节点被覆盖 → #GP。
 * 复盘：Docs/Debug/BUG_kpool_bitmap_shift64_silent_skip.md
 *
 * 编译运行：make run_kpool_bitmap （见同目录 Makefile）
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "memory/kpoolmemmgr.h"
#include "boot/panic_v2.h"

// 测试里不该走到 panic；真走到了就当场失败（顶替 kernel 世界的实现）。
extern "C" [[noreturn]] void panic_v2(x64_standard_context_v2*, const char* fmt, ...)
{
    std::fprintf(stderr, "PANIC in test: %s\n", fmt);
    std::abort();
}

namespace {

constexpr uint64_t kArenaBytes = 1ull << 20;      // 1 MiB 演练场

alignas(4096) uint8_t g_arena[kArenaBytes];
alignas(4096) uint8_t g_bitmap[kArenaBytes / 8];  // 1 bit = 8 B

using hcb_t = kpoolmemmgr_t::HCB_v2;

uint64_t arena_base() { return reinterpret_cast<uint64_t>(&g_arena[0]); }
uint64_t* bitmap_words() { return reinterpret_cast<uint64_t*>(&g_bitmap[0]); }

/// [bit_idx, bit_idx+count) 是否全为 v —— 按"整字批次"检查，和实现同构。
bool run_all(uint64_t bit_idx, uint64_t count, bool v)
{
    uint64_t* w = bitmap_words();
    for (uint64_t i = bit_idx; i < bit_idx + count;) {
        const uint64_t bi = i % 64;
        uint64_t batch = bit_idx + count - i;
        if (batch > 64 - bi) batch = 64 - bi;
        const uint64_t mask = (batch == 64) ? ~0ull
                                            : (((1ull << batch) - 1ull) << bi);
        const uint64_t got = w[i / 64] & mask;
        const uint64_t want = v ? mask : 0ull;
        if (got != want) return false;
        i += batch;
    }
    return true;
}

uint64_t popcount_bitmap()
{
    uint64_t n = 0;
    uint64_t* w = bitmap_words();
    for (uint64_t i = 0; i < kArenaBytes / 8 / 64; ++i)
        n += static_cast<uint64_t>(__builtin_popcountll(w[i]));
    return n;
}

/// alloc 的 user 指针 → 该块 run 的起始 bit。
uint64_t bit_of(const void* p)
{
    return (reinterpret_cast<uint64_t>(p) - arena_base()) / 8 - 1;
}

int check(bool cond, const char* what)
{
    if (cond) return 0;
    std::printf("FAIL: %s\n", what);
    return 1;
}

}  // namespace

int main()
{
    static hcb_t hcb;
    hcb.test_init(static_cast<vaddr_t>(arena_base()),
                  static_cast<vaddr_t>(reinterpret_cast<uint64_t>(&g_bitmap[0])),
                  static_cast<uint32_t>(kArenaBytes));

    alloc_flags_t flags{};

    // ── 用例 1：180,632 B（事故里画板的真实尺寸）中段必须全部置位 ─────
    // 这段跨越 354 个 word 批次，正是 `batch == 64` 丢位的重灾区。
    const uint32_t kBig = 180632;
    KURD_t kurd;
    void* p = nullptr;
    kurd = hcb.alloc(p, kBig, flags);
    if (check(!error_kurd(kurd) && p != nullptr, "alloc 180632 失败")) return 1;

    const uint64_t big_bit = bit_of(p);
    const uint64_t big_bits = (kBig + 8 + 7ull) / 8;
    if (check(run_all(big_bit, big_bits, true),
              "大分配中段没有全部置位（batch==64 丢位回归）")) return 1;
    if (check(popcount_bitmap() == big_bits, "置位数 != need_bits")) return 1;

    // ── 用例 2：释放后必须整段清零，否则这块永远不可再分配 ────────────
    kurd = hcb.free(p);
    if (check(!error_kurd(kurd), "free 失败")) return 1;
    if (check(run_all(big_bit, big_bits, false), "释放后中段没有清零")) return 1;
    if (check(popcount_bitmap() == 0, "释放后位图不为空")) return 1;

    // ── 用例 3：最坏对齐（bit_idx % 64 == 63 附近）下的小/中分配 ─────
    for (uint32_t i = 0; i < 7; ++i) {
        void* q = nullptr;
        kurd = hcb.alloc(q, 8, flags);
        if (check(!error_kurd(kurd), "alloc 8 失败")) return 1;
    }
    void* r = nullptr;
    kurd = hcb.alloc(r, 2048, flags);
    if (check(!error_kurd(kurd), "alloc 2048 失败")) return 1;
    const uint64_t r_bit = bit_of(r);
    const uint64_t r_bits = (2048 + 8 + 7ull) / 8;
    if (check(run_all(r_bit, r_bits, true), "2048 B 分配丢位")) return 1;

    std::printf("OK: 位图整段置位/清零（popcount=%lu）\n",
                static_cast<unsigned long>(popcount_bitmap()));
    return 0;
}
