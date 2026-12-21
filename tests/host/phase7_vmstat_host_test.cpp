// phase7_vmstat_host_test.cpp — 0.2.3 阶段 7 R5：统一计数器定义/更新点与对账
//
// 覆盖：
//   · chunk_dma_begin/end：RESIDENT 出站 DMA 计 Writeback；SWAPPED 换入读不计；
//   · chunk_account：kDirty/Dirty、Cached（仅 INODE/BLOCK）、swapout/swapin 提交
//     扣/加 Cached、删除回扣；
//   · vm_stat 快照：页/字节换算、MemFree/MemTotal 来自 FPA 原子计数、
//     SwapCached 恒 0；
//   · 碎片化多 interval swap fixture：swapon/SwapTotal/SwapFree 精确对账，
//     swapout 更新 pswpout/kswapd_steal/SwapFree，swapin 更新 pswpin/SwapFree；
//   · swap_global_reconcile：BCB 位图/free_slots/inflight/pool + vm_stat 对账。
#include <cstdio>
#include <cstring>

#include "memory/vm_stat.h"
#include "ummu/chunk_account.h"
#include "ummu/swap.hpp"
#include "ummu/ummu.h"
#include "block_device.hpp"
#include "swap_fake_disk.h"
#include "swap_fragmented_fixture.h"

extern uint64_t g_host_fpa_free_pages;
extern uint64_t g_host_fpa_total_pages;
extern void host_fake_as_reset();

namespace {

constexpr uint64_t kPage = 4096;
alignas(4096) uint8_t g_disk_backing[1u << 20];

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE7_VMSTAT_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE7_VMSTAT_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

struct fake_host_storage {
    content_host_t host;
    content_tree tree;
};

void test_chunk_accounting()
{
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    vm_stat_snapshot s{};

    vm_stat_snapshot_read(&s);
    check_u64(s.mem_total_pages, 4096, "snapshot mem total pages");
    check_u64(s.mem_free_pages, 2048, "snapshot mem free pages");
    check_u64(s.mem_free_bytes, 2048ull * 4096ull, "snapshot mem free bytes");
    check_u64(s.swap_cached_pages, 0, "SwapCached always 0");

    fake_host_storage fh{};
    fh.host.klass = CONTENT_INODE;

    chunk c{};
    c.set_order(1);                     /* 2 pages */
    c.set_state(ummu::chunk_state::resident);
    c.real_address = 0x1000;
    ummu::chunk_account::note_inserted(fh.host.klass, &c);
    vm_stat_snapshot_read(&s);
    check_u64(s.cached_pages, 2, "INODE resident insert adds Cached (order1)");
    check_u64(s.dirty_pages, 0, "clean insert Dirty 0");

    ummu::chunk_account::mark_dirty(&c);
    vm_stat_snapshot_read(&s);
    check_u64(s.dirty_pages, 2, "mark_dirty adds Dirty pages");
    ummu::chunk_account::set_dirty(&c, false);
    vm_stat_snapshot_read(&s);
    check_u64(s.dirty_pages, 0, "clear dirty subtracts Dirty pages");

    uint32_t gen = 0;
    check(chunk_dma_begin(&c, ummu::chunk_state::resident, &gen),
          "dma begin resident");
    vm_stat_snapshot_read(&s);
    check_u64(s.writeback_pages, 2, "resident on_dma counts Writeback");
    check(chunk_dma_end(&c, gen), "dma end resident");
    vm_stat_snapshot_read(&s);
    check_u64(s.writeback_pages, 0, "resident dma end subtracts Writeback");

    /* SWAPPED 换入读的 kOnDma 不计 Writeback。 */
    chunk cs{};
    cs.set_order(0);
    cs.set_state(ummu::chunk_state::swapped);
    cs.real_address = swap_encode_slot(0, 3);
    uint32_t sgen = 0;
    check(chunk_dma_begin(&cs, ummu::chunk_state::swapped, &sgen),
          "dma begin swapped");
    vm_stat_snapshot_read(&s);
    check_u64(s.writeback_pages, 0, "swapped swapin on_dma not Writeback");
    check(chunk_dma_end(&cs, sgen), "dma end swapped");

    /* swapout 提交：清残留 Dirty 并扣 Cached。 */
    ummu::chunk_account::mark_dirty(&c);
    ummu::chunk_account::before_swapout_commit(fh.host.klass, &c);
    c.set_state(ummu::chunk_state::swapped);
    vm_stat_snapshot_read(&s);
    check_u64(s.cached_pages, 0, "swapout commit subtracts Cached");
    check_u64(s.dirty_pages, 0, "swapout commit clears residual Dirty");
    /* swapin 提交：加 Cached。 */
    c.set_state(ummu::chunk_state::resident);
    c.real_address = 0x2000;
    ummu::chunk_account::after_swapin_commit(fh.host.klass, &c);
    vm_stat_snapshot_read(&s);
    check_u64(s.cached_pages, 2, "swapin commit adds Cached");
    ummu::chunk_account::note_removed(fh.host.klass, c);
    vm_stat_snapshot_read(&s);
    check_u64(s.cached_pages, 0, "removed resident subtracts Cached");

    /* ANON：不计 Cached，但 Dirty 仍按 RESIDENT&&kDirty 计。 */
    chunk ca{};
    ca.set_order(0);
    ca.set_state(ummu::chunk_state::resident);
    ca.real_address = 0x3000;
    ummu::chunk_account::note_inserted(CONTENT_ANON, &ca);
    ummu::chunk_account::mark_dirty(&ca);
    vm_stat_snapshot_read(&s);
    check_u64(s.cached_pages, 0, "ANON resident not counted in Cached");
    check_u64(s.dirty_pages, 1, "ANON resident dirty counts Dirty");
    ummu::chunk_account::note_removed(CONTENT_ANON, ca);
    vm_stat_snapshot_read(&s);
    check_u64(s.dirty_pages, 0, "ANON remove subtracts Dirty");
}

struct swap_env {
    kblk_test::gated_fake_disk disk;
    kblk::block_device dev;
    swap_storage_t* st = nullptr;
    bool ok = false;
};

bool swap_env_init(swap_env& e)
{
    std::memset(g_disk_backing, 0, sizeof(g_disk_backing));
    e.disk.cap = 2048;
    e.disk.lim = kblk::limits{};
    e.disk.lim.logical_block_size = 512;
    e.disk.lim.max_hw_bytes = 8192;
    e.disk.lim.dma_alignment = 4096;
    e.disk.lim.max_inflight = 16;
    e.disk.backing = g_disk_backing;
    e.disk.backing_bytes = sizeof(g_disk_backing);
    e.disk.open_gate();
    e.disk.reset_stats();
    if (e.disk.open_window(e.dev, 0, 2048, "swapfrag") != kblk::status::ok)
        return false;
    Ktemplats::list_doubly<swap_interval_t> l;
    if (!swap_frag_fixture::build_intervals(e.dev, l)) return false;
    e.st = new swap_storage_t();
    if (e.st == nullptr) return false;
    e.ok = (e.st->swapon(l, 32) == 0);
    return e.ok;
}

void swap_env_cleanup(swap_env& e)
{
    if (e.st != nullptr) {
        if (e.st->is_active()) (void)e.st->swapoff();
        delete e.st;
        e.st = nullptr;
    }
    e.ok = false;
}

void test_swap_counters_and_reconcile()
{
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    swap_env se;
    check(swap_env_init(se), "fragmented swap env init");
    if (!se.ok) return;

    vm_stat_snapshot s{};
    vm_stat_snapshot_read(&s);
    check_u64(s.swap_total_pages, swap_frag_fixture::total_pages() - 1,
              "swapon SwapTotal = usable slots (no slot0)");
    check_u64(s.swap_free_pages, swap_frag_fixture::total_pages() - 1,
              "swapon SwapFree = initial free_slots");
    check_u64(s.swap_total_bytes, s.swap_total_pages * 4096ull,
              "SwapTotal bytes = pages*4096");

    swap_reconcile_result rr{};
    check(swap_global_reconcile(&rr) == 0 && rr.ok,
          "reconcile ok after swapon");
    check_u64(rr.bcb_free_slots_sum, swap_frag_fixture::total_pages() - 1,
              "reconcile bcb free_slots matches");
    check(rr.active_storages == 1 && rr.bcb_valid && rr.slots_ok &&
              rr.counters_ok,
          "reconcile fields after swapon");

    content_host_t* h = nullptr;
    check(ummu_host_zero_create(2 * kPage, &h) == 0 && h != nullptr,
          "pure host create");
    if (h == nullptr) { swap_env_cleanup(se); return; }

    chunk* cs[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        check(h->ops->chunk_load_or_found(h, i * kPage, &cs[i]) == 0 &&
                  cs[i] != nullptr,
              "pure page load");
        ummu_chunk_put(h, cs[i], 0);
        spinlock_interrupt_about_guard g(h->lock);
        chunk* live = content_host_tree(h)->pages.find(i * kPage);
        if (live != nullptr) chunk_clear_accessed(live);
    }

    content_mem_wiring_result wr{};
    check(h->ops->mem_wiring(h, 2, &wr) == 0 && wr.reclaimed_pages == 2,
          "mem_wiring swapout 2 pages");
    vm_stat_snapshot_read(&s);
    check_u64(s.pswpout_pages, 2, "pswpout += 2 pages on swapout commit");
    check_u64(s.kswapd_steal_pages, 2, "kswapd_steal += 2 on mem_wiring");
    check_u64(s.swap_free_pages, swap_frag_fixture::total_pages() - 3,
              "SwapFree -= 2 slots on swapout");
    check_u64(s.swap_cached_pages, 0, "SwapCached stays 0 (swap-in frees slot)");
    check_u64(s.cached_pages, 0, "pure/anon swapout no Cached");
    check_u64(se.st->swap_out_pages(), 2, "storage swap_out_pages 2");
    check(swap_global_reconcile(&rr) == 0 && rr.ok,
          "reconcile ok after swapout");
    check_u64(rr.vm_pswpout_pages, 2, "reconcile sees pswpout");

    /* 被动换入两页：pswpin/SwapFree 更新，kswapd_steal 不增。 */
    for (uint32_t i = 0; i < 2; ++i) {
        chunk* in = nullptr;
        check(h->ops->chunk_load_or_found(h, i * kPage, &in) == 0 &&
                  in != nullptr && in->state() == ummu::chunk_state::resident,
              "passive swapin");
        if (in != nullptr) ummu_chunk_put(h, in, 0);
    }
    vm_stat_snapshot_read(&s);
    check_u64(s.pswpin_pages, 2, "pswpin += 2 pages on swapin commit");
    check_u64(s.kswapd_steal_pages, 2, "swapin does not change kswapd_steal");
    check_u64(s.swap_free_pages, swap_frag_fixture::total_pages() - 1,
              "SwapFree restored on swapin");
    check_u64(se.st->swap_in_pages(), 2, "storage swap_in_pages 2");
    check(swap_global_reconcile(&rr) == 0 && rr.ok,
          "reconcile ok after swapin");

    ummu_host_put(h);
    swap_env_cleanup(se);
    /* swapoff 空 storage 后 SwapTotal/SwapFree 归零。 */
    vm_stat_snapshot_read(&s);
    check_u64(s.swap_total_pages, 0, "swapoff subtracts SwapTotal");
    check_u64(s.swap_free_pages, 0, "swapoff subtracts SwapFree");
}

} // namespace

int main()
{
    ummu_init();
    test_chunk_accounting();
    test_swap_counters_and_reconcile();
    std::printf("##PHASE7_VMSTAT_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
