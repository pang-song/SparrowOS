// swap_engine_host_test.cpp — 0.2.3 阶段 3 L1：swap 引擎宿主验收
//
// 覆盖：
//   · swapon 生命周期/8B 头/窗口登记树查重与失败回滚/area_id 用尽与复用；
//   · swapout_async/wait、swapin_async/wait 成功两阶段（gate 卡住提交窗口）；
//   · 延迟提交不变量：wait 全部成功前 chunk/state/real_address 不变；
//   · I/O 失败注入（submit reject / wait io_error）回滚 + 重试成功；
//   · FPA 帧分配失败（-ENOMEM/-EBUSY）回滚 + 重试；
//   · 池耗尽 -EBUSY（瞬时占用）vs 请求超池容量 -ENOMEM；
//   · 多 interval 跨段自动拆 bio、order>0 多页 chunk、max_hw_bytes 预分段；
//   · 零堆分配窗口（operator new 计数在 async/wait 期间为 0）；
//   · swapoff 空 storage 注销/非空或 in-flight 拒绝；area_id 复用。

#include "ummu/chunk.h"
#include "ummu/host.h"
#include "ummu/swap.hpp"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "block_device.hpp"
#include "swap_fake_disk.h"
#include "swap_fragmented_fixture.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

/* ── 零堆分配观测：覆盖全局 operator new/delete（宿主测试专用）── */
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

/* host_inode_stubs.cpp 提供 */
extern uint64_t main_window_vbase;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern int g_host_fpa_fail_at;
extern int g_host_fpa_fail_rc;
extern uint64_t g_host_fpa_alloc_calls;
extern uint64_t g_host_fpa_outstanding_bytes;
extern uint64_t g_host_fpa_bad_frees;
extern page_state_t g_host_fpa_last_page_state;
extern uint64_t g_host_fpa_last_alloc_size;
extern uint8_t g_host_fpa_last_exact_alloc;
extern uint8_t g_host_fpa_last_exact_free;
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_bq_flush_pending_calls;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAP_ENGINE_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAP_ENGINE_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

constexpr uint64_t kPage = 4096;

/* 假盘背衬固定 1 MiB（不复用 new；避免干扰零分配窗口）。 */
alignas(4096) uint8_t g_disk_backing[1u << 20];

struct env_t {
    kblk_test::gated_fake_disk disk;
    kblk::block_device dev;
    pure_mem_t host;
    swap_storage_t* st = nullptr;
};

void init_env(env_t& e, uint64_t cap_lbas = 2048, uint32_t lbs = 512,
              uint64_t max_hw = 8192, uint32_t dma_align = 4096)
{
    std::memset(g_disk_backing, 0, sizeof(g_disk_backing));
    e.disk.cap = cap_lbas;
    e.disk.lim = kblk::limits{};
    e.disk.lim.logical_block_size = lbs;
    e.disk.lim.max_hw_bytes = max_hw;
    e.disk.lim.dma_alignment = dma_align;
    e.disk.backing = g_disk_backing;
    e.disk.backing_bytes = sizeof(g_disk_backing);
    e.disk.open_gate();
    e.disk.reset_stats();
    check(e.disk.open_window(e.dev, 0, cap_lbas, "w") == kblk::status::ok,
          "env: open window");
    e.host.tree.host = &e.host.host;
    e.host.host.refcount = &e.host.own_refcount;
    e.host.own_refcount = 1;
    e.st = nullptr;
    g_host_fpa_fail_at = 0;
    g_host_fpa_fail_rc = -ENOMEM;
}

int new_storage(env_t& e)
{
    check(e.st == nullptr, "env: storage not yet allocated");
    e.st = new swap_storage_t();
    return e.st != nullptr ? 0 : -ENOMEM;
}

void cleanup_env(env_t& e)
{
    if (e.st != nullptr) {
        if (e.st->is_active()) {
            const int rc = e.st->swapoff();
            if (rc != 0) {
                ++g_fail;
                std::printf("##SWAP_ENGINE_HOST_FAIL## cleanup: swapoff rc=%d\n",
                            rc);
            }
        }
        delete e.st;
        e.st = nullptr;
    }
}

bool interval_list_single(env_t& e, Ktemplats::list_doubly<swap_interval_t>& l,
                          uint64_t base_lba, uint64_t pages)
{
    swap_interval_t iv{};
    iv.blk = &e.dev;
    iv.pages_count = pages;
    iv.in_blk_base_lba = base_lba;
    return l.push_back(iv);
}

bool interval_list_two(env_t& e, Ktemplats::list_doubly<swap_interval_t>& l,
                       uint64_t b0, uint64_t p0, uint64_t b1, uint64_t p1)
{
    if (!interval_list_single(e, l, b0, p0)) return false;
    return interval_list_single(e, l, b1, p1);
}

void fill_pattern(phyaddr_t pa, uint64_t bytes, uint8_t seed)
{
    uint8_t* p = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    for (uint64_t i = 0; i < bytes; ++i)
        p[i] = static_cast<uint8_t>(seed ^ (i & 0xFFu) ^
                                    static_cast<uint8_t>(i >> 8));
}

bool verify_pattern(phyaddr_t pa, uint64_t bytes, uint8_t seed)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    for (uint64_t i = 0; i < bytes; ++i) {
        const uint8_t want = static_cast<uint8_t>(
            seed ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
        if (p[i] != want) return false;
    }
    return true;
}

bool verify_backing(uint64_t lba, uint64_t bytes, uint8_t seed)
{
    if (lba * 512ull + bytes > sizeof(g_disk_backing)) return false;
    const uint8_t* p = g_disk_backing + lba * 512ull;
    for (uint64_t i = 0; i < bytes; ++i) {
        const uint8_t want = static_cast<uint8_t>(
            seed ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
        if (p[i] != want) return false;
    }
    return true;
}

bool alloc_frame(uint64_t bytes, page_state_t ps, phyaddr_t* out)
{
    return FreePagesAllocator::alloc(bytes, BUDDY_ALLOC_EXACT, ps, out) == 0 &&
           out != nullptr && *out != 0;
}

void free_chunk_frame(chunk& c)
{
    if (c.state() == ummu::chunk_state::resident && c.real_address != 0) {
        (void)FreePagesAllocator::free(c.real_address, kPage << c.order(),
                                       /*exact=*/true);
        c.real_address = 0;
    }
}

bool global_table_empty()
{
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i) {
        if (global_swap_storages[i] != nullptr) return false;
    }
    return true;
}

void clear_global_table()
{
    spinlock_interrupt_about_guard g(global_swap_storages_lock);
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
        global_swap_storages[i] = nullptr;
}

/* 标准 swapon（单 interval 16 pages）+ chunk 准备。 */
bool setup_basic(env_t& e, uint32_t pool = 8, uint64_t pages = 16,
                 uint64_t base_lba = 0, uint32_t lbs = 512,
                 uint64_t max_hw = 8192)
{
    init_env(e, 2048, lbs, max_hw, 4096);
    Ktemplats::list_doubly<swap_interval_t> l;
    if (!interval_list_single(e, l, base_lba, pages)) return false;
    if (new_storage(e) != 0) return false;
    return e.st->swapon(l, pool) == 0;
}

void test_swapon_lifecycle_header_and_window()
{
    env_t e;
    init_env(e);
    std::memset(g_disk_backing, 0, sizeof(g_disk_backing));
    /* 预置 Linux swap 头区域哨兵（引擎头只占前 8B，不能改 1024 字节处）。 */
    g_disk_backing[1024] = 0x5A;
    g_disk_backing[1025] = 0xA5;

    Ktemplats::list_doubly<swap_interval_t> l;
    check(interval_list_single(e, l, 0, 16), "life: list build");
    check(new_storage(e) == 0, "life: alloc storage");
    check(e.st->swapon(l, 8) == 0, "life: swapon success");
    check(e.st->is_active(), "life: active after swapon");
    check(e.st->area_id() == 0, "life: first area_id 0");
    check(e.st->total_slots() == 16, "life: total_slots 16");
    check(e.st->free_slots() == 15, "life: slot0 reserved -> free 15");
    check(e.st->swapped_chunks() == 0, "life: initial swapped_chunks 0");
    check(global_swap_storages[0] == e.st, "life: global table published");
    check(e.disk.window_count() == 1, "life: gendisk interval registered");
    check(ummu::swap_detail::header_valid(g_disk_backing),
          "life: 8B engine header written");
    check(g_disk_backing[1024] == 0x5A && g_disk_backing[1025] == 0xA5,
          "life: Linux header bytes untouched");
    check(e.st->swapon(l, 8) == -EINVAL, "life: second swapon rejected");

    check(e.st->swapoff() == 0, "life: empty swapoff success");
    check(!e.st->is_active(), "life: inactive after swapoff");
    check(global_swap_storages[0] == nullptr, "life: global unregistered");
    check(e.disk.window_count() == 0, "life: window registration removed");
    check(e.st->swapoff() == -EINVAL, "life: second swapoff -EINVAL");
    cleanup_env(e);
    check(global_table_empty(), "life: global empty at end");

    /* 8B 头非零但不匹配 → -EINVAL，无任何登记/资源残留。 */
    init_env(e);
    std::memset(g_disk_backing, 0xEE, 8);
    Ktemplats::list_doubly<swap_interval_t> lbad;
    check(interval_list_single(e, lbad, 0, 8), "life: bad header list");
    check(new_storage(e) == 0, "life: bad header storage");
    check(e.st->swapon(lbad, 8) == -EINVAL, "life: bad header rejected");
    check(!e.st->is_active(), "life: bad header inactive");
    check(e.disk.window_count() == 0, "life: bad header no window");
    check(global_table_empty(), "life: bad header no global");
    cleanup_env(e);

    /* 已有窗口 claim 重叠拒绝 + 预检回滚；清除后可正常 swapon。 */
    init_env(e);
    kblk::gendisk_window_reg claim{};
    claim.start_lba = 120; claim.nr_lbas = 8;
    claim.kind = kblk::gendisk_window_kind::bdev_cache;
    check(e.disk.window_register(claim) == 0, "life: pre-claim registered");
    Ktemplats::list_doubly<swap_interval_t> lov;
    check(interval_list_single(e, lov, 100, 4), "life: overlap list");
    check(new_storage(e) == 0, "life: overlap storage");
    check(e.st->swapon(lov, 8) == -EBUSY, "life: overlap swapon -EBUSY");
    check(e.disk.window_count() == 1, "life: overlap leaves only claim");
    check(global_table_empty(), "life: overlap no global publish");
    check(!e.st->is_active(), "life: overlap inactive");
    cleanup_env(e);

    /* 完全同窗口 claim → -EEXIST。先移除上面的测试 claim。 */
    check(e.disk.window_unregister(claim) == 0, "life: base claim remove");
    check(e.disk.window_count() == 0, "life: claims cleared");
    Ktemplats::list_doubly<swap_interval_t> lexact;
    check(interval_list_single(e, lexact, 100, 4), "life: exact list");
    check(new_storage(e) == 0, "life: exact storage");
    kblk::gendisk_window_reg exact_claim{};
    exact_claim.start_lba = 100;
    exact_claim.nr_lbas = 4 * 8; /* 4 pages * 8 blocks/page (lbs512) */
    check(e.disk.window_register(exact_claim) == 0, "life: exact claim insert");
    check(e.st->swapon(lexact, 8) == -EEXIST, "life: exact window -EEXIST");
    check(e.disk.window_count() == 1, "life: exact reject keeps claim");
    check(global_table_empty(), "life: exact no global");
    cleanup_env(e);
    check(e.disk.window_unregister(exact_claim) == 0, "life: exact claim remove");
    check(e.disk.window_count() == 0, "life: claims drained");

    /* 64 个 area_id 用尽 → -EEXIST 且窗口登记回滚。 */
    Ktemplats::list_doubly<swap_interval_t> lfull;
    check(interval_list_single(e, lfull, 0, 16), "life: full list");
    check(new_storage(e) == 0, "life: full storage");
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
        global_swap_storages[i] = reinterpret_cast<swap_storage_t*>(0x1);
    check(e.st->swapon(lfull, 8) == -EEXIST, "life: area ids exhausted -EEXIST");
    check(e.disk.window_count() == 0, "life: exhausted rolls back window");
    check(!e.st->is_active(), "life: exhausted inactive");
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
        global_swap_storages[i] = nullptr;
    cleanup_env(e);

    /* 非法参数：空链表 / pool=0 / 输入重叠区间 / 空 blk。 */
    check(new_storage(e) == 0, "life: invalid storage");
    Ktemplats::list_doubly<swap_interval_t> lempty;
    check(e.st->swapon(lempty, 8) == -EINVAL, "life: empty list -EINVAL");
    Ktemplats::list_doubly<swap_interval_t> lone;
    check(interval_list_single(e, lone, 0, 8), "life: one list");
    check(e.st->swapon(lone, 0) == -EINVAL, "life: pool 0 -EINVAL");
    Ktemplats::list_doubly<swap_interval_t> lov_in;
    check(interval_list_single(e, lov_in, 0, 4), "life: input overlap 1");
    check(interval_list_single(e, lov_in, 1, 1), "life: input overlap 2");
    check(e.st->swapon(lov_in, 8) == -EINVAL, "life: input overlap -EINVAL");
    Ktemplats::list_doubly<swap_interval_t> lnull;
    swap_interval_t badiv{};
    badiv.blk = nullptr; badiv.pages_count = 4; badiv.in_blk_base_lba = 0;
    check(lnull.push_back(badiv), "life: null blk list");
    check(e.st->swapon(lnull, 8) == -EINVAL, "life: null blk -EINVAL");
    cleanup_env(e);
    check(global_table_empty(), "life: final global empty");
}

void test_swapout_swapin_success_two_phase()
{
    env_t e;
    check(setup_basic(e, 8, 16), "so: setup");
    check(e.st->area_id() == 0, "so: area 0");

    phyaddr_t pa = 0;
    check(alloc_frame(kPage, page_state_t::user_anonymous, &pa),
          "so: allocate chunk frame");
    fill_pattern(pa, kPage, 0x33);
    chunk c{};
    c.set_order(0);
    c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;
    const uint64_t base_bytes = g_host_fpa_outstanding_bytes;
    check_u64(base_bytes, kPage, "so: outstanding frames baseline");

    swap_bio b{};
    b.c = &c; b.host = &e.host.host; b.dir = swap_bio_dir::out;
    b.order = 0; b.page_state = page_state_t::user_anonymous;

    /* ── swapout async：gate 卡住完成，验证两阶段窗口 + 零分配 ── */
    e.disk.reset_stats();
    e.disk.close_gate();
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc_a = e.st->swapout_async(&b);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc_a == 0, "so: swapout_async success");
    check_u64(heap1, heap0, "so: swapout_async zero heap allocation");
    check(b.phase == swap_bio_phase::submitted, "so: phase submitted");
    check(c.state() == ummu::chunk_state::resident,
          "so: chunk still RESIDENT before wait commit");
    check(c.real_address == pa, "so: real_address still paddr before wait");
    check(c.has_flag(ummu::chunk_flags::kOnDma), "so: kOnDma latch set");
    check_u64(c.pin_count, 1, "so: DMA pin_count 1");
    check(c.dma_gen == b.dma_gen && b.dma_gen != 0, "so: dma_gen saved");
    check(b.base_slot >= 1, "so: base_slot reserved");
    check(b.bio_count == 1, "so: order0 single bio");
    check(e.st->free_slots() == 14, "so: slot reserved from free_slots");
    check(e.st->swapped_chunks() == 0, "so: not counted before commit");
    check(e.st->swap_out_pages() == 0, "so: out pages not counted before wait");
    check(e.disk.issued_count() == 1 && e.disk.settled_count() == 0,
          "so: I/O issued but gated incomplete");

    const uint64_t pop0 = g_host_bq_pop_all_calls;
    e.disk.open_gate();
    const uint64_t heap2 = g_heap_allocs.load(std::memory_order_relaxed);
    const uint64_t free0 = g_host_fpa_free_calls;
    const int rc_w = e.st->swapout_wait(&b);
    const uint64_t heap3 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc_w == 0, "so: swapout_wait success");
    check_u64(heap3, heap2, "so: swapout_wait zero heap allocation");
    check(c.state() == ummu::chunk_state::swapped,
          "so: chunk SWAPPED after wait");
    check(c.real_address ==
              swap_encode_slot(e.st->area_id(), b.base_slot),
          "so: real_address = slot encoding");
    check(!c.has_flag(ummu::chunk_flags::kOnDma), "so: latch cleared");
    check_u64(c.pin_count, 0, "so: pin returned");
    check(chunk_state_invariant_ok(c), "so: swapped invariant ok");
    check(b.phase == swap_bio_phase::done, "so: wait phase done");
    check(e.st->swapped_chunks() == 1, "so: swapped_chunks +1");
    check(e.st->swap_out_pages() == 1, "so: swap_out_pages +1");
    check(e.st->free_slots() == 14, "so: free_slots remains reserved");
    check(e.disk.settled_count() == 1, "so: I/O settled");
    check(g_host_fpa_free_calls == free0 + 1,
          "so: original frame freed once after commit");
    check(g_host_fpa_last_exact_free == 1, "so: frame freed exact");
    check_u64(g_host_fpa_outstanding_bytes, base_bytes - kPage,
              "so: FPA frame released");
    check(g_host_bq_pop_all_calls == pop0 + 1,
          "so: wait wakes page_wait");
    check(verify_backing(b.base_slot * 8ull, kPage, 0x33),
          "so: disk backing holds chunk page at slot LBA");
    check(e.st->swapout_wait(&b) == -EINVAL,
          "so: double swapout_wait -EINVAL");

    /* ── swapin async/wait 成功 + deferred commit ── */
    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 0; bi.page_state = page_state_t::user_anonymous;
    e.disk.reset_stats();
    e.disk.close_gate();
    const uint64_t swin_slot = c.real_address;
    const uint64_t heap4 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc_ia = e.st->swapin_async(&bi);
    const uint64_t heap5 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc_ia == 0, "si: swapin_async success");
    check_u64(heap5, heap4, "si: swapin_async zero heap allocation");
    check(c.state() == ummu::chunk_state::swapped,
          "si: still SWAPPED before wait commit");
    check(c.real_address == swin_slot,
          "si: real_address slot encoding unchanged before wait");
    check(c.has_flag(ummu::chunk_flags::kOnDma), "si: latch set");
    check_u64(c.pin_count, 1, "si: pin set");
    check(bi.paddr != 0, "si: new target frame allocated");
    check(g_host_fpa_last_page_state == page_state_t::user_anonymous &&
              g_host_fpa_last_alloc_size == kPage &&
              g_host_fpa_last_exact_alloc == 1,
          "si: FPA allocation exact/page_state/size");
    check_u64(g_host_fpa_outstanding_bytes, kPage,
              "si: target frame counted outstanding");
    check(e.st->swapped_chunks() == 1 &&
              e.st->swap_in_pages() == 0 && e.st->free_slots() == 14,
          "si: counters unchanged before wait commit");
    check(e.st->free_slots() == 14, "si: slot still occupied");
    check(bi.bio_count == 1, "si: order0 single bio");
    check(e.disk.issued_count() == 1 && e.disk.settled_count() == 0,
          "si: read issued gated");

    e.disk.open_gate();
    const uint64_t heap6 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc_iw = e.st->swapin_wait(&bi);
    const uint64_t heap7 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc_iw == 0, "si: swapin_wait success");
    check_u64(heap7, heap6, "si: swapin_wait zero heap allocation");
    check(c.state() == ummu::chunk_state::resident,
          "si: chunk RESIDENT after wait");
    check(c.real_address == bi.paddr,
          "si: real_address = target paddr");
    check(!c.has_flag(ummu::chunk_flags::kOnDma), "si: latch cleared");
    check_u64(c.pin_count, 0, "si: pin returned");
    check(chunk_state_invariant_ok(c), "si: resident invariant ok");
    check(e.st->swapped_chunks() == 0, "si: swapped_chunks -1");
    check(e.st->swap_in_pages() == 1, "si: swap_in_pages +1");
    check(e.st->free_slots() == 15, "si: slot returned on swapin complete");
    check(bi.phase == swap_bio_phase::done, "si: wait phase done");
    check(verify_pattern(bi.paddr, kPage, 0x33),
          "si: data read back matches pattern");
    check(e.st->swapin_wait(&bi) == -EINVAL, "si: double swapin_wait -EINVAL");

    cleanup_env(e);
    free_chunk_frame(c);
    check(global_table_empty(), "so/si: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "so/si: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "so/si: no bad frees");
}

void test_multi_interval_and_order_split()
{
    env_t e;
    init_env(e, 2048, 512, 8192, 4096);
    Ktemplats::list_doubly<swap_interval_t> l;
    /* interval0: 3 pages @ lba 0..23; interval1: 5 pages @ lba 32..71.
     * Logical slots 0..2 -> iv0, 3..7 -> iv1; boundary at slot3. */
    check(interval_list_two(e, l, 0, 3, 32, 5), "mi: interval list");
    check(new_storage(e) == 0, "mi: storage");
    check(e.st->swapon(l, 8) == 0, "mi: swapon two intervals");
    check(e.st->total_slots() == 8 && e.st->free_slots() == 7,
          "mi: total/free slots");
    check(e.disk.window_count() == 2, "mi: two window registrations unmerged");

    const uint64_t chunk_bytes = 2 * kPage; /* order=1 */
    phyaddr_t pa = 0;
    check(alloc_frame(chunk_bytes, page_state_t::user_anonymous, &pa),
          "mi: alloc order1 frame");
    fill_pattern(pa, kPage, 0x41);
    fill_pattern(pa + kPage, kPage, 0x82);
    chunk c{};
    c.set_order(1);
    c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;

    swap_bio b{};
    b.c = &c; b.host = &e.host.host; b.dir = swap_bio_dir::out;
    b.order = 1; b.page_state = page_state_t::user_anonymous;
    e.disk.reset_stats();
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc = e.st->swapout_async(&b);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc == 0, "mi: swapout_async order1 success");
    check_u64(heap1, heap0, "mi: order1 async zero alloc");
    check(b.base_slot == 2, "mi: order1 alloc slot2 (cross interval boundary)");
    check(b.bio_count == 2, "mi: cross interval split into 2 bios");
    check(e.st->free_slots() == 5, "mi: two slots reserved");
    check(e.disk.issued_count() == 2, "mi: two bios issued");
    const int wrc = e.st->swapout_wait(&b);
    check(wrc == 0, "mi: order1 swapout_wait success");
    check(c.state() == ummu::chunk_state::swapped, "mi: order1 swapped");
    check(c.real_address == swap_encode_slot(e.st->area_id(), 2),
          "mi: order1 slot encoding base 2");
    /* slot2 -> iv0 offset2 -> lba 0 + 2*8 = 16
     * slot3 -> iv1 offset0 -> lba 32 + 0*8 = 32 */
    check(verify_backing(16, kPage, 0x41), "mi: page0 written to iv0 slot2 LBA");
    check(verify_backing(32, kPage, 0x82), "mi: page1 written to iv1 slot3 LBA");

    /* swapin order1 复用同一 slot 映射，读回新帧。 */
    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 1; bi.page_state = page_state_t::user_anonymous;
    e.disk.reset_stats();
    e.disk.close_gate();
    check(e.st->swapin_async(&bi) == 0, "mi: swapin order1 async");
    check(bi.bio_count == 2, "mi: swapin order1 split 2 bios");
    check(c.state() == ummu::chunk_state::swapped,
          "mi: swapin order1 deferred before wait");
    e.disk.open_gate();
    check(e.st->swapin_wait(&bi) == 0, "mi: swapin order1 wait");
    check(c.state() == ummu::chunk_state::resident &&
              c.real_address == bi.paddr,
          "mi: order1 chunk resident with new frame");
    check(verify_pattern(bi.paddr, kPage, 0x41) &&
              verify_pattern(bi.paddr + kPage, kPage, 0x82),
          "mi: order1 data roundtrip intact");
    check(e.st->free_slots() == 7 && e.st->swapped_chunks() == 0 &&
              e.st->swap_in_pages() == 2,
          "mi: order1 swapin counters restored");

    cleanup_env(e);
    free_chunk_frame(c);
    check(e.disk.window_count() == 0, "mi: windows removed after swapoff");
    check(global_table_empty(), "mi: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "mi: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "mi: no bad frees");
}

void test_swapout_wait_failure_and_retry()
{
    env_t e;
    check(setup_basic(e, 8, 16), "sof: setup");
    phyaddr_t pa = 0;
    check(alloc_frame(kPage, page_state_t::user_anonymous, &pa),
          "sof: frame");
    fill_pattern(pa, kPage, 0x55);
    chunk c{};
    c.set_order(0);
    c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;

    swap_bio b{};
    b.c = &c; b.host = &e.host.host; b.dir = swap_bio_dir::out;
    b.order = 0; b.page_state = page_state_t::user_anonymous;
    e.disk.reset_stats();
    e.disk.close_gate();
    check(e.st->swapout_async(&b) == 0, "sof: async ok before failure");
    e.disk.set_fail(0, kblk::status::io_error, 0x1234);
    e.disk.open_gate();
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int wr = e.st->swapout_wait(&b);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(wr == -EIO, "sof: wait io_error -> -EIO");
    check_u64(heap1, heap0, "sof: failed wait zero alloc");
    check(c.state() == ummu::chunk_state::resident,
          "sof: chunk remains RESIDENT");
    check(c.real_address == pa, "sof: real_address remains original paddr");
    check(!c.has_flag(ummu::chunk_flags::kOnDma) && c.pin_count == 0,
          "sof: latch/pin cleared on wait failure");
    check(chunk_state_invariant_ok(c), "sof: resident invariant preserved");
    check(e.st->swapped_chunks() == 0 && e.st->swap_out_pages() == 0,
          "sof: no success counters");
    check(e.st->free_slots() == 15, "sof: reserved slot returned");
    check(b.phase == swap_bio_phase::failed && b.status == -EIO,
          "sof: request failed phase/status");
    check(e.st->swapout_wait(&b) == -EINVAL, "sof: failed wait not repeatable");
    check_u64(g_host_fpa_outstanding_bytes, kPage,
              "sof: original frame not freed on swapout failure");
    check(g_host_fpa_bad_frees == 0, "sof: no bad free");

    /* 重试同一 chunk（新 swap_bio）：成功。 */
    e.disk.reset_stats();
    swap_bio b2{};
    b2.c = &c; b2.host = &e.host.host; b2.dir = swap_bio_dir::out;
    b2.order = 0; b2.page_state = page_state_t::user_anonymous;
    check(e.st->swapout_async(&b2) == 0, "sof: retry async ok");
    check(e.st->swapout_wait(&b2) == 0, "sof: retry wait ok");
    check(c.state() == ummu::chunk_state::swapped &&
              e.st->swapped_chunks() == 1 && e.st->free_slots() == 14,
          "sof: retry committed");
    /* 换入以恢复干净状态（并验证失败后数据仍正确）。 */
    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 0; bi.page_state = page_state_t::user_anonymous;
    check(e.st->swapin_async(&bi) == 0, "sof: swapin cleanup async");
    check(e.st->swapin_wait(&bi) == 0, "sof: swapin cleanup wait");
    check(verify_pattern(bi.paddr, kPage, 0x55), "sof: data intact after retry");

    cleanup_env(e);
    free_chunk_frame(c);
    check(global_table_empty(), "sof: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "sof: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "sof: no bad frees final");
}

void test_async_submit_failure_and_multibio_success()
{
    env_t e;
    check(setup_basic(e, 8, 16), "asf: setup");
    phyaddr_t pa = 0;
    check(alloc_frame(kPage, page_state_t::user_anonymous, &pa), "asf: frame");
    fill_pattern(pa, kPage, 0x66);
    chunk c{};
    c.set_order(0);
    c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;

    e.disk.reset_stats();
    e.disk.reject_queue_call(1);
    swap_bio b{};
    b.c = &c; b.host = &e.host.host; b.dir = swap_bio_dir::out;
    b.order = 0; b.page_state = page_state_t::user_anonymous;
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc = e.st->swapout_async(&b);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc == -EIO, "asf: submit reject -> -EIO");
    check_u64(heap1, heap0, "asf: async submit failure zero alloc");
    check(c.state() == ummu::chunk_state::resident &&
              c.real_address == pa &&
              !c.has_flag(ummu::chunk_flags::kOnDma) && c.pin_count == 0,
          "asf: chunk unchanged after async submit failure");
    check(e.st->free_slots() == 15 && e.st->swapped_chunks() == 0,
          "asf: slot rolled back and no counters");
    check(b.phase == swap_bio_phase::failed && b.status == -EIO,
          "asf: async failure phase/status");
    check(e.disk.issued_count() == 0, "asf: rejected piece not issued");

    /* 重试成功（清理状态）。 */
    e.disk.reset_stats();
    swap_bio b2{};
    b2.c = &c; b2.host = &e.host.host; b2.dir = swap_bio_dir::out;
    b2.order = 0; b2.page_state = page_state_t::user_anonymous;
    check(e.st->swapout_async(&b2) == 0 && e.st->swapout_wait(&b2) == 0,
          "asf: retry swapout succeeds");
    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 0; bi.page_state = page_state_t::user_anonymous;
    check(e.st->swapin_async(&bi) == 0 && e.st->swapin_wait(&bi) == 0,
          "asf: cleanup swapin succeeds");
    free_chunk_frame(c);
    cleanup_env(e);

    /* 多 bio 部分提交失败：order3 8 页 → 4 个 8K 段；第 2 个队列调用 reject。 */
    env_t e2;
    init_env(e2, 2048, 512, 8192, 4096);
    Ktemplats::list_doubly<swap_interval_t> l;
    check(interval_list_single(e2, l, 0, 16), "asf: multi list");
    check(new_storage(e2) == 0, "asf: multi storage");
    check(e2.st->swapon(l, 8) == 0, "asf: multi swapon");
    phyaddr_t p3 = 0;
    check(alloc_frame(8 * kPage, page_state_t::user_anonymous, &p3),
          "asf: order3 frame");
    for (uint64_t p = 0; p < 8; ++p)
        fill_pattern(p3 + p * kPage, kPage,
                     static_cast<uint8_t>(0x10 + p));
    chunk c3{};
    c3.set_order(3);
    c3.set_state(ummu::chunk_state::resident);
    c3.real_address = p3;
    swap_bio b3{};
    b3.c = &c3; b3.host = &e2.host.host; b3.dir = swap_bio_dir::out;
    b3.order = 3; b3.page_state = page_state_t::user_anonymous;
    e2.disk.reset_stats();
    e2.disk.reject_queue_call(2);
    const uint64_t heap2 = g_heap_allocs.load(std::memory_order_relaxed);
    check(e2.st->swapout_async(&b3) == -EIO,
          "asf: multi-bio partial submit failure -EIO");
    const uint64_t heap3 = g_heap_allocs.load(std::memory_order_relaxed);
    check_u64(heap3, heap2, "asf: multi-bio failure zero alloc");
    check(c3.state() == ummu::chunk_state::resident &&
              c3.real_address == p3 &&
              !c3.has_flag(ummu::chunk_flags::kOnDma) && c3.pin_count == 0,
          "asf: multi-bio failure chunk unchanged");
    check(e2.st->free_slots() == 15 && e2.st->swapped_chunks() == 0,
          "asf: multi-bio failure slot/counters rolled back");
    check(e2.disk.issued_count() == 1 && e2.disk.settled_count() == 1,
          "asf: first bio submitted then drained; second rejected");
    check(e2.disk.unissued_piece_count() == 0,
          "asf: no in-flight piece left after drain");
    check(g_host_fpa_frames_outstanding == 1,
          "asf: original order3 frame retained");

    /* 重试成功 + 顺序写数据校验 + swapin 读回。 */
    e2.disk.reset_stats();
    swap_bio b3r{};
    b3r.c = &c3; b3r.host = &e2.host.host; b3r.dir = swap_bio_dir::out;
    b3r.order = 3; b3r.page_state = page_state_t::user_anonymous;
    check(e2.st->swapout_async(&b3r) == 0, "asf: order3 retry async");
    check(b3r.bio_count == 4, "asf: order3 split into 4 x 8K bios");
    check(e2.st->swapout_wait(&b3r) == 0, "asf: order3 retry wait");
    check(c3.state() == ummu::chunk_state::swapped &&
              e2.st->free_slots() == 7 && e2.st->swapped_chunks() == 1,
          "asf: order3 swapped, 8 slots reserved");
    /* base_slot 8? model M=4 (16 slots), usable [1,16), order3 aligned8 ->
     * only block 8..15 fits -> base_slot=8. Each page written at lba
     * (8+p)*8. */
    for (uint64_t p = 0; p < 8; ++p) {
        check(verify_backing((b3r.base_slot + p) * 8ull, kPage,
                             static_cast<uint8_t>(0x10 + p)),
              "asf: order3 page written at mapped LBA");
    }
    swap_bio bi3{};
    bi3.c = &c3; bi3.host = &e2.host.host; bi3.dir = swap_bio_dir::in;
    bi3.order = 3; bi3.page_state = page_state_t::user_anonymous;
    check(e2.st->swapin_async(&bi3) == 0 && e2.st->swapin_wait(&bi3) == 0,
          "asf: order3 swapin ok");
    bool all_ok = true;
    for (uint64_t p = 0; p < 8; ++p) {
        if (!verify_pattern(bi3.paddr + p * kPage, kPage,
                            static_cast<uint8_t>(0x10 + p)))
            all_ok = false;
    }
    check(all_ok, "asf: order3 all 8 pages roundtrip");
    check(e2.st->free_slots() == 15 && e2.st->swapped_chunks() == 0 &&
              e2.st->swap_in_pages() == 8,
          "asf: order3 swapin counters");

    free_chunk_frame(c3);
    cleanup_env(e2);
    check(global_table_empty(), "asf: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "asf: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "asf: no bad frees");
}

void test_pool_exhaustion_ebusy_vs_enomem()
{
    env_t e;
    /* pool = 1 slot；order0 请求占 1 槽。 */
    check(setup_basic(e, 1, 16), "pool: setup pool=1");
    phyaddr_t pa = 0, pb = 0;
    check(alloc_frame(kPage, page_state_t::user_anonymous, &pa) &&
              alloc_frame(kPage, page_state_t::user_anonymous, &pb),
          "pool: two frames");
    fill_pattern(pa, kPage, 0xA1);
    fill_pattern(pb, kPage, 0xB2);
    chunk ca{}, cb{};
    ca.set_order(0); ca.set_state(ummu::chunk_state::resident); ca.real_address = pa;
    cb.set_order(0); cb.set_state(ummu::chunk_state::resident); cb.real_address = pb;

    e.disk.reset_stats();
    e.disk.close_gate();
    swap_bio ba{};
    ba.c = &ca; ba.host = &e.host.host; ba.dir = swap_bio_dir::out;
    ba.order = 0; ba.page_state = page_state_t::user_anonymous;
    check(e.st->swapout_async(&ba) == 0, "pool: first request acquires slot");
    check(e.st->free_slots() == 14, "pool: first slot reserved");

    swap_bio bb{};
    bb.c = &cb; bb.host = &e.host.host; bb.dir = swap_bio_dir::out;
    bb.order = 0; bb.page_state = page_state_t::user_anonymous;
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int brc = e.st->swapout_async(&bb);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(brc == -EBUSY, "pool: exhausted contiguous slots -> -EBUSY");
    check_u64(heap1, heap0, "pool: EBUSY fail-fast zero alloc");
    check(cb.state() == ummu::chunk_state::resident &&
              cb.real_address == pb &&
              !cb.has_flag(ummu::chunk_flags::kOnDma) && cb.pin_count == 0,
          "pool: second chunk untouched");
    check(e.st->free_slots() == 14, "pool: second slot reservation rolled back");
    check(e.disk.issued_count() == 1,
          "pool: second request issued no I/O");
    check(bb.phase == swap_bio_phase::failed && bb.status == -EBUSY,
          "pool: second request failed phase/status");
    check(!e.disk.gate_is_open(), "pool: gate still closed");

    e.disk.open_gate();
    check(e.st->swapout_wait(&ba) == 0, "pool: first wait drains and frees slot");
    check(ca.state() == ummu::chunk_state::swapped &&
              e.st->swapped_chunks() == 1 && e.st->free_slots() == 14,
          "pool: first committed");
    /* 第二个请求重试应能拿槽（在途完成归还后）。 */
    e.disk.reset_stats();
    swap_bio bb2{};
    bb2.c = &cb; bb2.host = &e.host.host; bb2.dir = swap_bio_dir::out;
    bb2.order = 0; bb2.page_state = page_state_t::user_anonymous;
    check(e.st->swapout_async(&bb2) == 0, "pool: retry after drain succeeds");
    check(e.st->swapout_wait(&bb2) == 0, "pool: retry wait");
    check(cb.state() == ummu::chunk_state::swapped &&
              e.st->swapped_chunks() == 2 && e.st->free_slots() == 13,
          "pool: both swapped");

    /* 请求超池容量（order3 → 4 bios > pool_size=1）→ -ENOMEM（重试无意义）。 */
    env_t e2;
    check(setup_basic(e2, 1, 16), "pool: setup capacity env");
    phyaddr_t p3 = 0;
    check(alloc_frame(8 * kPage, page_state_t::user_anonymous, &p3),
          "pool: order3 frame");
    fill_pattern(p3, 8 * kPage, 0xC3);
    chunk c3{};
    c3.set_order(3); c3.set_state(ummu::chunk_state::resident);
    c3.real_address = p3;
    swap_bio b3{};
    b3.c = &c3; b3.host = &e2.host.host; b3.dir = swap_bio_dir::out;
    b3.order = 3; b3.page_state = page_state_t::user_anonymous;
    e2.disk.reset_stats();
    const uint64_t heap2 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc3 = e2.st->swapout_async(&b3);
    const uint64_t heap3 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc3 == -ENOMEM, "pool: request > pool capacity -> -ENOMEM");
    check_u64(heap3, heap2, "pool: ENOMEM zero alloc");
    check(c3.state() == ummu::chunk_state::resident &&
              c3.real_address == p3 &&
              !c3.has_flag(ummu::chunk_flags::kOnDma) && c3.pin_count == 0,
          "pool: over-capacity chunk untouched");
    check(e2.st->free_slots() == 15 && e2.st->swapped_chunks() == 0,
          "pool: over-capacity slot rolled back");
    check(e2.disk.issued_count() == 0, "pool: over-capacity no I/O");
    check(b3.phase == swap_bio_phase::failed && b3.status == -ENOMEM,
          "pool: over-capacity failed phase/status");

    /* 清理 e：换入两个 chunk 后 free。 */
    swap_bio ia{}, ib2{};
    ia.c = &ca; ia.host = &e.host.host; ia.dir = swap_bio_dir::in;
    ia.order = 0; ia.page_state = page_state_t::user_anonymous;
    ib2.c = &cb; ib2.host = &e.host.host; ib2.dir = swap_bio_dir::in;
    ib2.order = 0; ib2.page_state = page_state_t::user_anonymous;
    check(e.st->swapin_async(&ia) == 0 && e.st->swapin_wait(&ia) == 0,
          "pool: swapin A");
    check(e.st->swapin_async(&ib2) == 0 && e.st->swapin_wait(&ib2) == 0,
          "pool: swapin B");
    free_chunk_frame(ca);
    free_chunk_frame(cb);
    cleanup_env(e);
    free_chunk_frame(c3);
    cleanup_env(e2);
    check(global_table_empty(), "pool: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "pool: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "pool: no bad frees");
}

void test_swapin_failure_retry_and_invalid()
{
    env_t e;
    check(setup_basic(e, 8, 16), "sif: setup");
    const uint64_t chunk_bytes = 2 * kPage; /* order1 */
    phyaddr_t pa = 0;
    check(alloc_frame(chunk_bytes, page_state_t::user_anonymous, &pa),
          "sif: chunk frame");
    fill_pattern(pa, kPage, 0x71);
    fill_pattern(pa + kPage, kPage, 0x92);
    chunk c{};
    c.set_order(1);
    c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;

    /* 先换出成功。 */
    swap_bio bo{};
    bo.c = &c; bo.host = &e.host.host; bo.dir = swap_bio_dir::out;
    bo.order = 1; bo.page_state = page_state_t::user_anonymous;
    check(e.st->swapout_async(&bo) == 0 && e.st->swapout_wait(&bo) == 0,
          "sif: initial swapout order1");
    check(c.state() == ummu::chunk_state::swapped &&
              e.st->swapped_chunks() == 1 && e.st->free_slots() == 13,
          "sif: chunk swapped, 2 slots occupied");
    const uint64_t slot_enc = c.real_address;

    /* 非法输入：order 不符、非 SWAPPED 等 → 不改变状态。 */
    swap_bio bad{};
    bad.c = &c; bad.host = &e.host.host; bad.dir = swap_bio_dir::in;
    bad.order = 0; bad.page_state = page_state_t::user_anonymous;
    check(e.st->swapin_async(&bad) == -EINVAL,
          "sif: order mismatch -EINVAL");
    check(c.state() == ummu::chunk_state::swapped &&
              !c.has_flag(ummu::chunk_flags::kOnDma),
          "sif: rejected async leaves chunk unchanged");
    swap_bio bad_wrong_dir{};
    bad_wrong_dir.c = &c; bad_wrong_dir.host = &e.host.host;
    bad_wrong_dir.dir = swap_bio_dir::out; bad_wrong_dir.order = 1;
    check(e.st->swapin_async(&bad_wrong_dir) == -EINVAL,
          "sif: wrong direction -EINVAL");

    /* FPA 帧分配失败（-ENOMEM）→ 清 latch、槽保留、SWAPPED 不变。 */
    e.disk.reset_stats();
    g_host_fpa_fail_at = static_cast<int>(g_host_fpa_alloc_calls + 1);
    g_host_fpa_fail_rc = -ENOMEM;
    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 1; bi.page_state = page_state_t::user_anonymous;
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    check(e.st->swapin_async(&bi) == -ENOMEM,
          "sif: FPA -ENOMEM propagates");
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check_u64(heap1, heap0, "sif: FPA failure zero alloc");
    check(c.state() == ummu::chunk_state::swapped &&
              c.real_address == slot_enc &&
              !c.has_flag(ummu::chunk_flags::kOnDma) && c.pin_count == 0,
          "sif: FPA failure leaves chunk SWAPPED/unlatched");
    check(e.st->swapped_chunks() == 1 && e.st->swap_in_pages() == 0 &&
              e.st->free_slots() == 13,
          "sif: FPA failure counters/slot unchanged");
    check(bi.phase == swap_bio_phase::failed && bi.status == -ENOMEM,
          "sif: FPA failure phase/status");
    check(e.disk.issued_count() == 0, "sif: FPA failure issued no I/O");

    /* FPA -EBUSY 透传。 */
    g_host_fpa_fail_at = static_cast<int>(g_host_fpa_alloc_calls + 1);
    g_host_fpa_fail_rc = -EBUSY;
    swap_bio bi_busy{};
    bi_busy.c = &c; bi_busy.host = &e.host.host; bi_busy.dir = swap_bio_dir::in;
    bi_busy.order = 1; bi_busy.page_state = page_state_t::user_anonymous;
    check(e.st->swapin_async(&bi_busy) == -EBUSY,
          "sif: FPA -EBUSY propagates");
    check(c.state() == ummu::chunk_state::swapped &&
              !c.has_flag(ummu::chunk_flags::kOnDma),
          "sif: FPA EBUSY rollback state");

    /* 清除注入，重试成功（gate 卡住验证 deferred commit + 零分配）。 */
    g_host_fpa_fail_at = 0;
    g_host_fpa_fail_rc = -ENOMEM;
    e.disk.reset_stats();
    e.disk.close_gate();
    swap_bio bir{};
    bir.c = &c; bir.host = &e.host.host; bir.dir = swap_bio_dir::in;
    bir.order = 1; bir.page_state = page_state_t::user_file;
    const uint64_t heap2 = g_heap_allocs.load(std::memory_order_relaxed);
    check(e.st->swapin_async(&bir) == 0, "sif: retry swapin async");
    const uint64_t heap3 = g_heap_allocs.load(std::memory_order_relaxed);
    check_u64(heap3, heap2, "sif: retry async zero alloc");
    check(g_host_fpa_last_page_state == page_state_t::user_file &&
              g_host_fpa_last_alloc_size == chunk_bytes &&
              g_host_fpa_last_exact_alloc == 1,
          "sif: retry uses caller page_state/order/exact");
    check(c.state() == ummu::chunk_state::swapped &&
              c.real_address == slot_enc,
          "sif: retry deferred commit before wait");
    e.disk.open_gate();
    const uint64_t heap4 = g_heap_allocs.load(std::memory_order_relaxed);
    check(e.st->swapin_wait(&bir) == 0, "sif: retry swapin wait");
    const uint64_t heap5 = g_heap_allocs.load(std::memory_order_relaxed);
    check_u64(heap5, heap4, "sif: retry wait zero alloc");
    check(c.state() == ummu::chunk_state::resident &&
              c.real_address == bir.paddr,
          "sif: retry committed RESIDENT");
    check(verify_pattern(bir.paddr, kPage, 0x71) &&
              verify_pattern(bir.paddr + kPage, kPage, 0x92),
          "sif: retry data intact");
    check(e.st->swapped_chunks() == 0 && e.st->swap_in_pages() == 2 &&
              e.st->free_slots() == 15,
          "sif: swapin success counters/slot");

    cleanup_env(e);
    free_chunk_frame(c);
    check(global_table_empty(), "sif: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "sif: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "sif: no bad frees");
}

/* 2026-12-22 设计方细化：碎片化多 interval swap 夹具（故意切碎/乱序大
 * bdev 区域）覆盖多 interval 自动拆 bio、逻辑槽映射、跨段 order3 换出/换入
 * 与槽归还。 */
void test_fragmented_multi_interval_fixture()
{
    env_t e;
    init_env(e, 2048, 512, 8192, 4096);
    Ktemplats::list_doubly<swap_interval_t> l;
    check(swap_frag_fixture::build_intervals(e.dev, l),
          "frag: build scrambled intervals");
    check(l.size() == swap_frag_fixture::kSpecCount,
          "frag: all fixture intervals enqueued");
    check(new_storage(e) == 0, "frag: alloc storage");
    check(e.st->swapon(l, 32) == 0, "frag: swapon fragmented intervals");
    check_u64(e.st->total_slots(), swap_frag_fixture::kTotalPages,
              "frag: logical slots = fixture total pages");
    check_u64(e.st->free_slots(), swap_frag_fixture::kTotalPages - 1,
              "frag: slot0 header reserved");
    check(e.disk.window_count() == swap_frag_fixture::kSpecCount,
          "frag: one window claim per interval (not merged)");

    /* order3 8 页 chunk：跨多个碎片 interval，且 max_hw=8K → 4 硬件分段。 */
    const uint64_t bytes = 8 * kPage;
    phyaddr_t pa = 0;
    check(alloc_frame(bytes, page_state_t::user_anonymous, &pa),
          "frag: alloc order3 frame");
    for (uint64_t p = 0; p < 8; ++p)
        fill_pattern(pa + p * kPage, kPage, static_cast<uint8_t>(0x30 + p));
    chunk c{};
    c.set_order(3);
    c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;
    swap_bio b{};
    b.c = &c; b.host = &e.host.host; b.dir = swap_bio_dir::out;
    b.order = 3; b.page_state = page_state_t::user_anonymous;
    e.disk.reset_stats();
    check(e.st->swapout_async(&b) == 0, "frag: order3 swapout_async");
    check(b.bio_count >= 4, "frag: order3 split across intervals/max_hw");
    check(e.st->swapout_wait(&b) == 0, "frag: order3 swapout_wait");
    check(c.state() == ummu::chunk_state::swapped, "frag: chunk swapped");
    const uint64_t base_slot = swap_decode_base_slot(c.real_address);
    check((base_slot & 7ull) == 0 && base_slot >= 1,
          "frag: order3 base slot aligned");
    bool all_pages = true;
    for (uint64_t p = 0; p < 8; ++p) {
        uint64_t disk_page = 0;
        if (!swap_frag_fixture::slot_to_disk_page(base_slot + p, &disk_page))
            all_pages = false;
        const uint64_t byte_off = disk_page * kPage;
        const uint8_t* got = g_disk_backing + byte_off;
        for (uint64_t i = 0; i < kPage; ++i) {
            const uint8_t want = static_cast<uint8_t>(
                (0x30 + p) ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
            if (got[i] != want) all_pages = false;
        }
    }
    check(all_pages, "frag: pages mapped to scattered disk pages");

    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 3; bi.page_state = page_state_t::user_anonymous;
    e.disk.reset_stats();
    check(e.st->swapin_async(&bi) == 0, "frag: order3 swapin_async");
    check(bi.bio_count == b.bio_count, "frag: swapin same bio segments");
    check(e.st->swapin_wait(&bi) == 0, "frag: order3 swapin_wait");
    bool data_ok = true;
    for (uint64_t p = 0; p < 8; ++p) {
        if (!verify_pattern(bi.paddr + p * kPage, kPage,
                            static_cast<uint8_t>(0x30 + p))) {
            data_ok = false;
        }
    }
    check(data_ok, "frag: order3 roundtrip across fragmented intervals");
    check(e.st->swapped_chunks() == 0, "frag: swapped_chunks restored");
    check_u64(e.st->free_slots(), swap_frag_fixture::kTotalPages - 1,
              "frag: 8 slots returned to fragmented allocator");

    free_chunk_frame(c);
    cleanup_env(e);
    check(global_table_empty(), "frag: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "frag: FPA balanced");
}

void test_swapoff_busy_and_area_reuse()
{
    env_t e;
    check(setup_basic(e, 8, 8), "off: setup");
    check(e.st->area_id() == 0 && global_swap_storages[0] == e.st,
          "off: area 0 active");

    phyaddr_t pa = 0;
    check(alloc_frame(kPage, page_state_t::user_anonymous, &pa), "off: frame");
    fill_pattern(pa, kPage, 0x19);
    chunk c{};
    c.set_order(0); c.set_state(ummu::chunk_state::resident);
    c.real_address = pa;

    /* in-flight async 时 swapoff 被拒（inflight_count != 0）。 */
    e.disk.reset_stats();
    e.disk.close_gate();
    swap_bio b{};
    b.c = &c; b.host = &e.host.host; b.dir = swap_bio_dir::out;
    b.order = 0; b.page_state = page_state_t::user_anonymous;
    check(e.st->swapout_async(&b) == 0, "off: in-flight async");
    check(e.st->swapoff() == -EBUSY, "off: swapoff rejected while in-flight");
    check(e.st->is_active() && global_swap_storages[0] == e.st &&
              e.disk.window_count() == 1,
          "off: rejected swapoff leaves active/window/global");
    check(c.state() == ummu::chunk_state::resident &&
              c.has_flag(ummu::chunk_flags::kOnDma),
          "off: rejected swapoff does not disturb latch");
    e.disk.open_gate();
    check(e.st->swapout_wait(&b) == 0, "off: in-flight finishes");
    check(c.state() == ummu::chunk_state::swapped,
          "off: chunk swapped");

    /* 有 SWAPPED chunk 时（阶段 3 不落全量换入扫描）swapoff → -EBUSY 零变化。 */
    const uint64_t slot_enc = c.real_address;
    const uint64_t free_before = e.st->free_slots();
    check(e.st->swapoff() == -EBUSY, "off: swapoff with swapped chunks -EBUSY");
    check(e.st->is_active() && e.st->swapped_chunks() == 1 &&
              e.st->free_slots() == free_before &&
              c.state() == ummu::chunk_state::swapped &&
              c.real_address == slot_enc,
          "off: busy swapoff leaves chunk/slot/counters unchanged");
    check(global_swap_storages[0] == e.st && e.disk.window_count() == 1,
          "off: busy swapoff keeps global/window");

    /* 换入后空 storage 才能注销。 */
    swap_bio bi{};
    bi.c = &c; bi.host = &e.host.host; bi.dir = swap_bio_dir::in;
    bi.order = 0; bi.page_state = page_state_t::user_anonymous;
    check(e.st->swapin_async(&bi) == 0 && e.st->swapin_wait(&bi) == 0,
          "off: swapin back resident");
    check(e.st->swapoff() == 0, "off: empty swapoff after swapin success");
    check(!e.st->is_active() && global_swap_storages[0] == nullptr &&
              e.disk.window_count() == 0,
          "off: unregistered cleanly");
    check(e.st->swapoff() == -EINVAL, "off: repeat swapoff -EINVAL");
    cleanup_env(e);
    free_chunk_frame(c);

    /* 复用 area 0 与同一窗口重新 swapon（8B 头已存在且有效）。 */
    check(new_storage(e) == 0, "off: new storage reuse");
    Ktemplats::list_doubly<swap_interval_t> l2;
    check(interval_list_single(e, l2, 0, 8), "off: reuse list");
    check(e.st->swapon(l2, 8) == 0, "off: re-swapon same window succeeds");
    check(e.st->area_id() == 0 && global_swap_storages[0] == e.st &&
              e.disk.window_count() == 1,
          "off: area 0 reused and registered");
    check(ummu::swap_detail::header_valid(g_disk_backing),
          "off: header revalidated");
    check(e.st->swapoff() == 0, "off: reuse swapoff");
    cleanup_env(e);
    check(global_table_empty(), "off: global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "off: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "off: no bad frees");
}

} // namespace

int main()
{
    g_heap_allocs.store(0, std::memory_order_relaxed);
    g_host_fpa_fail_at = 0;
    g_host_fpa_fail_rc = -ENOMEM;

    test_swapon_lifecycle_header_and_window();
    test_swapout_swapin_success_two_phase();
    test_multi_interval_and_order_split();
    test_swapout_wait_failure_and_retry();
    test_async_submit_failure_and_multibio_success();
    test_pool_exhaustion_ebusy_vs_enomem();
    test_swapin_failure_retry_and_invalid();
    test_fragmented_multi_interval_fixture();
    test_swapoff_busy_and_area_reuse();

    std::printf("##SWAP_ENGINE_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
