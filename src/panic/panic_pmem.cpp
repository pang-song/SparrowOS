#include "panic/panic_pmem.h"

#include <stddef.h>
#include <stdint.h>

#include "util/OS_utils.h"   // memmove（wheels.asm，panic/init 同源）
#include "util/crc32.h"      // 原始账本指纹：证明 copy 模式下一字未改

// ════════════════════════════════════════════════════════════════════
// panic_pmem.cpp — 在 init 交接的 mem_map 上做页框分配
//
// 关键点：
//   · mem_map 是**活账本**（kernel 的 FPA 每次 alloc/free 都写它）；
//     panic 时它是崩溃瞬间的唯一真相，这里只按状态消费，不重建。
//   · 游标按"状态类"各一份，且单调向前：一个类扫完一遍仍无满足的
//     连续段就标记 exhausted，后续请求不再重复扫（分配只增不减，
//     被消费的页改标为 panic_property，不会回到原类）。
//   · 游标只向前不回落，单次分配失败不会把整个账本反复扫成 O(n²)。
// ════════════════════════════════════════════════════════════════════

namespace {

constexpr uint64_t kPageBytes = 0x1000;
constexpr uint32_t kMaxIntervals = 64;   // bbs 页里只可能放几十个，留足余量
constexpr uint32_t kJournalCap = 256;

// 消费顺序（见头文件注释）。禁止状态刻意不在表里出现。
constexpr page_state_t kOrder[] = {
    page_state_t::free,
    page_state_t::user_anonymous,
    page_state_t::user_file,
    page_state_t::dma,
    page_state_t::kernel_file_property,
    page_state_t::init_tmp_property,
    page_state_t::transfer_package,
    page_state_t::reserved,
};
constexpr uint32_t kOrderCount = sizeof(kOrder) / sizeof(kOrder[0]);

struct cursor_t {
    uint32_t interval_idx;
    uint64_t page_off;
    bool     exhausted;
};

page*             g_pages = nullptr;
uint64_t          g_entries = 0;
const interval_t* g_intervals = nullptr;
uint64_t          g_interval_count = 0;
bool              g_ready = false;

// ── 账本副本（方案 A）：原始 pages_arr 只读，只给取证与 CRC 用 ──
page*             g_orig_pages = nullptr;
uint64_t          g_orig_bytes = 0;
uint32_t          g_orig_crc = 0;
bool              g_orig_crc_valid = false;

cursor_t          g_cursor[kOrderCount];
panic_pmem_stats  g_stats;
panic_pmem_journal_entry g_journal[kJournalCap];
uint64_t          g_journal_count = 0;

inline uint64_t align_up_u64(uint64_t v, uint64_t a)
{
    return (v + (a - 1)) & ~(a - 1);
}

// ── 方案 A 的 bootstrap：复制账本前的只读扫描与副本自标记 ──

inline bool bytes_equal(const void* a, const void* b, uint64_t n)
{
    const uint8_t* x = static_cast<const uint8_t*>(a);
    const uint8_t* y = static_cast<const uint8_t*>(b);
    for (uint64_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) return false;
    }
    return true;
}

/**
 * 在原始账本里只读找一段连续 free 页（绝不写 pages[]）。
 *
 * 从最高区间向最低区间扫：panic 后续游标从低地址向上消费，把副本放到
 * 高地址，尽量不切碎低端的大 run（panic_heap 要连续 128 MiB）。
 * 只认 free，不为了复制元数据去吃 user_* / kernel_file_property / reserved。
 */
bool find_free_run_ro(const page* pages, const interval_t* ivs, uint64_t iv_count,
                      uint64_t need_pages, phyaddr_t* out_pa)
{
    if (pages == nullptr || ivs == nullptr || out_pa == nullptr || need_pages == 0)
        return false;

    for (uint64_t k = iv_count; k > 0; --k) {
        const interval_t& iv = ivs[k - 1];
        uint64_t off = 0;
        while (off < iv.numof4kbpgs) {
            if (pages[iv.baseidx_in_memmap + off].state != page_state_t::free) {
                ++off;
                continue;
            }
            uint64_t run_end = off;
            while (run_end < iv.numof4kbpgs &&
                   pages[iv.baseidx_in_memmap + run_end].state == page_state_t::free) {
                ++run_end;
            }
            if (run_end - off >= need_pages) {
                *out_pa = iv.base + (off << 12);
                return true;
            }
            off = run_end;
        }
    }
    return false;
}

/// 在副本里把「副本自己占用的页」标成 panic_property，防止被二次分配。
bool mark_copy_own_pages(page* copy, const interval_t* ivs, uint64_t iv_count,
                         phyaddr_t copy_pa, uint64_t copy_pages)
{
    if (copy == nullptr || ivs == nullptr || copy_pages == 0) return false;

    for (uint64_t k = 0; k < iv_count; ++k) {
        const interval_t& iv = ivs[k];
        const phyaddr_t end = iv.base + (iv.numof4kbpgs << 12);
        if (copy_pa < iv.base || copy_pa >= end) continue;

        const uint64_t off = (copy_pa - iv.base) >> 12;
        if (off + copy_pages > iv.numof4kbpgs) return false;

        const uint64_t idx = iv.baseidx_in_memmap + off;
        for (uint64_t p = 0; p < copy_pages; ++p) {
            copy[idx + p].state = page_state_t::panic_property;
        }
        return true;
    }
    return false;
}

inline bool state_is_forbidden(page_state_t s)
{
    return s == page_state_t::panic_property || s == page_state_t::panic_bbs ||
           s == page_state_t::kernel_pgtable || s == page_state_t::kernel_persisit ||
           s == page_state_t::kernel_pinned;
}

inline bool mark_is_valid(page_state_t m)
{
    return m == page_state_t::panic_property || m == page_state_t::kernel_pgtable;
}

void journal_push(phyaddr_t pa, uint32_t pages, page_state_t old_state,
                  page_state_t mark)
{
    if (g_journal_count < kJournalCap) {
        panic_pmem_journal_entry& e = g_journal[g_journal_count++];
        e.pa        = pa;
        e.pages     = pages;
        e.old_state = static_cast<uint8_t>(old_state);
        e.mark      = static_cast<uint8_t>(mark);
        e.reserved  = 0;
    } else {
        ++g_stats.journal_overflow;
    }
}

void count_states()
{
    for (uint32_t i = 0; i < 16; ++i) g_stats.by_state[i] = 0;
    g_stats.reserved_pages = 0;
    g_stats.total_pages = 0;

    for (uint64_t i = 0; i < g_interval_count; ++i) {
        const interval_t& iv = g_intervals[i];
        for (uint64_t p = 0; p < iv.numof4kbpgs; ++p) {
            const page_state_t s = g_pages[iv.baseidx_in_memmap + p].state;
            if (s == page_state_t::reserved) {
                ++g_stats.reserved_pages;
            } else if (static_cast<uint32_t>(s) < 16) {
                ++g_stats.by_state[static_cast<uint32_t>(s)];
            }
            ++g_stats.total_pages;
        }
    }
}

}  // namespace

bool panic_pmem_init(const panic_pmem_desc* desc)
{
    g_ready = false;
    g_pages = nullptr;
    g_entries = 0;
    g_intervals = nullptr;
    g_interval_count = 0;
    g_journal_count = 0;
    g_stats = panic_pmem_stats{};

    // 纯 init 不建立“原始账本”语义；由 init_from_bbs 在成功之后填回。
    g_orig_pages = nullptr;
    g_orig_bytes = 0;
    g_orig_crc = 0;
    g_orig_crc_valid = false;

    if (desc == nullptr || desc->pages == nullptr || desc->entries == 0 ||
        desc->intervals == nullptr || desc->interval_count == 0 ||
        desc->interval_count > kMaxIntervals) {
        return false;
    }

    uint64_t prev_idx_end = 0;
    uint64_t prev_pa_end = 0;
    for (uint64_t i = 0; i < desc->interval_count; ++i) {
        const interval_t& iv = desc->intervals[i];
        if ((iv.base & (kPageBytes - 1)) != 0 || iv.numof4kbpgs == 0) return false;
        if (iv.baseidx_in_memmap > desc->entries) return false;
        if (iv.numof4kbpgs > desc->entries - iv.baseidx_in_memmap) return false;
        // 区间升序、互不重叠（mem_map 下标与物理地址两条都查）。
        if (i != 0) {
            if (iv.baseidx_in_memmap < prev_idx_end) return false;
            if (iv.base < prev_pa_end) return false;
        }
        prev_idx_end = iv.baseidx_in_memmap + iv.numof4kbpgs;
        prev_pa_end  = iv.base + (iv.numof4kbpgs << 12);
    }

    g_pages = desc->pages;
    g_entries = desc->entries;
    g_intervals = desc->intervals;
    g_interval_count = desc->interval_count;

    for (uint32_t i = 0; i < kOrderCount; ++i) {
        g_cursor[i] = cursor_t{0, 0, false};
    }
    g_stats.entries = g_entries;
    g_stats.intervals = g_interval_count;
    count_states();
    g_ready = true;
    return true;
}

bool panic_pmem_init_from_bbs(const panic_bbs_t* bbs, uint64_t vbase)
{
    if (bbs == nullptr) return false;
    if (bbs->magic != PANIC_BBS_MAGIC || bbs->version != PANIC_BBS_VERSION) return false;
    if ((bbs->mem_view_flags & PANIC_MEM_VIEW_LEDGER) == 0) return false;
    if (bbs->pages_arr_base == 0 || bbs->pages_arr_entries == 0) return false;
    if (bbs->pages_arr_segs_count == 0 || bbs->segs_descriptor_off == 0) return false;

    const uint64_t iv_bytes =
        (uint64_t)bbs->pages_arr_segs_count * sizeof(interval_t);
    const uint64_t iv_off = bbs->segs_descriptor_off;
    if (iv_off < sizeof(panic_bbs_t)) return false;
    if (iv_off > 0x1000 || iv_bytes > 0x1000 - iv_off) return false;

    panic_pmem_desc d{};
    d.pages = reinterpret_cast<page*>(vbase + bbs->pages_arr_base);
    d.entries = bbs->pages_arr_entries;
    d.intervals = reinterpret_cast<const interval_t*>(
        reinterpret_cast<const uint8_t*>(bbs) + iv_off);
    d.interval_count = bbs->pages_arr_segs_count;

    // ── 方案 A：先把整份账本复制到私有页，原账本从此刻起只读 ──
    //   bootstrap 只从 free 类找连续 run（不先破坏证据），从高区间向下找
    //   （后续游标从低地址向上消费，副本放高处不切碎大 run）。找不到就退回
    //   原地模式：能力不变，只是没有“原账本未被改写”的保证。
    page* const orig_pages = d.pages;
    const uint64_t orig_bytes = d.entries * sizeof(page);
    const uint32_t orig_crc = crc32::compute(orig_pages, orig_bytes);

    const uint64_t copy_bytes = orig_bytes;
    const uint64_t copy_pages = (copy_bytes + kPageBytes - 1) / kPageBytes;
    phyaddr_t copy_pa = 0;
    page* ledger = orig_pages;

    if (copy_pages != 0 &&
        find_free_run_ro(d.pages, d.intervals, d.interval_count, copy_pages, &copy_pa)) {
        page* const dst = reinterpret_cast<page*>(vbase + copy_pa);
        memmove(dst, d.pages, copy_bytes);
        // 拷贝必须逐字节成立，且副本自身占用的页要在副本里标成 panic_property。
        if (bytes_equal(d.pages, dst, copy_bytes) &&
            mark_copy_own_pages(dst, d.intervals, d.interval_count, copy_pa, copy_pages)) {
            ledger = dst;
        } else {
            // 不该发生：run 是从同一批 interval 里挑的。退回原地，不 halt。
            copy_pa = 0;
        }
    }

    d.pages = ledger;
    const bool ok = panic_pmem_init(&d);
    if (ok) {
        g_orig_pages = orig_pages;
        g_orig_bytes = orig_bytes;
        g_orig_crc = orig_crc;
        g_orig_crc_valid = true;

        g_stats.ledger_orig_pa    = bbs->pages_arr_base;
        g_stats.ledger_bytes      = orig_bytes;
        g_stats.ledger_crc        = orig_crc;
        g_stats.ledger_copied     = (ledger != orig_pages) ? 1u : 0u;
        g_stats.ledger_copy_pa    = g_stats.ledger_copied ? copy_pa : 0;
        g_stats.ledger_copy_pages = g_stats.ledger_copied ? copy_pages : 0;
    }
    return ok;
}

phyaddr_t panic_pmem_alloc(uint64_t pages, uint8_t align_log2, page_state_t mark)
{
    if (!g_ready || pages == 0 || !mark_is_valid(mark)) return 0;
    if (align_log2 < 12) align_log2 = 12;
    if (align_log2 > 30) align_log2 = 30;
    const uint64_t align = 1ull << align_log2;

    for (uint32_t ci = 0; ci < kOrderCount; ++ci) {
        if (g_cursor[ci].exhausted) continue;
        const page_state_t want = kOrder[ci];
        if (state_is_forbidden(want)) continue;   // 双保险：表里不该出现

        cursor_t& cur = g_cursor[ci];
        while (cur.interval_idx < g_interval_count) {
            const interval_t& iv = g_intervals[cur.interval_idx];
            uint64_t off = cur.page_off;
            const uint64_t iv_end = iv.numof4kbpgs;

            while (off < iv_end) {
                // 跳过不属于本类的页（不改变游标语义：它们永远不会变成本类）。
                if (g_pages[iv.baseidx_in_memmap + off].state != want) {
                    ++off;
                    continue;
                }

                // 找连续同类 run。
                uint64_t run_end = off;
                while (run_end < iv_end &&
                       g_pages[iv.baseidx_in_memmap + run_end].state == want) {
                    ++run_end;
                }

                // 对齐：物理基址向上取整到 align。
                const phyaddr_t run_pa = iv.base + (off << 12);
                const phyaddr_t hit_pa = align_up_u64(run_pa, align);
                const uint64_t  skip = (hit_pa - run_pa) >> 12;
                const uint64_t  start = off + skip;
                if (start + pages <= run_end) {
                    const uint64_t idx = iv.baseidx_in_memmap + start;
                    for (uint64_t p = 0; p < pages; ++p) {
                        g_pages[idx + p].state = mark;
                    }
                    journal_push(hit_pa, (uint32_t)pages, want, mark);
                    ++g_stats.stolen_runs;
                    g_stats.stolen_pages += pages;
                    // 账本同步更新（count_states 只在 init 时跑；这里按 run 调整）
                    if (want == page_state_t::reserved) {
                        g_stats.reserved_pages -= pages;
                    } else if (static_cast<uint32_t>(want) < 16) {
                        g_stats.by_state[static_cast<uint32_t>(want)] -= pages;
                    }
                    g_stats.by_state[static_cast<uint32_t>(mark)] += pages;

                    cur.page_off = start + pages;
                    return hit_pa;
                }

                // 本 run 装不下：跳到 run 末尾继续（不回头）。
                off = run_end;
            }

            // 本区间扫完，去下一区间。
            ++cur.interval_idx;
            cur.page_off = 0;
        }

        // 扫完所有区间仍没有满足的连续段：本类永久 exhausted。
        cur.exhausted = true;
    }
    return 0;
}

bool panic_pmem_free(phyaddr_t pa, uint64_t pages)
{
    if (!g_ready || pages == 0) return false;
    if ((pa & 0xFFFull) != 0) return false;
    if (pages > 0xFFFFFFFFull) return false;

    // journal 是后进先出的：从最近一条倒着找。同 pa 被反复借/还时，只有最新的
    // 未归还记录才对应"当前这次占用"。
    for (uint32_t i = g_journal_count; i > 0; --i) {
        panic_pmem_journal_entry& e = g_journal[i - 1];
        if (e.mark != static_cast<uint8_t>(page_state_t::panic_property)) continue;
        if (e.pa != pa || e.pages != static_cast<uint32_t>(pages)) continue;

        // 反解区间下标（alloc 时已按区间扫过；这里只是把坐标算回来）。
        const interval_t* iv = nullptr;
        for (uint64_t k = 0; k < g_interval_count; ++k) {
            const interval_t& it = g_intervals[k];
            const phyaddr_t end = it.base + (it.numof4kbpgs << 12);
            if (pa >= it.base && pa < end) {
                iv = &it;
                break;
            }
        }
        if (iv == nullptr) continue;

        const uint64_t off = (pa - iv->base) >> 12;
        if (off + pages > iv->numof4kbpgs) continue;

        const page_state_t old = static_cast<page_state_t>(e.old_state);
        const uint64_t idx = iv->baseidx_in_memmap + off;
        for (uint64_t p = 0; p < pages; ++p) {
            g_pages[idx + p].state = old;
        }

        // 账本与 alloc 对称：alloc 时 want→mark，这里 mark→old。
        if (static_cast<uint32_t>(e.mark) < 16) {
            g_stats.by_state[static_cast<uint32_t>(e.mark)] -= pages;
        }
        if (old == page_state_t::reserved) {
            g_stats.reserved_pages += pages;
        } else if (static_cast<uint32_t>(old) < 16) {
            g_stats.by_state[static_cast<uint32_t>(old)] += pages;
        }

        e.mark = panic_pmem_journal_freed;   // 作废：保留 pa/pages 供事后对账
        return true;
    }
    return false;
}

const panic_pmem_stats* panic_pmem_get_stats()
{
    return &g_stats;
}

const panic_pmem_journal_entry* panic_pmem_journal(uint64_t* out_count)
{
    if (out_count != nullptr) *out_count = g_journal_count;
    return g_journal;
}

bool panic_pmem_state_at(phyaddr_t pa, page_state_t* out_state)
{
    if (!g_ready || out_state == nullptr) return false;
    for (uint64_t i = 0; i < g_interval_count; ++i) {
        const interval_t& iv = g_intervals[i];
        const phyaddr_t end = iv.base + (iv.numof4kbpgs << 12);
        if (pa < iv.base || pa >= end) continue;
        const uint64_t off = (pa - iv.base) >> 12;
        *out_state = g_pages[iv.baseidx_in_memmap + off].state;
        return true;
    }
    return false;
}

bool panic_pmem_ledger_intact()
{
    if (!g_ready || !g_orig_crc_valid || g_orig_pages == nullptr) return false;
    // 原地模式本来就会改账本，谈“未改写”没有意义。
    if (g_stats.ledger_copied == 0) return false;
    return crc32::compute(g_orig_pages, g_orig_bytes) == g_orig_crc;
}
