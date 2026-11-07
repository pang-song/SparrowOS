// panic_pmem 宿主单测 —— 合成 mem_map + interval，验证：
//   · 禁止状态永不被选中；
//   · 消费顺序 free → user_anonymous → user_file → dma → kernel_file_property …
//   · 跨区间、对齐、耗尽；
//   · journal 记录原状态；账本原地改标。
#include "panic/panic_pmem.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); ++g_fail; } \
} while (0)

namespace {

constexpr uint64_t kBase0 = 0x100000;
constexpr uint64_t kBase1 = 0x300000;
constexpr uint64_t kBase2 = 0x400000;

struct bench {
    page pages[64];
    interval_t ivs[3];
    panic_pmem_desc desc;

    bench() {
        memset(this, 0, sizeof(*this));
        ivs[0] = interval_t{ kBase0, 32, 0,  0  };
        ivs[1] = interval_t{ kBase1, 16, 32, 32 };
        ivs[2] = interval_t{ kBase2, 16, 48, 48 };
        desc.pages = pages;
        desc.entries = 64;
        desc.intervals = ivs;
        desc.interval_count = 3;
    }

    void set(uint32_t idx, page_state_t s) { pages[idx].state = s; }
    page_state_t get(uint32_t idx) const { return pages[idx].state; }
    uint32_t idx_of(phyaddr_t pa) const {
        if (pa >= kBase0 && pa < kBase0 + 32 * 0x1000) return (uint32_t)((pa - kBase0) >> 12);
        if (pa >= kBase1 && pa < kBase1 + 16 * 0x1000) return 32 + (uint32_t)((pa - kBase1) >> 12);
        if (pa >= kBase2 && pa < kBase2 + 16 * 0x1000) return 48 + (uint32_t)((pa - kBase2) >> 12);
        return 0xFFFFFFFFu;
    }
};

// 造一个“大部分 free、夹着各种状态”的账本
// 注意：desc 里存的是对象内部数组的指针，bench 不可拷贝后再用（会悬垂）。
void fill_mixed(bench& b)
{
    for (uint32_t i = 0; i < 64; ++i) b.set(i, page_state_t::free);
    b.set(4,  page_state_t::user_anonymous);
    b.set(5,  page_state_t::user_anonymous);
    b.set(6,  page_state_t::kernel_file_property);
    b.set(7,  page_state_t::kernel_pinned);
    b.set(8,  page_state_t::panic_property);
    b.set(9,  page_state_t::kernel_pgtable);
    b.set(10, page_state_t::kernel_persisit);
    b.set(11, page_state_t::dma);
    b.set(12, page_state_t::user_file);
    b.set(13, page_state_t::reserved);
}

}  // namespace

int main()
{
    // ── 1. 基本顺序：free 先于 user_anonymous ──
    {
        bench b;
        fill_mixed(b);
        CHECK(panic_pmem_init(&b.desc), "init mixed");
        phyaddr_t pa = panic_pmem_alloc(1, 12, page_state_t::panic_property);
        CHECK(pa == kBase0, "first page comes from free");
        CHECK(b.get(0) == page_state_t::panic_property, "allocated page marked panic_property");
    }

    // ── 2. 禁止状态永不被选中：把所有允许状态都吃掉后必须失败 ──
    {
        bench b;
        fill_mixed(b);
        CHECK(panic_pmem_init(&b.desc), "init forbidden");
        // 反复按 1 页分配，直到返回 0。
        for (int i = 0; i < 200; ++i) {
            phyaddr_t pa = panic_pmem_alloc(1, 12, page_state_t::panic_property);
            if (pa == 0) break;
            const uint32_t idx = b.idx_of(pa);
            CHECK(idx != 0xFFFFFFFFu, "allocated pa inside intervals");
            const page_state_t before = b.get(idx);
            CHECK(before == page_state_t::panic_property ||
                  before == page_state_t::free ||
                  before == page_state_t::user_anonymous ||
                  before == page_state_t::user_file ||
                  before == page_state_t::dma ||
                  before == page_state_t::kernel_file_property ||
                  before == page_state_t::reserved,
                  "only allowed states are consumed");
        }
        // 禁止状态页必须保持原状。
        CHECK(b.get(7) == page_state_t::kernel_pinned, "kernel_pinned untouched");
        CHECK(b.get(8) == page_state_t::panic_property, "panic_property untouched");
        CHECK(b.get(9) == page_state_t::kernel_pgtable, "kernel_pgtable untouched");
        CHECK(b.get(10) == page_state_t::kernel_persisit, "kernel_persisit untouched");
    }

    // ── 3. 优先级：free 用尽后先吃 user_anonymous，再 user_file，再 dma，
    //       再 kernel_file_property（kimg/ksymbols 尽量晚动）──
    {
        bench b;
        for (uint32_t i = 0; i < 64; ++i) b.set(i, page_state_t::free);
        b.set(0, page_state_t::user_anonymous);
        b.set(1, page_state_t::user_file);
        b.set(2, page_state_t::dma);
        b.set(3, page_state_t::kernel_file_property);
        // 只留 free 之外的 4 页：把其余 60 页标成 kernel_pinned（禁止）
        for (uint32_t i = 4; i < 64; ++i) b.set(i, page_state_t::kernel_pinned);
        CHECK(panic_pmem_init(&b.desc), "init order");
        phyaddr_t a = panic_pmem_alloc(1, 12, page_state_t::panic_property);
        CHECK(a == kBase0, "priority 1: user_anonymous before user_file");
        phyaddr_t c = panic_pmem_alloc(1, 12, page_state_t::panic_property);
        CHECK(c == kBase0 + 0x1000, "priority 2: user_file");
        phyaddr_t d = panic_pmem_alloc(1, 12, page_state_t::panic_property);
        CHECK(d == kBase0 + 0x2000, "priority 3: dma");
        phyaddr_t e = panic_pmem_alloc(1, 12, page_state_t::panic_property);
        CHECK(e == kBase0 + 0x3000, "priority 4: kernel_file_property last");
        CHECK(panic_pmem_alloc(1, 12, page_state_t::panic_property) == 0,
              "no forbidden page is used after exhaustion");
    }

    // ── 4. 对齐：run 起点不对齐时必须向上取整 ──
    {
        bench b;
        for (uint32_t i = 0; i < 64; ++i) b.set(i, page_state_t::free);
        CHECK(panic_pmem_init(&b.desc), "init align");
        // 先占掉 0..2，让下一个 free 从 0x103000 开始（64K 未对齐）
        CHECK(panic_pmem_alloc(3, 12, page_state_t::panic_property) == kBase0,
              "align: consume 3 pages");
        const phyaddr_t pa = panic_pmem_alloc(1, 16, page_state_t::panic_property);
        CHECK(pa != 0 && (pa & 0xFFFF) == 0, "64K aligned allocation");
        CHECK(pa == 0x110000, "aligned to next 64K boundary inside same interval");
    }

    // ── 5. 跨区间：单区间剩余不足时跳到下一个区间 ──
    {
        bench b;
        for (uint32_t i = 0; i < 64; ++i) b.set(i, page_state_t::free);
        // 区间 0 只留 2 页，区间 1 全部禁掉，区间 2 全 free
        for (uint32_t i = 2; i < 32; ++i) b.set(i, page_state_t::kernel_pinned);
        for (uint32_t i = 32; i < 48; ++i) b.set(i, page_state_t::kernel_pinned);
        CHECK(panic_pmem_init(&b.desc), "init cross interval");
        const phyaddr_t pa = panic_pmem_alloc(8, 12, page_state_t::panic_property);
        CHECK(pa == kBase2, "cross-interval: falls through to interval 2");
    }

    // ── 6. journal：记录原状态，且 run 连续 ──
    {
        bench b;
        fill_mixed(b);
        CHECK(panic_pmem_init(&b.desc), "init journal");
        CHECK(panic_pmem_alloc(2, 12, page_state_t::panic_property) == kBase0,
              "journal alloc");
        uint64_t n = 0;
        const panic_pmem_journal_entry* j = panic_pmem_journal(&n);
        CHECK(n == 1, "journal has one entry");
        CHECK(j[0].pa == kBase0 && j[0].pages == 2 &&
              j[0].old_state == (uint8_t)page_state_t::free &&
              j[0].mark == (uint8_t)page_state_t::panic_property,
              "journal entry fields");
    }

    // ── 6b. free：按 journal 还原 old_state；重复 free / 非本模块 run 都是 no-op ──
    {
        bench b;
        fill_mixed(b);
        CHECK(panic_pmem_init(&b.desc), "init free");
        const uint64_t base_pp =
            panic_pmem_get_stats()->by_state[(unsigned)page_state_t::panic_property];

        const phyaddr_t pa = panic_pmem_alloc(2, 12, page_state_t::panic_property);
        CHECK(pa == kBase0, "free: alloc 2 at interval head");
        CHECK(b.get(0) == page_state_t::panic_property &&
              b.get(1) == page_state_t::panic_property, "free: alloc marks run");
        CHECK(panic_pmem_get_stats()->by_state[(unsigned)page_state_t::panic_property] ==
              base_pp + 2, "free: alloc updates ledger");

        CHECK(panic_pmem_free(pa, 2), "free: returns true");
        CHECK(b.get(0) == page_state_t::free && b.get(1) == page_state_t::free,
              "free: restores pre-alloc state");
        CHECK(panic_pmem_get_stats()->by_state[(unsigned)page_state_t::panic_property] ==
              base_pp, "free: restores ledger");
        CHECK(!panic_pmem_free(pa, 2), "free: double free is a no-op");
        CHECK(!panic_pmem_free(pa + 0x5000, 1), "free: unknown pa rejected");

        const phyaddr_t pg = panic_pmem_alloc(1, 12, page_state_t::kernel_pgtable);
        CHECK(pg != 0, "free: alloc pgtable run");
        CHECK(!panic_pmem_free(pg, 1), "free: refuses kernel_pgtable run");
    }


    // ── 7. 坏区间必须拒绝 ──
    {
        bench b;
        b.ivs[1].baseidx_in_memmap = 60;   // 60+16 > 64
        CHECK(!panic_pmem_init(&b.desc), "reject interval beyond entries");
        b.ivs[1].baseidx_in_memmap = 16;
        b.ivs[1].base = kBase0 + 0x8000;    // 与区间 0 物理重叠
        CHECK(!panic_pmem_init(&b.desc), "reject overlapping intervals");
    }

    // ── 8. mark 非法必须拒绝 ──
    {
        bench b;
        CHECK(panic_pmem_init(&b.desc), "init mark");
        CHECK(panic_pmem_alloc(1, 12, page_state_t::free) == 0,
              "reject mark=free");
        CHECK(panic_pmem_alloc(1, 12, page_state_t::kernel_pinned) == 0,
              "reject mark=kernel_pinned");
    }

    if (g_fail == 0) {
        printf("panic_pmem_test: ALL PASS\n");
        return 0;
    }
    printf("panic_pmem_test: %d FAIL\n", g_fail);
    return 1;
}
