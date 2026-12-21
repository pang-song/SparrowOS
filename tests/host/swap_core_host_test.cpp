// swap_core_host_test.cpp — 0.2.3 阶段 3 L0：swap 引擎纯逻辑与槽分配器宿主验收
//
// 覆盖：
//   · chunk 元数据不变量 + slot 编码 [63:56] area / [55:0] base_slot 往返；
//   · swap_interval_t 校验/排序/逻辑槽域映射/重叠拒绝/LBS 换算；
//   · 槽 0 的 8B 固定头编解码/零判定/校验；
//   · gendisk 区间登记树（零分配侵入红黑树，只查重叠不合并，预检/登记/摘除/
//     失败回滚）;
//   · swap_alloc_engine + 真实 BCB_fnd_V5：位图初始化、槽 0/尾部保留、
//     多阶分配/释放对拍模型、四道释放护栏；
//   · 预分段游标：跨 interval 拆分、max_hw_bytes 拆分、页内拆分与 paddr 偏移。

#include "ummu/chunk.h"
#include "ummu/swap.hpp"
#include "ummu/swap_internal.h"
#include "memory/BCB_fnd_V5.h"
#include "block_device.hpp"
#include "kblk_fake_disk.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

static std::atomic<uint64_t> g_heap_allocs{0};
void* operator new(size_t n)
{
    g_heap_allocs.fetch_add(1, std::memory_order_relaxed);
    void* p = std::malloc(n ? n : 1);
    if (p == nullptr) std::abort();
    return p;
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

using ummu::swap_detail::bio_segment_t;
using ummu::swap_detail::interval_desc_t;
using ummu::swap_detail::segment_cursor_t;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAP_CORE_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAP_CORE_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

/* ── 1) encoding + chunk layout ─────────────────────────────────────── */
void test_encoding_and_chunk()
{
    static_assert(sizeof(chunk) == 32, "chunk packed layout changed");
    static_assert(static_cast<uint8_t>(ummu::chunk_state::resident) == 0 &&
                  static_cast<uint8_t>(ummu::chunk_state::swapped) == 1,
                  "chunk state encoding drift");
    static_assert(ummu::chunk_flags::kOnDma == uint16_t(1u << 1),
                  "kOnDma bit drift");

    for (uint32_t area = 0; area <= SWAP_MAX_AREA_ID; ++area) {
        const uint64_t slots[] = {
            0ull, 1ull, 2ull, 0x00FFull, 0xFFFFull, 0x10000ull,
            (1ull << 56) - 1ull, (1ull << 55) - 1ull,
        };
        for (uint64_t s : slots) {
            const uint64_t enc = swap_encode_slot(static_cast<uint8_t>(area), s);
            check(swap_decode_area(enc) == area, "enc: decode area roundtrip");
            check(swap_decode_base_slot(enc) == s,
                  "enc: decode base_slot roundtrip");
            check((enc & ~ummu::swap_encoding::kSlotMask) ==
                      (static_cast<uint64_t>(area) << 56),
                  "enc: area occupies bits 63:56");
        }
    }
    check(swap_decode_area(swap_encode_slot(63, 0)) == 63,
          "enc: max area id 63");
    check(swap_decode_base_slot(swap_encode_slot(0, 0xABCDEF1234567ull)) ==
              0xABCDEF1234567ull,
          "enc: low 56-bit slot preserved");

    /* chunk helper + kOnDma latch 基本不变量。 */
    chunk c{};
    c.real_address = 0x400000;
    c.set_order(3);
    c.add_flag(ummu::chunk_flags::kDirty);
    check(c.order() == 3 && chunk_is_resident(c) &&
              chunk_state_invariant_ok(c),
          "chunk: resident multi-order invariant");
    uint32_t gen = 0;
    check(chunk_dma_begin(&c, ummu::chunk_state::resident, &gen) && gen != 0,
          "chunk: dma_begin sets latch/gen");
    check(c.has_flag(ummu::chunk_flags::kOnDma) && c.pin_count == 1,
          "chunk: dma_begin sets flag/pin");
    check(!chunk_dma_begin(&c, ummu::chunk_state::resident, &gen),
          "chunk: second begin rejected");
    uint32_t saved_gen = c.dma_gen;
    check(!chunk_dma_end(&c, saved_gen + 1),
          "chunk: wrong gen end rejected without clearing");
    check(c.has_flag(ummu::chunk_flags::kOnDma) && c.pin_count == 1,
          "chunk: wrong gen leaves state unchanged");
    check(chunk_dma_end(&c, saved_gen) && !c.has_flag(ummu::chunk_flags::kOnDma) &&
              c.pin_count == 0,
          "chunk: dma_end clears latch/pin");
    check(!chunk_dma_end(&c, saved_gen), "chunk: double end rejected");
}

/* ── 2) header ─────────────────────────────────────────────────────── */
void test_slot0_header()
{
    uint8_t buf[8] = {};
    check(ummu::swap_detail::header_is_zero(buf), "header: zeros detected");
    check(!ummu::swap_detail::header_valid(buf), "header: zeros invalid");
    ummu::swap_detail::header_encode(buf);
    check(!ummu::swap_detail::header_is_zero(buf), "header: encoded nonzero");
    check(ummu::swap_detail::header_valid(buf), "header: encoded valid");

    uint8_t bad[8];
    std::memcpy(bad, buf, 8);
    bad[0] = 'X';
    check(!ummu::swap_detail::header_valid(bad), "header: bad magic rejected");
    std::memcpy(bad, buf, 8);
    bad[4] = 2;
    check(!ummu::swap_detail::header_valid(bad), "header: bad version rejected");
    std::memcpy(bad, buf, 8);
    bad[7] = 1;
    check(!ummu::swap_detail::header_valid(bad), "header: reserved byte rejected");
}

/* ── 3) gendisk interval registration tree ─────────────────────────── */
struct test_disk : public kblk_test::fake_gendisk {
    explicit test_disk(uint64_t cap_lbas = 4096) { cap = cap_lbas; }
};

void test_window_tree()
{
    test_disk d(8192);
    check(d.window_count() == 0, "win: empty tree count 0");
    check(d.window_check(10, 5) == 0, "win: empty tree no overlap");
    check(!d.window_overlaps(10, 5), "win: empty tree overlaps false");
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);

    kblk::gendisk_window_reg r1{};
    r1.start_lba = 10; r1.nr_lbas = 5; r1.kind = kblk::gendisk_window_kind::swap;
    kblk::gendisk_window_reg r2{};
    r2.start_lba = 20; r2.nr_lbas = 10;
    kblk::gendisk_window_reg r3{};
    r3.start_lba = 30; r3.nr_lbas = 4;
    check(d.window_register(r1) == 0, "win: insert r1");
    check(d.window_register(r2) == 0, "win: insert r2 non-overlap");
    check(d.window_count() == 2, "win: count 2");

    /* 相邻半开区间 [10,15)/[15,20) 不算重叠；且不得合并。 */
    kblk::gendisk_window_reg radj{};
    radj.start_lba = 15; radj.nr_lbas = 5;
    check(d.window_register(radj) == 0, "win: adjacent [10,15)+[15,20) allowed");
    check(d.window_count() == 3, "win: adjacent not merged");
    check(d.window_unregister(radj) == 0, "win: unregister adjacent");
    check(d.window_count() == 2, "win: count back 2");

    /* 完全重叠/部分重叠/包含关系/尾相接都拒。 */
    kblk::gendisk_window_reg exact = r1;
    exact.node = Ktemplats::RBIntrusiveNode{};
    check(d.window_check(10, 5) == -EEXIST, "win: exact duplicate check -EEXIST");
    check(d.window_register(exact) == -EEXIST, "win: exact duplicate register -EEXIST");
    kblk::gendisk_window_reg ov{};
    ov.start_lba = 12; ov.nr_lbas = 2;
    check(d.window_check(12, 2) == -EBUSY, "win: contained overlap -EBUSY");
    check(d.window_register(ov) == -EBUSY, "win: contained insert rejected");
    kblk::gendisk_window_reg ov2{};
    ov2.start_lba = 5; ov2.nr_lbas = 6;
    check(d.window_register(ov2) == -EBUSY, "win: predecessor overlap rejected");
    kblk::gendisk_window_reg ov3{};
    ov3.start_lba = 14; ov3.nr_lbas = 7;
    check(d.window_register(ov3) == -EBUSY, "win: tail overlap rejected");
    check(d.window_count() == 2, "win: rejected insertions leave tree intact");
    check(!ov.node.queued, "win: rejected node queued bit still false");

    /* 重叠 query 边界 [a,b) 精确：端点相接不算重叠。 */
    check(!d.window_overlaps(15, 5), "win: [15,20) does not overlap [10,15)");
    check(!d.window_overlaps(30, 1), "win: right boundary [30,31) free");
    check(d.window_overlaps(29, 2), "win: [29,31) overlaps r2 [20,30)");
    check(d.window_overlaps(0, 11), "win: [0,11) overlaps r1");

    /* 删除后再插入 + 非法参数。 */
    check(d.window_unregister(r1) == 0, "win: erase r1");
    check(d.window_unregister(r1) != 0, "win: double erase fails");
    check(d.window_check(10, 5) == 0, "win: freed range now check ok");
    kblk::gendisk_window_reg r1b{};
    r1b.start_lba = 10; r1b.nr_lbas = 5;
    check(d.window_register(r1b) == 0, "win: reinsert freed range");
    check(d.window_check(0, 0) == -EINVAL, "win: nr==0 invalid");
    check(d.window_check(UINT64_MAX - 2, 10) == -EINVAL,
          "win: overflow range invalid");
    check(d.window_unregister(r2) == 0, "win: erase r2");
    check(d.window_unregister(r1b) == 0, "win: erase r1b");
    check(d.window_count() == 0, "win: drained");
    check_u64(g_heap_allocs.load(std::memory_order_relaxed), heap0,
              "win: intrusive tree operations zero heap allocation");
}

/* ── 4) interval validation/sort/resolve/segments ──────────────────── */
struct disk_fixture {
    test_disk disk;
    kblk::block_device dev;
    explicit disk_fixture(uint64_t cap_lbas, uint32_t lbs, uint64_t max_hw,
                          uint32_t dma_align = 0, uint64_t start = 0,
                          uint64_t nr = 0)
        : disk(cap_lbas)
    {
        disk.lim.logical_block_size = lbs;
        disk.lim.max_hw_bytes = max_hw;
        disk.lim.dma_alignment = dma_align;
        const uint64_t win_nr = nr == 0 ? cap_lbas : nr;
        (void)disk.open_window(dev, start, win_nr, "w");
    }
};

void test_intervals_and_segments()
{
    /* 非法参数集合。 */
    interval_desc_t desc{};
    check(ummu::swap_detail::validate_interval(nullptr, 4, 0, &desc) == -EINVAL,
          "iv: null blk rejected");
    {
        kblk::block_device unbound;
        check(ummu::swap_detail::validate_interval(&unbound, 4, 0, &desc) == -EINVAL,
              "iv: unbound blk rejected");
    }
    {
        disk_fixture f(1024, 4096, 4096);
        check(ummu::swap_detail::validate_interval(&f.dev, 0, 0, &desc) == -EINVAL,
              "iv: pages_count 0 rejected");
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 0, &desc) == 0,
              "iv: basic 4K/lbs valid");
        check(desc.blocks_per_page == 1 && desc.max_blocks_eff == 1,
              "iv: 4K lbs conversion");
        check(ummu::swap_detail::validate_interval(&f.dev, 1024, 1, &desc) == -EINVAL,
              "iv: window overflow rejected");
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 1021, &desc) == -EINVAL,
              "iv: partial window overflow rejected");
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 1020, &desc) == 0,
              "iv: exact window end allowed");
    }
    {
        disk_fixture f(1024, 512, 4096, 0);
        check(ummu::swap_detail::validate_interval(&f.dev, 2, 0, &desc) == 0,
              "iv: lbs 512 valid");
        check(desc.blocks_per_page == 8, "iv: lbs 512 blocks/page 8");
        check(desc.max_blocks_eff == 8, "iv: lbs 512 max_hw 4K = 8 blocks");
        const uint64_t bps = 8;
        const uint64_t lba_span = 2 * bps;
        check(lba_span == 16, "iv: 2 pages = 16 512B blocks");
        check(ummu::swap_detail::validate_interval(&f.dev, 2, 1008, &desc) == 0,
              "iv: lbs512 window size in blocks");
        check(ummu::swap_detail::validate_interval(&f.dev, 2, 1009, &desc) == -EINVAL,
              "iv: lbs512 block-level out of range");
    }
    {
        disk_fixture f(1024, 1024, 8192);
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 0, &desc) == 0 &&
                  desc.blocks_per_page == 4 && desc.max_blocks_eff == 8,
              "iv: lbs 1024 conversion");
    }
    {
        disk_fixture f(1024, 2048, 16384);
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 0, &desc) == 0 &&
                  desc.blocks_per_page == 2 && desc.max_blocks_eff == 8,
              "iv: lbs 2048 conversion");
    }
    {
        disk_fixture f(1024, 8192, 8192);
        check(ummu::swap_detail::validate_interval(&f.dev, 1, 0, &desc) == -EINVAL,
              "iv: unsupported lbs 8192 rejected");
    }
    {
        disk_fixture f(1024, 512, 256);
        check(ummu::swap_detail::validate_interval(&f.dev, 1, 0, &desc) == -EINVAL,
              "iv: max_hw < lbs rejected");
    }
    {
        /* dma_alignment > lbs 时 max_blocks 按 align_blocks 取整，同 split。 */
        disk_fixture f(1024, 512, 12288, 4096);
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 0, &desc) == 0,
              "iv: dma align valid");
        check_u64(desc.max_blocks_eff, 24, "iv: 12K/4K align -> 24 blocks");
        disk_fixture g(1024, 512, 6144, 4096);
        check(ummu::swap_detail::validate_interval(&g.dev, 4, 0, &desc) == 0,
              "iv: dma align rounded down");
        check_u64(desc.max_blocks_eff, 8, "iv: 6K/4K align -> 8 blocks");
    }

    /* 排序 + 多 interval 逻辑映射 + 输入重叠拒绝。 */
    {
        test_disk d(4096);
        d.lim.logical_block_size = 512;
        d.lim.max_hw_bytes = 4096;
        kblk::block_device w1, w2, w3;
        check(d.open_window(w1, 256, 64, "p1") == kblk::status::ok,
              "iv: open window 1");
        check(d.open_window(w2, 0, 64, "p2") == kblk::status::ok,
              "iv: open window 2");
        check(d.open_window(w3, 128, 64, "p3") == kblk::status::ok,
              "iv: open window 3");
        interval_desc_t arr[3]{};
        check(ummu::swap_detail::validate_interval(&w1, 2, 10, &arr[0]) == 0,
              "iv-sort: validate w1");
        check(ummu::swap_detail::validate_interval(&w2, 3, 20, &arr[1]) == 0,
              "iv-sort: validate w2");
        check(ummu::swap_detail::validate_interval(&w3, 1, 0, &arr[2]) == 0,
              "iv-sort: validate w3");
        ummu::swap_detail::sort_intervals(arr, 3);
        uint64_t total = 0;
        check(ummu::swap_detail::finalize_intervals(arr, 3, &total) == 0,
              "iv-sort: finalize no overlap");
        check_u64(total, 6, "iv-sort: total pages 2+3+1");
        /* sorted by in_blk_base_lba: w3(0) -> w1(10) -> w2(20) */
        check(arr[0].blk == &w3 && arr[1].blk == &w1 && arr[2].blk == &w2,
              "iv-sort: sorted by in_blk_base_lba");
        check(arr[0].logical_page_base == 0 &&
                  arr[1].logical_page_base == 1 &&
                  arr[2].logical_page_base == 3,
              "iv-sort: logical bases cumulative");

        kblk::block_device* out_blk = nullptr;
        uint64_t lba = 0, max_lba = 0;
        check(ummu::swap_detail::resolve_slot(arr, 3, 0, &out_blk, &lba, &max_lba) == 0 &&
                  out_blk == &w3 && lba == 0 && max_lba == 8,
              "iv-resolve: slot0 in interval0");
        check(ummu::swap_detail::resolve_slot(arr, 3, 1, &out_blk, &lba, &max_lba) == 0 &&
                  out_blk == &w1 && lba == 10 && max_lba == 26,
              "iv-resolve: slot1 interval boundary (lbs512)");
        check(ummu::swap_detail::resolve_slot(arr, 3, 3, &out_blk, &lba, &max_lba) == 0 &&
                  out_blk == &w2 && lba == 20 && max_lba == 44,
              "iv-resolve: slot3 interval2");
        check(ummu::swap_detail::resolve_slot(arr, 3, 6, &out_blk, &lba, &max_lba) == -EINVAL,
              "iv-resolve: slot past total rejected");

        /* 重叠拒绝：同一 gendisk 坐标。w1 [256,320) 与新建窗口 [280,300) 重叠。 */
        kblk::block_device w4;
        check(d.open_window(w4, 280, 20, "p4") == kblk::status::ok,
              "iv-overlap: open w4");
        interval_desc_t ov[2]{};
        check(ummu::swap_detail::validate_interval(&w1, 2, 10, &ov[0]) == 0 &&
                  ummu::swap_detail::validate_interval(&w4, 1, 0, &ov[1]) == 0,
              "iv-overlap: validate");
        ummu::swap_detail::sort_intervals(ov, 2);
        uint64_t t = 0;
        check(ummu::swap_detail::finalize_intervals(ov, 2, &t) == -EINVAL,
              "iv-overlap: overlapping intervals rejected");
    }

    /* 预分段：跨 interval 边界 + max_hw 硬件拆分。 */
    {
        disk_fixture f1(1024, 512, 8192, 4096);  /* 8K chunks -> 2 pages/seg */
        disk_fixture f2(1024, 512, 8192, 4096);
        interval_desc_t arr[2]{};
        check(ummu::swap_detail::validate_interval(&f1.dev, 3, 0, &arr[0]) == 0,
              "seg: validate interval0");
        check(ummu::swap_detail::validate_interval(&f2.dev, 4, 0, &arr[1]) == 0,
              "seg: validate interval1");
        /* logical bases 0..2, 3..6; request slots [2, 6) (order=2, 4 slots) crosses */
        arr[0].logical_page_base = 0;
        arr[1].logical_page_base = 3;
        segment_cursor_t cur{};
        check(ummu::swap_detail::segment_cursor_init(arr, 2, 2, 2, 0x100000, &cur) == 0,
              "seg: cursor init");
        bio_segment_t segs[8]{};
        uint32_t n = 0;
        while (n < 8 && ummu::swap_detail::segment_next(&cur, &segs[n])) ++n;
        check(!cur.error, "seg: no cursor error");
        /* slot2 alone in iv0 (1 page), slots3-5 (3 pages) in iv1 with 2-page cap:
         * segments: iv0 1 page, iv1 2 pages, iv1 1 page => 3 segments. */
        check_u64(n, 3, "seg: cross interval split count 3");
        if (n == 3) {
            check(segs[0].blk == &f1.dev && segs[0].blocks == 8 &&
                      segs[0].bytes == 4096 && segs[0].lba == 16 &&
                      segs[0].byte_off == 0 && segs[0].paddr == 0x100000,
                  "seg: iv0 tail page 1");
            check(segs[1].blk == &f2.dev && segs[1].blocks == 16 &&
                      segs[1].bytes == 8192 && segs[1].lba == 0 &&
                      segs[1].byte_off == 4096 && segs[1].paddr == 0x101000,
                  "seg: iv1 first 2 pages");
            check(segs[2].blk == &f2.dev && segs[2].blocks == 8 &&
                      segs[2].bytes == 4096 && segs[2].lba == 16 &&
                      segs[2].byte_off == 12288 && segs[2].paddr == 0x103000,
                  "seg: iv1 final page");
        }
        uint32_t cnt = 0;
        check(ummu::swap_detail::count_bios(arr, 2, 2, 2, &cnt) == 0,
              "seg: count_bios ok");
        check_u64(cnt, 3, "seg: count_bios matches walk");
    }

    /* 极小块上限（max_hw < 4K）：页内按 lbs 块切分且不跨 4K 页。 */
    {
        disk_fixture f(1024, 512, 12288, 0); /* 24 blocks = 3 pages per seg */
        interval_desc_t arr[1]{};
        check(ummu::swap_detail::validate_interval(&f.dev, 4, 0, &arr[0]) == 0,
              "seg-tiny: validate");
        arr[0].logical_page_base = 0;
        segment_cursor_t cur{};
        check(ummu::swap_detail::segment_cursor_init(arr, 1, 0, 2, 0x200000, &cur) == 0,
              "seg-tiny: cursor init 4 pages");
        bio_segment_t seg[2]{};
        uint32_t n = 0;
        while (n < 2 && ummu::swap_detail::segment_next(&cur, &seg[n])) ++n;
        check(!cur.error && n == 2, "seg-tiny: 4 pages with 3-page cap -> 2 segs");
        if (n == 2) {
            check(seg[0].blocks == 24 && seg[0].bytes == 12288 &&
                      seg[0].lba == 0 && seg[0].paddr == 0x200000,
                  "seg-tiny: first 3-page segment");
            check(seg[1].blocks == 8 && seg[1].bytes == 4096 &&
                      seg[1].lba == 24 && seg[1].paddr == 0x203000,
                  "seg-tiny: trailing 1-page segment");
        }

        /* max_hw=6KiB, lbs=512 -> max_blocks 12; cap rounded to whole pages=1. */
        disk_fixture g(1024, 512, 6144, 0);
        check(ummu::swap_detail::validate_interval(&g.dev, 2, 0, &arr[0]) == 0,
              "seg-6k: validate");
        arr[0].logical_page_base = 0;
        segment_cursor_t c2{};
        check(ummu::swap_detail::segment_cursor_init(arr, 1, 0, 1, 0x300000, &c2) == 0,
              "seg-6k: cursor init");
        bio_segment_t s2[4]{};
        uint32_t m = 0;
        while (m < 4 && ummu::swap_detail::segment_next(&c2, &s2[m])) ++m;
        check_u64(m, 2, "seg-6k: 2 pages -> 2 single-page segments");
        if (m == 2) {
            check(s2[0].blocks == 8 && s2[0].lba == 0 &&
                      s2[0].paddr == 0x300000 && s2[1].blocks == 8 &&
                      s2[1].lba == 8 && s2[1].paddr == 0x301000,
                  "seg-6k: page-aligned lba/paddr");
        }

        /* max_hw=1536 (3 blocks), lbs=512 -> split inside one page. */
        disk_fixture h(1024, 512, 1536, 0);
        check(ummu::swap_detail::validate_interval(&h.dev, 1, 0, &arr[0]) == 0,
              "seg-subpage: validate");
        arr[0].logical_page_base = 0;
        segment_cursor_t c3{};
        check(ummu::swap_detail::segment_cursor_init(arr, 1, 0, 0, 0x400000, &c3) == 0,
              "seg-subpage: cursor init");
        bio_segment_t s3[4]{};
        uint32_t k = 0;
        while (k < 4 && ummu::swap_detail::segment_next(&c3, &s3[k])) ++k;
        check(!c3.error && k == 3, "seg-subpage: 3 partial-page bios");
        if (k == 3) {
            check(s3[0].blocks == 3 && s3[0].lba == 0 &&
                      s3[0].paddr == 0x400000 && s3[0].bytes == 1536,
                  "seg-subpage: first 3 blocks");
            check(s3[1].blocks == 3 && s3[1].lba == 3 &&
                      s3[1].paddr == 0x400600 && s3[1].bytes == 1536,
                  "seg-subpage: second 3 blocks");
            check(s3[2].blocks == 2 && s3[2].lba == 6 &&
                      s3[2].paddr == 0x400C00 && s3[2].bytes == 1024,
                  "seg-subpage: tail 2 blocks, no page crossing");
        }
    }
}

/* ── 5) swap_alloc_engine wrapper + real BCB_fnd_V5 ────────────────── */
bool init_engine(BCB_fnd_V5& fnd, uint64_t* bitmap, uint64_t words,
                 uint8_t m, uint64_t pages_count)
{
    if (!ummu::swap_detail::init_alloc_bitmap(bitmap, words, m, pages_count))
        return false;
    fnd.inherit_init(reinterpret_cast<vaddr_t>(bitmap), m);
    if (fnd.fold_up_from_leaves() != 0) return false;
    return fnd.btree_validation() == 0 && fnd.is_adult();
}

void test_alloc_engine()
{
    /* pages_count=9: M=4, 16 model slots; usable [1,9); tail [9,16) occupied. */
    {
        const uint64_t pages = 9;
        const uint8_t m = ummu::swap_detail::calc_model_order(pages);
        check_u64(m, 4, "alloc: ceil_log2(9)=4");
        const uint64_t words = ummu::swap_detail::alloc_bitmap_words(m);
        check_u64(words, 1, "alloc: 16 bits -> 1 u64 word");
        alignas(8) uint64_t bm[4] = {};
        BCB_fnd_V5 fnd;
        check(init_engine(fnd, bm, words, m, pages),
              "alloc: init/fold/validation pages=9");
        check(!fnd.is_free(0, 0), "alloc: leaf slot 0 occupied");
        for (uint64_t s = 9; s < 16; ++s)
            check(!fnd.is_free(0, s), "alloc: tail leaf occupied");

        uint64_t got[8] = {};
        for (uint32_t k = 0; k < 8; ++k) {
            const int rc = ummu::swap_detail::alloc_slot(fnd, m, 1, pages, 0, &got[k]);
            check(rc == 0 && got[k] >= 1 && got[k] < pages,
                  "alloc: order0 slot in usable range");
            check(!fnd.is_free(0, got[k]), "alloc: allocated leaf occupied");
        }
        check_u64(fnd.get_free_count(0), 0, "alloc: free_count0 0 after 8 allocs");
        uint64_t extra = 0;
        check(ummu::swap_detail::alloc_slot(fnd, m, 1, pages, 0, &extra) == -ENOMEM,
              "alloc: full -> -ENOMEM");

        /* 四道护栏：槽0、尾部、错阶、错对齐、重复释放。 */
        check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 0, 0) < 0,
              "alloc: free slot0 rejected");
        check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 0, 9) < 0,
              "alloc: free tail slot rejected");
        check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 1, got[0]) < 0,
              "alloc: free wrong order rejected");
        check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 2, got[0]) < 0,
              "alloc: free misaligned order2 rejected");
        check(fnd.btree_validation() == 0,
              "alloc: rejected frees leave BCB valid");
        check(!fnd.is_free(0, got[0]), "alloc: rejected frees leave slot occupied");

        for (uint32_t k = 0; k < 8; ++k) {
            check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 0, got[k]) == 0,
                  "alloc: free order0 success");
        }
        check(fnd.btree_validation() == 0, "alloc: BCB valid after frees");
        /* 保留槽 0 与尾部 [9,16) 使可用槽 1..8 无法合并成根；边界叶子
         * （1 与 8）保持 order-0 FREE，其余合并成更高阶块。 */
        check(!fnd.is_free(4, 0),
              "alloc: whole root cannot be free (slot0/tail reserved)");
        check_u64(fnd.get_free_count(0), 2,
                  "alloc: boundary usable leaves stay order0");
        check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 0, got[0]) < 0,
              "alloc: double free rejected");
        check(fnd.btree_validation() == 0, "alloc: double free leaves BCB valid");
    }

    /* pages_count=1: usable 区间空；任何分配 ENOMEM；释放全拒。 */
    {
        const uint64_t pages = 1;
        const uint8_t m = ummu::swap_detail::calc_model_order(pages);
        check_u64(m, 0, "alloc: pages=1 -> M=0");
        const uint64_t words = ummu::swap_detail::alloc_bitmap_words(m);
        alignas(8) uint64_t bm[1] = {};
        BCB_fnd_V5 fnd;
        check(init_engine(fnd, bm, words, m, pages),
              "alloc: pages=1 init/fold ok");
        uint64_t out = 0;
        check(ummu::swap_detail::alloc_slot(fnd, m, 1, pages, 0, &out) == -ENOMEM,
              "alloc: pages=1 no free slot -> -ENOMEM");
        check(ummu::swap_detail::free_slot(fnd, m, 1, pages, 0, 0) < 0,
              "alloc: pages=1 slot0 guarded");
    }

    /* 非 2 次幂且较大：pages=33 (M=6), 混合多阶分配/合并 + 模型对拍。 */
    {
        const uint64_t pages = 33;
        const uint8_t m = ummu::swap_detail::calc_model_order(pages);
        check_u64(m, 6, "alloc: ceil_log2(33)=6");
        const uint64_t words = ummu::swap_detail::alloc_bitmap_words(m);
        check_u64(words, 2, "alloc: 128 bits -> 2 u64 words");
        alignas(8) uint64_t bm[4] = {};
        BCB_fnd_V5 fnd;
        check(init_engine(fnd, bm, words, m, pages),
              "alloc: pages=33 init/fold ok");

        /* 参考模型：位图逐槽占用（1=已占或不可用）。 */
        bool used[64] = {};
        for (uint64_t s = 0; s < 64; ++s) used[s] = true;
        for (uint64_t s = 1; s < pages; ++s) used[s] = false;

        /* 混合顺序：order3, order0, order2, order1... 直到碎片化。 */
        const uint8_t orders[] = {3, 0, 2, 1, 0, 0, 2, 1, 0, 1, 0, 0, 0, 0, 0, 0};
        uint64_t allocated[32][2]{};
        uint32_t na = 0;
        for (uint8_t o : orders) {
            uint64_t base = 0;
            const int rc = ummu::swap_detail::alloc_slot(fnd, m, 1, pages, o, &base);
            if (rc == 0) {
                const uint64_t slots = 1ull << o;
                check(base >= 1 && base + slots <= pages &&
                          (base & (slots - 1)) == 0,
                      "alloc33: returned slot aligned/in usable range");
                bool clean = true;
                for (uint64_t s = base; s < base + slots; ++s) {
                    if (used[s]) clean = false;
                    used[s] = true;
                }
                check(clean, "alloc33: no overlap with model used set");
                allocated[na][0] = base;
                allocated[na][1] = o;
                ++na;
            } else {
                check(rc == -ENOMEM || rc == -EIO,
                      "alloc33: failure is ENOMEM/EIO");
            }
            check(fnd.btree_validation() == 0, "alloc33: BCB valid after alloc");
        }
        check(na > 0, "alloc33: allocated some blocks");

        /* 以逆序释放，检查与 BCB 位图/模型一致：全部该槽 FREE（order0）。 */
        for (uint32_t i = na; i > 0; --i) {
            const uint64_t base = allocated[i - 1][0];
            const uint8_t o = static_cast<uint8_t>(allocated[i - 1][1]);
            const int rc = ummu::swap_detail::free_slot(fnd, m, 1, pages, o, base);
            check(rc == 0, "alloc33: free recorded block");
            for (uint64_t s = base; s < base + (1ull << o); ++s)
                used[s] = false;
            check(fnd.btree_validation() == 0, "alloc33: BCB valid after free");
            /* 若整块已归还，对应阶节点 FREE；用逐叶子核对（叶子合并后仍
             * 应从父节点查询 bit，但 btree_validation 已保证规范态）。 */
        }
        check_u64(fnd.get_free_count(0), 2,
                  "alloc33: boundary leaves 1/32 stay order0");
        check(fnd.get_free_count(1) + fnd.get_free_count(2) +
                  fnd.get_free_count(3) + fnd.get_free_count(4) +
                  fnd.get_free_count(5) > 0,
              "alloc33: interior free slots merged to higher orders");
        /* 重新全量 order0 分配 32 槽应成功且恰覆盖 [1,33)。 */
        bool got_all[64] = {};
        for (uint32_t k = 0; k < 32; ++k) {
            uint64_t base = 0;
            const int rc = ummu::swap_detail::alloc_slot(fnd, m, 1, pages, 0, &base);
            check(rc == 0 && base >= 1 && base < pages, "alloc33: re-alloc all 32");
            if (rc == 0) {
                check(!got_all[base], "alloc33: re-alloc distinct slot");
                got_all[base] = true;
            }
        }
        for (uint64_t s = 1; s < pages; ++s)
            check(got_all[s], "alloc33: every usable slot allocated exactly once");
        uint64_t out = 0;
        check(ummu::swap_detail::alloc_slot(fnd, m, 1, pages, 0, &out) == -ENOMEM,
              "alloc33: exhausted");
        check(fnd.btree_validation() == 0, "alloc33: final BCB valid");
    }
}

} // namespace

int main()
{
    test_encoding_and_chunk();
    test_slot0_header();
    test_window_tree();
    test_intervals_and_segments();
    test_alloc_engine();
    std::printf("##SWAP_CORE_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
