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
#include "abi/usercall_abi.h"

namespace {

constexpr uint64_t kPage = 4096;
constexpr uint32_t kRamPages = 64;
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
                  "kswapdtest: timeout waiting high=%llu free=%llu\n",
                  (unsigned long long)high,
                  (unsigned long long)FreePagesAllocator::get_free_pages());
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
            spinlock_interrupt_about_guard g(h->lock);
            content_tree* tree = content_host_tree(h);
            tree->pages.for_each([&](uint64_t, chunk& c) {
                chunk_clear_accessed(&c);
                return true;
            });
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

const kshell_v2_cmd_t g_swap_runtime_command_table[] = {
    {"swaptest", "0.2.3 phase5/6 runtime swap/bdev mem_wiring/multi-AS concurrency self-test",
        cmd_swaptest, command_risk_level_t::WARNING, false},
    {"kswapdtest", "0.2.3 phase7 runtime kswapd low-pressure reclaim self-test",
        cmd_kswapdtest, command_risk_level_t::WARNING, false},
};

} // namespace

void register_swap_runtime_kshell_commands()
{
    kshell_v2::command_register_table(
        g_swap_runtime_command_table,
        sizeof(g_swap_runtime_command_table) /
            sizeof(g_swap_runtime_command_table[0]));
}
