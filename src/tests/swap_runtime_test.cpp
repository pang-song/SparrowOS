/* ────────────────────────────────────────────────────────────────────────
 * tests/swap_runtime_test.cpp — 0.2.3 阶段5 运行期 kshell 验收命令 `swaptest`
 *
 * 运行期只验真耦合（宿主测试已覆盖纯逻辑/失败注入）：
 *   · 单岛（pure_mem）未映射页 + 映射页（真实 AddressSpace/rmap/PTE/TLB）
 *     换出→被动换入校验和一致；unmap-first 后 PTE 确实不在，重 fault 重装；
 *   · 默认使用「碎片化多 interval swap 夹具」（故意切碎打乱的 RAM gendisk
 *     区间）建立临时 storage，覆盖多 interval 跨段 I/O；若已有 swapon 的
 *     active storage 则复用该 storage（避免抢占 area 0 的选择顺序）；
 *   · bdev（同一 RAM gendisk 另一窗口）clean drop / dirty sync+drop：
 *     再读从 RAM 背衬重读一致，dirty 写入确实落回背衬。
 *
 * 所有资源（FPA 页、AddressSpace、interval/binding、host/chunk、swap storage、
 * bdev entry、临时 gendisk）在正常/失败路径成对回收。命令线程态 IF=1（kshell
 * 会话线程），不持任何自旋锁调用 ummu/swap/FPA/kblk。
 * ──────────────────────────────────────────────────────────────────────── */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "log/printk.h"

#include <cerrno>
#include <cstdint>

#include "block_device.hpp"
#include "fs/bdev/bdev.h"
#include "memory/AddresSpace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/vm_pressure.h"
#include "memory/vm_stat.h"
#include "memory/main_phyaddr_access_window.h"
#include "ummu/ensure.h"
#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "ummu/kswapd.h"
#include "arch/x86_64/core_hardwares/serial_port.h"
#include "arch/x86_64/mem_init.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/scheduler_types.h"
#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_pages.h"
#include "vfs/vfs.h"
#include "vfs/open.h"
#include "vfs/inode.h"
#include "vfs/private_file.h"
#include "vfs/kshell_view.h"
#include "shell/kshell_cwd.h"
#include "abi/usercall_abi.h"

namespace {

constexpr uint64_t kPage = 4096;
constexpr uint32_t kRamPages = 128;
constexpr uint64_t kRamLbs = 4096; /* 简单：1 lba = 1 页，单 bio <= 4K */

uint32_t page_checksum(const uint8_t* p)
{
    uint32_t h = 2166136261u;
    for (uint64_t i = 0; i < kPage; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

void fill_runtime_pattern(uint8_t* p, uint8_t seed)
{
    for (uint64_t i = 0; i < kPage; ++i) {
        p[i] = static_cast<uint8_t>(seed ^ (i & 0xFFu) ^
                                    static_cast<uint8_t>((i >> 8) & 0xFFu));
    }
}

void rt_marker(const char* s)
{
    uint64_t n = 0;
    while (s[n] != '\0') ++n;
    polling_puts(s, n);
    polling_puts("\r\n", 2);
}

/* ── 最小 RAM gendisk（仅 swaptest 使用；同步完成、零异步队列）── */
class ram_gendisk : public kblk::gendisk {
public:
    kblk::limits lim{};
    phyaddr_t pages[kRamPages] = {};
    uint32_t next_cid = 0;
    /* 观测计数器（仅测试夹具；swapoff 不得发写/discard/write_zeroes）。 */
    uint32_t read_ops = 0;
    uint32_t write_ops = 0;
    uint32_t discard_ops = 0;
    uint32_t write_zeroes_ops = 0;

    bool setup()
    {
        lim.logical_block_size = static_cast<uint32_t>(kRamLbs);
        lim.dma_alignment = static_cast<uint32_t>(kPage);
        lim.max_hw_bytes = kPage;
        lim.max_inflight = 8;
        for (uint32_t i = 0; i < kRamPages; ++i) {
            phyaddr_t pa = 0;
            if (FreePagesAllocator::alloc(kPage, BUDDY_ALLOC_EXACT,
                                          page_state_t::kernel_pinned,
                                          &pa) < 0 ||
                pa == 0) {
                return false;
            }
            pages[i] = pa;
            __builtin_memset(reinterpret_cast<void*>(
                                 static_cast<uintptr_t>(PHYACC_VA(pa))),
                             0, kPage);
        }
        return true;
    }

    void teardown()
    {
        for (uint32_t i = 0; i < kRamPages; ++i) {
            if (pages[i] != 0) {
                (void)FreePagesAllocator::free(pages[i], kPage, true);
                pages[i] = 0;
            }
        }
    }

    const char* name() const override { return "swaptest_ram"; }
    const kblk::limits& get_limits() const override { return lim; }
    uint64_t capacity_lbas() const override { return kRamPages; }

protected:
    kblk::issue_result try_queue_one(kblk::bio& b, kblk::piece& p) override
    {
        p.cid = ++next_cid;
        p.st = kblk::status::ok;
        p.detail = 0;
        const kblk::op o = b.operation();
        if (o == kblk::op::flush || p.count == 0) return kblk::issue_result::ok;
        if (p.lba >= kRamPages || p.count != 1 ||
            (o != kblk::op::read && o != kblk::op::write &&
             o != kblk::op::write_zeroes && o != kblk::op::discard)) {
            p.st = kblk::status::out_of_range;
            return kblk::issue_result::ok;
        }
        uint8_t* dst = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(pages[p.lba])));
        if (o == kblk::op::read) ++read_ops;
        else if (o == kblk::op::write) ++write_ops;
        else if (o == kblk::op::discard) ++discard_ops;
        else if (o == kblk::op::write_zeroes) ++write_zeroes_ops;
        if (o == kblk::op::write_zeroes || o == kblk::op::discard) {
            __builtin_memset(dst, 0, kPage);
            return kblk::issue_result::ok;
        }
        if (b.buffer().pbase == 0 || b.buffer().size < kPage) {
            p.st = kblk::status::bad_param;
            return kblk::issue_result::ok;
        }
        uint8_t* buf = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(b.buffer().pbase)));
        if (o == kblk::op::read) __builtin_memcpy(buf, dst, kPage);
        else __builtin_memcpy(dst, buf, kPage);
        return kblk::issue_result::ok;
    }

    bool try_reap(kblk::bio&, kblk::piece&) override { return true; }
    void wait_one(kblk::bio&, uint32_t) override {}
};

struct frag_runtime_spec { uint32_t base_page; uint32_t pages; };
/* 故意乱序/大小不一，全部落在 RAM 盘 0..31 页内（共 24 页）。 */
constexpr frag_runtime_spec kFragSpecs[] = {
    {12, 3}, {0, 1}, {20, 4}, {4, 2}, {16, 4}, {8, 3}, {28, 4}, {24, 2},
};
constexpr uint32_t kFragCount = sizeof(kFragSpecs) / sizeof(kFragSpecs[0]);

pgaccess runtime_prot()
{
    pgaccess p{};
    p.is_readable = 1;
    p.is_writeable = 1;
    p.cache_strategy = WB;
    return p;
}

swap_storage_t* find_active_storage()
{
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i) {
        swap_storage_t* st = nullptr;
        {
            spinlock_interrupt_about_guard g(global_swap_storages_lock);
            st = global_swap_storages[i];
        }
        if (st != nullptr && st->is_active()) return st;
    }
    return nullptr;
}

/* 在 RAM gendisk 0..31 页构造碎片化多 interval storage。 */
int make_frag_storage(kblk::gendisk* disk, kblk::block_device* win,
                      swap_storage_t** out)
{
    *out = nullptr;
    const kblk::status wrc = disk->open_window(*win, 0, 32, "swapfrag32");
    if (wrc != kblk::status::ok) return -EIO;
    swap_storage_t* st = new swap_storage_t();
    if (st == nullptr) return -ENOMEM;
    Ktemplats::list_doubly<swap_interval_t> l;
    for (uint32_t i = 0; i < kFragCount; ++i) {
        swap_interval_t iv{};
        iv.blk = win;
        iv.pages_count = kFragSpecs[i].pages;
        iv.in_blk_base_lba = kFragSpecs[i].base_page; /* lbs=4K：1 lba/页 */
        if (!l.push_back(iv)) {
            delete st;
            return -ENOMEM;
        }
    }
    const int rc = st->swapon(l, 16);
    if (rc != 0) {
        delete st;
        return rc;
    }
    *out = st;
    return 0;
}

/* 未映射页：pure_mem host 3 个 order0 页 swapout → swapin checksum。 */
int runtime_unmapped_roundtrip(content_host_t* h, uint32_t* out_reclaimed)
{
    chunk* cs[3] = {};
    uint32_t sums[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        const uint64_t off = static_cast<uint64_t>(i) * kPage;
        const int rc = h->ops->chunk_load_or_found(h, off, &cs[i]);
        if (rc != 0 || cs[i] == nullptr) return rc != 0 ? rc : -EIO;
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(cs[i]->real_address)));
        fill_runtime_pattern(p, static_cast<uint8_t>(0x21 + i));
        sums[i] = page_checksum(p);
        ummu_chunk_put(h, cs[i], 0);
        {
            spinlock_interrupt_about_guard g(h->lock);
            chunk* live = content_host_tree(h)->pages.find(off);
            if (live != nullptr) chunk_clear_accessed(live);
        }
    }
    content_mem_wiring_result res{};
    const int wrc = h->ops->mem_wiring(h, 3, &res);
    if (wrc != 0) return wrc;
    if (out_reclaimed != nullptr) *out_reclaimed = res.reclaimed_pages;
    if (res.reclaimed_pages != 3) return -EIO;
    for (uint32_t i = 0; i < 3; ++i) {
        const uint64_t off = static_cast<uint64_t>(i) * kPage;
        chunk* c = nullptr;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c = content_host_tree(h)->pages.find(off);
        }
        if (c == nullptr || c->state() != ummu::chunk_state::swapped)
            return -EIO;
    }
    for (uint32_t i = 0; i < 3; ++i) {
        const uint64_t off = static_cast<uint64_t>(i) * kPage;
        chunk* c = nullptr;
        const int lrc = h->ops->chunk_load_or_found(h, off, &c);
        if (lrc != 0 || c == nullptr) return lrc != 0 ? lrc : -EIO;
        if (c->state() != ummu::chunk_state::resident) {
            ummu_chunk_put(h, c, 0);
            return -EIO;
        }
        const uint8_t* p = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        if (page_checksum(p) != sums[i]) {
            ummu_chunk_put(h, c, 0);
            return -EIO;
        }
        ummu_chunk_put(h, c, 0);
    }
    return 0;
}

/* 映射页：真实 AddressSpace + rmap + PTE；unmap-first 后 PTE 消失，再 fault
 * 触发换入 + 重装 PTE，校验和一致。 */
int runtime_mapped_roundtrip()
{
    content_host_t* h = nullptr;
    int rc = ummu_host_zero_create(2 * kPage, &h);
    if (rc != 0 || h == nullptr) return rc != 0 ? rc : -ENOMEM;

    AddressSpace* as = new AddressSpace();
    if (as == nullptr) {
        ummu_host_put(h);
        return -ENOMEM;
    }
    rc = as->second_stage_init();
    if (rc != 0) {
        delete as;
        ummu_host_put(h);
        return rc;
    }

    process_vm_table vm{};
    vm.address_space = as;
    ummu_interval_t* iv = nullptr;
    const uint64_t vbase = 0x400000;
    rc = ummu_interval_create(vbase, 2, runtime_prot(), &iv);
    if (rc != 0 || iv == nullptr) {
        delete as;
        ummu_host_put(h);
        return rc != 0 ? rc : -ENOMEM;
    }
    iv->owner_slot = &vm;
    rc = ummu_bind(iv, h, vbase, 2 * kPage, 0);
    if (rc != 0) {
        (void)ummu_interval_destroy(iv);
        delete as;
        ummu_host_put(h);
        return rc;
    }

    uint32_t sums[2] = {};
    content_mem_wiring_result res{};
    for (uint32_t i = 0; i < 2; ++i) {
        const uint64_t va = vbase + static_cast<uint64_t>(i) * kPage;
        ummu_faultin_req req{};
        req.as = as;
        req.host = h;
        req.vbase = vbase;
        req.bytes = 2 * kPage;
        req.host_off = 0;
        req.vend = vbase + 2 * kPage;
        req.vaddr = va;
        req.prot = runtime_prot();
        req.write_fault = true;
        rc = ummu_faultin_page(&req, nullptr);
        if (rc != 0) goto fail;
        /* 只需确认映射存在；vaddr_to_paddr 的 paddr 数值口径不可作
         * PHYACC 访问（直接用 RESIDENT chunk 的 real_address 取帧）。 */
        phyaddr_t pa_chk = 0;
        if (as->vaddr_to_paddr(va, &pa_chk) != 0) {
            rc = -EIO;
            goto fail;
        }
        chunk* c0 = nullptr;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c0 = content_host_tree(h)->pages.find(
                static_cast<uint64_t>(i) * kPage);
            if (c0 != nullptr && c0->state() == ummu::chunk_state::resident)
                chunk_clear_accessed(c0);
        }
        if (c0 == nullptr || c0->real_address == 0) {
            rc = -EIO;
            goto fail;
        }
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c0->real_address)));
        fill_runtime_pattern(p, static_cast<uint8_t>(0x51 + i));
        sums[i] = page_checksum(p);
    }

    rc = h->ops->mem_wiring(h, 2, &res);
    if (rc != 0) goto fail;
    if (res.reclaimed_pages != 2) { rc = -EIO; goto fail; }
    for (uint32_t i = 0; i < 2; ++i) {
        phyaddr_t pa = 0;
        if (as->vaddr_to_paddr(vbase + static_cast<uint64_t>(i) * kPage,
                               &pa) == 0) {
            rc = -EIO; /* 映射页换出后 PTE 必须已清 */
            goto fail;
        }
        chunk* c = nullptr;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c = content_host_tree(h)->pages.find(
                static_cast<uint64_t>(i) * kPage);
        }
        if (c == nullptr || c->state() != ummu::chunk_state::swapped) {
            rc = -EIO;
            goto fail;
        }
    }

    for (uint32_t i = 0; i < 2; ++i) {
        const uint64_t va = vbase + static_cast<uint64_t>(i) * kPage;
        ummu_faultin_req req{};
        req.as = as;
        req.host = h;
        req.vbase = vbase;
        req.bytes = 2 * kPage;
        req.host_off = 0;
        req.vend = vbase + 2 * kPage;
        req.vaddr = va;
        req.prot = runtime_prot();
        req.write_fault = true;
        rc = ummu_faultin_page(&req, nullptr);
        if (rc != 0) goto fail;
        phyaddr_t pa_chk = 0;
        if (as->vaddr_to_paddr(va, &pa_chk) != 0) {
            rc = -EIO;
            goto fail;
        }
        chunk* c0 = nullptr;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c0 = content_host_tree(h)->pages.find(
                static_cast<uint64_t>(i) * kPage);
        }
        if (c0 == nullptr || c0->state() != ummu::chunk_state::resident) {
            rc = -EIO;
            goto fail;
        }
        const uint8_t* p = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c0->real_address)));
        if (page_checksum(p) != sums[i]) {
            rc = -EIO;
            goto fail;
        }
    }

    {
        ummu_unmap_result ur{};
        (void)ummu_host_unmap_range_filtered(h, 0, 2 * kPage,
                                             UMMU_UNMAP_OWNED, &ur);
    }

fail:
    (void)ummu_unbind_all(iv);
    (void)ummu_interval_destroy(iv);
    as->purge_pcid_caches_before_destroy();
    delete as;
    ummu_host_put(h);
    return rc;
}

/* bdev RAM 窗口（页 32..63）clean drop / dirty sync+drop。 */
int runtime_bdev_roundtrip(ram_gendisk* disk)
{
    uint32_t rdev = 0;
    int rc = bdev_register_window(disk, 32, 32, "swaptest_bdev", &rdev);
    if (rc != 0 || rdev == 0) return rc != 0 ? rc : -EIO;
    inode_t* ino = nullptr;
    rc = bdev_lookup_inode(rdev, &ino);
    if (rc != 0 || ino == nullptr) {
        (void)bdev_unregister(rdev);
        return rc != 0 ? rc : -EIO;
    }

    /* kshell 线程栈只有 16 KiB：大缓冲放静态区，避免压栈。 */
    static uint8_t buf[kPage];
    content_mem_wiring_result res{};
    content_mem_wiring_result dres{};

    do {
        /* 在盘上预置 clean 页数据。 */
        uint8_t* disk_page = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(disk->pages[32])));
        fill_runtime_pattern(disk_page, 0x80);
        const uint32_t orig_sum = page_checksum(disk_page);

        if (bdev_read(ino, 0, buf, kPage) != static_cast<int64_t>(kPage) ||
            page_checksum(buf) != orig_sum) {
            rc = -EIO;
            break;
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* c = content_host_tree(&ino->host)->pages.find(0);
            if (c != nullptr) chunk_clear_accessed(c);
        }
        rc = ino->host.ops->mem_wiring(&ino->host, 1, &res);
        if (rc != 0) break;
        if (res.reclaimed_pages != 1 ||
            ino->tree.pages.nr_entries() != 0) {
            rc = -EIO;
            break;
        }
        __builtin_memset(buf, 0, kPage);
        if (bdev_read(ino, 0, buf, kPage) != static_cast<int64_t>(kPage) ||
            page_checksum(buf) != orig_sum) {
            rc = -EIO;
            break;
        }

        /* dirty：写新页 → mem_wiring sync+drop → 盘背衬更新且重读一致。 */
        fill_runtime_pattern(buf, 0xC3);
        const uint32_t new_sum = page_checksum(buf);
        if (bdev_write(ino, 0, buf, kPage) != static_cast<int64_t>(kPage)) {
            rc = -EIO;
            break;
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* c = content_host_tree(&ino->host)->pages.find(0);
            if (c != nullptr) chunk_clear_accessed(c);
        }
        rc = ino->host.ops->mem_wiring(&ino->host, 1, &dres);
        if (rc != 0) break;
        if (dres.reclaimed_pages != 1 ||
            ino->tree.pages.nr_entries() != 0) {
            rc = -EIO;
            break;
        }
        if (page_checksum(disk_page) != new_sum) {
            rc = -EIO;
            break;
        }
        __builtin_memset(buf, 0, kPage);
        if (bdev_read(ino, 0, buf, kPage) != static_cast<int64_t>(kPage) ||
            page_checksum(buf) != new_sum) {
            rc = -EIO;
            break;
        }
    } while (false);

    vfs_inode_put(ino);
    (void)bdev_unregister(rdev);
    return rc;
}


/* ════════════════════════════════════════════════════════════════════════
 * 0.2.3 阶段6：多 AS / 多岛并发与共享 tmpfs 并发换入运行期验收
 * ════════════════════════════════════════════════════════════════════════ */

uint8_t g_rt_src_page[kPage];

struct rt_shared_ctx_t {
    inode_t* ino;
    AddressSpace* as[2];
    ummu_interval_t* iv[2];
    uint64_t vbase[2];
    pgaccess prot;
    uint32_t n;
    uint32_t ready;
    uint32_t go;
    uint32_t ok;
    uint32_t fail;
    uint32_t bad;
    uint32_t expected_sum;
};
rt_shared_ctx_t g_rt_shared_ctx;

/* 多 island 工作线程（kthread）：等主线程统一放行后，在自己的 AddressSpace
 * 上 fault 共享 tmpfs 页；若 SWAPPED 走 ummu_host_wait_page_ready 单 latch
 * 并发换入。 */
void* rt_shared_worker(void* a0, void*, void*, void*, void*)
{
    const uint32_t idx = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(a0));
    rt_shared_ctx_t* c = &g_rt_shared_ctx;
    if (idx >= c->n) return nullptr;
    __atomic_add_fetch(&c->ready, 1u, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&c->go, __ATOMIC_ACQUIRE) == 0) {
        kthread_sleep_hres(100);
    }

    ummu_faultin_req req{};
    req.as = c->as[idx];
    req.host = &c->ino->host;
    req.vbase = c->vbase[idx];
    req.bytes = kPage;
    req.host_off = 0;
    req.vend = c->vbase[idx] + kPage;
    req.vaddr = c->vbase[idx];
    req.prot = c->prot;
    req.write_fault = false;
    const int rc = ummu_faultin_page(&req, nullptr);
    if (rc != 0) {
        __atomic_add_fetch(&c->fail, 1u, __ATOMIC_RELAXED);
        return nullptr;
    }
    chunk* ch = nullptr;
    {
        spinlock_interrupt_about_guard g(c->ino->host.lock);
        ch = content_host_tree(&c->ino->host)->pages.find(0);
    }
    if (ch == nullptr || ch->state() != ummu::chunk_state::resident ||
        ch->real_address == 0) {
        __atomic_add_fetch(&c->fail, 1u, __ATOMIC_RELAXED);
        return nullptr;
    }
    const uint8_t* p = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(ch->real_address)));
    if (page_checksum(p) != c->expected_sum) {
        __atomic_add_fetch(&c->bad, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&c->ok, 1u, __ATOMIC_RELEASE);
    }
    return nullptr;
}

bool rt_join_kthread(uint64_t tid)
{
    if (tid == INVALID_TID) return false;
    for (int i = 0; i < 40000; ++i) {
        zombie_observe_results_t zr = ZOMBIE_ALIVE;
        (void)zombie_observe(tid, &zr);
        if (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND) break;
        if (i == 39999) return false;
        kthread_sleep_hres(100);
    }
    for (int i = 0; i < 40000; ++i) {
        const int rc = release_kthread(tid);
        if (rc == 0) return true;
        if (rc != -EAGAIN && rc != -EBUSY) return false;
        kthread_sleep_hres(100);
    }
    return false;
}

/* 多 AS 映射同一 pure_mem 宿主：每轮两 AS 都建立 PTE，mem_wiring unmap-first
 * 清全部 AS PTE 并换出，再逐 AS 重 fault 换入并校验和；重复多轮。 */
int runtime_multi_as_rounds(swap_storage_t* st, uint32_t rounds,
                            uint32_t* out_reclaimed)
{
    if (out_reclaimed != nullptr) *out_reclaimed = 0;
    if (st == nullptr) return -EINVAL;
    constexpr uint32_t kN = 2;
    constexpr uint32_t kPages = 2;
    const uint64_t vbase = 0x400000;
    content_host_t* h = nullptr;
    int rc = ummu_host_zero_create(kPages * kPage, &h);
    if (rc != 0 || h == nullptr) return rc != 0 ? rc : -ENOMEM;

    AddressSpace* as[kN] = {};
    process_vm_table vm[kN];
    ummu_interval_t* iv[kN] = {};

    for (uint32_t i = 0; i < kN; ++i) {
        as[i] = new AddressSpace();
        if (as[i] == nullptr) { rc = -ENOMEM; goto cleanup; }
        rc = as[i]->second_stage_init();
        if (rc != 0) goto cleanup;
        vm[i].address_space = as[i];
        rc = ummu_interval_create(vbase, kPages, runtime_prot(), &iv[i]);
        if (rc != 0 || iv[i] == nullptr) { rc = rc ? rc : -ENOMEM; goto cleanup; }
        iv[i]->owner_slot = &vm[i];
        rc = ummu_bind(iv[i], h, vbase, kPages * kPage, 0);
        if (rc != 0) goto cleanup;
    }

    for (uint32_t round = 0; round < rounds; ++round) {
        /* 两个 AS 都建立映射（已 resident；若上轮未清干净此处也能发现）。 */
        for (uint32_t i = 0; i < kN; ++i) {
            for (uint32_t p = 0; p < kPages; ++p) {
                const uint64_t va = vbase + static_cast<uint64_t>(p) * kPage;
                ummu_faultin_req req{};
                req.as = as[i];
                req.host = h;
                req.vbase = vbase;
                req.bytes = kPages * kPage;
                req.host_off = 0;
                req.vend = vbase + kPages * kPage;
                req.vaddr = va;
                req.prot = runtime_prot();
                req.write_fault = true;
                rc = ummu_faultin_page(&req, nullptr);
                if (rc != 0) goto cleanup;
                phyaddr_t pa = 0;
                if (as[i]->vaddr_to_paddr(va, &pa) != 0) {
                    rc = -EIO;
                    goto cleanup;
                }
            }
        }

        uint32_t sums[kPages] = {};
        for (uint32_t p = 0; p < kPages; ++p) {
            chunk* c = nullptr;
            {
                spinlock_interrupt_about_guard g(h->lock);
                c = content_host_tree(h)->pages.find(
                    static_cast<uint64_t>(p) * kPage);
                if (c != nullptr) chunk_clear_accessed(c);
            }
            if (c == nullptr || c->state() != ummu::chunk_state::resident)
                { rc = -EIO; goto cleanup; }
            uint8_t* frame = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            fill_runtime_pattern(frame,
                static_cast<uint8_t>(0x40 + round * 3 + p));
            sums[p] = page_checksum(frame);
        }

        content_mem_wiring_result res{};
        rc = h->ops->mem_wiring(h, kPages, &res);
        if (rc != 0 || res.reclaimed_pages != kPages) {
            rc = rc != 0 ? rc : -EIO;
            goto cleanup;
        }
        if (out_reclaimed != nullptr) *out_reclaimed += res.reclaimed_pages;

        /* 两个 AS 的 PTE 必须都被 unmap-first 清除，chunk 转 SWAPPED。 */
        for (uint32_t i = 0; i < kN; ++i) {
            for (uint32_t p = 0; p < kPages; ++p) {
                const uint64_t va = vbase + static_cast<uint64_t>(p) * kPage;
                phyaddr_t pa = 0;
                if (as[i]->vaddr_to_paddr(va, &pa) == 0) {
                    rc = -EIO;
                    goto cleanup;
                }
            }
        }
        for (uint32_t p = 0; p < kPages; ++p) {
            chunk* c = nullptr;
            {
                spinlock_interrupt_about_guard g(h->lock);
                c = content_host_tree(h)->pages.find(
                    static_cast<uint64_t>(p) * kPage);
            }
            if (c == nullptr || c->state() != ummu::chunk_state::swapped ||
                c->map_count != 0) {
                rc = -EIO;
                goto cleanup;
            }
        }

        const uint64_t in0 = st->swap_in_pages();
        for (uint32_t i = 0; i < kN; ++i) {
            for (uint32_t p = 0; p < kPages; ++p) {
                const uint64_t va = vbase + static_cast<uint64_t>(p) * kPage;
                ummu_faultin_req req{};
                req.as = as[i];
                req.host = h;
                req.vbase = vbase;
                req.bytes = kPages * kPage;
                req.host_off = 0;
                req.vend = vbase + kPages * kPage;
                req.vaddr = va;
                req.prot = runtime_prot();
                req.write_fault = true;
                rc = ummu_faultin_page(&req, nullptr);
                if (rc != 0) goto cleanup;
                phyaddr_t pa = 0;
                if (as[i]->vaddr_to_paddr(va, &pa) != 0) {
                    rc = -EIO;
                    goto cleanup;
                }
            }
        }
        if (st->swap_in_pages() - in0 != kPages) {
            rc = -EIO;
            goto cleanup;
        }
        for (uint32_t p = 0; p < kPages; ++p) {
            chunk* c = nullptr;
            {
                spinlock_interrupt_about_guard g(h->lock);
                c = content_host_tree(h)->pages.find(
                    static_cast<uint64_t>(p) * kPage);
            }
            if (c == nullptr || c->state() != ummu::chunk_state::resident)
                { rc = -EIO; goto cleanup; }
            const uint8_t* frame = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            if (page_checksum(frame) != sums[p]) { rc = -EIO; goto cleanup; }
        }
    }
    rc = 0;

cleanup:
    for (uint32_t i = 0; i < kN; ++i) {
        if (iv[i] != nullptr) {
            (void)ummu_unbind_all(iv[i]);
            (void)ummu_interval_destroy(iv[i]);
            iv[i] = nullptr;
        }
        if (as[i] != nullptr) {
            as[i]->purge_pcid_caches_before_destroy();
            delete as[i];
            as[i] = nullptr;
        }
    }
    ummu_host_put(h);
    return rc;
}

/* 共享 tmpfs 页多 AS 并发换入：每轮写新数据 → 两 AS 映射(PTE) → 换出 →
 * 两 kthread island 在各自 AS 上并发 fault 同一页（单 latch 换入，另一 island
 * 真睡 page_wait）→ 数据校验和一致 + swap_in 只增 1；重复多轮。 */
int runtime_shared_tmpfs_rounds(swap_storage_t* st, uint32_t rounds,
                                uint32_t* out_ok_rounds)
{
    if (out_ok_rounds != nullptr) *out_ok_rounds = 0;
    if (st == nullptr) return -EINVAL;

    vfs_view_t* view = vfs_view_create();
    if (view == nullptr) return -ENOMEM;
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    int rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    if (rc != 0 || root == nullptr) {
        if (rc == 0) rc = -EIO;
        vfs_view_put(view);
        return rc;
    }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;
    file_t* f = nullptr;
    rc = vfs_open(view, {nullptr, "/sh6"}, {O_CREAT | O_RDWR, 0644}, &f);
    if (rc != 0 || f == nullptr) {
        if (rc == 0) rc = -EIO;
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
        vfs_view_put(view);
        return rc;
    }
    inode_t* ino = f->f_inode;
    AddressSpace* as[2] = {};
    process_vm_table vm[2];
    ummu_interval_t* iv[2] = {};
    const uint64_t vbase[2] = { 0x800000, 0x900000 };

    for (uint32_t i = 0; i < 2; ++i) {
        as[i] = new AddressSpace();
        if (as[i] == nullptr) { rc = -ENOMEM; goto cleanup; }
        rc = as[i]->second_stage_init();
        if (rc != 0) goto cleanup;
        vm[i].address_space = as[i];
        rc = ummu_interval_create(vbase[i], 1, runtime_prot(), &iv[i]);
        if (rc != 0 || iv[i] == nullptr) { rc = rc ? rc : -ENOMEM; goto cleanup; }
        iv[i]->owner_slot = &vm[i];
        rc = ummu_bind(iv[i], &ino->host, vbase[i], kPage, 0);
        if (rc != 0) goto cleanup;
    }

    for (uint32_t round = 0; round < rounds; ++round) {
        fill_runtime_pattern(g_rt_src_page,
                             static_cast<uint8_t>(0x60 + round * 5));
        const uint32_t sum = page_checksum(g_rt_src_page);
        int64_t wr = tmpfs_pages_write(ino, 0, g_rt_src_page, kPage);
        if (wr != static_cast<int64_t>(kPage)) {
            rc = wr < 0 ? static_cast<int>(wr) : -EIO;
            goto cleanup;
        }
        /* 两个 AS 都先建立 PTE（resident），验证多 AS 映射共享页。 */
        for (uint32_t i = 0; i < 2; ++i) {
            ummu_faultin_req req{};
            req.as = as[i];
            req.host = &ino->host;
            req.vbase = vbase[i];
            req.bytes = kPage;
            req.host_off = 0;
            req.vend = vbase[i] + kPage;
            req.vaddr = vbase[i];
            req.prot = runtime_prot();
            req.write_fault = false;
            rc = ummu_faultin_page(&req, nullptr);
            if (rc != 0) goto cleanup;
            phyaddr_t pa = 0;
            if (as[i]->vaddr_to_paddr(vbase[i], &pa) != 0) {
                rc = -EIO;
                goto cleanup;
            }
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* c = content_host_tree(&ino->host)->pages.find(0);
            if (c == nullptr || c->state() != ummu::chunk_state::resident) {
                rc = -EIO;
                goto cleanup;
            }
            chunk_clear_accessed(c);
        }

        content_mem_wiring_result res{};
        rc = ino->host.ops->mem_wiring(&ino->host, 1, &res);
        if (rc != 0 || res.reclaimed_pages != 1) {
            rc = rc != 0 ? rc : -EIO;
            goto cleanup;
        }
        /* 共享 tmpfs 页换出后两 AS PTE 必须清除、chunk SWAPPED。 */
        for (uint32_t i = 0; i < 2; ++i) {
            phyaddr_t pa = 0;
            if (as[i]->vaddr_to_paddr(vbase[i], &pa) == 0) {
                rc = -EIO;
                goto cleanup;
            }
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* c = content_host_tree(&ino->host)->pages.find(0);
            if (c == nullptr || c->state() != ummu::chunk_state::swapped) {
                rc = -EIO;
                goto cleanup;
            }
        }

        rt_shared_ctx_t* c = &g_rt_shared_ctx;
        c->ino = ino;
        c->n = 2;
        c->ready = 0;
        c->go = 0;
        c->ok = 0;
        c->fail = 0;
        c->bad = 0;
        c->expected_sum = sum;
        c->prot = runtime_prot();
        for (uint32_t i = 0; i < 2; ++i) {
            c->as[i] = as[i];
            c->iv[i] = iv[i];
            c->vbase[i] = vbase[i];
        }

        const uint64_t in0 = st->swap_in_pages();
        uint64_t tids[2] = { INVALID_TID, INVALID_TID };
        uint32_t spawned = 0;
        bool spawn_failed = false;
        const uint32_t ncpu = logical_processor_count ? logical_processor_count : 1;
        for (uint32_t i = 0; i < 2; ++i) {
            kthread_creating_package pkg{};
            pkg.func_raw = reinterpret_cast<uint64_t>(&rt_shared_worker);
            pkg.args[0] = static_cast<uint64_t>(i);
            pkg.launch_pid = i % ncpu;
            pkg.name = "swap6_shared";
            pkg.launch_flags = Scheduler::LAUNCH_PREEMPT;
            int src = 0;
            const uint64_t tid = creat_kthread(&pkg, &src);
            if (tid == INVALID_TID || src < 0) {
                spawn_failed = true;
                break;
            }
            tids[spawned++] = tid;
        }
        if (spawn_failed) {
            __atomic_store_n(&c->go, 1u, __ATOMIC_RELEASE);
            for (uint32_t i = 0; i < spawned; ++i)
                (void)rt_join_kthread(tids[i]);
            rc = -EIO;
            goto cleanup;
        }
        for (int spin = 0; spin < 40000; ++spin) {
            if (__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) >= 2) break;
            kthread_sleep_hres(100);
        }
        if (__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) < 2) {
            __atomic_store_n(&c->go, 1u, __ATOMIC_RELEASE);
            for (uint32_t i = 0; i < 2; ++i) (void)rt_join_kthread(tids[i]);
            rc = -EIO;
            goto cleanup;
        }
        __atomic_store_n(&c->go, 1u, __ATOMIC_RELEASE);
        bool joined = true;
        for (uint32_t i = 0; i < 2; ++i) {
            if (!rt_join_kthread(tids[i])) joined = false;
        }
        if (!joined || __atomic_load_n(&c->ok, __ATOMIC_ACQUIRE) != 2 ||
            __atomic_load_n(&c->fail, __ATOMIC_RELAXED) != 0 ||
            __atomic_load_n(&c->bad, __ATOMIC_RELAXED) != 0) {
            rc = -EIO;
            goto cleanup;
        }
        if (st->swap_in_pages() - in0 != 1) {
            rc = -EIO;
            goto cleanup;
        }
        for (uint32_t i = 0; i < 2; ++i) {
            phyaddr_t pa = 0;
            if (as[i]->vaddr_to_paddr(vbase[i], &pa) != 0) {
                rc = -EIO;
                goto cleanup;
            }
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* ch = content_host_tree(&ino->host)->pages.find(0);
            if (ch == nullptr || ch->state() != ummu::chunk_state::resident) {
                rc = -EIO;
                goto cleanup;
            }
            const uint8_t* frame = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(ch->real_address)));
            if (page_checksum(frame) != sum) {
                rc = -EIO;
                goto cleanup;
            }
        }
        if (out_ok_rounds != nullptr) ++*out_ok_rounds;
    }
    rc = 0;

cleanup:
    for (uint32_t i = 0; i < 2; ++i) {
        if (iv[i] != nullptr) {
            (void)ummu_unbind_all(iv[i]);
            (void)ummu_interval_destroy(iv[i]);
            iv[i] = nullptr;
        }
        if (as[i] != nullptr) {
            as[i]->purge_pcid_caches_before_destroy();
            delete as[i];
            as[i] = nullptr;
        }
    }
    if (rc == 0) {
        (void)vfs_truncate(view, nullptr, "/sh6", 0);
    }
    vfs_file_put(f);
    if (rc == 0) {
        (void)vfs_unlink(view, nullptr, "/sh6");
    }
    root_ino->i_nlink = 0;
    (void)vfs_umount(view, root);
    vfs_view_put(view);
    return rc;
}

/* 阶段 7：把内容树里当前 SWAPPED 的 chunk 全部换回 RESIDENT（仅清理临时
 * 碎片化 fixture 时需要，便于 swapoff 空 storage 通过）。遍历全局存活链
 * 逐桶快照 + host 引用保活；只对无在途 DMA 的 swapped chunk 调
 * chunk_load_or_found（内部单 latch 被动换入）。 */
int runtime_swapin_all_swapped()
{
    ummu_tree_cursor cur{};
    ummu_tree_cursor_reset(&cur);
    for (uint32_t guard = 0; guard < 256; ++guard) {
        content_host_t* hosts[8] = {};
        uint32_t n = 0;
        bool done = false;
        const int src = ummu_tree_registry_scan(&cur, hosts, 8, &n, &done);
        if (src < 0) return src;
        for (uint32_t i = 0; i < n; ++i) {
            content_host_t* h = hosts[i];
            content_tree* tree = content_host_tree(h);
            for (uint32_t batch = 0; batch < 32; ++batch) {
                uint64_t offs[16] = {};
                uint32_t cnt = 0;
                {
                    spinlock_interrupt_about_guard g(h->lock);
                    tree->pages.for_each([&](uint64_t off, chunk& c) {
                        if (cnt >= 16) return false;
                        if (c.state() == ummu::chunk_state::swapped &&
                            !chunk_is_busy(c)) {
                            offs[cnt++] = off;
                        }
                        return true;
                    });
                }
                if (cnt == 0) break;
                uint32_t progressed = 0;
                for (uint32_t k = 0; k < cnt; ++k) {
                    if (h->ops == nullptr ||
                        h->ops->chunk_load_or_found == nullptr)
                        continue;
                    chunk* c = nullptr;
                    const int rc = h->ops->chunk_load_or_found(h, offs[k], &c);
                    if (rc == 0 && c != nullptr) {
                        ummu_chunk_put(h, c, 0);
                        ++progressed;
                    }
                }
                if (progressed == 0) break;
            }
            (void)ummu_host_put(h);
        }
        if (n == 0 && done) break;
        if (done) break;
    }
    return 0;
}

int runtime_kswapd_low_pressure(exec_log_slice& out)
{
    (void)ummu_init();
    ram_gendisk* disk = new ram_gendisk();
    if (disk == nullptr) return -ENOMEM;
    if (!disk->setup()) {
        disk->teardown();
        delete disk;
        return -ENOMEM;
    }

    int rc = 0;
    kblk::block_device frag_win{};
    swap_storage_t* frag_st = nullptr;
    swap_storage_t* active = nullptr;
    vm_watermark_config orig{};
    uint8_t old_order = 0;
    constexpr uint32_t kHostPages = 8;
    content_host_t* h = nullptr;
    uint32_t sums[kHostPages] = {};
    uint64_t free_base = 0;
    uint64_t low = 0;
    uint64_t high = 0;
    kswapd_stats st_before{};
    kswapd_stats st_idle{};
    kswapd_stats st_after{};
    vm_stat_snapshot vm_before{};
    vm_stat_snapshot vm_after{};
    phyaddr_t dummy[2] = {0, 0};
    bool reached = false;
    uint64_t steal_delta = 0;
    uint64_t out_delta = 0;
    uint32_t swapped_before = 0;

    active = find_active_storage();
    if (active == nullptr) {
        const int mrc = make_frag_storage(disk, &frag_win, &frag_st);
        if (mrc != 0) {
            out.print(klog::level::ERROR,
                      "kswapdtest: fragmented swapon failed rc=%d\n", mrc);
            disk->teardown();
            delete disk;
            return mrc;
        }
        active = frag_st;
    }
    (void)active;

    rc = kswapd_start();
    if (rc < 0) {
        out.print(klog::level::ERROR, "kswapdtest: start failed rc=%d\n", rc);
        goto cleanup;
    }
    for (uint32_t i = 0; i < 1000 && !kswapd_running(); ++i)
        kthread_sleep_hres(1000);
    if (!kswapd_running()) {
        out.print(klog::level::ERROR, "kswapdtest: kswapd not running\n");
        rc = -ETIMEDOUT;
        goto cleanup;
    }

    vm_pressure_get(&orig);

    old_order = ummu_anon_max_order_get();
    ummu_anon_max_order_set(0);

    rc = ummu_host_zero_create(kHostPages * kPage, &h);
    if (rc != 0 || h == nullptr) {
        rc = rc != 0 ? rc : -ENOMEM;
        goto cleanup_all;
    }
    for (uint32_t i = 0; i < kHostPages; ++i) {
        chunk* c = nullptr;
        rc = h->ops->chunk_load_or_found(h, i * kPage, &c);
        if (rc != 0 || c == nullptr) {
            rc = rc != 0 ? rc : -EIO;
            goto cleanup_all;
        }
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        fill_runtime_pattern(p, static_cast<uint8_t>(0x71 + i));
        sums[i] = page_checksum(p);
        ummu_chunk_put(h, c, 0);
        {
            spinlock_interrupt_about_guard g(h->lock);
            chunk* live = content_host_tree(h)->pages.find(i * kPage);
            if (live != nullptr) chunk_clear_accessed(live);
        }
    }

    free_base = FreePagesAllocator::get_free_pages();
    if (free_base < 8) { rc = -ENOMEM; goto cleanup_all; }
    low = free_base - 2;
    high = free_base + 2;
    vm_pressure_test_set_watermarks(low, high);

    kswapd_stats_read(&st_before);
    vm_stat_snapshot_read(&vm_before);

    /* 无压力窗口：free=free_base > low，kswapd 不应调用 mem_wiring。 */
    kthread_sleep_hres(20000);
    kswapd_stats_read(&st_idle);
    if (st_idle.host_calls != st_before.host_calls ||
        st_idle.reclaimed_pages != st_before.reclaimed_pages) {
        out.print(klog::level::ERROR,
                  "kswapdtest: reclaimed without pressure (calls %llu->%llu)\n",
                  (unsigned long long)st_before.host_calls,
                  (unsigned long long)st_idle.host_calls);
        rc = -EIO;
        goto cleanup_all;
    }

    /* 两次真实 FPA alloc 把 free 推到 low；第二次 alloc 的 notify 唤醒 kswapd。 */
    for (uint32_t i = 0; i < 2; ++i) {
        rc = FreePagesAllocator::alloc(kPage, BUDDY_ALLOC_EXACT,
                                       page_state_t::kernel_pinned, &dummy[i]);
        if (rc < 0 || dummy[i] == 0) {
            rc = rc < 0 ? rc : -ENOMEM;
            goto cleanup_all;
        }
    }

    for (uint32_t i = 0; i < 10000; ++i) {
        if (FreePagesAllocator::get_free_pages() >= high) {
            reached = true;
            break;
        }
        kthread_sleep_hres(1000);
    }
    if (!reached) {
        out.print(klog::level::ERROR,
                  "kswapdtest: timeout waiting high=%llu free=%llu trees=%u\n",
                  (unsigned long long)high,
                  (unsigned long long)FreePagesAllocator::get_free_pages(),
                  (unsigned)ummu_tree_registry_count());
        rc = -ETIMEDOUT;
        goto cleanup_all;
    }

    kswapd_stats_read(&st_after);
    vm_stat_snapshot_read(&vm_after);
    steal_delta = vm_after.kswapd_steal_pages - vm_before.kswapd_steal_pages;
    out_delta = vm_after.pswpout_pages - vm_before.pswpout_pages;
    if (st_after.wakeups <= st_before.wakeups ||
        st_after.rounds <= st_before.rounds ||
        st_after.reclaimed_pages - st_before.reclaimed_pages < 4 ||
        steal_delta < 4) {
        out.print(klog::level::ERROR,
                  "kswapdtest: stats mismatch wake=%llu->%llu rounds=%llu->%llu "
                  "reclaimed=%llu->%llu steal_delta=%llu\n",
                  (unsigned long long)st_before.wakeups,
                  (unsigned long long)st_after.wakeups,
                  (unsigned long long)st_before.rounds,
                  (unsigned long long)st_after.rounds,
                  (unsigned long long)st_before.reclaimed_pages,
                  (unsigned long long)st_after.reclaimed_pages,
                  (unsigned long long)steal_delta);
        rc = -EIO;
        goto cleanup_all;
    }
    if (out_delta == 0) {
        out.print(klog::level::ERROR,
                  "kswapdtest: no swapout counted by kswapd (steal=%llu)\n",
                  (unsigned long long)steal_delta);
        rc = -EIO;
        goto cleanup_all;
    }

    /* 统计已采样：先恢复原水位再换入/校验页。否则临时水位仍生效时，
     * 校验阶段的换入帧分配会把 free 压回 low，触发 notify 让 kswapd
     * 再次换出同一批页，形成测试自身的 swapout/swapin 抖动/饥饿。 */
    vm_pressure_test_set_watermarks(orig.low_pages, orig.high_pages);

    /* 校验我们的 8 页：被 kswapd 换出的页触发真实被动换入并校验数据。 */
    for (uint32_t i = 0; i < kHostPages; ++i) {
        {
            spinlock_interrupt_about_guard g(h->lock);
            chunk* c = content_host_tree(h)->pages.find(i * kPage);
            if (c != nullptr && c->state() == ummu::chunk_state::swapped)
                ++swapped_before;
        }
    }
    for (uint32_t i = 0; i < kHostPages; ++i) {
        chunk* c = nullptr;
        rc = h->ops->chunk_load_or_found(h, i * kPage, &c);
        if (rc != 0 || c == nullptr) {
            rc = rc != 0 ? rc : -EIO;
            goto cleanup_all;
        }
        const uint8_t* p = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        if (page_checksum(p) != sums[i]) {
            ummu_chunk_put(h, c, 0);
            rc = -EIO;
            goto cleanup_all;
        }
        ummu_chunk_put(h, c, 0);
    }
    if (swapped_before > 0) {
        vm_stat_snapshot vm_in{};
        vm_stat_snapshot_read(&vm_in);
        if (vm_in.pswpin_pages - vm_after.pswpin_pages < swapped_before) {
            out.print(klog::level::ERROR,
                      "kswapdtest: pswpin delta %llu < swapped %u\n",
                      (unsigned long long)(vm_in.pswpin_pages -
                                           vm_after.pswpin_pages),
                      (unsigned)swapped_before);
            rc = -EIO;
            goto cleanup_all;
        }
    } else {
        /* kswapd 选了别的树：本窗口仍显式验证一次 swapout/换入的 pswpin 更新。 */
        for (uint32_t round = 0; round < 4; ++round) {
            {
                spinlock_interrupt_about_guard g(h->lock);
                content_tree* tree = content_host_tree(h);
                tree->pages.for_each([&](uint64_t, chunk& c) {
                    chunk_clear_accessed(&c);
                    return true;
                });
            }
            content_mem_wiring_result wr{};
            const int wrc = h->ops->mem_wiring(h, 1, &wr);
            if (wrc == 0 && wr.reclaimed_pages == 1) break;
        }
        for (uint32_t i = 0; i < kHostPages; ++i) {
            chunk* c = nullptr;
            rc = h->ops->chunk_load_or_found(h, i * kPage, &c);
            if (rc != 0 || c == nullptr) {
                rc = rc != 0 ? rc : -EIO;
                goto cleanup_all;
            }
            const uint8_t* p = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            if (page_checksum(p) != sums[i]) {
                ummu_chunk_put(h, c, 0);
                rc = -EIO;
                goto cleanup_all;
            }
            ummu_chunk_put(h, c, 0);
        }
        vm_stat_snapshot vm_in{};
        vm_stat_snapshot_read(&vm_in);
        if (vm_in.pswpin_pages <= vm_after.pswpin_pages) {
            out.print(klog::level::ERROR,
                      "kswapdtest: pswpin did not advance on swapin\n");
            rc = -EIO;
            goto cleanup_all;
        }
    }

    out.print(klog::level::INFO,
              "kswapdtest: low_pressure ok wakeups=%llu reclaimed=%llu "
              "steal=%llu pswpout_delta=%llu swapped_by_kswapd=%u\n",
              (unsigned long long)(st_after.wakeups - st_before.wakeups),
              (unsigned long long)(st_after.reclaimed_pages -
                                   st_before.reclaimed_pages),
              (unsigned long long)steal_delta,
              (unsigned long long)out_delta,
              (unsigned)swapped_before);
    rt_marker("KSWAPD_LOW_PRESSURE_OK");
    rt_marker("SWAPTEST_KSWAPD_OK");
    rc = 0;

cleanup_all:
    for (uint32_t i = 0; i < 2; ++i) {
        if (dummy[i] != 0) {
            (void)FreePagesAllocator::free(dummy[i], kPage, true);
            dummy[i] = 0;
        }
    }
    vm_pressure_test_set_watermarks(orig.low_pages, orig.high_pages);
    if (h != nullptr) ummu_host_put(h);
    ummu_anon_max_order_set(old_order);
cleanup:
    if (frag_st != nullptr) {
        (void)runtime_swapin_all_swapped();
        if (frag_st->is_active()) (void)frag_st->swapoff();
        delete frag_st;
    }
    disk->teardown();
    delete disk;
    return rc;
}


/* ════════════════════════════════════════════════════════════════════════
 * 0.2.3 阶段8：强化与压力验收命令 `swapstress`
 *   · 混合压力多轮（anon + tmpfs + bdev clean/dirty，碎片化多 interval 夹具）
 *   · swap 槽耗尽边界（保持 RESIDENT、无半换出、计数器对账、归还后恢复）
 *   · 被借用源页最后回收（撤 alias PTE/TLB、无悬空、数据一致）
 *   · 共享 tmpfs 多岛 + teardown 并发（kthread 竞争同一页换入/拆除）
 *   · 并发读写 vs 持续换出/换入竞态（不丢写、校验和一致、无死锁）
 * ════════════════════════════════════════════════════════════════════════ */

struct stress_frag_spec { uint32_t base_page; uint32_t pages; };
/* 与宿主阶段8/阶段3 夹具同构的碎片化布局：乱序、大小不一，共 50 页。 */
constexpr stress_frag_spec kStressFragSpecs[] = {
    {52, 5}, {0, 1}, {80, 4}, {20, 7}, {4, 3}, {68, 8},
    {30, 4}, {9, 5}, {61, 3}, {16, 2}, {48, 2}, {37, 6},
};
constexpr uint32_t kStressFragCount =
    sizeof(kStressFragSpecs) / sizeof(kStressFragSpecs[0]);
constexpr uint32_t kStressSlotsTotal = 50;
constexpr uint32_t kStressSlotsUsable = 49;

int make_stress_frag_storage(ram_gendisk* disk, kblk::block_device* win,
                             swap_storage_t** out)
{
    *out = nullptr;
    const kblk::status wrc = disk->open_window(*win, 0, 96, "swapstress96");
    if (wrc != kblk::status::ok) return -EIO;
    swap_storage_t* st = new swap_storage_t();
    if (st == nullptr) return -ENOMEM;
    Ktemplats::list_doubly<swap_interval_t> l;
    for (uint32_t i = 0; i < kStressFragCount; ++i) {
        swap_interval_t iv{};
        iv.blk = win;
        iv.pages_count = kStressFragSpecs[i].pages;
        iv.in_blk_base_lba = kStressFragSpecs[i].base_page;
        if (!l.push_back(iv)) {
            delete st;
            return -ENOMEM;
        }
    }
    const int rc = st->swapon(l, 64);
    if (rc != 0) {
        delete st;
        return rc;
    }
    *out = st;
    return 0;
}

pgaccess runtime_ro_prot()
{
    pgaccess p = runtime_prot();
    p.is_writeable = 0;
    return p;
}

int stress_fail(exec_log_slice& out, const char* what, int rc)
{
    out.print(klog::level::ERROR, "swapstress: %s (code=%d)\n", what, rc);
    return rc;
}

#define S8_REQUIRE(cond, code, what) \
    do { if (!(cond)) { rc = stress_fail(out, (what), (code)); goto cleanup; } } while (0)

int runtime_stress_mixed(swap_storage_t* st, ram_gendisk* disk,
                         exec_log_slice& out)
{
    int rc = 0;
    vfs_view_t* view = nullptr;
    vfsmount_t* root = nullptr;
    inode_t* root_ino = nullptr;
    file_t* f = nullptr;
    inode_t* tino = nullptr;
    content_host_t* ah = nullptr;
    inode_t* bino = nullptr;
    uint32_t rdev = 0;

    view = vfs_view_create();
    {
    S8_REQUIRE(view != nullptr, -ENOMEM, "mixed view create");
    tmpfs_mount_opts_t opts{ 256, 64 };
    rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    S8_REQUIRE(rc == 0 && root != nullptr, rc != 0 ? rc : -EIO,
               "mixed mount tmpfs");
    root_ino = root->mnt_sb->s_root->d_inode;
    rc = vfs_open(view, {nullptr, "/s8mix"}, {O_CREAT | O_RDWR, 0644}, &f);
    S8_REQUIRE(rc == 0 && f != nullptr, rc != 0 ? rc : -EIO,
               "mixed create tmpfs file");
    tino = f->f_inode;

    rc = ummu_host_zero_create(4 * kPage, &ah);
    S8_REQUIRE(rc == 0 && ah != nullptr, rc != 0 ? rc : -ENOMEM,
               "mixed anon host create");

    rc = bdev_register_window(disk, 96, 32, "s8bdev", &rdev);
    S8_REQUIRE(rc == 0 && rdev != 0, rc != 0 ? rc : -EIO,
               "mixed bdev register");
    rc = bdev_lookup_inode(rdev, &bino);
    S8_REQUIRE(rc == 0 && bino != nullptr, rc != 0 ? rc : -EIO,
               "mixed bdev lookup");

    static uint8_t wbuf[kPage];
    static uint8_t rbuf[kPage];
    for (uint32_t round = 0; round < 3; ++round) {
        /* anon 4 页 */
        for (uint32_t i = 0; i < 4; ++i) {
            chunk* c = nullptr;
            rc = ah->ops->chunk_load_or_found(ah, i * kPage, &c);
            S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                       "mixed anon load");
            uint8_t* p = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            fill_runtime_pattern(p,
                static_cast<uint8_t>(0x10 + round * 13 + i));
            ummu_chunk_put(ah, c, 0);
            chunk* live = nullptr;
            {
                spinlock_interrupt_about_guard g(ah->lock);
                live = content_host_tree(ah)->pages.find(i * kPage);
                if (live != nullptr) chunk_clear_accessed(live);
            }
        }
        /* tmpfs 4 页 */
        for (uint32_t i = 0; i < 4; ++i) {
            fill_runtime_pattern(rbuf,
                static_cast<uint8_t>(0x50 + round * 11 + i));
            int64_t wr = tmpfs_pages_write(tino, i * kPage, rbuf, kPage);
            S8_REQUIRE(wr == static_cast<int64_t>(kPage),
                       wr < 0 ? static_cast<int>(wr) : -EIO,
                       "mixed tmpfs write");
            {
                spinlock_interrupt_about_guard g(tino->host.lock);
                chunk* live = content_host_tree(&tino->host)->pages.find(
                    i * kPage);
                if (live != nullptr) chunk_clear_accessed(live);
            }
        }
        /* bdev 8 页：0..3 clean（背衬预置），4..7 dirty */
        for (uint32_t i = 0; i < 4; ++i) {
            uint8_t* dp = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(disk->pages[96 + i])));
            fill_runtime_pattern(dp,
                static_cast<uint8_t>(0x80 + round * 7 + i));
        }
        for (uint32_t i = 0; i < 8; ++i) {
            chunk* c = nullptr;
            rc = bino->host.ops->chunk_load_or_found(&bino->host,
                                                     i * kPage, &c);
            S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                       "mixed bdev load");
            ummu_chunk_put(&bino->host, c, 0);
        }
        for (uint32_t i = 4; i < 8; ++i) {
            fill_runtime_pattern(wbuf,
                static_cast<uint8_t>(0xC0 + round * 5 + i));
            int64_t wr = bdev_write(bino, i * kPage, wbuf, kPage);
            S8_REQUIRE(wr == static_cast<int64_t>(kPage),
                       wr < 0 ? static_cast<int>(wr) : -EIO,
                       "mixed bdev dirty write");
        }
        for (uint32_t i = 0; i < 8; ++i) {
            spinlock_interrupt_about_guard g(bino->host.lock);
            chunk* live = content_host_tree(&bino->host)->pages.find(
                i * kPage);
            if (live != nullptr) chunk_clear_accessed(live);
        }

        S8_REQUIRE(content_host_tree(ah)->pages.nr_entries() == 4 &&
                   content_host_tree(&tino->host)->pages.nr_entries() == 4 &&
                   content_host_tree(&bino->host)->pages.nr_entries() == 8,
                   -EIO, "mixed three classes resident before reclaim");

        vm_stat_snapshot v0{};
        vm_stat_snapshot_read(&v0);
        const uint64_t out0 = st->swap_out_pages();
        const uint64_t sw0 = st->swapped_chunks();
        const uint64_t free0 = st->free_slots();

        content_mem_wiring_result ares{};
        content_mem_wiring_result tres{};
        content_mem_wiring_result bres{};
        rc = ah->ops->mem_wiring(ah, 4, &ares);
        S8_REQUIRE(rc == 0 && ares.reclaimed_pages == 4, rc != 0 ? rc : -EIO,
                   "mixed anon mem_wiring");
        rc = tino->host.ops->mem_wiring(&tino->host, 4, &tres);
        S8_REQUIRE(rc == 0 && tres.reclaimed_pages == 4, rc != 0 ? rc : -EIO,
                   "mixed tmpfs mem_wiring");
        rc = bino->host.ops->mem_wiring(&bino->host, 8, &bres);
        S8_REQUIRE(rc == 0 && bres.reclaimed_pages == 8, rc != 0 ? rc : -EIO,
                   "mixed bdev mem_wiring");

        S8_REQUIRE(st->swapped_chunks() - sw0 == 8 &&
                   st->swap_out_pages() - out0 == 8 &&
                   st->free_slots() + 8 == free0,
                   -EIO, "mixed swapout slot/accounting deltas");
        S8_REQUIRE(content_host_tree(ah)->pages.nr_entries() == 4 &&
                   content_host_tree(&tino->host)->pages.nr_entries() == 4 &&
                   content_host_tree(&bino->host)->pages.nr_entries() == 0,
                   -EIO, "mixed bdev dropped, anon/tmpfs kept swapped");
        for (uint32_t i = 0; i < 4; ++i) {
            chunk* c = nullptr;
            {
                spinlock_interrupt_about_guard g(ah->lock);
                c = content_host_tree(ah)->pages.find(i * kPage);
            }
            S8_REQUIRE(c != nullptr &&
                       c->state() == ummu::chunk_state::swapped,
                       -EIO, "mixed anon SWAPPED");
        }

        vm_stat_snapshot v1{};
        vm_stat_snapshot_read(&v1);
        S8_REQUIRE(v1.pswpout_pages - v0.pswpout_pages == 8,
                   -EIO, "mixed pswpout +8");
        S8_REQUIRE(v1.kswapd_steal_pages - v0.kswapd_steal_pages == 16,
                   -EIO, "mixed kswapd_steal +16");
        S8_REQUIRE(v1.dirty_pages + 4 <= v0.dirty_pages &&
                   v1.writeback_pages == 0,
                   -EIO, "mixed Dirty/Writeback fallback");
        swap_reconcile_result rr{};
        rc = swap_global_reconcile(&rr);
        S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
                   "mixed reconcile after reclaim");

        /* bdev 背衬校验 */
        for (uint32_t i = 0; i < 8; ++i) {
            uint8_t* dp = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(disk->pages[96 + i])));
            fill_runtime_pattern(wbuf, (i < 4)
                ? static_cast<uint8_t>(0x80 + round * 7 + i)
                : static_cast<uint8_t>(0xC0 + round * 5 + i));
            S8_REQUIRE(__builtin_memcmp(dp, wbuf, kPage) == 0,
                       -EIO, "mixed bdev backing data match");
        }

        /* 换入/重读校验 */
        for (uint32_t i = 0; i < 4; ++i) {
            chunk* c = nullptr;
            rc = ah->ops->chunk_load_or_found(ah, i * kPage, &c);
            S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                       "mixed anon swapin");
            const uint8_t* p = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            fill_runtime_pattern(wbuf,
                static_cast<uint8_t>(0x10 + round * 13 + i));
            S8_REQUIRE(__builtin_memcmp(p, wbuf, kPage) == 0,
                       -EIO, "mixed anon data after swapin");
            ummu_chunk_put(ah, c, 0);
        }
        for (uint32_t i = 0; i < 4; ++i) {
            chunk* c = nullptr;
            rc = tino->host.ops->chunk_load_or_found(&tino->host,
                                                     i * kPage, &c);
            S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                       "mixed tmpfs swapin");
            const uint8_t* p = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            fill_runtime_pattern(wbuf,
                static_cast<uint8_t>(0x50 + round * 11 + i));
            S8_REQUIRE(__builtin_memcmp(p, wbuf, kPage) == 0,
                       -EIO, "mixed tmpfs data after swapin");
            ummu_chunk_put(&tino->host, c, 0);
        }
        for (uint32_t i = 0; i < 8; ++i) {
            chunk* c = nullptr;
            rc = bino->host.ops->chunk_load_or_found(&bino->host,
                                                     i * kPage, &c);
            S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                       "mixed bdev reload");
            const uint8_t* p = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            fill_runtime_pattern(wbuf, (i < 4)
                ? static_cast<uint8_t>(0x80 + round * 7 + i)
                : static_cast<uint8_t>(0xC0 + round * 5 + i));
            S8_REQUIRE(__builtin_memcmp(p, wbuf, kPage) == 0,
                       -EIO, "mixed bdev data after reload");
            ummu_chunk_put(&bino->host, c, 0);
        }

        vm_stat_snapshot v2{};
        vm_stat_snapshot_read(&v2);
        S8_REQUIRE(v2.pswpin_pages - v1.pswpin_pages == 8,
                   -EIO, "mixed pswpin +8");
        S8_REQUIRE(st->swapped_chunks() == sw0,
                   -EIO, "mixed swapped_chunks restored");
        rc = swap_global_reconcile(&rr);
        S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
                   "mixed reconcile after swapin");
    }
    out.print(klog::level::INFO,
              "swapstress: mixed rounds=3 ok (anon+tmpfs+bdev-dirty)\n");
    rc = 0;

    }
cleanup:
    if (ah != nullptr) ummu_host_put(ah);
    if (bino != nullptr) vfs_inode_put(bino);
    if (rdev != 0) (void)bdev_unregister(rdev);
    if (f != nullptr) vfs_file_put(f);
    if (view != nullptr && root != nullptr && root_ino != nullptr) {
        (void)vfs_truncate(view, nullptr, "/s8mix", 0);
        (void)vfs_unlink(view, nullptr, "/s8mix");
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
    }
    if (view != nullptr) vfs_view_put(view);
    return rc;
}

int runtime_stress_slot_exhaustion(swap_storage_t* st, exec_log_slice& out)
{
    int rc = 0;
    constexpr uint32_t kPages = 56;
    content_host_t* h = nullptr;
    static uint32_t sums[kPages];

    rc = ummu_host_zero_create(kPages * kPage, &h);
    {
    S8_REQUIRE(rc == 0 && h != nullptr, rc != 0 ? rc : -ENOMEM,
               "slot anon host create");
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        rc = h->ops->chunk_load_or_found(h, i * kPage, &c);
        S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                   "slot anon load");
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        fill_runtime_pattern(p, static_cast<uint8_t>(0x31 + i));
        sums[i] = page_checksum(p);
        ummu_chunk_put(h, c, 0);
        {
            spinlock_interrupt_about_guard g(h->lock);
            chunk* live = content_host_tree(h)->pages.find(i * kPage);
            if (live != nullptr) chunk_clear_accessed(live);
        }
    }
    S8_REQUIRE(st->free_slots() >= kStressSlotsUsable,
               -EIO, "slot storage has usable capacity");
    const uint64_t free_initial = st->free_slots();
    const uint64_t sw0 = st->swapped_chunks();
    vm_stat_snapshot v0{};
    vm_stat_snapshot_read(&v0);

    content_mem_wiring_result r1{};
    const int wrc1 = h->ops->mem_wiring(h, 64, &r1);
    S8_REQUIRE(wrc1 == -ENOMEM &&
               r1.reclaimed_pages == static_cast<uint32_t>(free_initial) &&
               free_initial == kStressSlotsUsable,
               wrc1 < 0 ? wrc1 : -EIO, "slot exhaustion swapout boundary");
    S8_REQUIRE(st->free_slots() == 0 &&
               st->swapped_chunks() - sw0 == kStressSlotsUsable,
               -EIO, "slot storage exhausted counters");
    uint32_t swapped = 0, resident = 0;
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c = content_host_tree(h)->pages.find(i * kPage);
        }
        S8_REQUIRE(c != nullptr, -EIO, "slot chunk present");
        if (c->state() == ummu::chunk_state::swapped) {
            ++swapped;
        } else {
            S8_REQUIRE(c->state() == ummu::chunk_state::resident &&
                       c->real_address != 0 && c->pin_count == 0 &&
                       c->map_count == 0 &&
                       !c->has_flag(ummu::chunk_flags::kOnDma),
                       -EIO, "slot boundary no half-swapout state");
            ++resident;
        }
    }
    S8_REQUIRE(swapped == kStressSlotsUsable &&
               resident == kPages - kStressSlotsUsable,
               -EIO, "slot boundary counts swapped/resident");
    vm_stat_snapshot v1{};
    vm_stat_snapshot_read(&v1);
    S8_REQUIRE(v1.pswpout_pages - v0.pswpout_pages == kStressSlotsUsable &&
               v1.kswapd_steal_pages - v0.kswapd_steal_pages ==
                   kStressSlotsUsable,
               -EIO, "slot pswpout/steal deltas");
    S8_REQUIRE(v1.swap_free_pages + kStressSlotsUsable == v0.swap_free_pages,
               -EIO, "slot SwapFree delta == usable slots");
    swap_reconcile_result rr{};
    rc = swap_global_reconcile(&rr);
    S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
               "slot reconcile exhausted");

    /* 剩余 resident 页数据仍完好 */
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c = content_host_tree(h)->pages.find(i * kPage);
        }
        if (c != nullptr && c->state() == ummu::chunk_state::resident) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            S8_REQUIRE(page_checksum(p) == sums[i], -EIO,
                       "slot resident data intact");
        }
    }

    /* 再尝试：0 回收、计数零漂移 */
    content_mem_wiring_result r2{};
    const int wrc2 = h->ops->mem_wiring(h, 8, &r2);
    S8_REQUIRE(wrc2 == -ENOMEM && r2.reclaimed_pages == 0,
               wrc2 < 0 ? wrc2 : -EIO, "slot retry reclaims 0");
    vm_stat_snapshot v2{};
    vm_stat_snapshot_read(&v2);
    S8_REQUIRE(v2.pswpout_pages == v1.pswpout_pages &&
               v2.kswapd_steal_pages == v1.kswapd_steal_pages &&
               st->swapped_chunks() - sw0 == kStressSlotsUsable &&
               st->free_slots() == 0,
               -EIO, "slot retry zero counter drift");
    rc = swap_global_reconcile(&rr);
    S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
               "slot reconcile after retry");

    /* 换入 3 页还槽 → 回收恢复，恰好用掉 3 槽 */
    for (uint32_t i = 0; i < 3; ++i) {
        chunk* c = nullptr;
        rc = h->ops->chunk_load_or_found(h, i * kPage, &c);
        S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                   "slot swapin to free slots");
        const uint8_t* p = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        S8_REQUIRE(page_checksum(p) == sums[i], -EIO,
                   "slot swapin data match");
        ummu_chunk_put(h, c, 0);
    }
    S8_REQUIRE(st->free_slots() == 3, -EIO, "slot free_slots 3");
    for (uint32_t i = 0; i < kPages; ++i) {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* live = content_host_tree(h)->pages.find(i * kPage);
        if (live != nullptr) chunk_clear_accessed(live);
    }
    content_mem_wiring_result r3{};
    const int wrc3 = h->ops->mem_wiring(h, 4, &r3);
    S8_REQUIRE(wrc3 == -ENOMEM && r3.reclaimed_pages == 3,
               wrc3 < 0 ? wrc3 : -EIO, "slot resume reclaim 3");
    S8_REQUIRE(st->free_slots() == 0 &&
               st->swapped_chunks() - sw0 == kStressSlotsUsable,
               -EIO, "slot resumed exhausted again");
    rc = swap_global_reconcile(&rr);
    S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
               "slot reconcile resumed");

    /* 全部换入校验和一致（清理） */
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        rc = h->ops->chunk_load_or_found(h, i * kPage, &c);
        S8_REQUIRE(rc == 0 && c != nullptr, rc != 0 ? rc : -EIO,
                   "slot final swapin");
        const uint8_t* p = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        S8_REQUIRE(page_checksum(p) == sums[i], -EIO,
                   "slot final data match");
        ummu_chunk_put(h, c, 0);
    }
    S8_REQUIRE(st->swapped_chunks() == sw0, -EIO,
               "slot storage drained");
    out.print(klog::level::INFO,
              "swapstress: slot_exhaustion ok (49 slots, 7 resident, resume)\n");
    rc = 0;

    }
cleanup:
    if (h != nullptr) ummu_host_put(h);
    return rc;
}

int runtime_stress_borrow(swap_storage_t* st, exec_log_slice& out)
{
    int rc = 0;
    vfs_view_t* view = nullptr;
    vfsmount_t* root = nullptr;
    inode_t* root_ino = nullptr;
    file_t* f = nullptr;
    inode_t* src = nullptr;
    content_host_t* ph = nullptr;
    AddressSpace* as = nullptr;
    ummu_interval_t* iv = nullptr;
    static uint8_t pat[4][kPage];
    static uint8_t rbuf[kPage];

    view = vfs_view_create();
    {
    S8_REQUIRE(view != nullptr, -ENOMEM, "borrow view create");
    tmpfs_mount_opts_t opts{ 256, 64 };
    rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    S8_REQUIRE(rc == 0 && root != nullptr, rc != 0 ? rc : -EIO,
               "borrow mount tmpfs");
    root_ino = root->mnt_sb->s_root->d_inode;
    rc = vfs_open(view, {nullptr, "/s8borrow"}, {O_CREAT | O_RDWR, 0644}, &f);
    S8_REQUIRE(rc == 0 && f != nullptr, rc != 0 ? rc : -EIO,
               "borrow create source");
    src = f->f_inode;
    for (uint32_t i = 0; i < 4; ++i) {
        fill_runtime_pattern(pat[i], static_cast<uint8_t>(0x17 + i * 9));
        int64_t wr = tmpfs_pages_write(src, i * kPage, pat[i], kPage);
        S8_REQUIRE(wr == static_cast<int64_t>(kPage),
                   wr < 0 ? static_cast<int>(wr) : -EIO,
                   "borrow write source page");
    }
    for (uint32_t i = 0; i < 4; ++i) {
        spinlock_interrupt_about_guard g(src->host.lock);
        chunk* live = content_host_tree(&src->host)->pages.find(i * kPage);
        if (live != nullptr) chunk_clear_accessed(live);
    }
    rc = vfs_private_file_create(src, {0, 4 * kPage, 4 * kPage},
                                 PRIVATE_FILE_USER_MAP, &ph);
    S8_REQUIRE(rc == 0 && ph != nullptr, rc != 0 ? rc : -ENOMEM,
               "borrow private host create");
    as = new AddressSpace();
    S8_REQUIRE(as != nullptr, -ENOMEM, "borrow AddressSpace alloc");
    rc = as->second_stage_init();
    S8_REQUIRE(rc == 0, rc, "borrow AS init");
    process_vm_table vm{};
    vm.address_space = as;
    const uint64_t vbase = 0x600000;
    rc = ummu_interval_create(vbase, 1, runtime_ro_prot(), &iv);
    S8_REQUIRE(rc == 0 && iv != nullptr, rc != 0 ? rc : -ENOMEM,
               "borrow interval create");
    iv->owner_slot = &vm;
    rc = ummu_bind(iv, ph, vbase, kPage, 0);
    S8_REQUIRE(rc == 0, rc, "borrow bind private ro");
    ummu_faultin_req req{};
    req.as = as;
    req.host = ph;
    req.vbase = vbase;
    req.bytes = kPage;
    req.host_off = 0;
    req.vend = vbase + kPage;
    req.vaddr = vbase;
    req.prot = runtime_ro_prot();
    req.write_fault = false;
    rc = ummu_faultin_page(&req, nullptr);
    S8_REQUIRE(rc == 0, rc, "borrow RO faultin alias");
    chunk* alias = nullptr;
    chunk* src0 = nullptr;
    {
        spinlock_interrupt_about_guard g(ph->lock);
        alias = content_host_tree(ph)->pages.find(0);
    }
    {
        spinlock_interrupt_about_guard g(src->host.lock);
        src0 = content_host_tree(&src->host)->pages.find(0);
    }
    S8_REQUIRE(alias != nullptr &&
               alias->state() == ummu::chunk_state::borrowed &&
               alias->map_count == 1 && src0 != nullptr &&
               src0->borrow_count == 1,
               -EIO, "borrow alias/borrow_count state");
    phyaddr_t pa_chk = 0;
    S8_REQUIRE(as->vaddr_to_paddr(vbase, &pa_chk) == 0,
               -EIO, "borrow alias PTE present");
    for (uint32_t i = 0; i < 4; ++i) {
        spinlock_interrupt_about_guard g(src->host.lock);
        chunk* live = content_host_tree(&src->host)->pages.find(i * kPage);
        if (live != nullptr) chunk_clear_accessed(live);
    }

    content_mem_wiring_result r1{};
    rc = src->host.ops->mem_wiring(&src->host, 2, &r1);
    S8_REQUIRE(rc == 0 && r1.reclaimed_pages == 2, rc != 0 ? rc : -EIO,
               "borrow normal pages first");
    S8_REQUIRE(src0->state() == ummu::chunk_state::resident &&
               src0->borrow_count == 1 &&
               alias->state() == ummu::chunk_state::borrowed &&
               as->vaddr_to_paddr(vbase, &pa_chk) == 0,
               -EIO, "borrow source deferred with alias intact");
    content_mem_wiring_result r2{};
    rc = src->host.ops->mem_wiring(&src->host, 1, &r2);
    S8_REQUIRE(rc == 0 && r2.reclaimed_pages == 1, rc != 0 ? rc : -EIO,
               "borrow third normal page");
    S8_REQUIRE(src0->state() == ummu::chunk_state::resident &&
               src0->borrow_count == 1,
               -EIO, "borrow source still deferred");
    const uint64_t sw_before = st->swapped_chunks();
    content_mem_wiring_result r3{};
    rc = src->host.ops->mem_wiring(&src->host, 1, &r3);
    S8_REQUIRE(rc == 0 && r3.reclaimed_pages == 1, rc != 0 ? rc : -EIO,
               "borrow source reclaimed last");
    S8_REQUIRE(src0->state() == ummu::chunk_state::swapped &&
               src0->borrow_count == 0 &&
               !src0->has_flag(ummu::chunk_flags::kOnDma),
               -EIO, "borrow source SWAPPED");
    S8_REQUIRE(st->swapped_chunks() - sw_before == 1,
               -EIO, "borrow storage swapped source");
    {
        spinlock_interrupt_about_guard g(ph->lock);
        alias = content_host_tree(ph)->pages.find(0);
    }
    S8_REQUIRE(alias == nullptr, -EIO, "borrow alias record removed");
    S8_REQUIRE(as->vaddr_to_paddr(vbase, &pa_chk) != 0,
               -EIO, "borrow no dangling alias PTE");
    swap_reconcile_result rr{};
    rc = swap_global_reconcile(&rr);
    S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
               "borrow reconcile after swapout");

    /* private 读回退播种 + 源页换入数据一致 */
    chunk* pc = nullptr;
    rc = ph->ops->chunk_load_or_found_ro(ph, 0, &pc);
    S8_REQUIRE(rc == 0 && pc != nullptr, rc != 0 ? rc : -EIO,
               "borrow private fallback read");
    S8_REQUIRE(pc->state() == ummu::chunk_state::resident &&
               chunk_borrow_source(*pc) == nullptr &&
               __builtin_memcmp(reinterpret_cast<const void*>(
                   static_cast<uintptr_t>(PHYACC_VA(pc->real_address))),
                   pat[0], kPage) == 0,
               -EIO, "borrow fallback data match");
    ummu_chunk_put(ph, pc, 0);
    S8_REQUIRE(src0->state() == ummu::chunk_state::resident,
               -EIO, "borrow source swapped in by read_kernel");
    for (uint32_t i = 0; i < 4; ++i) {
        int64_t rd = tmpfs_pages_read(src, i * kPage, rbuf, kPage);
        S8_REQUIRE(rd == static_cast<int64_t>(kPage) &&
                   __builtin_memcmp(rbuf, pat[i], kPage) == 0,
                   rd < 0 ? static_cast<int>(rd) : -EIO,
                   "borrow source data consistency");
    }
    rc = swap_global_reconcile(&rr);
    S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
               "borrow reconcile after swapin");
    out.print(klog::level::INFO,
              "swapstress: borrowed_source_last_reclaim ok\n");
    rc = 0;

    }
cleanup:
    if (iv != nullptr) {
        (void)ummu_unbind_all(iv);
        (void)ummu_interval_destroy(iv);
    }
    if (as != nullptr) {
        as->purge_pcid_caches_before_destroy();
        delete as;
    }
    if (ph != nullptr) ummu_host_put(ph);
    if (f != nullptr) vfs_file_put(f);
    if (view != nullptr && root != nullptr && root_ino != nullptr) {
        (void)vfs_truncate(view, nullptr, "/s8borrow", 0);
        (void)vfs_unlink(view, nullptr, "/s8borrow");
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
    }
    if (view != nullptr) vfs_view_put(view);
    return rc;
}

/* ── 共享 tmpfs 多岛 + teardown 并发（runtime kthread）── */
struct s8_teardown_ctx {
    inode_t* ino = nullptr;
    AddressSpace* as = nullptr;
    ummu_interval_t* iv = nullptr;
    uint64_t vbase = 0;
    uint32_t expected_sum = 0;
    uint32_t ready = 0;
    uint32_t go = 0;
    uint32_t ok = 0;
    uint32_t fail = 0;
    uint32_t bad = 0;
};
s8_teardown_ctx g_s8_td_ctx;

void* s8_teardown_worker(void*, void*, void*, void*, void*)
{
    s8_teardown_ctx* c = &g_s8_td_ctx;
    __atomic_add_fetch(&c->ready, 1u, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&c->go, __ATOMIC_ACQUIRE) == 0)
        kthread_sleep_hres(100);

    ummu_faultin_req req{};
    req.as = c->as;
    req.host = &c->ino->host;
    req.vbase = c->vbase;
    req.bytes = kPage;
    req.host_off = 0;
    req.vend = c->vbase + kPage;
    req.vaddr = c->vbase;
    req.prot = runtime_prot();
    req.write_fault = false;
    if (ummu_faultin_page(&req, nullptr) != 0) {
        __atomic_add_fetch(&c->fail, 1u, __ATOMIC_RELAXED);
        return nullptr;
    }
    chunk* ch = nullptr;
    {
        spinlock_interrupt_about_guard g(c->ino->host.lock);
        ch = content_host_tree(&c->ino->host)->pages.find(0);
    }
    if (ch == nullptr || ch->state() != ummu::chunk_state::resident ||
        ch->real_address == 0 ||
        page_checksum(reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(ch->real_address)))) !=
            c->expected_sum) {
        __atomic_add_fetch(&c->bad, 1u, __ATOMIC_RELAXED);
    }
    /* 模拟进程 teardown：置 dying → 撤本 interval PTE → teardown →
     * drain 回收引用 → purge/delete AS。 */
    c->as->as_begin_destroy();
    ummu_unmap_result ur{};
    int drc = ummu_interval_unmap_range(c->as, c->iv, c->vbase,
                                        c->vbase + kPage, &ur);
    int trc = ummu_interval_teardown(c->iv);
    c->iv = nullptr;
    if (drc < 0 || trc < 0) {
        __atomic_add_fetch(&c->fail, 1u, __ATOMIC_RELAXED);
        return nullptr;
    }
    while (c->as->as_reclaim_refs() != 0) kthread_yield();
    c->as->purge_pcid_caches_before_destroy();
    delete c->as;
    c->as = nullptr;
    __atomic_add_fetch(&c->ok, 1u, __ATOMIC_RELEASE);
    return nullptr;
}

int runtime_stress_shared_teardown(swap_storage_t* st, exec_log_slice& out)
{
    int rc = 0;
    vfs_view_t* view = nullptr;
    vfsmount_t* root = nullptr;
    inode_t* root_ino = nullptr;
    file_t* f = nullptr;
    inode_t* ino = nullptr;
    static uint8_t wbuf[kPage];
    AddressSpace* as[2] = {nullptr, nullptr};
    ummu_interval_t* iv[2] = {nullptr, nullptr};
    const uint64_t vbase[2] = { 0x800000, 0x880000 };
    process_vm_table vm[2];
    process_vm_table td_vm;

    view = vfs_view_create();
    {
    S8_REQUIRE(view != nullptr, -ENOMEM, "shared view create");
    tmpfs_mount_opts_t opts{ 256, 64 };
    rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    S8_REQUIRE(rc == 0 && root != nullptr, rc != 0 ? rc : -EIO,
               "shared mount tmpfs");
    root_ino = root->mnt_sb->s_root->d_inode;
    rc = vfs_open(view, {nullptr, "/s8sh"}, {O_CREAT | O_RDWR, 0644}, &f);
    S8_REQUIRE(rc == 0 && f != nullptr, rc != 0 ? rc : -EIO,
               "shared create file");
    ino = f->f_inode;

    for (uint32_t i = 0; i < 2; ++i) {
        as[i] = new AddressSpace();
        S8_REQUIRE(as[i] != nullptr, -ENOMEM, "shared AS alloc");
        rc = as[i]->second_stage_init();
        S8_REQUIRE(rc == 0, rc, "shared AS init");
        rc = ummu_interval_create(vbase[i], 1, runtime_prot(), &iv[i]);
        S8_REQUIRE(rc == 0 && iv[i] != nullptr, rc != 0 ? rc : -ENOMEM,
                   "shared interval create");
        vm[i].address_space = as[i];
        iv[i]->owner_slot = &vm[i];
        rc = ummu_bind(iv[i], &ino->host, vbase[i], kPage, 0);
        S8_REQUIRE(rc == 0, rc, "shared bind stable island");
    }

    for (uint32_t round = 0; round < 3; ++round) {
        fill_runtime_pattern(wbuf, static_cast<uint8_t>(0x29 + round * 17));
        const uint32_t sum = page_checksum(wbuf);
        int64_t wr = tmpfs_pages_write(ino, 0, wbuf, kPage);
        S8_REQUIRE(wr == static_cast<int64_t>(kPage),
                   wr < 0 ? static_cast<int>(wr) : -EIO,
                   "shared write page");
        for (uint32_t i = 0; i < 2; ++i) {
            ummu_faultin_req req{};
            req.as = as[i];
            req.host = &ino->host;
            req.vbase = vbase[i];
            req.bytes = kPage;
            req.host_off = 0;
            req.vend = vbase[i] + kPage;
            req.vaddr = vbase[i];
            req.prot = runtime_prot();
            req.write_fault = false;
            rc = ummu_faultin_page(&req, nullptr);
            S8_REQUIRE(rc == 0, rc, "shared stable faultin");
            phyaddr_t pa = 0;
            S8_REQUIRE(as[i]->vaddr_to_paddr(vbase[i], &pa) == 0,
                       -EIO, "shared stable PTE present");
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* c = content_host_tree(&ino->host)->pages.find(0);
            if (c != nullptr) chunk_clear_accessed(c);
        }
        content_mem_wiring_result res{};
        rc = ino->host.ops->mem_wiring(&ino->host, 1, &res);
        S8_REQUIRE(rc == 0 && res.reclaimed_pages == 1, rc != 0 ? rc : -EIO,
                   "shared swapout before concurrent swapin");
        for (uint32_t i = 0; i < 2; ++i) {
            phyaddr_t pa = 0;
            S8_REQUIRE(as[i]->vaddr_to_paddr(vbase[i], &pa) != 0,
                       -EIO, "shared stable PTE cleared on swapout");
        }

        /* 第三岛：参与的并发换入，并同时执行 teardown。 */
        AddressSpace* td_as = new AddressSpace();
        S8_REQUIRE(td_as != nullptr, -ENOMEM, "teardown AS alloc");
        rc = td_as->second_stage_init();
        S8_REQUIRE(rc == 0, rc, "teardown AS init");
        td_vm.address_space = td_as;
        ummu_interval_t* td_iv = nullptr;
        const uint64_t td_vbase = 0x900000;
        rc = ummu_interval_create(td_vbase, 1, runtime_prot(), &td_iv);
        S8_REQUIRE(rc == 0 && td_iv != nullptr, rc != 0 ? rc : -ENOMEM,
                   "teardown interval create");
        td_iv->owner_slot = &td_vm;
        rc = ummu_bind(td_iv, &ino->host, td_vbase, kPage, 0);
        S8_REQUIRE(rc == 0, rc, "teardown bind island");

        rt_shared_ctx_t* c = &g_rt_shared_ctx;
        c->ino = ino;
        c->n = 2;
        c->ready = 0;
        c->go = 0;
        c->ok = 0;
        c->fail = 0;
        c->bad = 0;
        c->expected_sum = sum;
        c->prot = runtime_prot();
        for (uint32_t i = 0; i < 2; ++i) {
            c->as[i] = as[i];
            c->iv[i] = iv[i];
            c->vbase[i] = vbase[i];
        }
        s8_teardown_ctx* td = &g_s8_td_ctx;
        td->ino = ino;
        td->as = td_as;
        td->iv = td_iv;
        td->vbase = td_vbase;
        td->expected_sum = sum;
        td->ready = 0;
        td->go = 0;
        td->ok = 0;
        td->fail = 0;
        td->bad = 0;

        const uint64_t in0 = st->swap_in_pages();
        uint64_t tids[3] = { INVALID_TID, INVALID_TID, INVALID_TID };
        uint32_t spawned = 0;
        bool spawn_failed = false;
        const uint32_t ncpu = logical_processor_count ?
                              logical_processor_count : 1;
        for (uint32_t i = 0; i < 2; ++i) {
            kthread_creating_package pkg{};
            pkg.func_raw = reinterpret_cast<uint64_t>(&rt_shared_worker);
            pkg.args[0] = static_cast<uint64_t>(i);
            pkg.launch_pid = i % ncpu;
            pkg.name = "s8_shared";
            pkg.launch_flags = Scheduler::LAUNCH_PREEMPT;
            int src_err = 0;
            const uint64_t tid = creat_kthread(&pkg, &src_err);
            if (tid == INVALID_TID || src_err < 0) {
                spawn_failed = true;
                break;
            }
            tids[spawned++] = tid;
        }
        if (!spawn_failed) {
            kthread_creating_package pkg{};
            pkg.func_raw = reinterpret_cast<uint64_t>(&s8_teardown_worker);
            pkg.args[0] = 0;
            pkg.launch_pid = spawned % ncpu;
            pkg.name = "s8_teardown";
            pkg.launch_flags = Scheduler::LAUNCH_PREEMPT;
            int src_err = 0;
            const uint64_t tid = creat_kthread(&pkg, &src_err);
            if (tid == INVALID_TID || src_err < 0) spawn_failed = true;
            else tids[spawned++] = tid;
        }
        if (spawn_failed) {
            __atomic_store_n(&c->go, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&td->go, 1u, __ATOMIC_RELEASE);
            for (uint32_t i = 0; i < spawned; ++i)
                (void)rt_join_kthread(tids[i]);
            rc = -EIO;
            goto cleanup;
        }
        for (int spin = 0; spin < 40000; ++spin) {
            if (__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) >= 2 &&
                __atomic_load_n(&td->ready, __ATOMIC_ACQUIRE) >= 1)
                break;
            kthread_sleep_hres(100);
        }
        S8_REQUIRE(__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) >= 2 &&
                   __atomic_load_n(&td->ready, __ATOMIC_ACQUIRE) >= 1,
                   -ETIMEDOUT, "shared workers ready");
        __atomic_store_n(&c->go, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&td->go, 1u, __ATOMIC_RELEASE);
        bool joined = true;
        for (uint32_t i = 0; i < spawned; ++i) {
            if (!rt_join_kthread(tids[i])) joined = false;
        }
        S8_REQUIRE(joined, -ETIMEDOUT, "shared workers joined");
        S8_REQUIRE(__atomic_load_n(&c->ok, __ATOMIC_ACQUIRE) == 2 &&
                   __atomic_load_n(&c->fail, __ATOMIC_RELAXED) == 0 &&
                   __atomic_load_n(&c->bad, __ATOMIC_RELAXED) == 0,
                   -EIO, "shared stable islands faultin ok");
        S8_REQUIRE(__atomic_load_n(&td->ok, __ATOMIC_ACQUIRE) == 1 &&
                   __atomic_load_n(&td->fail, __ATOMIC_RELAXED) == 0 &&
                   __atomic_load_n(&td->bad, __ATOMIC_RELAXED) == 0 &&
                   td->as == nullptr,
                   -EIO, "shared teardown island raced and cleaned ok");
        S8_REQUIRE(st->swap_in_pages() - in0 == 1,
                   -EIO, "shared single swapin commit for 3 islands");
        for (uint32_t i = 0; i < 2; ++i) {
            phyaddr_t pa = 0;
            S8_REQUIRE(as[i]->vaddr_to_paddr(vbase[i], &pa) == 0,
                       -EIO, "shared stable PTE restored");
        }
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            chunk* ch = content_host_tree(&ino->host)->pages.find(0);
            S8_REQUIRE(ch != nullptr &&
                       ch->state() == ummu::chunk_state::resident &&
                       page_checksum(reinterpret_cast<const uint8_t*>(
                           static_cast<uintptr_t>(PHYACC_VA(
                               ch->real_address)))) == sum,
                       -EIO, "shared page resident checksum consistent");
        }
        S8_REQUIRE(st->swapped_chunks() == 0, -EIO,
                   "shared storage swapped_chunks 0");
        swap_reconcile_result rr{};
        rc = swap_global_reconcile(&rr);
        S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
                   "shared reconcile after round");
    }
    out.print(klog::level::INFO,
              "swapstress: shared_tmpfs_teardown rounds=3 ok\n");
    rc = 0;

    }
cleanup:
    if (iv[0] != nullptr) {
        (void)ummu_unbind_all(iv[0]);
        (void)ummu_interval_destroy(iv[0]);
    }
    if (iv[1] != nullptr) {
        (void)ummu_unbind_all(iv[1]);
        (void)ummu_interval_destroy(iv[1]);
    }
    for (uint32_t i = 0; i < 2; ++i) {
        if (as[i] != nullptr) {
            as[i]->purge_pcid_caches_before_destroy();
            delete as[i];
        }
    }
    if (f != nullptr) vfs_file_put(f);
    if (view != nullptr && root != nullptr && root_ino != nullptr) {
        (void)vfs_truncate(view, nullptr, "/s8sh", 0);
        (void)vfs_unlink(view, nullptr, "/s8sh");
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
    }
    if (view != nullptr) vfs_view_put(view);
    return rc;
}

/* ── 并发读写 vs 持续换出/换入（多核 kthread）── */
struct s8_race_writer_ctx {
    inode_t* ino = nullptr;
    uint32_t idx = 0;
    uint32_t rounds = 24;
    uint32_t ready = 0;
    uint32_t go = 0;
    uint32_t done = 0;
    uint32_t ok = 0;
    uint32_t fail = 0;
    uint32_t last_seed = 0;
};
struct s8_race_reclaim_ctx {
    inode_t* ino = nullptr;
    uint32_t ready = 0;
    uint32_t go = 0;
    uint32_t attempts = 0;
    uint32_t reclaimed = 0;
    uint32_t errors = 0;
};
s8_race_writer_ctx g_s8_rw[2];
s8_race_reclaim_ctx g_s8_rr_ctx;
uint8_t g_s8_rw_buf[2][kPage];
uint8_t g_s8_rr_buf[2][kPage];

void* s8_race_writer_worker(void* a0, void*, void*, void*, void*)
{
    const uint32_t idx = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(a0));
    s8_race_writer_ctx* c = &g_s8_rw[idx];
    __atomic_add_fetch(&c->ready, 1u, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&c->go, __ATOMIC_ACQUIRE) == 0)
        kthread_sleep_hres(100);
    for (uint32_t r = 0; r < c->rounds; ++r) {
        const uint8_t seed = static_cast<uint8_t>(
            0x41 + idx * 13 + (r * 7) % 200);
        fill_runtime_pattern(g_s8_rw_buf[idx], seed);
        const int64_t wr = tmpfs_pages_write(c->ino, idx * kPage,
                                             g_s8_rw_buf[idx], kPage);
        if (wr != static_cast<int64_t>(kPage)) {
            __atomic_add_fetch(&c->fail, 1u, __ATOMIC_RELAXED);
            break;
        }
        const int64_t rd = tmpfs_pages_read(c->ino, idx * kPage,
                                            g_s8_rr_buf[idx], kPage);
        if (rd != static_cast<int64_t>(kPage) ||
            __builtin_memcmp(g_s8_rr_buf[idx], g_s8_rw_buf[idx],
                             kPage) != 0) {
            __atomic_add_fetch(&c->fail, 1u, __ATOMIC_RELAXED);
            break;
        }
        c->last_seed = seed;
        __atomic_add_fetch(&c->ok, 1u, __ATOMIC_RELEASE);
        kthread_sleep_hres(1000);
    }
    __atomic_store_n(&c->done, 1u, __ATOMIC_RELEASE);
    return nullptr;
}

void* s8_race_reclaim_worker(void*, void*, void*, void*, void*)
{
    s8_race_reclaim_ctx* c = &g_s8_rr_ctx;
    __atomic_add_fetch(&c->ready, 1u, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&c->go, __ATOMIC_ACQUIRE) == 0)
        kthread_sleep_hres(100);
    for (;;) {
        const bool done =
            __atomic_load_n(&g_s8_rw[0].done, __ATOMIC_ACQUIRE) != 0 &&
            __atomic_load_n(&g_s8_rw[1].done, __ATOMIC_ACQUIRE) != 0;
        if (done) break;
        for (uint32_t i = 0; i < 2; ++i) {
            spinlock_interrupt_about_guard g(c->ino->host.lock);
            chunk* ch = content_host_tree(&c->ino->host)->pages.find(
                i * kPage);
            if (ch != nullptr) chunk_clear_accessed(ch);
        }
        content_mem_wiring_result res{};
        const int rc = c->ino->host.ops->mem_wiring(&c->ino->host, 1, &res);
        ++c->attempts;
        if (rc < 0) {
            ++c->errors;
            break;
        }
        if (res.reclaimed_pages > 0) c->reclaimed += res.reclaimed_pages;
        if (c->attempts > 200000) break;
        kthread_yield();
    }
    return nullptr;
}

int runtime_stress_concurrent_race(swap_storage_t* st, exec_log_slice& out)
{
    int rc = 0;
    vfs_view_t* view = nullptr;
    vfsmount_t* root = nullptr;
    inode_t* root_ino = nullptr;
    file_t* f = nullptr;
    inode_t* ino = nullptr;
    static uint8_t init_buf[kPage];

    view = vfs_view_create();
    {
    S8_REQUIRE(view != nullptr, -ENOMEM, "race view create");
    tmpfs_mount_opts_t opts{ 256, 64 };
    rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    S8_REQUIRE(rc == 0 && root != nullptr, rc != 0 ? rc : -EIO,
               "race mount tmpfs");
    root_ino = root->mnt_sb->s_root->d_inode;
    rc = vfs_open(view, {nullptr, "/s8race"}, {O_CREAT | O_RDWR, 0644}, &f);
    S8_REQUIRE(rc == 0 && f != nullptr, rc != 0 ? rc : -EIO,
               "race create file");
    ino = f->f_inode;
    fill_runtime_pattern(init_buf, 0x11);
    int64_t wr = tmpfs_pages_write(ino, 0, init_buf, kPage);
    S8_REQUIRE(wr == static_cast<int64_t>(kPage),
               wr < 0 ? static_cast<int>(wr) : -EIO,
               "race init page0");
    wr = tmpfs_pages_write(ino, kPage, init_buf, kPage);
    S8_REQUIRE(wr == static_cast<int64_t>(kPage),
               wr < 0 ? static_cast<int>(wr) : -EIO,
               "race init page1");

    for (uint32_t i = 0; i < 2; ++i) {
        g_s8_rw[i] = s8_race_writer_ctx{};
        g_s8_rw[i].ino = ino;
        g_s8_rw[i].idx = i;
        g_s8_rw[i].rounds = 24;
    }
    g_s8_rr_ctx = s8_race_reclaim_ctx{};
    g_s8_rr_ctx.ino = ino;

    const uint32_t ncpu = logical_processor_count ?
                          logical_processor_count : 1;
    uint64_t tids[3] = { INVALID_TID, INVALID_TID, INVALID_TID };
    uint32_t spawned = 0;
    bool spawn_failed = false;
    for (uint32_t i = 0; i < 2; ++i) {
        kthread_creating_package pkg{};
        pkg.func_raw = reinterpret_cast<uint64_t>(&s8_race_writer_worker);
        pkg.args[0] = static_cast<uint64_t>(i);
        pkg.launch_pid = i % ncpu;
        pkg.name = "s8_race_w";
        pkg.launch_flags = Scheduler::LAUNCH_PREEMPT;
        int src_err = 0;
        const uint64_t tid = creat_kthread(&pkg, &src_err);
        if (tid == INVALID_TID || src_err < 0) {
            spawn_failed = true;
            break;
        }
        tids[spawned++] = tid;
    }
    if (!spawn_failed) {
        kthread_creating_package pkg{};
        pkg.func_raw = reinterpret_cast<uint64_t>(&s8_race_reclaim_worker);
        pkg.args[0] = 0;
        pkg.launch_pid = spawned % ncpu;
        pkg.name = "s8_race_r";
        pkg.launch_flags = Scheduler::LAUNCH_PREEMPT;
        int src_err = 0;
        const uint64_t tid = creat_kthread(&pkg, &src_err);
        if (tid == INVALID_TID || src_err < 0) spawn_failed = true;
        else tids[spawned++] = tid;
    }
    if (spawn_failed) {
        for (uint32_t i = 0; i < 2; ++i)
            __atomic_store_n(&g_s8_rw[i].go, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_s8_rr_ctx.go, 1u, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < spawned; ++i)
            (void)rt_join_kthread(tids[i]);
        rc = -EIO;
        goto cleanup;
    }
    for (int spin = 0; spin < 40000; ++spin) {
        if (__atomic_load_n(&g_s8_rw[0].ready, __ATOMIC_ACQUIRE) >= 1 &&
            __atomic_load_n(&g_s8_rw[1].ready, __ATOMIC_ACQUIRE) >= 1 &&
            __atomic_load_n(&g_s8_rr_ctx.ready, __ATOMIC_ACQUIRE) >= 1)
            break;
        kthread_sleep_hres(100);
    }
    S8_REQUIRE(__atomic_load_n(&g_s8_rw[0].ready, __ATOMIC_ACQUIRE) >= 1 &&
               __atomic_load_n(&g_s8_rw[1].ready, __ATOMIC_ACQUIRE) >= 1 &&
               __atomic_load_n(&g_s8_rr_ctx.ready, __ATOMIC_ACQUIRE) >= 1,
               -ETIMEDOUT, "race workers ready");
    const uint64_t in0 = st->swap_in_pages();
    const uint64_t out0 = st->swap_out_pages();
    __atomic_store_n(&g_s8_rw[0].go, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_s8_rw[1].go, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_s8_rr_ctx.go, 1u, __ATOMIC_RELEASE);
    bool joined = true;
    for (uint32_t i = 0; i < spawned; ++i) {
        if (!rt_join_kthread(tids[i])) joined = false;
    }
    S8_REQUIRE(joined, -ETIMEDOUT, "race workers joined");
    S8_REQUIRE(__atomic_load_n(&g_s8_rw[0].fail, __ATOMIC_RELAXED) == 0 &&
               __atomic_load_n(&g_s8_rw[1].fail, __ATOMIC_RELAXED) == 0 &&
               g_s8_rw[0].ok == g_s8_rw[0].rounds &&
               g_s8_rw[1].ok == g_s8_rw[1].rounds,
               -EIO, "race writers no lost write / checksum mismatch");
    S8_REQUIRE(g_s8_rr_ctx.errors == 0,
               -EIO, "race reclaim path no errors");
    S8_REQUIRE(g_s8_rr_ctx.reclaimed > 0,
               -EIO, "race reclaim really swapped pages during writes");
    S8_REQUIRE(st->swap_out_pages() - out0 >= g_s8_rr_ctx.reclaimed &&
               st->swap_in_pages() - in0 >= 1,
               -EIO, "race storage swapout/swapin observed");

    /* 最终读回：被换出的页被动换入，内容为最后写入的 seed。 */
    for (uint32_t i = 0; i < 2; ++i) {
        const int64_t rd = tmpfs_pages_read(ino, i * kPage,
                                            g_s8_rr_buf[i], kPage);
        S8_REQUIRE(rd == static_cast<int64_t>(kPage),
                   rd < 0 ? static_cast<int>(rd) : -EIO,
                   "race final read");
        fill_runtime_pattern(init_buf,
            static_cast<uint8_t>(g_s8_rw[i].last_seed));
        S8_REQUIRE(__builtin_memcmp(g_s8_rr_buf[i], init_buf, kPage) == 0,
                   -EIO, "race final data consistent");
    }
    S8_REQUIRE(st->swapped_chunks() == 0,
               -EIO, "race swapped_chunks drained after final read");
    swap_reconcile_result rr{};
    rc = swap_global_reconcile(&rr);
    S8_REQUIRE(rc == 0 && rr.ok, rc != 0 ? rc : -EIO,
               "race reconcile");
    out.print(klog::level::INFO,
              "swapstress: concurrent_race rounds=48 swaps=%u in=%llu out=%llu ok\n",
              (unsigned)g_s8_rr_ctx.reclaimed,
              (unsigned long long)(st->swap_in_pages() - in0),
              (unsigned long long)(st->swap_out_pages() - out0));
    rc = 0;

    }
cleanup:
    if (f != nullptr) vfs_file_put(f);
    if (view != nullptr && root != nullptr && root_ino != nullptr) {
        (void)vfs_truncate(view, nullptr, "/s8race", 0);
        (void)vfs_unlink(view, nullptr, "/s8race");
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
    }
    if (view != nullptr) vfs_view_put(view);
    return rc;
}

#undef S8_REQUIRE

int swap_stress_run(exec_log_slice& out)
{
    (void)ummu_init();
    /* 阶段8 压力夹具必须独占首 active storage（swapout 选择首 active area；
     * 槽耗尽场景需要固定 49 槽的自建碎片化 storage）。 */
    if (find_active_storage() != nullptr) {
        out.print(klog::level::ERROR,
                  "swapstress: active swap storage present; run before swapon\n");
        return -EBUSY;
    }
    ram_gendisk* disk = new ram_gendisk();
    if (disk == nullptr) return -ENOMEM;
    if (!disk->setup()) {
        disk->teardown();
        delete disk;
        return -ENOMEM;
    }
    kblk::block_device frag_win{};
    swap_storage_t* st = nullptr;
    const int mrc = make_stress_frag_storage(disk, &frag_win, &st);
    if (mrc != 0 || st == nullptr) {
        out.print(klog::level::ERROR,
                  "swapstress: fragmented swapon failed rc=%d\n", mrc);
        disk->teardown();
        delete disk;
        return mrc != 0 ? mrc : -ENOMEM;
    }
    if (st->total_slots() != kStressSlotsTotal ||
        st->free_slots() != kStressSlotsUsable) {
        out.print(klog::level::ERROR,
                  "swapstress: fixture slots total=%llu free=%llu\n",
                  (unsigned long long)st->total_slots(),
                  (unsigned long long)st->free_slots());
        (void)st->swapoff();
        delete st;
        disk->teardown();
        delete disk;
        return -EIO;
    }

    const uint8_t old_order = ummu_anon_max_order_get();
    ummu_anon_max_order_set(0);
    int rc = 0;

    rc = runtime_stress_mixed(st, disk, out);
    if (rc == 0) {
        rt_marker("SWAPSTRESS_MIXED_OK");
        rc = runtime_stress_slot_exhaustion(st, out);
    }
    if (rc == 0) {
        rt_marker("SWAPSTRESS_SLOT_EXHAUST_OK");
        rc = runtime_stress_borrow(st, out);
    }
    if (rc == 0) {
        rt_marker("SWAPSTRESS_BORROW_OK");
        rc = runtime_stress_shared_teardown(st, out);
    }
    if (rc == 0) {
        rt_marker("SWAPSTRESS_SHARED_TEARDOWN_OK");
        rc = runtime_stress_concurrent_race(st, out);
    }
    if (rc == 0) {
        rt_marker("SWAPSTRESS_CONCURRENT_OK");
        swap_reconcile_result rr{};
        const int rrc = swap_global_reconcile(&rr);
        if (rrc != 0 || !rr.ok) {
            out.print(klog::level::ERROR,
                      "swapstress: final reconcile rc=%d ok=%u\n",
                      rrc, (unsigned)rr.ok);
            rc = rrc != 0 ? rrc : -EIO;
        }
    }
    ummu_anon_max_order_set(old_order);

    (void)runtime_swapin_all_swapped();
    if (st->is_active()) {
        const int offrc = st->swapoff();
        if (rc == 0 && offrc != 0) rc = offrc;
    }
    delete st;
    disk->teardown();
    delete disk;
    if (rc == 0) {
        out.print(klog::level::INFO, "swapstress: all ok\n");
        rt_marker("SWAPSTRESS_ALL_OK");
    } else {
        out.print(klog::level::ERROR, "swapstress: failed rc=%d\n", rc);
    }
    return rc;
}

int cmd_swapstress(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "[ERROR] Usage: swapstress\n");
        return -EINVAL;
    }
    return swap_stress_run(out);
}

int swap_runtime_run(exec_log_slice& out)
{
    (void)ummu_init();
    ram_gendisk* disk = new ram_gendisk();
    if (disk == nullptr) return -ENOMEM;
    if (!disk->setup()) {
        disk->teardown();
        delete disk;
        return -ENOMEM;
    }

    kblk::block_device frag_win{};
    swap_storage_t* frag_st = nullptr;
    swap_storage_t* active = find_active_storage();
    if (active == nullptr) {
        int rc = make_frag_storage(disk, &frag_win, &frag_st);
        if (rc != 0) {
            out.print(klog::level::ERROR,
                      "swaptest: fragmented swapon failed rc=%d\n", rc);
            disk->teardown();
            delete disk;
            return rc;
        }
        active = frag_st;
    }

    /* 运行时 swap 校验：未映射 + 映射单岛页（强制 order0 逐页夹具）。 */
    const uint8_t old_order = ummu_anon_max_order_get();
    ummu_anon_max_order_set(0);
    content_host_t* h = nullptr;
    int rc = ummu_host_zero_create(3 * kPage, &h);
    if (rc == 0 && h != nullptr) {
        uint32_t reclaimed = 0;
        rc = runtime_unmapped_roundtrip(h, &reclaimed);
        if (rc == 0) {
            out.print(klog::level::INFO,
                      "swaptest: unmapped_roundtrip ok reclaimed=%u\n",
                      (unsigned)reclaimed);
            rt_marker("SWAPTIME_UNMAPPED_OK");
        }
        ummu_host_put(h);
    }
    if (rc != 0) {
        ummu_anon_max_order_set(old_order);
        out.print(klog::level::ERROR,
                  "swaptest: unmapped swap roundtrip failed rc=%d\n", rc);
        goto cleanup;
    }

    rc = runtime_mapped_roundtrip();
    ummu_anon_max_order_set(old_order);
    if (rc == 0) {
        out.print(klog::level::INFO, "swaptest: mapped_roundtrip ok\n");
        rt_marker("SWAPTIME_MAPPED_OK");
    } else {
        out.print(klog::level::ERROR,
                  "swaptest: mapped swap roundtrip failed rc=%d\n", rc);
        goto cleanup;
    }

    rt_marker("SWAPTEST_BDEV_BEGIN");
    rc = runtime_bdev_roundtrip(disk);
    if (rc == 0) {
        out.print(klog::level::INFO, "swaptest: bdev_clean_dirty_drop ok\n");
        rt_marker("SWAPTEST_BDEV_OK");
    } else {
        out.print(klog::level::ERROR,
                  "swaptest: bdev clean/dirty drop failed rc=%d\n", rc);
        goto cleanup;
    }

    out.print(klog::level::INFO, "swaptest: fragmented_fixture=%s\n",
              (active == frag_st && frag_st != nullptr) ? "ram-fragmented"
                                                         : "active-storage");

    /* 阶段6：多 AS unmap-first/换入轮次 + 共享 tmpfs 多 island 并发换入。
     * 跨 AS 测试按 order0 逐页夹具（每页独立 chunk，便于逐 AS/逐页核对
     * PTE 与 swap_in 增量）。 */
    ummu_anon_max_order_set(0);
    {
        uint32_t multi_reclaimed = 0;
        rc = runtime_multi_as_rounds(active, 3, &multi_reclaimed);
        if (rc == 0) {
            out.print(klog::level::INFO,
                      "swaptest: multi_as_rounds ok reclaimed=%u\n",
                      (unsigned)multi_reclaimed);
            rt_marker("SWAPTIME_MULTI_AS_OK");
        } else {
            out.print(klog::level::ERROR,
                      "swaptest: multi_as_rounds failed rc=%d\n", rc);
            goto cleanup;
        }
        uint32_t shared_rounds = 0;
        rc = runtime_shared_tmpfs_rounds(active, 3, &shared_rounds);
        if (rc == 0 && shared_rounds == 3) {
            out.print(klog::level::INFO,
                      "swaptest: shared_tmpfs_concurrent_rounds ok rounds=%u\n",
                      (unsigned)shared_rounds);
            rt_marker("SWAPTIME_SHARED_TMPFS_OK");
        } else {
            out.print(klog::level::ERROR,
                      "swaptest: shared_tmpfs concurrent failed rc=%d rounds=%u\n",
                      rc, (unsigned)shared_rounds);
            if (rc == 0) rc = -EIO;
            goto cleanup;
        }
        ummu_anon_max_order_set(old_order);
    }
    rt_marker("SWAP_RUNTIME_ALL_OK");

cleanup:
    ummu_anon_max_order_set(old_order);
    if (frag_st != nullptr) {
        if (frag_st->is_active()) (void)frag_st->swapoff();
        delete frag_st;
    }
    disk->teardown();
    delete disk;
    return rc;
}

int cmd_swaptest(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "[ERROR] Usage: swaptest\n");
        return -EINVAL;
    }
    return swap_runtime_run(out);
}

int cmd_kswapdtest(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count != 1) {
        out.print(klog::level::ERROR, "[ERROR] Usage: kswapdtest\n");
        return -EINVAL;
    }
    return runtime_kswapd_low_pressure(out);
}

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.3 swapoff 运行期验收命令 `swapofftest`
 *   · 无参数（默认模式 A，要求当前无 active storage）：自建碎片化 RAM
 *     gendisk storage，制造多宿主/多 order 的 SWAPPED chunk，直接调用引擎
 *     swap_storage_t::swapoff() 全量排干，验证数据换回、槽/计数归零、
 *     pswpin 累加、无写/discard、重复 swapoff -EINVAL、同窗口复用与空
 *     storage 回归；负向路径（普通文件/不存在/flags≠0）在命令内部断言。
 *   · `swapofftest <path>`（模式 B）：要求已有 active storage（例如 kshell
 *     `swapon <path>` 之后），在 active storage 上制造 SWAPPED chunk，经真实
 *     入口 vfs_swapoff(view,path,0)（与 kshell `swapoff <path>` 同路径）全量
 *     排干，并断言重复路径 swapoff -EINVAL 与全局/数据对账。
 *   · 所有负向断言均在命令内部吞并校验（rc 仍为 0），不把预期失败命令交给
 *     --cmd；不硬编码任何机器/分区路径。
 * ════════════════════════════════════════════════════════════════════════ */

constexpr uint32_t kSwoffH3Pages = 8;
constexpr uint32_t kSwoffH0Pages = 4;
constexpr uint32_t kSwoffMappedPages = 2;
constexpr uint32_t kSwoffTmpfsPages = 2;
constexpr uint64_t kSwoffMappedVbase = 0x400000;

struct swapoff_fixture {
    content_host_t* h3 = nullptr;
    uint8_t ord3 = 0;
    uint32_t pages3 = 0;
    uint32_t sums3[kSwoffH3Pages] = {};
    content_host_t* h0 = nullptr;
    uint32_t sums0[kSwoffH0Pages] = {};
    AddressSpace* as = nullptr;
    process_vm_table vm{};
    ummu_interval_t* iv = nullptr;
    content_host_t* mh = nullptr;
    uint32_t msums[kSwoffMappedPages] = {};
    vfs_view_t* view = nullptr;
    vfsmount_t* root = nullptr;
    inode_t* root_ino = nullptr;
    file_t* tf = nullptr;
    inode_t* tino = nullptr;
    uint32_t tsums[kSwoffTmpfsPages] = {};
    uint32_t total_chunks = 0;
    uint32_t total_pages = 0;
};

void swapoff_fixture_cleanup(swapoff_fixture* fx)
{
    if (fx == nullptr) return;
    if (fx->iv != nullptr) {
        (void)ummu_unbind_all(fx->iv);
        (void)ummu_interval_destroy(fx->iv);
        fx->iv = nullptr;
    }
    if (fx->as != nullptr) {
        fx->as->purge_pcid_caches_before_destroy();
        delete fx->as;
        fx->as = nullptr;
    }
    if (fx->mh != nullptr) {
        ummu_host_put(fx->mh);
        fx->mh = nullptr;
    }
    if (fx->h0 != nullptr) {
        ummu_host_put(fx->h0);
        fx->h0 = nullptr;
    }
    if (fx->h3 != nullptr) {
        ummu_host_put(fx->h3);
        fx->h3 = nullptr;
    }
    if (fx->tf != nullptr) {
        vfs_file_put(fx->tf);
        fx->tf = nullptr;
    }
    if (fx->view != nullptr && fx->root != nullptr && fx->root_ino != nullptr) {
        (void)vfs_truncate(fx->view, nullptr, "/swofftmp", 0);
        (void)vfs_unlink(fx->view, nullptr, "/swofftmp");
        fx->root_ino->i_nlink = 0;
        (void)vfs_umount(fx->view, fx->root);
    }
    if (fx->view != nullptr) {
        vfs_view_put(fx->view);
        fx->view = nullptr;
    }
    fx->root = nullptr;
    fx->root_ino = nullptr;
    fx->tino = nullptr;
}

/* 在 active storage 上制造 SWAPPED chunk：order3（尽量）/ order0 / 映射页 /
 * tmpfs 页；记录每页校验和。调用方保证当前唯一 active storage 为本测试使用。 */
int swapoff_fixture_prepare(swapoff_fixture* fx, exec_log_slice& out)
{
    if (fx == nullptr) return -EINVAL;
    int rc = 0;
    const uint8_t old_order = ummu_anon_max_order_get();
    static uint8_t wbuf[kPage];

    /* ── h3：pure_mem 8 页，默认最大 order 3（FPA 连续不足时允许降档）。 ── */
    ummu_anon_max_order_set(3);
    rc = ummu_host_zero_create(kSwoffH3Pages * kPage, &fx->h3);
    if (rc != 0 || fx->h3 == nullptr) {
        rc = rc != 0 ? rc : -ENOMEM;
        out.print(klog::level::ERROR,
                  "swapofftest: h3 host create rc=%d\n", rc);
        goto done;
    }
    {
        chunk* c = nullptr;
        rc = fx->h3->ops->chunk_load_or_found(fx->h3, 0, &c);
        if (rc != 0 || c == nullptr) {
            rc = rc != 0 ? rc : -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: h3 load rc=%d\n", rc);
            goto done;
        }
        fx->ord3 = c->order();
        if (fx->ord3 > 3) fx->ord3 = 3;
        fx->pages3 = 1u << fx->ord3;
        uint8_t* base = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        for (uint32_t p = 0; p < fx->pages3; ++p) {
            fill_runtime_pattern(base + p * kPage,
                                 static_cast<uint8_t>(0x31 + p));
            fx->sums3[p] = page_checksum(base + p * kPage);
        }
        ummu_chunk_put(fx->h3, c, 0);
        spinlock_interrupt_about_guard g(fx->h3->lock);
        chunk* live = content_host_tree(fx->h3)->pages.find(0);
        if (live != nullptr) chunk_clear_accessed(live);
    }

    /* ── h0：pure_mem 4 页，强制 order0。 ── */
    ummu_anon_max_order_set(0);
    rc = ummu_host_zero_create(kSwoffH0Pages * kPage, &fx->h0);
    if (rc != 0 || fx->h0 == nullptr) {
        rc = rc != 0 ? rc : -ENOMEM;
        out.print(klog::level::ERROR,
                  "swapofftest: h0 host create rc=%d\n", rc);
        goto done;
    }
    for (uint32_t i = 0; i < kSwoffH0Pages; ++i) {
        chunk* c = nullptr;
        rc = fx->h0->ops->chunk_load_or_found(fx->h0, i * kPage, &c);
        if (rc != 0 || c == nullptr) {
            rc = rc != 0 ? rc : -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: h0 load[%u] rc=%d\n", (unsigned)i, rc);
            goto done;
        }
        if (c->order() != 0) {
            ummu_chunk_put(fx->h0, c, 0);
            rc = -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: h0 chunk order=%u not 0\n",
                      (unsigned)c->order());
            goto done;
        }
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        fill_runtime_pattern(p, static_cast<uint8_t>(0x21 + i));
        fx->sums0[i] = page_checksum(p);
        ummu_chunk_put(fx->h0, c, 0);
        {
            spinlock_interrupt_about_guard g(fx->h0->lock);
            chunk* live = content_host_tree(fx->h0)->pages.find(i * kPage);
            if (live != nullptr) chunk_clear_accessed(live);
        }
    }

    /* ── 映射页：真实 AddressSpace + PTE，order0 2 页。 ── */
    rc = ummu_host_zero_create(kSwoffMappedPages * kPage, &fx->mh);
    if (rc != 0 || fx->mh == nullptr) {
        rc = rc != 0 ? rc : -ENOMEM;
        out.print(klog::level::ERROR,
                  "swapofftest: mapped host create rc=%d\n", rc);
        goto done;
    }
    fx->as = new AddressSpace();
    if (fx->as == nullptr) { rc = -ENOMEM; goto done; }
    rc = fx->as->second_stage_init();
    if (rc != 0) goto done;
    fx->vm.address_space = fx->as;
    rc = ummu_interval_create(kSwoffMappedVbase, kSwoffMappedPages,
                              runtime_prot(), &fx->iv);
    if (rc != 0 || fx->iv == nullptr) {
        rc = rc != 0 ? rc : -ENOMEM;
        goto done;
    }
    fx->iv->owner_slot = &fx->vm;
    rc = ummu_bind(fx->iv, fx->mh, kSwoffMappedVbase,
                   kSwoffMappedPages * kPage, 0);
    if (rc != 0) goto done;
    for (uint32_t i = 0; i < kSwoffMappedPages; ++i) {
        const uint64_t va = kSwoffMappedVbase + static_cast<uint64_t>(i) * kPage;
        ummu_faultin_req req{};
        req.as = fx->as;
        req.host = fx->mh;
        req.vbase = kSwoffMappedVbase;
        req.bytes = kSwoffMappedPages * kPage;
        req.host_off = 0;
        req.vend = kSwoffMappedVbase + kSwoffMappedPages * kPage;
        req.vaddr = va;
        req.prot = runtime_prot();
        req.write_fault = true;
        rc = ummu_faultin_page(&req, nullptr);
        if (rc != 0) goto done;
        phyaddr_t pa_chk = 0;
        if (fx->as->vaddr_to_paddr(va, &pa_chk) != 0) { rc = -EIO; goto done; }
        spinlock_interrupt_about_guard g(fx->mh->lock);
        chunk* c = content_host_tree(fx->mh)->pages.find(i * kPage);
        if (c == nullptr || c->state() != ummu::chunk_state::resident ||
            c->real_address == 0) {
            rc = -EIO;
            goto done;
        }
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        fill_runtime_pattern(p, static_cast<uint8_t>(0x51 + i));
        fx->msums[i] = page_checksum(p);
        chunk_clear_accessed(c);
    }

    /* ── tmpfs：inode host 2 页（零分配既有工程夹具）。 ── */
    fx->view = vfs_view_create();
    if (fx->view == nullptr) { rc = -ENOMEM; goto done; }
    {
        tmpfs_mount_opts_t opts{ 256, 64 };
        rc = vfs_mount_tmpfs(fx->view, "/", &opts, &fx->root);
        if (rc != 0 || fx->root == nullptr) {
            rc = rc != 0 ? rc : -EIO;
            goto done;
        }
        fx->root_ino = fx->root->mnt_sb->s_root->d_inode;
        rc = vfs_open(fx->view, {nullptr, "/swofftmp"},
                      {O_CREAT | O_RDWR, 0644}, &fx->tf);
        if (rc != 0 || fx->tf == nullptr) {
            rc = rc != 0 ? rc : -EIO;
            goto done;
        }
        fx->tino = fx->tf->f_inode;
    }
    for (uint32_t i = 0; i < kSwoffTmpfsPages; ++i) {
        fill_runtime_pattern(wbuf, static_cast<uint8_t>(0x61 + i));
        fx->tsums[i] = page_checksum(wbuf);
        const int64_t wr = tmpfs_pages_write(fx->tino, i * kPage, wbuf, kPage);
        if (wr != static_cast<int64_t>(kPage)) {
            rc = wr < 0 ? static_cast<int>(wr) : -EIO;
            goto done;
        }
        spinlock_interrupt_about_guard g(fx->tino->host.lock);
        chunk* live = content_host_tree(&fx->tino->host)->pages.find(i * kPage);
        if (live != nullptr) chunk_clear_accessed(live);
    }

    /* ── 四组全部换出（SWAPPED），页面留在盘槽、帧已释放。 ── */
    {
        content_mem_wiring_result r3{};
        rc = fx->h3->ops->mem_wiring(fx->h3, fx->pages3, &r3);
        if (rc != 0 || r3.reclaimed_pages != fx->pages3) {
            rc = rc != 0 ? rc : -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: h3 swapout rc=%d reclaimed=%u/%u\n",
                      rc, (unsigned)r3.reclaimed_pages, (unsigned)fx->pages3);
            goto done;
        }
        content_mem_wiring_result r0{};
        rc = fx->h0->ops->mem_wiring(fx->h0, kSwoffH0Pages, &r0);
        if (rc != 0 || r0.reclaimed_pages != kSwoffH0Pages) {
            rc = rc != 0 ? rc : -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: h0 swapout rc=%d reclaimed=%u/%u\n",
                      rc, (unsigned)r0.reclaimed_pages,
                      (unsigned)kSwoffH0Pages);
            goto done;
        }
        content_mem_wiring_result rm{};
        rc = fx->mh->ops->mem_wiring(fx->mh, kSwoffMappedPages, &rm);
        if (rc != 0 || rm.reclaimed_pages != kSwoffMappedPages) {
            rc = rc != 0 ? rc : -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: mapped swapout rc=%d reclaimed=%u/%u\n",
                      rc, (unsigned)rm.reclaimed_pages,
                      (unsigned)kSwoffMappedPages);
            goto done;
        }
        content_mem_wiring_result rt{};
        rc = fx->tino->host.ops->mem_wiring(&fx->tino->host,
                                            kSwoffTmpfsPages, &rt);
        if (rc != 0 || rt.reclaimed_pages != kSwoffTmpfsPages) {
            rc = rc != 0 ? rc : -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: tmpfs swapout rc=%d reclaimed=%u/%u\n",
                      rc, (unsigned)rt.reclaimed_pages,
                      (unsigned)kSwoffTmpfsPages);
            goto done;
        }
    }

    /* 换出后断言：各 chunk 均 SWAPPED；映射页 PTE 已清。 */
    {
        bool all_swapped = true;
        {
            spinlock_interrupt_about_guard g(fx->h3->lock);
            chunk* c = content_host_tree(fx->h3)->pages.find(0);
            if (c == nullptr || c->state() != ummu::chunk_state::swapped)
                all_swapped = false;
        }
        for (uint32_t i = 0; i < kSwoffH0Pages; ++i) {
            spinlock_interrupt_about_guard g(fx->h0->lock);
            chunk* c = content_host_tree(fx->h0)->pages.find(i * kPage);
            if (c == nullptr || c->state() != ummu::chunk_state::swapped)
                all_swapped = false;
        }
        for (uint32_t i = 0; i < kSwoffMappedPages; ++i) {
            spinlock_interrupt_about_guard g(fx->mh->lock);
            chunk* c = content_host_tree(fx->mh)->pages.find(i * kPage);
            if (c == nullptr || c->state() != ummu::chunk_state::swapped)
                all_swapped = false;
        }
        for (uint32_t i = 0; i < kSwoffTmpfsPages; ++i) {
            spinlock_interrupt_about_guard g(fx->tino->host.lock);
            chunk* c = content_host_tree(&fx->tino->host)->pages.find(i * kPage);
            if (c == nullptr || c->state() != ummu::chunk_state::swapped)
                all_swapped = false;
        }
        if (!all_swapped) {
            rc = -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: fixture chunks not all SWAPPED\n");
            goto done;
        }
        for (uint32_t i = 0; i < kSwoffMappedPages; ++i) {
            phyaddr_t pa_chk = 0;
            if (fx->as->vaddr_to_paddr(kSwoffMappedVbase +
                                       static_cast<uint64_t>(i) * kPage,
                                       &pa_chk) == 0) {
                rc = -EIO;
                out.print(klog::level::ERROR,
                          "swapofftest: mapped PTE still present after swapout\n");
                goto done;
            }
        }
    }

    fx->total_chunks = 1u + kSwoffH0Pages + kSwoffMappedPages +
                       kSwoffTmpfsPages;
    fx->total_pages = fx->pages3 + kSwoffH0Pages + kSwoffMappedPages +
                      kSwoffTmpfsPages;
    rc = 0;

done:
    ummu_anon_max_order_set(old_order);
    return rc;
}

int swapoff_verify_chunk_resident(exec_log_slice& out, content_host_t* h,
                                  uint64_t off, uint8_t expect_order,
                                  const uint32_t* sums, uint32_t pages,
                                  const char* tag)
{
    if (h == nullptr || sums == nullptr) return -EINVAL;
    chunk* c = nullptr;
    phyaddr_t ra = 0;
    uint8_t ord = 0;
    bool busy = false;
    bool state_ok = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        c = content_host_tree(h)->pages.find(off);
        if (c != nullptr) {
            ord = c->order();
            ra = c->real_address;
            busy = chunk_is_busy(*c);
            state_ok = (c->state() == ummu::chunk_state::resident);
        }
    }
    if (c == nullptr || !state_ok || ra == 0 || busy ||
        ord != expect_order || (1u << ord) != pages) {
        out.print(klog::level::ERROR,
                  "swapofftest: %s chunk off=%llu invalid (state_res=%u "
                  "ra=%llu busy=%u ord=%u/%u pages=%u/%u)\n",
                  tag, (unsigned long long)off, (unsigned)state_ok,
                  (unsigned long long)ra, (unsigned)busy,
                  (unsigned)ord, (unsigned)expect_order,
                  (unsigned)(1u << ord), (unsigned)pages);
        return -EIO;
    }
    const uint8_t* base = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(ra)));
    for (uint32_t p = 0; p < pages; ++p) {
        if (page_checksum(base + p * kPage) != sums[p]) {
            out.print(klog::level::ERROR,
                      "swapofftest: %s chunk off=%llu page=%u data checksum "
                      "mismatch\n",
                      tag, (unsigned long long)off, (unsigned)p);
            return -EIO;
        }
    }
    return 0;
}

/* swapoff 后：chunk 数据/状态校验 + 映射页重 fault 校验 + tmpfs 读回校验。 */
int swapoff_verify_chunks(exec_log_slice& out, swapoff_fixture* fx)
{
    if (fx == nullptr) return -EINVAL;
    int rc = swapoff_verify_chunk_resident(out, fx->h3, 0, fx->ord3,
                                           fx->sums3, fx->pages3, "h3");
    if (rc != 0) return rc;
    for (uint32_t i = 0; i < kSwoffH0Pages; ++i) {
        rc = swapoff_verify_chunk_resident(out, fx->h0, i * kPage, 0,
                                           &fx->sums0[i], 1, "h0");
        if (rc != 0) return rc;
    }
    for (uint32_t i = 0; i < kSwoffMappedPages; ++i) {
        rc = swapoff_verify_chunk_resident(out, fx->mh, i * kPage, 0,
                                           &fx->msums[i], 1, "mapped");
        if (rc != 0) return rc;
        phyaddr_t pa_chk = 0;
        if (fx->as->vaddr_to_paddr(kSwoffMappedVbase +
                                   static_cast<uint64_t>(i) * kPage,
                                   &pa_chk) == 0) {
            out.print(klog::level::ERROR,
                      "swapofftest: mapped PTE unexpectedly present\n");
            return -EIO;
        }
    }
    /* swapoff 后再次 fault：应把已 RESIDENT 的页重新映射 PTE 且数据一致。 */
    for (uint32_t i = 0; i < kSwoffMappedPages; ++i) {
        const uint64_t va = kSwoffMappedVbase + static_cast<uint64_t>(i) * kPage;
        ummu_faultin_req req{};
        req.as = fx->as;
        req.host = fx->mh;
        req.vbase = kSwoffMappedVbase;
        req.bytes = kSwoffMappedPages * kPage;
        req.host_off = 0;
        req.vend = kSwoffMappedVbase + kSwoffMappedPages * kPage;
        req.vaddr = va;
        req.prot = runtime_prot();
        req.write_fault = true;
        rc = ummu_faultin_page(&req, nullptr);
        if (rc != 0) {
            out.print(klog::level::ERROR,
                      "swapofftest: mapped refault rc=%d\n", rc);
            return rc;
        }
        phyaddr_t pa_chk = 0;
        if (fx->as->vaddr_to_paddr(va, &pa_chk) != 0) {
            out.print(klog::level::ERROR,
                      "swapofftest: mapped PTE not restored after refault\n");
            return -EIO;
        }
        rc = swapoff_verify_chunk_resident(out, fx->mh, i * kPage, 0,
                                           &fx->msums[i], 1, "mapped");
        if (rc != 0) return rc;
    }
    static uint8_t rbuf[kPage];
    for (uint32_t i = 0; i < kSwoffTmpfsPages; ++i) {
        rc = swapoff_verify_chunk_resident(out, &fx->tino->host, i * kPage, 0,
                                           &fx->tsums[i], 1, "tmpfs");
        if (rc != 0) return rc;
        __builtin_memset(rbuf, 0, kPage);
        const int64_t rd = tmpfs_pages_read(fx->tino, i * kPage, rbuf, kPage);
        if (rd != static_cast<int64_t>(kPage) ||
            page_checksum(rbuf) != fx->tsums[i]) {
            out.print(klog::level::ERROR,
                      "swapofftest: tmpfs read[%u] rd=%lld mismatch\n",
                      (unsigned)i, (long long)rd);
            return -EIO;
        }
    }
    return 0;
}

/* swapoff 后全局对账：无 active storage、SwapTotal/Free=0、pswpin 精确
 * 累加 drained_pages、pswpout/kswapd_steal 不因 swapoff 增加。 */
int swapoff_verify_global_post(exec_log_slice& out,
                               const vm_stat_snapshot& vb,
                               uint32_t expect_pages)
{
    swap_storage_status_t snaps[SWAP_MAX_STORAGES];
    uint32_t n = 0xFFFFFFFFu;
    int rc = swap_global_status_snapshot(snaps, SWAP_MAX_STORAGES, &n);
    if (rc != 0 || n != 0) {
        out.print(klog::level::ERROR,
                  "swapofftest: status snapshot rc=%d n=%u (expected 0)\n",
                  rc, (unsigned)n);
        return -EIO;
    }
    swap_reconcile_result rr{};
    rc = swap_global_reconcile(&rr);
    if (rc != 0 || !rr.ok || rr.active_storages != 0 || rr.total_slots != 0 ||
        rr.usable_slots != 0 || rr.free_slots_sum != 0 ||
        rr.bcb_free_slots_sum != 0 || rr.swapped_chunks_sum != 0 ||
        rr.inflight_sum != 0 || rr.io_pool_used_sum != 0 ||
        rr.vm_swap_total_pages != 0 || rr.vm_swap_free_pages != 0 ||
        !rr.bcb_valid || !rr.slots_ok || !rr.counters_ok) {
        out.print(klog::level::ERROR,
                  "swapofftest: reconcile rc=%d ok=%u active=%u slots=%llu "
                  "free=%llu swapped=%llu inflight=%u pool=%llu total=%llu "
                  "vm_free=%llu bcb=%u slots_ok=%u counters_ok=%u\n",
                  rc, (unsigned)rr.ok, (unsigned)rr.active_storages,
                  (unsigned long long)rr.total_slots,
                  (unsigned long long)rr.free_slots_sum,
                  (unsigned long long)rr.swapped_chunks_sum,
                  (unsigned)rr.inflight_sum,
                  (unsigned long long)rr.io_pool_used_sum,
                  (unsigned long long)rr.vm_swap_total_pages,
                  (unsigned long long)rr.vm_swap_free_pages,
                  (unsigned)rr.bcb_valid, (unsigned)rr.slots_ok,
                  (unsigned)rr.counters_ok);
        return -EIO;
    }
    vm_stat_snapshot va{};
    vm_stat_snapshot_read(&va);
    const bool pin_ok = va.pswpin_pages >= vb.pswpin_pages &&
        (va.pswpin_pages - vb.pswpin_pages) == expect_pages;
    if (va.swap_total_pages != 0 || va.swap_free_pages != 0 || !pin_ok ||
        va.pswpout_pages != vb.pswpout_pages ||
        va.kswapd_steal_pages != vb.kswapd_steal_pages) {
        out.print(klog::level::ERROR,
                  "swapofftest: vm_stat mismatch total=%llu free=%llu "
                  "pswpin=%llu->%llu expect_delta=%u pswpout=%llu->%llu "
                  "steal=%llu->%llu\n",
                  (unsigned long long)va.swap_total_pages,
                  (unsigned long long)va.swap_free_pages,
                  (unsigned long long)vb.pswpin_pages,
                  (unsigned long long)va.pswpin_pages,
                  (unsigned)expect_pages,
                  (unsigned long long)vb.pswpout_pages,
                  (unsigned long long)va.pswpout_pages,
                  (unsigned long long)vb.kswapd_steal_pages,
                  (unsigned long long)va.kswapd_steal_pages);
        return -EIO;
    }
    return 0;
}

/* 准备阶段的 active storage 前置断言（唯一 active、基线 swapped=0、槽扣减）。 */
int swapoff_verify_pre_state(exec_log_slice& out, swap_storage_t* st,
                             const swapoff_fixture& fx,
                             uint64_t free_before, uint64_t swapped_before)
{
    if (st == nullptr || !st->is_active()) return -EINVAL;
    if (st->swapped_chunks() - swapped_before != fx.total_chunks ||
        st->free_slots() + fx.total_pages != free_before) {
        out.print(klog::level::ERROR,
                  "swapofftest: pre-state mismatch swapped=%llu->%llu(+%u) "
                  "free=%llu->%llu(-%u)\n",
                  (unsigned long long)swapped_before,
                  (unsigned long long)st->swapped_chunks(),
                  (unsigned)fx.total_chunks,
                  (unsigned long long)free_before,
                  (unsigned long long)st->free_slots(),
                  (unsigned)fx.total_pages);
        return -EIO;
    }
    swap_storage_status_t snaps[SWAP_MAX_STORAGES];
    uint32_t n = 0;
    int rc = swap_global_status_snapshot(snaps, SWAP_MAX_STORAGES, &n);
    if (rc != 0 || n != 1 || !snaps[0].active ||
        snaps[0].swapped_chunks != st->swapped_chunks()) {
        out.print(klog::level::ERROR,
                  "swapofftest: pre status rc=%d n=%u active=%u swapped=%llu\n",
                  rc, (unsigned)n, n > 0 ? (unsigned)snaps[0].active : 0u,
                  n > 0 ? (unsigned long long)snaps[0].swapped_chunks : 0ull);
        return -EIO;
    }
    swap_reconcile_result rr{};
    rc = swap_global_reconcile(&rr);
    if (rc != 0 || !rr.ok) {
        out.print(klog::level::ERROR,
                  "swapofftest: pre reconcile rc=%d ok=%u\n",
                  rc, (unsigned)rr.ok);
        return -EIO;
    }
    return 0;
}

/* 模式 A：无 active storage 时用 RAM 碎片化夹具验证引擎 swapoff 全链路。 */
int runtime_swapoff_engine(exec_log_slice& out)
{
    (void)ummu_init();
    if (find_active_storage() != nullptr) {
        out.print(klog::level::ERROR,
                  "swapofftest: active swap storage present; run swapoff first "
                  "(or pass <path> for entry mode)\n");
        return -EBUSY;
    }
    ram_gendisk* disk = new ram_gendisk();
    if (disk == nullptr) return -ENOMEM;
    if (!disk->setup()) {
        disk->teardown();
        delete disk;
        return -ENOMEM;
    }

    kblk::block_device frag_win{};
    swap_storage_t* st = nullptr;
    swapoff_fixture fx{};
    int rc = 0;
    uint32_t order3_seen = 0;
    uint32_t drained_chunks = 0;
    uint32_t drained_pages = 0;

    /* ── 第 1 轮：非空碎片化 storage，引擎 swapoff 全量排干。 ── */
    rc = make_stress_frag_storage(disk, &frag_win, &st);
    if (rc != 0 || st == nullptr) {
        out.print(klog::level::ERROR,
                  "swapofftest: fragmented swapon failed rc=%d\n", rc);
        rc = rc != 0 ? rc : -ENOMEM;
        goto cleanup;
    }
    if (st->total_slots() != kStressSlotsTotal ||
        st->free_slots() != kStressSlotsUsable) {
        out.print(klog::level::ERROR,
                  "swapofftest: fixture slots total=%llu free=%llu\n",
                  (unsigned long long)st->total_slots(),
                  (unsigned long long)st->free_slots());
        rc = -EIO;
        goto cleanup;
    }
    {
        const uint64_t free0 = st->free_slots();
        const uint64_t sw0 = st->swapped_chunks();
        if (sw0 != 0) {
            out.print(klog::level::ERROR,
                      "swapofftest: new storage swapped_chunks=%llu\n",
                      (unsigned long long)sw0);
            rc = -EIO;
            goto cleanup;
        }
        rc = swapoff_fixture_prepare(&fx, out);
        if (rc != 0) goto cleanup;
        rc = swapoff_verify_pre_state(out, st, fx, free0, sw0);
        if (rc != 0) goto cleanup;
        order3_seen = fx.ord3 == 3 ? 1u : 0u;
        drained_chunks = fx.total_chunks;
        drained_pages = fx.total_pages;

        vm_stat_snapshot vb{};
        vm_stat_snapshot_read(&vb);
        const uint32_t rd0 = disk->read_ops;
        const uint32_t wr0 = disk->write_ops;
        const uint32_t dc0 = disk->discard_ops;
        const uint32_t wz0 = disk->write_zeroes_ops;
        const int offrc = st->swapoff();
        if (offrc != 0) {
            rc = offrc;
            out.print(klog::level::ERROR,
                      "swapofftest: engine swapoff failed rc=%d\n", offrc);
            goto cleanup;
        }
        if (disk->write_ops != wr0 || disk->discard_ops != dc0 ||
            disk->write_zeroes_ops != wz0) {
            out.print(klog::level::ERROR,
                      "swapofftest: swapoff issued write/discard/zeroes "
                      "(wr %u->%u dc %u->%u wz %u->%u)\n",
                      (unsigned)wr0, (unsigned)disk->write_ops,
                      (unsigned)dc0, (unsigned)disk->discard_ops,
                      (unsigned)wz0, (unsigned)disk->write_zeroes_ops);
            rc = -EIO;
            goto cleanup;
        }
        if (disk->read_ops == rd0) {
            out.print(klog::level::ERROR,
                      "swapofftest: swapoff issued no read I/O\n");
            rc = -EIO;
            goto cleanup;
        }
        if (st->is_active() || find_active_storage() != nullptr) {
            out.print(klog::level::ERROR,
                      "swapofftest: storage still active after swapoff\n");
            rc = -EIO;
            goto cleanup;
        }
        rc = swapoff_verify_global_post(out, vb, fx.total_pages);
        if (rc != 0) goto cleanup;
        rc = swapoff_verify_chunks(out, &fx);
        if (rc != 0) goto cleanup;

        /* 负向：重复引擎 swapoff → -EINVAL，无状态变化。 */
        const int second = st->swapoff();
        if (second != -EINVAL) {
            out.print(klog::level::ERROR,
                      "swapofftest: repeat swapoff rc=%d expected -EINVAL\n",
                      second);
            rc = -EIO;
            goto cleanup;
        }
        /* 负向路径（在夹具 tmpfs view 上）：普通文件 / 不存在 / flags≠0。 */
        const int fprc = vfs_swapoff(fx.view, {nullptr, "/swofftmp"}, 0);
        if (fprc != -EOPNOTSUPP) {
            out.print(klog::level::ERROR,
                      "swapofftest: swapoff regular file rc=%d expected "
                      "-EOPNOTSUPP\n", fprc);
            rc = -EIO;
            goto cleanup;
        }
        const int nprc = vfs_swapoff(fx.view, {nullptr, "/swoff_missing"}, 0);
        if (nprc != -ENOENT) {
            out.print(klog::level::ERROR,
                      "swapofftest: swapoff missing path rc=%d expected "
                      "-ENOENT\n", nprc);
            rc = -EIO;
            goto cleanup;
        }
        const int bfrc = vfs_swapoff(fx.view, {nullptr, "/swofftmp"}, 1);
        if (bfrc != -EINVAL) {
            out.print(klog::level::ERROR,
                      "swapofftest: swapoff flags!=0 rc=%d expected -EINVAL\n",
                      bfrc);
            rc = -EIO;
            goto cleanup;
        }
    }
    out.print(klog::level::INFO,
              "swapofftest: fragmented_ram ok slots=%u drained_chunks=%u "
              "drained_pages=%u order3=%u\n",
              (unsigned)kStressSlotsTotal, (unsigned)drained_chunks,
              (unsigned)drained_pages, (unsigned)order3_seen);
    rt_marker("SWAPOFFTEST_DRAIN_OK");

    /* 释放本轮对象；继续同窗口复用与空 storage 回归。 */
    delete st;
    st = nullptr;
    swapoff_fixture_cleanup(&fx);

    /* ── 第 2 轮：同窗口/同 area 复用（8B 头/Linux 头保留反证）。 ── */
    {
        kblk::block_device win2{};
        swap_storage_t* st2 = nullptr;
        swapoff_fixture fx2{};
        rc = make_stress_frag_storage(disk, &win2, &st2);
        if (rc != 0 || st2 == nullptr) {
            out.print(klog::level::ERROR,
                      "swapofftest: reuse swapon failed rc=%d\n", rc);
            rc = rc != 0 ? rc : -ENOMEM;
            goto cleanup;
        }
        if (st2->total_slots() != kStressSlotsTotal ||
            st2->free_slots() != kStressSlotsUsable) {
            out.print(klog::level::ERROR,
                      "swapofftest: reuse fixture slots total=%llu free=%llu\n",
                      (unsigned long long)st2->total_slots(),
                      (unsigned long long)st2->free_slots());
            (void)st2->swapoff();
            delete st2;
            rc = -EIO;
            goto cleanup;
        }
        const uint64_t free0 = st2->free_slots();
        rc = swapoff_fixture_prepare(&fx2, out);
        if (rc != 0) {
            if (st2->is_active()) {
                (void)runtime_swapin_all_swapped();
                (void)st2->swapoff();
            }
            delete st2;
            swapoff_fixture_cleanup(&fx2);
            goto cleanup;
        }
        rc = swapoff_verify_pre_state(out, st2, fx2, free0, 0);
        if (rc != 0) {
            if (st2->is_active()) {
                (void)runtime_swapin_all_swapped();
                (void)st2->swapoff();
            }
            delete st2;
            swapoff_fixture_cleanup(&fx2);
            goto cleanup;
        }
        vm_stat_snapshot vb2{};
        vm_stat_snapshot_read(&vb2);
        const int offrc2 = st2->swapoff();
        if (offrc2 != 0) {
            out.print(klog::level::ERROR,
                      "swapofftest: reuse swapoff failed rc=%d\n", offrc2);
            if (st2->is_active()) {
                (void)runtime_swapin_all_swapped();
                (void)st2->swapoff();
            }
            delete st2;
            swapoff_fixture_cleanup(&fx2);
            rc = offrc2;
            goto cleanup;
        }
        if (st2->is_active() || find_active_storage() != nullptr) {
            delete st2;
            swapoff_fixture_cleanup(&fx2);
            rc = -EIO;
            out.print(klog::level::ERROR,
                      "swapofftest: reuse storage still active\n");
            goto cleanup;
        }
        rc = swapoff_verify_global_post(out, vb2, fx2.total_pages);
        if (rc == 0) rc = swapoff_verify_chunks(out, &fx2);
        delete st2;
        swapoff_fixture_cleanup(&fx2);
        if (rc != 0) goto cleanup;
    }
    rt_marker("SWAPOFFTEST_REUSE_OK");

    /* ── 第 3 轮：空 storage swapoff 回归。 ── */
    {
        kblk::block_device win3{};
        swap_storage_t* st3 = nullptr;
        rc = make_stress_frag_storage(disk, &win3, &st3);
        if (rc != 0 || st3 == nullptr) {
            out.print(klog::level::ERROR,
                      "swapofftest: empty swapon failed rc=%d\n", rc);
            rc = rc != 0 ? rc : -ENOMEM;
            goto cleanup;
        }
        vm_stat_snapshot vb3{};
        vm_stat_snapshot_read(&vb3);
        const int offrc3 = st3->swapoff();
        if (offrc3 != 0) {
            out.print(klog::level::ERROR,
                      "swapofftest: empty swapoff failed rc=%d\n", offrc3);
            delete st3;
            rc = offrc3;
            goto cleanup;
        }
        const int active_ok = st3->is_active() ||
                              find_active_storage() != nullptr;
        delete st3;
        if (active_ok) {
            out.print(klog::level::ERROR,
                      "swapofftest: empty storage still active\n");
            rc = -EIO;
            goto cleanup;
        }
        rc = swapoff_verify_global_post(out, vb3, 0);
        if (rc != 0) goto cleanup;
    }
    rt_marker("SWAPOFFTEST_EMPTY_OK");

    /* ── 负向：从未 active 的对象 swapoff → -EINVAL。 ── */
    {
        swap_storage_t* fresh = new swap_storage_t();
        if (fresh == nullptr) { rc = -ENOMEM; goto cleanup; }
        const int frc = fresh->swapoff();
        delete fresh;
        if (frc != -EINVAL) {
            out.print(klog::level::ERROR,
                      "swapofftest: inactive object swapoff rc=%d expected "
                      "-EINVAL\n", frc);
            rc = -EIO;
            goto cleanup;
        }
    }
    rc = 0;
    out.print(klog::level::INFO, "swapofftest: all ok\n");
    rt_marker("SWAPOFFTEST_ALL_OK");

cleanup:
    if (st != nullptr) {
        if (st->is_active()) {
            (void)runtime_swapin_all_swapped();
            (void)st->swapoff();
        }
        delete st;
        st = nullptr;
    }
    swapoff_fixture_cleanup(&fx);
    disk->teardown();
    delete disk;
    if (rc != 0) {
        out.print(klog::level::ERROR, "swapofftest: failed rc=%d\n", rc);
    }
    return rc;
}

/* 模式 B：active storage 上制造 SWAPPED chunk，经真实 vfs_swapoff 路径入口
 * 全量排干（与 kshell `swapoff <path>` 同路径；bdev entry 持有并释放 storage）。 */
int runtime_swapoff_path(const char* path, exec_log_slice& out)
{
    if (path == nullptr || path[0] == '\0') return -EINVAL;
    (void)ummu_init();
    swap_storage_t* st = find_active_storage();
    if (st == nullptr) {
        out.print(klog::level::ERROR,
                  "swapofftest: %s: no active swap storage (run swapon first)\n",
                  path);
        return -EINVAL;
    }
    vfs_view_t* view = vfs_kshell_view_borrow();
    if (view == nullptr || view->root == nullptr) {
        out.print(klog::level::ERROR, "swapofftest: no kshell view\n");
        return -ENOENT;
    }
    const path_t* base = kshell_cwd::borrow();
    swapoff_fixture fx{};
    int rc = 0;
    uint32_t order3_seen = 0;
    uint32_t drained_chunks = 0;
    uint32_t drained_pages = 0;
    vm_stat_snapshot vb{};
    int offrc = 0;
    const uint64_t free0 = st->free_slots();
    const uint64_t sw0 = st->swapped_chunks();
    if (sw0 != 0) {
        out.print(klog::level::ERROR,
                  "swapofftest: path mode requires fresh storage (swapped=%llu)\n",
                  (unsigned long long)sw0);
        return -EBUSY;
    }

    rc = swapoff_fixture_prepare(&fx, out);
    if (rc != 0) goto cleanup;
    rc = swapoff_verify_pre_state(out, st, fx, free0, sw0);
    if (rc != 0) goto cleanup;
    order3_seen = fx.ord3 == 3 ? 1u : 0u;
    drained_chunks = fx.total_chunks;
    drained_pages = fx.total_pages;

    /* flags≠0 在路径入口先拒绝且不影响 active storage。 */
    {
        const int bfrc = vfs_swapoff(view, {base, path}, 1);
        if (bfrc != -EINVAL) {
            out.print(klog::level::ERROR,
                      "swapofftest: path flags!=0 rc=%d expected -EINVAL\n",
                      bfrc);
            rc = -EIO;
            goto cleanup;
        }
        if (!st->is_active() || st->swapped_chunks() != fx.total_chunks ||
            st->free_slots() + fx.total_pages != free0) {
            out.print(klog::level::ERROR,
                      "swapofftest: flags!=0 mutated state\n");
            rc = -EIO;
            goto cleanup;
        }
    }

    vm_stat_snapshot_read(&vb);
    offrc = vfs_swapoff(view, {base, path}, 0);
    if (offrc != 0) {
        rc = offrc;
        out.print(klog::level::ERROR,
                  "swapofftest: vfs_swapoff(%s) failed rc=%d\n", path, offrc);
        goto cleanup;
    }
    /* bdev_swap_swapoff 成功已 delete storage；不得再解引用 st。 */
    st = nullptr;
    if (find_active_storage() != nullptr) {
        out.print(klog::level::ERROR,
                  "swapofftest: active storage remains after path swapoff\n");
        rc = -EIO;
        goto cleanup;
    }
    rc = swapoff_verify_global_post(out, vb, fx.total_pages);
    if (rc != 0) goto cleanup;
    rc = swapoff_verify_chunks(out, &fx);
    if (rc != 0) goto cleanup;

    /* 负向：同一路径重复 swapoff → -EINVAL，全局仍空。 */
    {
        const int again = vfs_swapoff(view, {base, path}, 0);
        if (again != -EINVAL) {
            out.print(klog::level::ERROR,
                      "swapofftest: repeat path swapoff rc=%d expected "
                      "-EINVAL\n", again);
            rc = -EIO;
            goto cleanup;
        }
        rc = swapoff_verify_global_post(out, vb, fx.total_pages);
        if (rc != 0) goto cleanup;
    }
    out.print(klog::level::INFO,
              "swapofftest: path_entry ok drained_chunks=%u drained_pages=%u "
              "order3=%u\n",
              (unsigned)drained_chunks, (unsigned)drained_pages,
              (unsigned)order3_seen);
    rt_marker("SWAPOFFTEST_PATH_OK");
    out.print(klog::level::INFO, "swapofftest: all ok\n");
    rt_marker("SWAPOFFTEST_ALL_OK");
    rc = 0;

cleanup:
    if (rc != 0) {
        (void)runtime_swapin_all_swapped();
    }
    swapoff_fixture_cleanup(&fx);
    if (rc != 0) {
        out.print(klog::level::ERROR, "swapofftest: failed rc=%d\n", rc);
    }
    return rc;
}

bool swoff_copy_path(const token_t& tk, char* dst, size_t cap)
{
    if (tk.str == nullptr || dst == nullptr || cap == 0) return false;
    if (tk.len == 0 || tk.len >= cap) return false;
    for (size_t i = 0; i < tk.len; ++i) dst[i] = tk.str[i];
    dst[tk.len] = '\0';
    return true;
}

int cmd_swapofftest(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count == 0 || line->token_count > 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: swapofftest [<path>]\n");
        return -EINVAL;
    }
    if (line->token_count == 1) return runtime_swapoff_engine(out);
    char path[VFS_PATH_MAX];
    if (!swoff_copy_path(line->tokens[1], path, sizeof(path))) {
        out.print(klog::level::ERROR,
                  "swapofftest: invalid or too long path\n");
        return -EINVAL;
    }
    return runtime_swapoff_path(path, out);
}

const kshell_v2_cmd_t g_swap_runtime_command_table[] = {
    {"swaptest", "0.2.3 phase5/6 runtime swap/bdev mem_wiring/multi-AS concurrency self-test",
        cmd_swaptest, command_risk_level_t::WARNING, false},
    {"kswapdtest", "0.2.3 phase7 runtime kswapd low-pressure reclaim self-test",
        cmd_kswapdtest, command_risk_level_t::WARNING, false},
    {"swapstress", "0.2.3 phase8 runtime mixed/slot-exhaustion/borrow/concurrency stress self-test",
        cmd_swapstress, command_risk_level_t::WARNING, false},
    {"swapofftest", "0.2.3 swapoff runtime drain/reuse/path-entry self-test <swapofftest [<path>]>",
        cmd_swapofftest, command_risk_level_t::WARNING, false},
};

} // namespace

void register_swap_runtime_kshell_commands()
{
    kshell_v2::command_register_table(
        g_swap_runtime_command_table,
        sizeof(g_swap_runtime_command_table) /
            sizeof(g_swap_runtime_command_table[0]));
}
