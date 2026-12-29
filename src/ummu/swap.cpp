/*
 * ummu/swap.cpp — swap 引擎核心（0.2.3 阶段 3，draft）
 *
 * 负责：
 *   · swap_interval_t 排序/校验/连续逻辑槽域映射（slot 0 保留 8B 头）；
 *   · swap_alloc_engine = BCB_fnd_V5 护栏包装（4K 槽号 <-> BCB offset，槽 0
 *     与尾部保留、四道释放护栏）；
 *   · global_swap_storages[64] / area_id 登记/注销；
 *   · swap_io_pool 预分配 IO 槽 + 外部 swap_bio 两阶段 async/wait；
 *   · 跨 interval + max_hw_bytes 预分段（每段单片内联，回收路径零堆分配）；
 *   · gendisk 区间登记树（零分配侵入红黑树，只查重叠、不合并）。
 *
 * 锁纪律（同 commit 同步 Docs/LockDiscipline.md）：
 *   · global_swap_storages_lock / swap_storage_t::lock / gendisk::window_lock
 *     都是叶锁，互不嵌套；
 *   · host.lock 与 storage lock 不嵌套：先 host.lock 置/清 latch，放锁后
 *     再取 storage lock 做槽/池/计数；I/O 提交/wait 与 FPA 一律在锁外；
 *   · swap*_async/wait 线程态 IF=1；异步接口 fail-fast（不阻塞等池槽），
 *     池瞬时占用/无连续段返回 -EBUSY，请求本身超池容量返回 -ENOMEM。
 */
#include "ummu/swap.hpp"
#include "ummu/host.h"
#include "ummu/content_tree.h"
#include "ummu/ummu.h"
#include "memory/FreePagesAllocator.h"
#include "memory/vm_stat.h"
#include "ummu/chunk_account.h"
#include "memory/main_phyaddr_access_window.h"
#include "Scheduler/kthread_abi.h"
#include "util/lock.h"
#ifdef KERNEL_MODE
#include "memory/kpoolmemmgr.h"
#endif

#include <cerrno>
#include <cstdint>
#include <new>

static_assert(alignof(kblk::bio) <= alignof(uint64_t),
              "kblk::bio raw pool must remain 8-byte aligned");
static_assert(sizeof(ummu::swap_detail::interval_desc_t) > 0,
              "swap internal header must be visible");

/* ── 全局 storage 表 ─────────────────────────────────────────────────── */
swap_storage_t* global_swap_storages[SWAP_MAX_STORAGES] = {};
spinlock_cpp_t global_swap_storages_lock;

/* 全局表 lookup 保活：swap_storage_t 私有 friend（见 swap.hpp）。
 * lookup_refs_ 只在本锁内增/减；Phase6 摘表后等待归零再置 inactive。 */
struct swap_storage_lookup_access {
    static swap_storage_t* pin(uint8_t area_id)
    {
        if (area_id >= SWAP_MAX_STORAGES) return nullptr;
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        swap_storage_t* st = global_swap_storages[area_id];
        if (st != nullptr) ++st->lookup_refs_;
        return st;
    }

    static void unpin(swap_storage_t* st)
    {
        if (st == nullptr) return;
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        if (st->lookup_refs_ > 0) --st->lookup_refs_;
    }

    static uint32_t refs(swap_storage_t* st)
    {
        if (st == nullptr) return 0;
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        return st->lookup_refs_;
    }

    static uint32_t pin_all(swap_storage_t** out)
    {
        uint32_t n = 0;
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i) {
            swap_storage_t* st = global_swap_storages[i];
            if (st != nullptr) {
                ++st->lookup_refs_;
                out[n++] = st;
            }
        }
        return n;
    }

    static bool active_unfrozen(swap_storage_t* st)
    {
        if (st == nullptr) return false;
        spinlock_interrupt_about_guard g(st->lock);
        return st->active_ && !st->swapoff_in_progress;
    }

    static bool swapping_off(swap_storage_t* st)
    {
        if (st == nullptr) return false;
        spinlock_interrupt_about_guard g(st->lock);
        return st->swapoff_in_progress;
    }
};

namespace {

constexpr uint64_t kSlotBytes = SWAP_SLOT_BYTES; /* 4096 */

inline uint64_t order_bytes(uint8_t order)
{
    return kSlotBytes << order;
}

inline bool valid_order(uint8_t order)
{
    return order < 52; /* 2^51 * 4K 仍可放进 uint64；实际受 FPA/BCB 限制 */
}

inline int kblk_errno(kblk::status st)
{
    (void)st;
    return -EIO;
}

inline uint64_t pool_words_for_slots(uint32_t slots)
{
    return (static_cast<uint64_t>(slots) + 7ull) >> 3;
}

inline bool pool_bit_get(const uint8_t* bm, uint64_t i)
{
    return ((bm[i >> 3] >> (i & 7)) & 1u) != 0;
}

inline void pool_bit_set(uint8_t* bm, uint64_t i, bool on)
{
    const uint8_t mask = static_cast<uint8_t>(1u << (i & 7));
    if (on)
        bm[i >> 3] = static_cast<uint8_t>(bm[i >> 3] | mask);
    else
        bm[i >> 3] = static_cast<uint8_t>(bm[i >> 3] & ~mask);
}

inline uint8_t free_area_id_locked()
{
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i) {
        if (global_swap_storages[i] == nullptr)
            return static_cast<uint8_t>(i);
    }
    return 0xFF;
}

/* 读/校验/首次写入逻辑槽 0 的 8B 引擎头（位于第一 interval 的起始 LBA）。
 * 使用一张临时 FPA 页做块层读改写；Linux swap 头由外部 mkswap 生成，
 * 引擎不触碰 1024/4086 等字段。全 0 才写入引擎头，否则必须匹配。 */
int prepare_slot0_header(const ummu::swap_detail::interval_desc_t& first)
{
    phyaddr_t page = 0;
    const int arc = FreePagesAllocator::alloc(
        kSlotBytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, &page);
    if (arc < 0 || page == 0) return -ENOMEM;

    uint8_t* buf = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(page)));
    kblk::pbuf_t pbuf{page, kSlotBytes};

    int ret = 0;
    kblk::bio rb(*first.blk, kblk::op::read, first.in_blk_base_lba, 1, pbuf);
    kblk::status st = rb.submit();
    if (st == kblk::status::ok) st = rb.wait();
    else (void)rb.wait();
    if (st != kblk::status::ok) {
        ret = -EIO;
        goto done;
    }

    if (ummu::swap_detail::header_is_zero(buf)) {
        ummu::swap_detail::header_encode(buf);
        kblk::bio wb(*first.blk, kblk::op::write, first.in_blk_base_lba, 1, pbuf);
        st = wb.submit();
        if (st == kblk::status::ok) st = wb.wait();
        else (void)wb.wait();
        if (st != kblk::status::ok) {
            ret = -EIO;
            goto done;
        }
    } else if (!ummu::swap_detail::header_valid(buf)) {
        ret = -EINVAL;
    }

done:
    (void)FreePagesAllocator::free(page, kSlotBytes, /*exact=*/true);
    return ret;
}

/* ── swapoff 私有 plan / 批次元数据（仅管理员线程 swapoff() 使用）────────
 * 全部一次性堆分配，不进入 storage io_pool；不改变回收热路径零分配前提。 */
struct swapoff_plan_item {
    swap_bio bio{};
    uint64_t tree_off = 0;   /* chunk 在 content_tree.pages 中的起始字节偏移 */
    uint64_t slots = 0;      /* 1ull << order */
    uint8_t  stage = 0;      /* 0=empty 1=latched 2=frames_ready 3=io_done 4=committed */
};

struct swapoff_batch_ctx {
    uint64_t*   raw_words = nullptr; /* 私有 bio 原始存储（uint64_t 数组） */
    kblk::bio*  raw_bios = nullptr;  /* 指向 raw_words 的 bio 存储视图 */
    kblk::bio** bio_ptrs = nullptr;  /* 单批 bio 指针表 */
    uint32_t    bio_cap = 0;         /* 单批最大 bio 数 */
};

constexpr uint32_t kSwapoffDrainMaxAttempts = 200000;
constexpr uint32_t kSwapoffMaxStablePasses = 8;
constexpr uint32_t kSwapoffBatchTargetBios = 64;
constexpr uint32_t kSwapoffFpaBusyRetries = 8;
constexpr uint64_t kSwapoffFreeMarginBytes = 1ull << 20;

/* swapoff Phase1/Phase2 元数据分配：必须是可失败返回 nullptr 的非 panic 路径。
 *   · 内核：直接走 __wrapped_heap_alloc（kpoolmemmgr 失败返负 errno，不 panic；
 *     全局 operator new 在 OOM 时 panic，无法支撑 -ENOMEM 回滚契约）；
 *   · 宿主测试：直接标量 ::operator new(bytes)（测试替换全局 operator new
 *     注入 nullptr），配对 ::operator delete。 */
void* swapoff_meta_alloc(uint64_t bytes)
{
    if (bytes == 0) return nullptr;
#ifdef KERNEL_MODE
    void* p = nullptr;
    const int rc = __wrapped_heap_alloc(bytes, &p, default_flags);
    if (rc < 0 || p == nullptr) return nullptr;
    return p;
#else
    return ::operator new(static_cast<size_t>(bytes));
#endif
}

void swapoff_meta_free(void* p)
{
    if (p == nullptr) return;
#ifdef KERNEL_MODE
    __wrapped_heap_free(p);
#else
    ::operator delete(p);
#endif
}

} // namespace

/* ── swap_storage_t 生命周期 ─────────────────────────────────────────── */

swap_storage_t::swap_storage_t() = default;

swap_storage_t::~swap_storage_t()
{
    /* 契约：析构前必须已 swapoff 且无在途请求。析构只释放自身内存资源，
     * 不触碰 global_swap_storages / gendisk 登记树等业务状态。 */
    destroy_io_pool();
    destroy_alloc_engine();
    delete[] intervals;
    delete[] window_regs;
    intervals = nullptr;
    window_regs = nullptr;
    intervals_count = 0;
    registered_windows_ = 0;
}

/* ── 槽分配引擎包装 ──────────────────────────────────────────────────── */

int swap_storage_t::build_alloc_engine()
{
    if (pages_count_ == 0) return -EINVAL;
    const uint8_t m = ummu::swap_detail::calc_model_order(pages_count_);
    if (m >= 63) return -EINVAL;
    const uint64_t words = ummu::swap_detail::alloc_bitmap_words(m);
    if (words == 0) return -EINVAL;

    uint64_t* bm = new uint64_t[words];
    if (bm == nullptr) return -ENOMEM;
    if (!ummu::swap_detail::init_alloc_bitmap(bm, words, m, pages_count_)) {
        delete[] bm;
        return -EINVAL;
    }

    alloc_engine.fnd.inherit_init(reinterpret_cast<vaddr_t>(bm), m);
    const loc_code_t lc = alloc_engine.fnd.fold_up_from_leaves();
    if (lc != 0) {
        delete[] bm;
        alloc_engine = swap_alloc_engine{};
        return -EIO;
    }

    alloc_engine.bitmap = reinterpret_cast<uint8_t*>(bm);
    alloc_engine.model_order = m;
    alloc_engine.usable_lo = 1; /* 逻辑槽 0 保留 */
    alloc_engine.usable_hi = pages_count_;
    return 0;
}

void swap_storage_t::destroy_alloc_engine()
{
    if (alloc_engine.bitmap != nullptr) {
        delete[] reinterpret_cast<uint64_t*>(alloc_engine.bitmap);
        alloc_engine.bitmap = nullptr;
    }
    alloc_engine.fnd = BCB_fnd_V5{};
    alloc_engine.model_order = 0;
    alloc_engine.usable_lo = 0;
    alloc_engine.usable_hi = 0;
}

int swap_storage_t::alloc_slot(uint8_t order, uint64_t* out_base_slot)
{
    /* 调用方持 storage.lock；free_slots_ 与分配器同临界区更新。 */
    const int rc = ummu::swap_detail::alloc_slot(alloc_engine.fnd,
                                                 alloc_engine.model_order,
                                                 alloc_engine.usable_lo,
                                                 alloc_engine.usable_hi,
                                                 order, out_base_slot);
    if (rc != 0) return rc;
    const uint64_t slots = 1ull << order;
    if (free_slots_ < slots) {
        (void)ummu::swap_detail::free_slot(alloc_engine.fnd,
                                           alloc_engine.model_order,
                                           alloc_engine.usable_lo,
                                           alloc_engine.usable_hi,
                                           order, *out_base_slot);
        *out_base_slot = 0;
        return -EIO;
    }
    free_slots_ -= slots;
    vm_stat_swap_free_sub(slots);
    return 0;
}

int swap_storage_t::free_slot(uint8_t order, uint64_t base_slot)
{
    const int rc = ummu::swap_detail::free_slot(alloc_engine.fnd,
                                                alloc_engine.model_order,
                                                alloc_engine.usable_lo,
                                                alloc_engine.usable_hi,
                                                order, base_slot);
    if (rc != 0) return rc;
    free_slots_ += (1ull << order);
    vm_stat_swap_free_add(1ull << order);
    return 0;
}

/* 0.2.3 阶段 4：统一释放分派（SWAPPED 记录）归还槽。调用方不得持本锁。 */
int swap_storage_t::release_swapped_slot(uint8_t order, uint64_t base_slot)
{
    spinlock_interrupt_about_guard g(lock);
    if (!active_) return -EINVAL;
    const int rc = free_slot(order, base_slot);
    if (rc != 0) return rc;
    if (in_storage_chunks_ == 0) return -EIO; /* 记账违约防御：槽已还，计数不掩盖 */
    --in_storage_chunks_;
    return 0;
}

/* chunk_release.cpp 的弱桥接目标：先 global 查表（叶锁）→ 放锁 → storage
 * lock 归还；两把叶锁不嵌套，也不与 host.lock 嵌套。 */
extern "C" int swap_engine_release_slot_for_area(uint8_t area_id, uint8_t order,
                                                 uint64_t base_slot)
{
    if (area_id >= SWAP_MAX_STORAGES) return -EINVAL;
    swap_storage_t* st = swap_storage_lookup_access::pin(area_id);
    if (st == nullptr) return -ENODEV;
    const int rc = st->release_swapped_slot(order, base_slot);
    swap_storage_lookup_access::unpin(st);
    return rc;
}

void swap_storage_t::status_snapshot(swap_storage_status_t* out)
{
    if (out == nullptr) return;
    spinlock_interrupt_about_guard g(lock);
    out->area_id = area_id_;
    out->active = active_;
    out->total_slots = pages_count_;
    out->free_slots = free_slots_;
    out->swapped_chunks = in_storage_chunks_;
    out->swap_in_pages = swap_in_pages_;
    out->swap_out_pages = swap_out_pages_;
}

int swap_storage_t::reconcile(swap_storage_reconcile* out)
{
    if (out == nullptr) return -EINVAL;
    *out = swap_storage_reconcile{};
    spinlock_interrupt_about_guard g(lock);
    if (!active_) return -EINVAL;

    out->area_id = area_id_;
    out->total_slots = pages_count_;
    out->usable_slots = pages_count_ > 0 ? pages_count_ - 1 : 0;
    out->free_slots = free_slots_;
    out->swapped_chunks = in_storage_chunks_;
    out->swap_in_pages = swap_in_pages_;
    out->swap_out_pages = swap_out_pages_;
    out->inflight = inflight_count_;

    uint64_t calc = 0;
    const uint8_t max_ord = alloc_engine.fnd.get_max_order();
    for (uint8_t o = 0; o <= max_ord && o < 65; ++o) {
        calc += alloc_engine.fnd.get_free_count(o) << o;
    }
    out->bcb_free_slots = calc;
    out->bcb_valid = (alloc_engine.fnd.btree_validation() == 0);

    uint64_t used_pool = 0;
    if (io_pool.slot_bitmap != nullptr) {
        for (uint32_t i = 0; i < io_pool.bio_pool_size; ++i) {
            if (pool_bit_get(io_pool.slot_bitmap, i)) ++used_pool;
        }
    }
    out->io_pool_used = used_pool;

    const uint64_t used_slots =
        out->usable_slots >= out->free_slots
            ? out->usable_slots - out->free_slots : 0;
    bool ok = out->bcb_valid && (out->free_slots == out->bcb_free_slots) &&
              (out->swapped_chunks <= used_slots) &&
              (out->free_slots <= out->usable_slots);
    if (out->inflight == 0 && used_pool != 0) ok = false;
    if (out->inflight > 0 && used_pool < out->inflight) ok = false;
    out->slot_ok = ok;
    return 0;
}

int swap_global_reconcile(swap_reconcile_result* out)
{
    if (out == nullptr) return -EINVAL;
    *out = swap_reconcile_result{};

    swap_storage_t* ptrs[SWAP_MAX_STORAGES] = {};
    const uint32_t total = swap_storage_lookup_access::pin_all(ptrs);

    bool all_slot_ok = true;
    bool all_bcb_ok = true;
    for (uint32_t i = 0; i < total; ++i) {
        swap_storage_reconcile sr{};
        const int rc = ptrs[i]->reconcile(&sr);
        swap_storage_lookup_access::unpin(ptrs[i]);
        if (rc != 0) continue;
        ++out->active_storages;
        out->total_slots += sr.total_slots;
        out->usable_slots += sr.usable_slots;
        out->free_slots_sum += sr.free_slots;
        out->bcb_free_slots_sum += sr.bcb_free_slots;
        out->swapped_chunks_sum += sr.swapped_chunks;
        out->swap_in_pages_sum += sr.swap_in_pages;
        out->swap_out_pages_sum += sr.swap_out_pages;
        out->inflight_sum += sr.inflight;
        out->io_pool_used_sum += sr.io_pool_used;
        if (!sr.slot_ok) all_slot_ok = false;
        if (!sr.bcb_valid) all_bcb_ok = false;
    }

    vm_stat_snapshot vm{};
    vm_stat_snapshot_read(&vm);
    out->vm_swap_total_pages = vm.swap_total_pages;
    out->vm_swap_free_pages = vm.swap_free_pages;
    out->vm_pswpin_pages = vm.pswpin_pages;
    out->vm_pswpout_pages = vm.pswpout_pages;
    out->bcb_valid = all_bcb_ok;
    out->slots_ok = all_slot_ok &&
                    out->free_slots_sum == out->bcb_free_slots_sum &&
                    out->swapped_chunks_sum <=
                        (out->usable_slots >= out->free_slots_sum
                             ? out->usable_slots - out->free_slots_sum : 0);
    out->counters_ok =
        (out->vm_swap_total_pages == out->usable_slots) &&
        (out->vm_swap_free_pages == out->free_slots_sum) &&
        (out->vm_pswpin_pages >= out->swap_in_pages_sum) &&
        (out->vm_pswpout_pages >= out->swap_out_pages_sum);
    out->ok = all_slot_ok && out->bcb_valid && out->slots_ok &&
              out->counters_ok;
    return out->ok ? 0 : -EIO;
}

int swap_global_status_snapshot(swap_storage_status_t* out, uint32_t cap,
                                uint32_t* out_count)
{
    if (out == nullptr || out_count == nullptr || cap == 0) return -EINVAL;
    *out_count = 0;

    swap_storage_t* ptrs[SWAP_MAX_STORAGES] = {};
    const uint32_t total = swap_storage_lookup_access::pin_all(ptrs);

    uint32_t written = 0;
    for (uint32_t i = 0; i < total; ++i) {
        swap_storage_status_t st{};
        ptrs[i]->status_snapshot(&st);
        swap_storage_lookup_access::unpin(ptrs[i]);
        if (!st.active) continue;
        if (written >= cap) {
            for (uint32_t j = i + 1; j < total; ++j)
                swap_storage_lookup_access::unpin(ptrs[j]);
            *out_count = written;
            return -ENOSPC;
        }
        out[written++] = st;
    }
    *out_count = written;
    return 0;
}

int swap_storage_t::resolve_interval(uint64_t slot,
                                     kblk::block_device** out_blk,
                                     uint64_t* out_lba,
                                     uint64_t* out_max_lba)
{
    return ummu::swap_detail::resolve_slot(intervals, intervals_count, slot,
                                           out_blk, out_lba, out_max_lba);
}

/* ── IO 槽池 ─────────────────────────────────────────────────────────── */

int swap_storage_t::init_io_pool()
{
    const uint32_t n = io_pool.bio_pool_size;
    if (n == 0) return -EINVAL;

    const uint64_t bytes = static_cast<uint64_t>(n) * sizeof(kblk::bio);
    const uint64_t words = (bytes + 7ull) >> 3;
    uint64_t* raw = new uint64_t[words];
    if (raw == nullptr) return -ENOMEM;

    kblk::bio** ptrs = new kblk::bio*[n];
    if (ptrs == nullptr) {
        delete[] raw;
        return -ENOMEM;
    }
    const uint64_t bm_bytes = pool_words_for_slots(n);
    uint8_t* bm = new uint8_t[bm_bytes];
    if (bm == nullptr) {
        delete[] ptrs;
        delete[] raw;
        return -ENOMEM;
    }
    __builtin_memset(bm, 0, bm_bytes);

    io_pool.bio_pool = reinterpret_cast<kblk::bio*>(raw);
    io_pool.bio_ptrs_pool = ptrs;
    io_pool.slot_bitmap = bm;
    for (uint32_t i = 0; i < n; ++i)
        io_pool.bio_ptrs_pool[i] = &io_pool.bio_pool[i];
    return 0;
}

void swap_storage_t::destroy_io_pool()
{
    if (io_pool.bio_pool != nullptr) {
        delete[] reinterpret_cast<uint64_t*>(io_pool.bio_pool);
        io_pool.bio_pool = nullptr;
    }
    if (io_pool.bio_ptrs_pool != nullptr) {
        delete[] io_pool.bio_ptrs_pool;
        io_pool.bio_ptrs_pool = nullptr;
    }
    if (io_pool.slot_bitmap != nullptr) {
        delete[] io_pool.slot_bitmap;
        io_pool.slot_bitmap = nullptr;
    }
    io_pool.bio_pool_size = 0;
}

/* 调用方持 storage.lock。token 编码 (start << 32) | count（count>0 ⇒ 非 0）。 */
void* swap_storage_t::acquire_io_slot(swap_bio* bio)
{
    if (bio == nullptr || io_pool.slot_bitmap == nullptr ||
        io_pool.bio_ptrs_pool == nullptr || io_pool.bio_pool == nullptr)
        return nullptr;
    const uint64_t need = bio->bio_count;
    const uint64_t cap = io_pool.bio_pool_size;
    if (need == 0 || need > cap) return nullptr;

    for (uint64_t start = 0; start + need <= cap; ++start) {
        bool free = true;
        for (uint64_t k = 0; k < need; ++k) {
            if (pool_bit_get(io_pool.slot_bitmap, start + k)) {
                free = false;
                break;
            }
        }
        if (!free) continue;
        for (uint64_t k = 0; k < need; ++k)
            pool_bit_set(io_pool.slot_bitmap, start + k, true);
        bio->bios = &io_pool.bio_ptrs_pool[start];
        const uintptr_t tok =
            (static_cast<uintptr_t>(start) << 32) |
            static_cast<uintptr_t>(need);
        bio->io_token = reinterpret_cast<void*>(tok);
        return bio->io_token;
    }
    return nullptr;
}

/* 调用方持 storage.lock。 */
void swap_storage_t::release_io_slot(void* slot)
{
    if (slot == nullptr || io_pool.slot_bitmap == nullptr) return;
    const uintptr_t tok = reinterpret_cast<uintptr_t>(slot);
    const uint64_t start = static_cast<uint64_t>(tok >> 32);
    const uint64_t count = static_cast<uint64_t>(tok & 0xFFFFFFFFull);
    const uint64_t cap = io_pool.bio_pool_size;
    if (count == 0 || start > cap || count > cap - start) return;
    for (uint64_t k = 0; k < count; ++k)
        pool_bit_set(io_pool.slot_bitmap, start + k, false);
}

void swap_storage_t::destroy_bios_(swap_bio* bio)
{
    if (bio == nullptr) return;
    if (bio->bios != nullptr) {
        for (uint32_t i = 0; i < bio->bio_count; ++i) {
            if (bio->bios[i] != nullptr)
                bio->bios[i]->~bio();
        }
    }
    void* tok = bio->io_token;
    if (tok != nullptr) {
        spinlock_interrupt_about_guard g(lock);
        release_io_slot(tok);
    }
    bio->io_token = nullptr;
    bio->bios = nullptr;
}

/*
 * 预分段构造全部 kblk::bio 并逐个 submit（锁外调用）。
 * 任一步失败：排干已提交（含当前失败 bio 的在飞片）后返回 -EIO，调用方负责
 * destroy_bios_（析构已构造对象 + 归还池槽）、回滚槽/帧/latch。
 */
int swap_storage_t::submit_all_(swap_bio* bio)
{
    if (bio == nullptr || bio->bios == nullptr || bio->bio_count == 0)
        return -EIO;

    ummu::swap_detail::segment_cursor_t cur{};
    int rc = ummu::swap_detail::segment_cursor_init(
        intervals, intervals_count, bio->base_slot, bio->order,
        bio->paddr, &cur);
    if (rc != 0) return -EIO;

    const kblk::op op = (bio->dir == swap_bio_dir::out) ? kblk::op::write
                                                        : kblk::op::read;
    uint32_t built = 0;
    for (;;) {
        if (built >= bio->bio_count) break;
        ummu::swap_detail::bio_segment_t seg{};
        if (!ummu::swap_detail::segment_next(&cur, &seg)) {
            /* 逻辑上 count_bios 已校验过同一路径；保守地按已构造数清理。 */
            bio->bio_count = built;
            return -EIO;
        }
        kblk::bio* dst = bio->bios[built];
        if (dst == nullptr) {
            bio->bio_count = built;
            return -EIO;
        }
        kblk::pbuf_t pbuf{seg.paddr, seg.bytes};
        new (dst) kblk::bio(*seg.blk, op, seg.lba, seg.blocks, pbuf);
        ++built;
    }
    if (built != bio->bio_count) {
        bio->bio_count = built;
        return -EIO;
    }

    bio->submitted = 0;
    for (uint32_t i = 0; i < bio->bio_count; ++i) {
        const kblk::status st = bio->bios[i]->submit();
        if (st == kblk::status::ok) {
            ++bio->submitted;
            continue;
        }
        /* 排干：当前失败 bio 可能仍有已投出的片；之前已提交的也全部 wait。 */
        (void)bio->bios[i]->wait();
        for (uint32_t j = 0; j < i; ++j)
            (void)bio->bios[j]->wait();
        return kblk_errno(st);
    }
    return 0;
}

int swap_storage_t::wait_all_(swap_bio* bio)
{
    if (bio == nullptr || bio->bios == nullptr) return -EINVAL;
    int first = 0;
    for (uint32_t i = 0; i < bio->bio_count; ++i) {
        const kblk::status st = bio->bios[i]->wait();
        if (st != kblk::status::ok && first == 0)
            first = kblk_errno(st);
    }
    bio->status = first;
    return first;
}

/* ── swapon ──────────────────────────────────────────────────────────── */

int swap_storage_t::swapon(const Ktemplats::list_doubly<swap_interval_t>& swap_intervals,
                           uint32_t bio_pool_size)
{
    if (bio_pool_size == 0) return -EINVAL;
    {
        spinlock_interrupt_about_guard g(lock);
        if (active_) return -EINVAL;
    }

    /* list_doubly 仅提供非 const begin/end；这里只做只读遍历。 */
    Ktemplats::list_doubly<swap_interval_t>& l =
        const_cast<Ktemplats::list_doubly<swap_interval_t>&>(swap_intervals);
    uint32_t n = 0;
    for (auto it = l.begin(); it != l.end(); ++it) {
        if (n == 0xFFFFFFFFu) return -EINVAL;
        ++n;
    }
    if (n == 0) return -EINVAL;

    ummu::swap_detail::interval_desc_t* ivs =
        new ummu::swap_detail::interval_desc_t[n];
    if (ivs == nullptr) return -ENOMEM;
    uint32_t i = 0;
    int rc = 0;
    for (auto it = l.begin(); it != l.end(); ++it, ++i) {
        rc = ummu::swap_detail::validate_interval(
            (*it).blk, (*it).pages_count, (*it).in_blk_base_lba, &ivs[i]);
        if (rc != 0) {
            delete[] ivs;
            return rc;
        }
    }

    ummu::swap_detail::sort_intervals(ivs, n);
    uint64_t total_pages = 0;
    rc = ummu::swap_detail::finalize_intervals(ivs, n, &total_pages);
    if (rc != 0) {
        delete[] ivs;
        return rc;
    }

    /* 头校验/写入在资源分配前完成；失败不改任何全局/窗口状态。 */
    rc = prepare_slot0_header(ivs[0]);
    if (rc != 0) {
        delete[] ivs;
        return rc;
    }

    intervals = ivs;
    intervals_count = n;
    pages_count_ = total_pages;
    free_slots_ = total_pages > 0 ? total_pages - 1 : 0;
    in_storage_chunks_ = 0;
    swap_in_pages_ = 0;
    swap_out_pages_ = 0;
    inflight_count_ = 0;
    io_pool.bio_pool_size = bio_pool_size;

    auto cleanup_partial = [this]() {
        for (uint32_t k = 0; k < registered_windows_; ++k) {
            if (intervals != nullptr && window_regs != nullptr &&
                intervals[k].blk != nullptr &&
                intervals[k].blk->disk() != nullptr) {
                (void)intervals[k].blk->disk()->window_unregister(window_regs[k]);
            }
        }
        registered_windows_ = 0;
        destroy_io_pool();
        destroy_alloc_engine();
        delete[] intervals;
        delete[] window_regs;
        intervals = nullptr;
        window_regs = nullptr;
        intervals_count = 0;
        pages_count_ = 0;
        free_slots_ = 0;
        in_storage_chunks_ = 0;
        swap_in_pages_ = 0;
        swap_out_pages_ = 0;
        inflight_count_ = 0;
        active_ = false;
        swapoff_in_progress = false;
        area_id_ = 0xFF;
    };

    /* gendisk 区间登记项（一 interval 一项，数组随 storage 存活）。 */
    window_regs = new kblk::gendisk_window_reg[n]();
    if (window_regs == nullptr) {
        cleanup_partial();
        return -ENOMEM;
    }
    for (uint32_t k = 0; k < n; ++k) {
        window_regs[k].start_lba = intervals[k].disk_start_lba;
        window_regs[k].nr_lbas = intervals[k].disk_nr_lbas;
        window_regs[k].kind = kblk::gendisk_window_kind::swap;
        window_regs[k].owner = this;
    }

    rc = build_alloc_engine();
    if (rc != 0) {
        cleanup_partial();
        return rc;
    }
    rc = init_io_pool();
    if (rc != 0) {
        cleanup_partial();
        return rc;
    }

    /* 先对全部 interval 做一次无插入的重叠预检（含已有 claim 与输入间冲突）。 */
    for (uint32_t k = 0; k < n; ++k) {
        kblk::gendisk* disk = intervals[k].blk->disk();
        rc = disk->window_check(window_regs[k].start_lba,
                                window_regs[k].nr_lbas);
        if (rc != 0) {
            cleanup_partial();
            return rc;
        }
    }
    /* 原子登记：任一失败撤销已登记项。 */
    for (uint32_t k = 0; k < n; ++k) {
        kblk::gendisk* disk = intervals[k].blk->disk();
        rc = disk->window_register(window_regs[k]);
        if (rc != 0) {
            cleanup_partial();
            return rc;
        }
        ++registered_windows_;
    }

    /* 分配 area_id 并发布；并发抢同一个 id 时重试有限次。 */
    bool published = false;
    for (int tries = 0; tries < 4 && !published; ++tries) {
        uint8_t id = 0xFF;
        {
            spinlock_interrupt_about_guard g(global_swap_storages_lock);
            id = free_area_id_locked();
        }
        if (id == 0xFF) {
            cleanup_partial();
            return -EEXIST;
        }
        {
            spinlock_interrupt_about_guard g(lock);
            area_id_ = id;
            active_ = true;
            swapoff_in_progress = false;
        }
        bool ok = false;
        {
            spinlock_interrupt_about_guard g(global_swap_storages_lock);
            if (global_swap_storages[id] == nullptr) {
                lookup_refs_ = 0; /* 新发布实例无旧 lookup 持有者 */
                global_swap_storages[id] = this;
                /* R5：登记成功才对全局 SwapTotal/SwapFree 入账
                 * （SwapTotal 不含保留头槽 0，与 free_slots_ 同口径）。 */
                vm_stat_swap_total_add(pages_count_ > 0 ? pages_count_ - 1 : 0);
                vm_stat_swap_free_add(free_slots_);
                ok = true;
            }
        }
        if (ok) {
            published = true;
            break;
        }
        {
            spinlock_interrupt_about_guard g(lock);
            active_ = false;
            area_id_ = 0xFF;
        }
    }
    if (!published) {
        cleanup_partial();
        return -EEXIST;
    }
    return 0;
}

/* ── swapoff：swap_engine.md §6 全量排干 Phase 0-6 ───────────────────────
 * 错误集合：0 / -EINVAL（未 active）/ -ENOMEM（预分配真实不足）/ -EIO（I/O
 * 或内部不一致）/ -EBUSY（并发 swapoff、在途排干/扫描重试耗尽、计数不一致）。
 * 失败 Phase0-5 整体回滚：先清全部 latch → 解冻 → 锁外 wake → 逆序释放帧
 * 与元数据；chunk/槽/real_address/vm_stat 零变化，可重试。
 * 锁纪律：host.lock / storage.lock / global 表锁 / window_lock 互不嵌套；
 * chunk_dma_* 仅在 host.lock 内；FPA / kblk I/O / 元数据分配 / yield / wake
 * 全部在无自旋锁、IF=1 下执行。 */
int swap_storage_t::swapoff()
{
    if (!local_irq_enabled()) return -EBUSY;

    swapoff_plan_item* plan = nullptr;
    content_host_t** held = nullptr;
    swapoff_batch_ctx batch{};
    uint32_t count = 0;
    uint32_t held_count = 0;
    uint32_t plan_cap = 0;
    uint64_t snapshot = 0;
    uint8_t area = 0xFF;
    uint64_t total_pages = 0;
    uint64_t usable = 0;

    auto free_meta = [&]() {
        if (plan != nullptr) {
            for (uint32_t i = 0; i < plan_cap; ++i)
                plan[i].~swapoff_plan_item();
        }
        swapoff_meta_free(plan);
        plan = nullptr;
        plan_cap = 0;
        swapoff_meta_free(held);
        held = nullptr;
        swapoff_meta_free(batch.bio_ptrs);
        batch.bio_ptrs = nullptr;
        swapoff_meta_free(batch.raw_words);
        batch.raw_words = nullptr;
        batch.raw_bios = nullptr;
        batch.bio_cap = 0;
    };

    auto wake_live_excluding = [&](content_host_t* const* exclude,
                                   uint32_t exclude_count) {
        ummu_tree_cursor cur{};
        ummu_tree_cursor_reset(&cur);
        for (;;) {
            content_host_t* hs[8];
            uint32_t n = 0;
            bool done = false;
            const int src = ummu_tree_registry_scan(&cur, hs, 8, &n, &done);
            if (src < 0) break;
            for (uint32_t i = 0; i < n; ++i) {
                content_host_t* h = hs[i];
                bool skip = false;
                if (exclude != nullptr) {
                    for (uint32_t k = 0; k < exclude_count; ++k) {
                        if (exclude[k] == h) { skip = true; break; }
                    }
                }
                if (!skip) content_page_wake_all(content_host_tree(h));
                (void)ummu_host_put(h);
            }
            if (done) break;
        }
    };

    /* 统一回滚（Phase0-5 任意失败 / Phase5 防御性部分失败）：
     * 清未提交项 poll 的 latch → 解冻 → wake（held 去重 + 必要时全局活树）
     * → 逆序释放未提交换入帧 → 归还 held 引用 → 释放 plan/held/batch。
     * stage==4 的已提交项（理论不可达）不释放帧。 */
    auto rollback_all = [&](bool collection_complete) {
        for (uint32_t i = 0; i < count; ++i) {
            swapoff_plan_item& it = plan[i];
            if (it.stage >= 1 && it.stage < 4 && it.bio.c != nullptr &&
                it.bio.host != nullptr) {
                spinlock_interrupt_about_guard g(it.bio.host->lock);
                if (it.bio.c->state() == ummu::chunk_state::swapped &&
                    it.bio.c->has_flag(ummu::chunk_flags::kOnDma) &&
                    it.bio.c->dma_gen == it.bio.dma_gen) {
                    (void)chunk_dma_end(it.bio.c, it.bio.dma_gen);
                }
            }
        }
        {
            spinlock_interrupt_about_guard g(lock);
            swapoff_in_progress = false;
        }
        for (uint32_t i = 0; i < held_count; ++i)
            content_page_wake_all(content_host_tree(held[i]));
        if (!collection_complete)
            wake_live_excluding(held, held_count);
        for (int32_t i = static_cast<int32_t>(count) - 1; i >= 0; --i) {
            swapoff_plan_item& it = plan[i];
            if (it.stage >= 2 && it.stage < 4 && it.bio.paddr != 0) {
                (void)FreePagesAllocator::free(it.bio.paddr,
                                               order_bytes(it.bio.order),
                                               /*exact=*/true);
                it.bio.paddr = 0;
            }
        }
        for (uint32_t i = 0; i < held_count; ++i) {
            (void)ummu_host_put(held[i]);
            held[i] = nullptr;
        }
        held_count = 0;
        free_meta();
    };

    auto reconcile_locked = [this](swap_storage_reconcile* out) {
        *out = swap_storage_reconcile{};
        out->area_id = area_id_;
        out->total_slots = pages_count_;
        out->usable_slots = pages_count_ > 0 ? pages_count_ - 1 : 0;
        out->free_slots = free_slots_;
        out->swapped_chunks = in_storage_chunks_;
        out->swap_in_pages = swap_in_pages_;
        out->swap_out_pages = swap_out_pages_;
        out->inflight = inflight_count_;

        uint64_t calc = 0;
        const uint8_t max_ord = alloc_engine.fnd.get_max_order();
        for (uint8_t o = 0; o <= max_ord && o < 65; ++o)
            calc += alloc_engine.fnd.get_free_count(o) << o;
        out->bcb_free_slots = calc;
        out->bcb_valid = (alloc_engine.fnd.btree_validation() == 0);

        uint64_t used_pool = 0;
        if (io_pool.slot_bitmap != nullptr) {
            for (uint32_t i = 0; i < io_pool.bio_pool_size; ++i) {
                if (pool_bit_get(io_pool.slot_bitmap, i)) ++used_pool;
            }
        }
        out->io_pool_used = used_pool;

        const uint64_t used_slots =
            out->usable_slots >= out->free_slots
                ? out->usable_slots - out->free_slots : 0;
        bool ok = out->bcb_valid && (out->free_slots == out->bcb_free_slots) &&
                  (out->swapped_chunks <= used_slots) &&
                  (out->free_slots <= out->usable_slots);
        if (out->inflight == 0 && used_pool != 0) ok = false;
        if (out->inflight > 0 && used_pool < out->inflight) ok = false;
        out->slot_ok = ok;
    };

    /* ── Phase 0：冻结 + 排干在途请求 ─────────────────────────────── */
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) return -EINVAL;
        if (swapoff_in_progress) return -EBUSY;
        swapoff_in_progress = true;
        area = area_id_;
        total_pages = pages_count_;
        usable = pages_count_ > 0 ? pages_count_ - 1 : 0;
    }

    for (uint32_t i = 0;; ++i) {
        uint32_t inflight = 0;
        {
            spinlock_interrupt_about_guard g(lock);
            inflight = inflight_count_;
        }
        if (inflight == 0) break;
        if (i >= kSwapoffDrainMaxAttempts) {
            rollback_all(false);
            return -EBUSY;
        }
        if (local_irq_enabled()) kthread_yield();
    }

    /* ── Phase 1：快照 / 一次性元数据 / 扫描锁存直到稳定 ───────────── */
    {
        spinlock_interrupt_about_guard g(lock);
        snapshot = in_storage_chunks_;
    }
    if (snapshot > 0) {
        if (snapshot > UINT32_MAX) {
            rollback_all(false);
            return -EBUSY;
        }
        const uint32_t cap = static_cast<uint32_t>(snapshot);
        void* const plan_raw = swapoff_meta_alloc(
            static_cast<uint64_t>(cap) * sizeof(swapoff_plan_item));
        void* const held_raw =
            plan_raw != nullptr
                ? swapoff_meta_alloc(static_cast<uint64_t>(cap) *
                                     sizeof(content_host_t*))
                : nullptr;
        if (plan_raw == nullptr || held_raw == nullptr) {
            swapoff_meta_free(plan_raw);
            swapoff_meta_free(held_raw);
            rollback_all(false);
            return -ENOMEM;
        }
        plan = static_cast<swapoff_plan_item*>(plan_raw);
        plan_cap = cap;
        for (uint32_t i = 0; i < cap; ++i)
            new (&plan[i]) swapoff_plan_item();
        held = static_cast<content_host_t**>(held_raw);
        for (uint32_t i = 0; i < cap; ++i)
            held[i] = nullptr;
    }

    auto plan_contains = [&](const chunk* c) -> bool {
        for (uint32_t i = 0; i < count; ++i) {
            if (plan[i].bio.c == c) return true;
        }
        return false;
    };

    bool stable = false;
    for (uint32_t pass = 0; pass < kSwapoffMaxStablePasses; ++pass) {
        uint32_t added = 0;
        bool pending_busy = false;
        int plan_error = 0;
        ummu_tree_cursor cur{};
        ummu_tree_cursor_reset(&cur);
        for (;;) {
            content_host_t* hosts[8];
            uint32_t n = 0;
            bool done = false;
            const int src = ummu_tree_registry_scan(&cur, hosts, 8, &n, &done);
            if (src < 0) {
                plan_error = -EIO;
                break;
            }
            for (uint32_t i = 0; i < n; ++i) {
                content_host_t* h = hosts[i];
                bool took_any = false;
                if (plan_error == 0) {
                    content_tree* tree = content_host_tree(h);
                    spinlock_interrupt_about_guard g(h->lock);
                    tree->pages.for_each([&](uint64_t off, chunk& c) -> bool {
                        if (c.state() != ummu::chunk_state::swapped) return true;
                        if (swap_decode_area(c.real_address) != area) return true;
                        if (plan_contains(&c)) return true;
                        if (c.has_flag(ummu::chunk_flags::kOnDma) ||
                            c.pin_count != 0 || c.map_count != 0 ||
                            c.borrow_count != 0) {
                            pending_busy = true;
                            return true;
                        }
                        if (count >= snapshot) {
                            plan_error = -EBUSY;
                            return false;
                        }
                        const uint8_t ord = c.order();
                        if (!valid_order(ord) || c.real_address == 0) {
                            plan_error = -EIO;
                            return false;
                        }
                        const uint64_t base = swap_decode_base_slot(c.real_address);
                        const uint64_t slots = 1ull << ord;
                        if (base == 0 || base > total_pages ||
                            slots > total_pages - base ||
                            (base & (slots - 1)) != 0 ||
                            c.real_address != swap_encode_slot(area, base)) {
                            plan_error = -EIO;
                            return false;
                        }
                        uint32_t gen = 0;
                        if (!chunk_dma_begin(&c, ummu::chunk_state::swapped,
                                             &gen)) {
                            pending_busy = true;
                            return true;
                        }
                        swapoff_plan_item& it = plan[count++];
                        it.tree_off = off;
                        it.slots = slots;
                        it.stage = 1;
                        it.bio.c = &c;
                        it.bio.host = h;
                        it.bio.dir = swap_bio_dir::in;
                        it.bio.order = ord;
                        it.bio.page_state = h->page_state;
                        it.bio.owner = this;
                        it.bio.phase = swap_bio_phase::idle;
                        it.bio.base_slot = base;
                        it.bio.paddr = 0;
                        it.bio.bio_count = 0;
                        it.bio.submitted = 0;
                        it.bio.dma_gen = gen;
                        it.bio.status = 0;
                        it.bio.bios = nullptr;
                        it.bio.io_token = nullptr;
                        took_any = true;
                        ++added;
                        return true;
                    });
                }
                if (took_any) {
                    bool dup = false;
                    for (uint32_t k = 0; k < held_count; ++k) {
                        if (held[k] == h) { dup = true; break; }
                    }
                    if (!dup) held[held_count++] = h;
                    else (void)ummu_host_put(h);
                } else {
                    (void)ummu_host_put(h);
                }
                if (plan_error != 0) {
                    for (uint32_t k = i + 1; k < n; ++k)
                        (void)ummu_host_put(hosts[k]);
                    break;
                }
            }
            if (plan_error != 0) break;
            if (done) break;
        }
        if (plan_error != 0) {
            const int rc = plan_error;
            rollback_all(false);
            return rc;
        }
        if (added == 0 && !pending_busy) {
            bool inflight_zero = false;
            {
                spinlock_interrupt_about_guard g(lock);
                inflight_zero = (inflight_count_ == 0);
            }
            if (inflight_zero) {
                stable = true;
                break;
            }
        }
        if (pass + 1 == kSwapoffMaxStablePasses) {
            rollback_all(false);
            return -EBUSY;
        }
        if (local_irq_enabled()) kthread_yield();
    }
    if (!stable) {
        rollback_all(false);
        return -EBUSY;
    }

    /* 计数/槽账/BCB 对账 */
    uint64_t plan_slots = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (plan_slots > UINT64_MAX - plan[i].slots) {
            rollback_all(true);
            return -EIO;
        }
        plan_slots += plan[i].slots;
    }
    int acct_rc = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        if (inflight_count_ != 0 || in_storage_chunks_ != count) {
            acct_rc = -EBUSY;
        } else if (free_slots_ > usable) {
            acct_rc = -EIO;
        } else if (usable - free_slots_ != plan_slots) {
            acct_rc = -EBUSY;
        } else {
            swap_storage_reconcile sr{};
            reconcile_locked(&sr);
            if (!sr.bcb_valid || sr.bcb_free_slots != free_slots_)
                acct_rc = -EIO;
        }
    }
    if (acct_rc != 0) {
        rollback_all(true);
        return acct_rc;
    }

    /* latch 建立后按 host 去重、锁外 IF=1 唤醒：让已在等待的 fault/释放
     * 重新检查 SWAPPED+kOnDma（序数法不丢唤醒；提交/回滚还会再次 wake）。 */
    for (uint32_t i = 0; i < held_count; ++i)
        content_page_wake_all(content_host_tree(held[i]));

    /* ── Phase 2：预算 / early reject / order 降序 / 私有 batch 存储 ── */
    if (count > 0) {
        uint64_t need_bytes = 0;
        uint32_t max_bio = 0;
        int prep_rc = 0;
        for (uint32_t i = 0; i < count; ++i) {
            swapoff_plan_item& it = plan[i];
            const uint64_t bytes = order_bytes(it.bio.order);
            if (need_bytes > UINT64_MAX - bytes) {
                prep_rc = -ENOMEM;
                break;
            }
            need_bytes += bytes;
            uint32_t nb = 0;
            const int crc = ummu::swap_detail::count_bios(
                intervals, intervals_count, it.bio.base_slot, it.bio.order, &nb);
            if (crc != 0 || nb == 0) {
                prep_rc = -EIO;
                break;
            }
            it.bio.bio_count = nb;
            if (nb > max_bio) max_bio = nb;
        }
        if (prep_rc != 0) {
            rollback_all(true);
            return prep_rc;
        }
        uint64_t required = need_bytes;
        if (required > UINT64_MAX - kSwapoffFreeMarginBytes)
            required = UINT64_MAX;
        else
            required += kSwapoffFreeMarginBytes;
        if (FreePagesAllocator::get_free_bytes() < required) {
            rollback_all(true);
            return -ENOMEM;
        }

        /* 原地 heapsort（min-heap + 尾部提取）：按 order 降序（O(n log n)，
         * 零额外分配）。min-heap 每次把最小 order 换到尾部，最终 plan[0]
         * 为最大 order（order3 → order0）。 */
        auto swap_item = [&](uint32_t a, uint32_t b) {
            if (a == b) return;
            swapoff_plan_item tmp = plan[a];
            plan[a] = plan[b];
            plan[b] = tmp;
        };
        auto sift_down = [&](uint32_t root, uint32_t end) {
            for (;;) {
                uint32_t child = root * 2u + 1u;
                if (child >= end) break;
                if (child + 1u < end &&
                    plan[child].bio.order > plan[child + 1u].bio.order)
                    ++child;
                if (plan[root].bio.order <= plan[child].bio.order) break;
                swap_item(root, child);
                root = child;
            }
        };
        for (int32_t start = static_cast<int32_t>(count / 2) - 1;
             start >= 0; --start)
            sift_down(static_cast<uint32_t>(start), count);
        for (uint32_t end = count; end > 1; --end) {
            swap_item(0, end - 1);
            sift_down(0, end - 1);
        }

        uint32_t batch_cap = max_bio > kSwapoffBatchTargetBios
                                 ? max_bio : kSwapoffBatchTargetBios;
        uint64_t raw_bytes =
            static_cast<uint64_t>(batch_cap) * sizeof(kblk::bio);
        if (raw_bytes == 0 || raw_bytes > UINT64_MAX - 7ull) {
            rollback_all(true);
            return -ENOMEM;
        }
        const uint64_t words = (raw_bytes + 7ull) >> 3;
        batch.bio_cap = batch_cap;
        void* const raw_words_raw =
            swapoff_meta_alloc(words * sizeof(uint64_t));
        void* const bio_ptrs_raw =
            raw_words_raw != nullptr
                ? swapoff_meta_alloc(static_cast<uint64_t>(batch_cap) *
                                     sizeof(kblk::bio*))
                : nullptr;
        if (raw_words_raw == nullptr || bio_ptrs_raw == nullptr) {
            swapoff_meta_free(raw_words_raw);
            swapoff_meta_free(bio_ptrs_raw);
            rollback_all(true);
            return -ENOMEM;
        }
        batch.raw_words = static_cast<uint64_t*>(raw_words_raw);
        batch.raw_bios = reinterpret_cast<kblk::bio*>(batch.raw_words);
        batch.bio_ptrs = static_cast<kblk::bio**>(bio_ptrs_raw);
        for (uint32_t i = 0; i < batch_cap; ++i)
            batch.bio_ptrs[i] = nullptr;
    }

    /* ── Phase 3：FPA exact 全量预分配（order 降序）────────────────── */
    for (uint32_t i = 0; i < count; ++i) {
        swapoff_plan_item& it = plan[i];
        const uint64_t bytes = order_bytes(it.bio.order);
        int arc = -EBUSY;
        for (uint32_t t = 0; t < kSwapoffFpaBusyRetries; ++t) {
            phyaddr_t pa = 0;
            arc = FreePagesAllocator::alloc(bytes, BUDDY_ALLOC_EXACT,
                                            it.bio.page_state, &pa);
            if (arc == 0 && pa != 0) {
                it.bio.paddr = pa;
                it.stage = 2;
                arc = 0;
                break;
            }
            if (arc == 0) arc = -ENOMEM;
            if (arc != -EBUSY) break;
            if (local_irq_enabled()) kthread_yield();
        }
        if (it.stage != 2) {
            rollback_all(true);
            return (arc == -EBUSY) ? -EBUSY : -ENOMEM;
        }
    }

    /* ── Phase 4：私有 batch bio 分批 submit/wait（不占 io_pool）───── */
    {
        uint32_t idx = 0;
        while (idx < count) {
            uint32_t b_end = idx;
            uint32_t used_bios = 0;
            while (b_end < count &&
                   used_bios + plan[b_end].bio.bio_count <= batch.bio_cap) {
                used_bios += plan[b_end].bio.bio_count;
                ++b_end;
            }
            if (b_end == idx) {
                rollback_all(true);
                return -EIO;
            }

            uint32_t slot_cursor = 0;
            uint32_t submitted_end = idx;
            int first_err = 0;
            for (uint32_t j = idx; j < b_end; ++j) {
                swapoff_plan_item& it = plan[j];
                const uint32_t orig_count = it.bio.bio_count;
                for (uint32_t k = 0; k < orig_count; ++k)
                    batch.bio_ptrs[slot_cursor + k] =
                        &batch.raw_bios[slot_cursor + k];
                it.bio.bios = &batch.bio_ptrs[slot_cursor];
                it.bio.io_token = nullptr;
                it.bio.owner = this;
                it.bio.dir = swap_bio_dir::in;
                it.bio.phase = swap_bio_phase::prepared;
                it.bio.submitted = 0;
                it.bio.status = 0;
                const int s = submit_all_(&it.bio);
                if (s != 0) {
                    destroy_bios_(&it.bio);
                    it.bio.phase = swap_bio_phase::failed;
                    it.bio.status = s;
                    first_err = s;
                    break;
                }
                it.bio.phase = swap_bio_phase::submitted;
                ++submitted_end;
                slot_cursor += orig_count;
            }

            for (uint32_t j = idx; j < submitted_end; ++j) {
                swapoff_plan_item& it = plan[j];
                const int w = wait_all_(&it.bio);
                destroy_bios_(&it.bio);
                if (w != 0) {
                    it.bio.phase = swap_bio_phase::failed;
                    it.bio.status = w;
                    if (first_err == 0) first_err = w;
                } else {
                    it.bio.phase = swap_bio_phase::done;
                    it.bio.status = 0;
                    if (first_err == 0) it.stage = 3;
                }
            }
            if (first_err != 0) {
                rollback_all(true);
                return -EIO;
            }
            idx = b_end;
        }
    }

    /* ── Phase 5：pre-commit 全量复核 → deferred commit → wake ─────── */
    int pre_rc = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        if (inflight_count_ != 0 || in_storage_chunks_ != count) {
            pre_rc = -EBUSY;
        } else if (free_slots_ > usable || usable - free_slots_ != plan_slots) {
            pre_rc = -EIO;
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                const swapoff_plan_item& it = plan[i];
                const uint8_t ord = it.bio.order;
                const uint64_t base = it.bio.base_slot;
                if (ord > alloc_engine.model_order || base == 0 ||
                    base > pages_count_ || it.slots > pages_count_ - base ||
                    (base & (it.slots - 1)) != 0 ||
                    alloc_engine.fnd.is_free(ord, base >> ord) ||
                    !alloc_engine.fnd.can_return_block(ord, base >> ord)) {
                    pre_rc = -EIO;
                    break;
                }
            }
            if (pre_rc == 0) {
                swap_storage_reconcile sr{};
                reconcile_locked(&sr);
                if (!sr.bcb_valid || sr.bcb_free_slots != free_slots_)
                    pre_rc = -EIO;
            }
        }
    }
    if (pre_rc == 0) {
        for (uint32_t i = 0; i < count; ++i) {
            const swapoff_plan_item& it = plan[i];
            content_host_t* h = it.bio.host;
            chunk* c = it.bio.c;
            bool ok = false;
            {
                spinlock_interrupt_about_guard g(h->lock);
                content_tree* tree = content_host_tree(h);
                uint64_t found_off = 0;
                chunk* found = tree->pages.find_with_key(it.tree_off,
                                                         &found_off);
                if (found == c && found_off == it.tree_off &&
                    c->state() == ummu::chunk_state::swapped &&
                    c->has_flag(ummu::chunk_flags::kOnDma) &&
                    c->dma_gen == it.bio.dma_gen &&
                    c->pin_count == 1 && c->map_count == 0 &&
                    c->borrow_count == 0 && c->order() == it.bio.order &&
                    swap_decode_area(c->real_address) == area &&
                    swap_decode_base_slot(c->real_address) == it.bio.base_slot)
                    ok = true;
            }
            if (!ok) {
                pre_rc = -EIO;
                break;
            }
        }
    }
    if (pre_rc != 0) {
        rollback_all(true);
        return pre_rc;
    }

    int commit_rc = 0;
    for (uint32_t i = 0; i < count; ++i) {
        swapoff_plan_item& it = plan[i];
        content_host_t* h = it.bio.host;
        chunk* c = it.bio.c;
        bool committed = false;
        {
            spinlock_interrupt_about_guard g(h->lock);
            if (c->state() == ummu::chunk_state::swapped &&
                c->has_flag(ummu::chunk_flags::kOnDma) &&
                c->dma_gen == it.bio.dma_gen &&
                c->pin_count == 1 && c->map_count == 0 &&
                c->borrow_count == 0 &&
                swap_decode_area(c->real_address) == area &&
                swap_decode_base_slot(c->real_address) == it.bio.base_slot) {
                if (chunk_dma_end(c, it.bio.dma_gen)) {
                    c->real_address = it.bio.paddr;
                    c->set_state(ummu::chunk_state::resident);
                    chunk_mark_accessed(c);
                    ummu::chunk_account::after_swapin_commit(h->klass, c);
                    committed = true;
                }
            }
        }
        if (!committed) {
            commit_rc = -EIO;
            break;
        }
        int frc = 0;
        {
            spinlock_interrupt_about_guard g(lock);
            frc = free_slot(it.bio.order, it.bio.base_slot);
            if (frc == 0) {
                if (in_storage_chunks_ > 0) --in_storage_chunks_;
                swap_in_pages_ += it.slots;
                vm_stat_pswpin_add(it.slots);
            }
        }
        it.stage = 4;
        it.bio.phase = swap_bio_phase::done;
        it.bio.status = 0;
        if (frc != 0) {
            commit_rc = -EIO;
            break;
        }
    }
    if (commit_rc != 0) {
        rollback_all(true);
        return commit_rc;
    }

    /* 提交成功后按 host 去重（held[] 已去重）、锁外 IF=1 唤醒等待者。 */
    for (uint32_t i = 0; i < held_count; ++i)
        content_page_wake_all(content_host_tree(held[i]));

    /* ── Phase 6：对账 + 摘表 + 等 lookup pin 归零 + 注销/释放 ─────── */
    int fin_rc = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        swap_storage_reconcile sr{};
        reconcile_locked(&sr);
        if (!sr.bcb_valid || sr.swapped_chunks != 0 || sr.inflight != 0 ||
            sr.free_slots != usable || sr.bcb_free_slots != usable ||
            sr.io_pool_used != 0 || !sr.slot_ok) {
            fin_rc = -EIO;
        }
    }
    if (fin_rc != 0) {
        /* 提交已完成不可逆：不摘表、不释放引擎，保持 active 可重试；
         * 解冻并再次唤醒涉及树，释放本次 plan/held/batch 元数据。 */
        {
            spinlock_interrupt_about_guard g(lock);
            swapoff_in_progress = false;
        }
        for (uint32_t i = 0; i < held_count; ++i)
            content_page_wake_all(content_host_tree(held[i]));
        for (uint32_t i = 0; i < held_count; ++i) {
            (void)ummu_host_put(held[i]);
            held[i] = nullptr;
        }
        held_count = 0;
        free_meta();
        return -EIO;
    }

    const uint8_t id = area;
    uint64_t off_usable = pages_count_ > 0 ? pages_count_ - 1 : 0;
    uint64_t off_free = 0;
    uint32_t iv_count = 0;
    ummu::swap_detail::interval_desc_t* ivs = nullptr;
    kblk::gendisk_window_reg* wins = nullptr;
    {
        spinlock_interrupt_about_guard g(lock);
        off_free = free_slots_;
        iv_count = intervals_count;
        ivs = intervals;
        wins = window_regs;
        intervals = nullptr;
        window_regs = nullptr;
        intervals_count = 0;
        registered_windows_ = 0;
    }

    if (id < SWAP_MAX_STORAGES) {
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        if (global_swap_storages[id] == this) {
            global_swap_storages[id] = nullptr;
            vm_stat_swap_total_sub(off_usable);
            vm_stat_swap_free_sub(off_free);
        }
    }

    /* 摘表后新 lookup 不再命中；等已取得的 pin 全部归还后再置 inactive。 */
    for (;;) {
        if (swap_storage_lookup_access::refs(this) == 0) break;
        if (local_irq_enabled()) kthread_yield();
        else asm volatile("pause" ::: "memory");
    }

    {
        spinlock_interrupt_about_guard g(lock);
        active_ = false;
        swapoff_in_progress = false;
        area_id_ = 0xFF;
    }

    int urc = 0;
    for (uint32_t k = 0; k < iv_count; ++k) {
        if (ivs != nullptr && wins != nullptr && ivs[k].blk != nullptr &&
            ivs[k].blk->disk() != nullptr) {
            const int r = ivs[k].blk->disk()->window_unregister(wins[k]);
            if (r != 0 && urc == 0) urc = r;
        }
    }

    for (uint32_t i = 0; i < held_count; ++i) {
        (void)ummu_host_put(held[i]);
        held[i] = nullptr;
    }
    held_count = 0;
    free_meta();
    destroy_io_pool();
    destroy_alloc_engine();
    delete[] ivs;
    delete[] wins;
    {
        spinlock_interrupt_about_guard g(lock);
        pages_count_ = 0;
        free_slots_ = 0;
        in_storage_chunks_ = 0;
        swap_in_pages_ = 0;
        swap_out_pages_ = 0;
        inflight_count_ = 0;
        active_ = false;
        swapoff_in_progress = false;
        area_id_ = 0xFF;
    }
    return urc == 0 ? 0 : -EIO;
}

/* ── 0.2.3 阶段5：宿主回收/换入同步桥（供 ummu mem_wiring 与访问路径）──
 * 选 active storage（0.2.3 单 area 典型；多 area 取第一个 active）后走同一
 * 两阶段 async/wait 契约；不新增 storage 状态机，不分配 swap_bio（栈上壳）。
 * 线程态 IF=1、调用方不持 host.lock/storage.lock；失败由引擎按契约回滚。 */

extern "C" int swap_engine_swapin_sync(chunk* c, content_host_t* h,
                                       page_state_t ps)
{
    if (c == nullptr || h == nullptr) return -EINVAL;

    uint8_t area = 0xFF;
    uint8_t order = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->state() != ummu::chunk_state::swapped) return -EINVAL;
        if (c->has_flag(ummu::chunk_flags::kOnDma)) return -EBUSY;
        order = c->order();
        area = swap_decode_area(c->real_address);
    }
    if (area >= SWAP_MAX_STORAGES) return -EINVAL;

    swap_storage_t* st = swap_storage_lookup_access::pin(area);
    if (st == nullptr) return -EIO;

    swap_bio bio{};
    bio.c = c;
    bio.host = h;
    bio.dir = swap_bio_dir::in;
    bio.order = order;
    bio.page_state = ps;
    const int arc = st->swapin_async(&bio);
    const int rc = (arc != 0) ? arc : st->swapin_wait(&bio);
    swap_storage_lookup_access::unpin(st);
    return rc;
}

extern "C" int swap_engine_swapout_sync(chunk* c, content_host_t* h,
                                        page_state_t ps)
{
    if (c == nullptr || h == nullptr) return -EINVAL;

    uint8_t order = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->state() != ummu::chunk_state::resident) return -EINVAL;
        if (c->real_address == 0) return -EINVAL;
        if (c->has_flag(ummu::chunk_flags::kOnDma)) return -EBUSY;
        order = c->order();
    }

    /* 全局表 pin 快照（叶锁内只增 ref），放锁后逐个查 storage.lock：
     * 跳过 swapoff 冻结项；单 area 全部冻结返回 -EBUSY。多 area 轮转留后继。 */
    swap_storage_t* cand[SWAP_MAX_STORAGES] = {};
    const uint32_t ncand = swap_storage_lookup_access::pin_all(cand);
    swap_storage_t* st = nullptr;
    for (uint32_t i = 0; i < ncand; ++i) {
        if (st == nullptr &&
            swap_storage_lookup_access::active_unfrozen(cand[i])) {
            st = cand[i];
        } else {
            swap_storage_lookup_access::unpin(cand[i]);
        }
    }
    if (st == nullptr) return ncand != 0 ? -EBUSY : -ENODEV;

    swap_bio bio{};
    bio.c = c;
    bio.host = h;
    bio.dir = swap_bio_dir::out;
    bio.order = order;
    bio.page_state = ps;
    const int arc = st->swapout_async(&bio);
    const int rc = (arc != 0) ? arc : st->swapout_wait(&bio);
    swap_storage_lookup_access::unpin(st);
    return rc;
}

/* 阶段6：latched 同步桥。调用方已在 host.lock 内取得 kOnDma latch（gen），
 * 失败路径保证清 latch + wake_all（含参数/查找失败），成功后引擎提交并唤醒。
 * chunk/base_slot 校验在 *_async_latched 内复核；本层不重复 begin。 */
namespace {
bool swap_force_clear_latch(chunk* c, content_host_t* h, uint32_t gen)
{
    if (c == nullptr || h == nullptr || gen == 0) return false;
    bool cleared = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->has_flag(ummu::chunk_flags::kOnDma) && c->dma_gen == gen) {
            cleared = chunk_dma_end(c, gen);
        }
    }
    if (cleared) content_page_wake_all(content_host_tree(h));
    return cleared;
}
} // namespace

extern "C" int swap_engine_swapin_latched_sync(chunk* c, content_host_t* h,
                                               page_state_t ps, uint32_t gen)
{
    if (c == nullptr || h == nullptr || gen == 0) return -EINVAL;

    uint8_t area = 0xFF;
    uint8_t order = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->state() != ummu::chunk_state::swapped ||
            !c->has_flag(ummu::chunk_flags::kOnDma) ||
            c->dma_gen != gen || c->real_address == 0) {
            return -EINVAL;
        }
        order = c->order();
        area = swap_decode_area(c->real_address);
    }
    if (area >= SWAP_MAX_STORAGES) {
        (void)swap_force_clear_latch(c, h, gen);
        return -EINVAL;
    }

    swap_storage_t* st = swap_storage_lookup_access::pin(area);
    if (st == nullptr) {
        (void)swap_force_clear_latch(c, h, gen);
        return -EIO;
    }

    swap_bio bio{};
    bio.c = c;
    bio.host = h;
    bio.dir = swap_bio_dir::in;
    bio.order = order;
    bio.page_state = ps;
    bio.dma_gen = gen;
    const int arc = st->swapin_async_latched(&bio);
    if (arc != 0) {
        (void)swap_force_clear_latch(c, h, gen);
        swap_storage_lookup_access::unpin(st);
        return arc;
    }
    const int rc = st->swapin_wait(&bio);
    swap_storage_lookup_access::unpin(st);
    return rc;
}

extern "C" int swap_engine_swapout_latched_sync(chunk* c, content_host_t* h,
                                                page_state_t ps, uint32_t gen)
{
    if (c == nullptr || h == nullptr || gen == 0) return -EINVAL;

    uint8_t order = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->state() != ummu::chunk_state::resident ||
            c->real_address == 0 ||
            !c->has_flag(ummu::chunk_flags::kOnDma) ||
            c->dma_gen != gen) {
            return -EINVAL;
        }
        order = c->order();
    }

    swap_storage_t* cand[SWAP_MAX_STORAGES] = {};
    const uint32_t ncand = swap_storage_lookup_access::pin_all(cand);
    swap_storage_t* st = nullptr;
    for (uint32_t i = 0; i < ncand; ++i) {
        if (st == nullptr &&
            swap_storage_lookup_access::active_unfrozen(cand[i])) {
            st = cand[i];
        } else {
            swap_storage_lookup_access::unpin(cand[i]);
        }
    }
    if (st == nullptr) {
        (void)swap_force_clear_latch(c, h, gen);
        return ncand != 0 ? -EBUSY : -ENODEV;
    }

    swap_bio bio{};
    bio.c = c;
    bio.host = h;
    bio.dir = swap_bio_dir::out;
    bio.order = order;
    bio.page_state = ps;
    bio.dma_gen = gen;
    const int arc = st->swapout_async_latched(&bio);
    if (arc != 0) {
        (void)swap_force_clear_latch(c, h, gen);
        swap_storage_lookup_access::unpin(st);
        return arc;
    }
    const int rc = st->swapout_wait(&bio);
    swap_storage_lookup_access::unpin(st);
    return rc;
}

/* 0.2.3 swapoff 冻结查询桥（ummu.cpp 等待/故障路径弱声明；两把叶锁不嵌套）。 */
extern "C" int swap_engine_area_swapping_off(uint8_t area_id, bool* out_swapping)
{
    if (area_id >= SWAP_MAX_STORAGES || out_swapping == nullptr) return -EINVAL;
    *out_swapping = false;
    swap_storage_t* st = swap_storage_lookup_access::pin(area_id);
    if (st == nullptr) return 0;
    *out_swapping = swap_storage_lookup_access::swapping_off(st);
    swap_storage_lookup_access::unpin(st);
    return 0;
}

/* ── swapout_async / swapout_wait ───────────────────────────────────── */

int swap_storage_t::swapout_async(swap_bio* bio)
{
    if (bio == nullptr || bio->c == nullptr || bio->host == nullptr)
        return -EINVAL;
    if (bio->dir != swap_bio_dir::out) return -EINVAL;
    if (!valid_order(bio->order)) return -EINVAL;

    chunk* c = bio->c;
    content_host_t* h = bio->host;

    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) return -EINVAL;
        if (swapoff_in_progress) return -EBUSY;
    }

    uint32_t gen = 0;
    uint64_t old_paddr = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->order() != bio->order) return -EINVAL;
        if (c->state() == ummu::chunk_state::faulting) return -EBUSY;
        if (c->state() == ummu::chunk_state::borrowed) return -EINVAL;
        if (c->state() != ummu::chunk_state::resident) return -EINVAL;
        if (c->has_flag(ummu::chunk_flags::kOnDma)) return -EBUSY;
        if (c->pin_count != 0 || c->map_count != 0 || c->borrow_count != 0)
            return -EBUSY;
        if (c->real_address == 0) return -EINVAL;
        if (!chunk_dma_begin(c, ummu::chunk_state::resident, &gen))
            return -EBUSY;
        old_paddr = c->real_address;
    }

    bio->owner = this;
    bio->phase = swap_bio_phase::prepared;
    bio->base_slot = 0;
    bio->paddr = old_paddr;
    bio->bio_count = 0;
    bio->submitted = 0;
    bio->dma_gen = gen;
    bio->status = 0;
    bio->bios = nullptr;
    bio->io_token = nullptr;

    return swapout_launch_(bio);
}

/* 阶段6：调用方已持 resident+kOnDma latch 并完成 unmap-first/ACK 复核。 */
int swap_storage_t::swapout_async_latched(swap_bio* bio)
{
    if (bio == nullptr || bio->c == nullptr || bio->host == nullptr)
        return -EINVAL;
    if (bio->dir != swap_bio_dir::out) return -EINVAL;
    if (!valid_order(bio->order)) return -EINVAL;
    if (bio->dma_gen == 0) return -EINVAL;

    chunk* c = bio->c;
    content_host_t* h = bio->host;

    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) return -EINVAL;
        if (swapoff_in_progress) return -EBUSY;
    }

    uint64_t old_paddr = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->order() != bio->order) return -EINVAL;
        if (c->state() != ummu::chunk_state::resident) return -EINVAL;
        if (c->real_address == 0) return -EINVAL;
        if (!c->has_flag(ummu::chunk_flags::kOnDma) ||
            c->dma_gen != bio->dma_gen) {
            return -EBUSY;
        }
        if (c->map_count != 0 || c->borrow_count != 0 || c->pin_count != 1) {
            return -EBUSY;
        }
        old_paddr = c->real_address;
    }

    bio->owner = this;
    bio->phase = swap_bio_phase::prepared;
    bio->base_slot = 0;
    bio->paddr = old_paddr;
    bio->bio_count = 0;
    bio->submitted = 0;
    bio->status = 0;
    bio->bios = nullptr;
    bio->io_token = nullptr;

    return swapout_launch_(bio);
}

int swap_storage_t::swapout_launch_(swap_bio* bio)
{
    chunk* c = bio->c;
    content_host_t* h = bio->host;
    const uint32_t gen = bio->dma_gen;
    uint64_t base_slot = 0;
    int rc = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) rc = -EINVAL;
        else if (swapoff_in_progress) rc = -EBUSY;
        else {
            rc = alloc_slot(bio->order, &base_slot);
            if (rc == 0) ++inflight_count_;
        }
    }
    if (rc != 0) {
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = rc;
        return rc;
    }
    bio->base_slot = base_slot;

    uint32_t bio_count = 0;
    rc = ummu::swap_detail::count_bios(intervals, intervals_count,
                                       base_slot, bio->order, &bio_count);
    if (rc != 0 || bio_count == 0 ||
        bio_count > io_pool.bio_pool_size) {
        const int err = (rc != 0 || bio_count == 0) ? -EINVAL : -ENOMEM;
        {
            spinlock_interrupt_about_guard g(lock);
            (void)free_slot(bio->order, base_slot);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = err;
        return err;
    }
    bio->bio_count = bio_count;

    void* tok = nullptr;
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_ || swapoff_in_progress) rc = -EBUSY;
        else {
            tok = acquire_io_slot(bio);
            if (tok == nullptr) rc = -EBUSY;
        }
    }
    if (tok == nullptr) {
        const int err = rc != 0 ? rc : -EBUSY;
        {
            spinlock_interrupt_about_guard g(lock);
            (void)free_slot(bio->order, base_slot);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = err;
        return err;
    }

    rc = submit_all_(bio);
    if (rc != 0) {
        destroy_bios_(bio);
        {
            spinlock_interrupt_about_guard g(lock);
            (void)free_slot(bio->order, base_slot);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        bio->phase = swap_bio_phase::failed;
        bio->status = rc;
        content_page_wake_all(content_host_tree(h));
        return rc;
    }

    bio->phase = swap_bio_phase::submitted;
    return 0;
}


int swap_storage_t::swapout_wait(swap_bio* bio)
{
    if (bio == nullptr || bio->owner != this ||
        bio->phase != swap_bio_phase::submitted ||
        bio->dir != swap_bio_dir::out)
        return -EINVAL;

    const int wr = wait_all_(bio);
    chunk* c = bio->c;
    content_host_t* h = bio->host;

    if (wr != 0) {
        /* I/O 失败：保持 RESIDENT/原 real_address，归还预留槽 + 清 latch。 */
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, bio->dma_gen);
        }
        {
            spinlock_interrupt_about_guard g(lock);
            (void)free_slot(bio->order, bio->base_slot);
            if (inflight_count_ > 0) --inflight_count_;
        }
        destroy_bios_(bio);
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = wr;
        return wr;
    }

    const uint64_t slots = 1ull << bio->order;
    const uint64_t bytes = order_bytes(bio->order);
    /* 延迟提交（deferred commit）：全部 I/O 成功后才在 host.lock 内改
     * real_address/state 并清 latch；之前 chunk 保持 RESIDENT。 */
    bool committed = false;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->state() == ummu::chunk_state::resident &&
            c->has_flag(ummu::chunk_flags::kOnDma) &&
            c->dma_gen == bio->dma_gen &&
            c->real_address == bio->paddr) {
            if (chunk_dma_end(c, bio->dma_gen)) {
                /* R5：清残留 kDirty 并扣 Cached（INODE/BLOCK）后再翻 SWAPPED。 */
                ummu::chunk_account::before_swapout_commit(h->klass, c);
                c->real_address =
                    swap_encode_slot(area_id_, bio->base_slot);
                c->set_state(ummu::chunk_state::swapped);
                chunk_clear_accessed(c);
                committed = true;
            }
        }
    }

    if (!committed) {
        /* 复核失败（不应发生）：不提交状态，归还预留槽，保留原帧。 */
        {
            spinlock_interrupt_about_guard g(lock);
            (void)free_slot(bio->order, bio->base_slot);
            if (inflight_count_ > 0) --inflight_count_;
        }
        destroy_bios_(bio);
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = -EINVAL;
        return -EINVAL;
    }

    {
        spinlock_interrupt_about_guard g(lock);
        ++in_storage_chunks_;
        swap_out_pages_ += slots;
        vm_stat_pswpout_add(slots);
        if (inflight_count_ > 0) --inflight_count_;
    }
    destroy_bios_(bio);

    /* 锁外释放原物理帧（exact 配对）并唤醒等待者。 */
    if (bio->paddr != 0)
        (void)FreePagesAllocator::free(bio->paddr, bytes, /*exact=*/true);
    content_page_wake_all(content_host_tree(h));
    bio->phase = swap_bio_phase::done;
    bio->status = 0;
    return 0;
}

/* ── swapin_async / swapin_wait ──────────────────────────────────────── */

int swap_storage_t::swapin_async(swap_bio* bio)
{
    if (bio == nullptr || bio->c == nullptr || bio->host == nullptr)
        return -EINVAL;
    if (bio->dir != swap_bio_dir::in) return -EINVAL;
    if (!valid_order(bio->order)) return -EINVAL;

    chunk* c = bio->c;
    content_host_t* h = bio->host;

    uint8_t area = 0xFF;
    uint64_t total_slots = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) return -EINVAL;
        if (swapoff_in_progress) return -EBUSY;
        area = area_id_;
        total_slots = pages_count_;
    }

    uint32_t gen = 0;
    uint64_t base_slot = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->order() != bio->order) return -EINVAL;
        if (c->state() != ummu::chunk_state::swapped) return -EINVAL;
        if (c->has_flag(ummu::chunk_flags::kOnDma)) return -EBUSY;
        if (swap_decode_area(c->real_address) != area) return -EINVAL;
        base_slot = swap_decode_base_slot(c->real_address);
        const uint64_t slots = 1ull << bio->order;
        if (base_slot == 0 || base_slot > total_slots ||
            slots > total_slots - base_slot ||
            (base_slot & (slots - 1)) != 0)
            return -EINVAL;
        if (!chunk_dma_begin(c, ummu::chunk_state::swapped, &gen))
            return -EBUSY;
    }

    bio->owner = this;
    bio->phase = swap_bio_phase::prepared;
    bio->base_slot = base_slot;
    bio->paddr = 0;
    bio->bio_count = 0;
    bio->submitted = 0;
    bio->dma_gen = gen;
    bio->status = 0;
    bio->bios = nullptr;
    bio->io_token = nullptr;

    return swapin_launch_(bio);
}

/* 阶段6：调用方已在 host.lock 内取得 SWAPPED+kOnDma latch（win 单赢家）。 */
int swap_storage_t::swapin_async_latched(swap_bio* bio)
{
    if (bio == nullptr || bio->c == nullptr || bio->host == nullptr)
        return -EINVAL;
    if (bio->dir != swap_bio_dir::in) return -EINVAL;
    if (!valid_order(bio->order)) return -EINVAL;
    if (bio->dma_gen == 0) return -EINVAL;

    chunk* c = bio->c;
    content_host_t* h = bio->host;

    uint8_t area = 0xFF;
    uint64_t total_slots = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) return -EINVAL;
        if (swapoff_in_progress) return -EBUSY;
        area = area_id_;
        total_slots = pages_count_;
    }

    uint64_t base_slot = 0;
    {
        spinlock_interrupt_about_guard g(h->lock);
        if (c->order() != bio->order) return -EINVAL;
        if (c->state() != ummu::chunk_state::swapped) return -EINVAL;
        if (!c->has_flag(ummu::chunk_flags::kOnDma) ||
            c->dma_gen != bio->dma_gen) {
            return -EBUSY;
        }
        if (c->real_address == 0 ||
            swap_decode_area(c->real_address) != area) {
            return -EINVAL;
        }
        base_slot = swap_decode_base_slot(c->real_address);
        const uint64_t slots = 1ull << bio->order;
        if (base_slot == 0 || base_slot > total_slots ||
            slots > total_slots - base_slot ||
            (base_slot & (slots - 1)) != 0)
            return -EINVAL;
    }

    bio->owner = this;
    bio->phase = swap_bio_phase::prepared;
    bio->base_slot = base_slot;
    bio->paddr = 0;
    bio->bio_count = 0;
    bio->submitted = 0;
    bio->status = 0;
    bio->bios = nullptr;
    bio->io_token = nullptr;

    return swapin_launch_(bio);
}

int swap_storage_t::swapin_launch_(swap_bio* bio)
{
    chunk* c = bio->c;
    content_host_t* h = bio->host;
    const uint32_t gen = bio->dma_gen;
    const uint64_t base_slot = bio->base_slot;
    int rc = 0;
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_) rc = -EINVAL;
        else if (swapoff_in_progress) rc = -EBUSY;
        else if (alloc_engine.fnd.is_free(bio->order,
                                          base_slot >> bio->order))
            rc = -EINVAL; /* 槽必须仍被该 SWAPPED chunk 占用 */
        else {
            ++inflight_count_;
        }
    }
    if (rc != 0) {
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = rc;
        return rc;
    }

    uint32_t bio_count = 0;
    rc = ummu::swap_detail::count_bios(intervals, intervals_count,
                                       base_slot, bio->order, &bio_count);
    if (rc != 0 || bio_count == 0 ||
        bio_count > io_pool.bio_pool_size) {
        const int err = (rc != 0 || bio_count == 0) ? -EINVAL : -ENOMEM;
        {
            spinlock_interrupt_about_guard g(lock);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = err;
        return err;
    }
    bio->bio_count = bio_count;

    /* 目标帧（锁外 FPA exact，按调用方 page_state）。 */
    phyaddr_t pa = 0;
    const int arc = FreePagesAllocator::alloc(
        order_bytes(bio->order), BUDDY_ALLOC_EXACT, bio->page_state, &pa);
    if (arc < 0 || pa == 0) {
        const int err = (arc == -EBUSY) ? -EBUSY : -ENOMEM;
        {
            spinlock_interrupt_about_guard g(lock);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = err;
        return err;
    }
    bio->paddr = pa;

    void* tok = nullptr;
    {
        spinlock_interrupt_about_guard g(lock);
        if (!active_ || swapoff_in_progress) rc = -EBUSY;
        else {
            tok = acquire_io_slot(bio);
            if (tok == nullptr) rc = -EBUSY;
        }
    }
    if (tok == nullptr) {
        const int err = rc != 0 ? rc : -EBUSY;
        (void)FreePagesAllocator::free(pa, order_bytes(bio->order),
                                       /*exact=*/true);
        {
            spinlock_interrupt_about_guard g(lock);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = err;
        return err;
    }

    rc = submit_all_(bio);
    if (rc != 0) {
        destroy_bios_(bio);
        (void)FreePagesAllocator::free(pa, order_bytes(bio->order),
                                       /*exact=*/true);
        {
            spinlock_interrupt_about_guard g(lock);
            if (inflight_count_ > 0) --inflight_count_;
        }
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, gen);
        }
        bio->phase = swap_bio_phase::failed;
        bio->status = rc;
        content_page_wake_all(content_host_tree(h));
        return rc;
    }

    bio->phase = swap_bio_phase::submitted;
    return 0;
}

int swap_storage_t::swapin_wait(swap_bio* bio)
{
    if (bio == nullptr || bio->owner != this ||
        bio->phase != swap_bio_phase::submitted ||
        bio->dir != swap_bio_dir::in)
        return -EINVAL;

    const int wr = wait_all_(bio);
    chunk* c = bio->c;
    content_host_t* h = bio->host;
    const uint64_t slots = 1ull << bio->order;
    const uint64_t bytes = order_bytes(bio->order);

    if (wr == 0) {
        const uint8_t area = area_id_;
        bool committed = false;
        {
            spinlock_interrupt_about_guard g(h->lock);
            if (c->state() == ummu::chunk_state::swapped &&
                c->has_flag(ummu::chunk_flags::kOnDma) &&
                c->dma_gen == bio->dma_gen &&
                swap_decode_area(c->real_address) == area &&
                swap_decode_base_slot(c->real_address) == bio->base_slot) {
                if (chunk_dma_end(c, bio->dma_gen)) {
                    c->real_address = bio->paddr;
                    c->set_state(ummu::chunk_state::resident);
                    chunk_mark_accessed(c);
                    ummu::chunk_account::after_swapin_commit(h->klass, c);
                    committed = true;
                }
            }
        }
        if (committed) {
            bool slot_freed = false;
            {
                spinlock_interrupt_about_guard g(lock);
                slot_freed = (free_slot(bio->order, bio->base_slot) == 0);
                if (slot_freed) {
                    if (in_storage_chunks_ > 0) --in_storage_chunks_;
                    swap_in_pages_ += slots;
                    vm_stat_pswpin_add(slots);
                }
                if (inflight_count_ > 0) --inflight_count_;
            }
            destroy_bios_(bio);
            content_page_wake_all(content_host_tree(h));
            bio->phase = slot_freed ? swap_bio_phase::done
                                    : swap_bio_phase::failed;
            bio->status = slot_freed ? 0 : -EIO;
            return bio->status;
        }
        /* 提交复核失败（不应发生）：保留槽与 SWAPPED，释放新帧。 */
        {
            spinlock_interrupt_about_guard g(h->lock);
            (void)chunk_dma_end(c, bio->dma_gen);
        }
        (void)FreePagesAllocator::free(bio->paddr, bytes, /*exact=*/true);
        {
            spinlock_interrupt_about_guard g(lock);
            if (inflight_count_ > 0) --inflight_count_;
        }
        destroy_bios_(bio);
        content_page_wake_all(content_host_tree(h));
        bio->phase = swap_bio_phase::failed;
        bio->status = -EINVAL;
        return -EINVAL;
    }

    /* I/O 失败：释放已分配目标帧，保留 SWAPPED 与槽编码，清 latch 可重试。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        (void)chunk_dma_end(c, bio->dma_gen);
    }
    if (bio->paddr != 0)
        (void)FreePagesAllocator::free(bio->paddr, bytes, /*exact=*/true);
    {
        spinlock_interrupt_about_guard g(lock);
        if (inflight_count_ > 0) --inflight_count_;
    }
    destroy_bios_(bio);
    content_page_wake_all(content_host_tree(h));
    bio->phase = swap_bio_phase::failed;
    bio->status = wr;
    return wr;
}
