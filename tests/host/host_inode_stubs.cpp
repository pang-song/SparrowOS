// host_inode_stubs.cpp — 宿主单测共用最小桩（H-2 inode host 接线 + R1 多 AS 假 AS）
//
// 被测 VFS/UMMU TU 在宿主侧链接这里提供的：
//   · main_window_vbase（PHYACC_VA 基址；桩分配器返回 malloc 指针值当 paddr）；
//   · FreePagesAllocator::alloc/free（malloc 背衬，带失败注入/计数，线程安全）；
//   · read_gs_u64；
//   · 假 AddressSpace 叶方法（enable / disable / invalidate / scan / protect）：
//     每个 AddressSpace* 独立一份 PTE 表与调用计数（默认单例 + host_fake_as_new
//     额外实例），支持 0.2.3 阶段6 多 AS 顺序/保活/teardown 编排；全局聚合计数
//     仍保留给既有测试；
//   · 假 AS 回收保活引用（as_try_get_reclaim / as_put_reclaim / as_begin_destroy /
//     as_reclaim_refs / as_reclaim_dying）：与真实 AddressSpace 同语义但零锁原子；
//   · page_wait 唤醒探针：bq_pop_all / bq_flush_pending / block_if_equal 桩；
//     g_host_block_if_equal_blocking=true 时 block_if_equal 真正等待 page_seq 变化
//     （由 bq_pop_all 通知），供阶段6 并发单 latch/唤醒测试使用。
//   · 不含任何内核状态依赖。

#include <cstdlib>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <chrono>

#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/AddresSpace.h"
#include "ummu/ummu.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"
#include "boot/boot_cfg.h"
#include "boot/boot_cfg_view.h"

#include <cerrno>

uint64_t main_window_vbase = 0;

/* 0.2.3 阶段 7 宿主桩：FPA 原子水位读数（测试直接赋值控制水位；真实 FPA
 * 在 alloc/free 成功路径维护）。 */
uint64_t g_host_fpa_free_pages = 0;
uint64_t g_host_fpa_total_pages = 0;

/* boot.cfg 去中心化旋钮桩：宿主不加载 blob，全部回缺失默认。 */
const blob_parser* boot_cfg_view()
{
    return nullptr;
}

bool knob_int(const blob_parser* cfg, const char* key, int lo, int hi, int* out)
{
    (void)cfg;
    (void)key;
    (void)lo;
    (void)hi;
    (void)out;
    return false;
}

uint64_t FreePagesAllocator::get_free_pages()
{
    return __atomic_load_n(&g_host_fpa_free_pages, __ATOMIC_ACQUIRE);
}

uint64_t FreePagesAllocator::get_total_pages()
{
    return __atomic_load_n(&g_host_fpa_total_pages, __ATOMIC_ACQUIRE);
}

uint64_t FreePagesAllocator::get_total_budget_bytes()
{
    return __atomic_load_n(&g_host_fpa_total_pages, __ATOMIC_ACQUIRE) << 12;
}

uint64_t FreePagesAllocator::get_free_bytes()
{
    return __atomic_load_n(&g_host_fpa_free_pages, __ATOMIC_ACQUIRE) << 12;
}

/* H-4：宿主 FPA 桩的未归还帧计数（private_file_t 懒播种/释放测试用）。 */
int g_host_fpa_frames_outstanding = 0;
uint64_t g_host_fpa_free_calls = 0;

/* 0.2.3 阶段 3 swap 引擎宿主测试：可控失败注入 + 观测（默认不生效）。 */
int g_host_fpa_fail_at = 0;                 /* 1 起第 N 次 alloc 失败；0=关 */
int g_host_fpa_fail_rc = -ENOMEM;
/* 0.2.3 swapoff 测试扩展（默认 0 保持旧语义）：
 *   g_host_fpa_fail_repeat：0/1 = 仅 fail_at 这一次；N>1 = fail_at..fail_at+N-1
 *     连续失败；<0 = 从 fail_at 起一直失败直到清除。
 *   g_host_fpa_fail_size：0=不限；否则仅 size 匹配的分配才命中注入。 */
int g_host_fpa_fail_repeat = 0;
uint64_t g_host_fpa_fail_size = 0;
uint64_t g_host_fpa_alloc_calls = 0;
uint64_t g_host_fpa_outstanding_bytes = 0;
uint64_t g_host_fpa_bad_frees = 0;
page_state_t g_host_fpa_last_page_state = page_state_t::free;
uint64_t g_host_fpa_last_alloc_size = 0;
uint64_t g_host_fpa_last_free_size = 0;
uint8_t g_host_fpa_last_exact_alloc = 0;
uint8_t g_host_fpa_last_exact_free = 0;

/* 成功 alloc/free 顺序日志（swapoff 降序分配/逆序精确释放断言）。 */
struct host_fpa_alloc_log_entry {
    uint64_t size;
    uint64_t bytes;
    page_state_t page_state;
    uint8_t exact;
};
struct host_fpa_free_log_entry {
    uint64_t size;
    uint8_t exact;
};
host_fpa_alloc_log_entry g_host_fpa_alloc_log[512];
uint32_t g_host_fpa_alloc_log_count = 0;
host_fpa_free_log_entry g_host_fpa_free_log[512];
uint32_t g_host_fpa_free_log_count = 0;

void host_fpa_test_reset_logs()
{
    g_host_fpa_alloc_log_count = 0;
    g_host_fpa_free_log_count = 0;
}

int FreePagesAllocator::alloc(uint64_t size, buddy_alloc_params params,
                              page_state_t interval_type, phyaddr_t* out_base)
{
    if (out_base == nullptr) return -EINVAL;
    *out_base = 0;
    if (size == 0) return -EINVAL;
    const uint64_t call = __atomic_add_fetch(&g_host_fpa_alloc_calls, 1,
                                             __ATOMIC_RELAXED);
    bool inject_fail = false;
    if (g_host_fpa_fail_at > 0 &&
        call >= static_cast<uint64_t>(g_host_fpa_fail_at) &&
        (g_host_fpa_fail_size == 0 || size == g_host_fpa_fail_size)) {
        const int rep = g_host_fpa_fail_repeat;
        if (rep <= 1) {
            inject_fail = (call == static_cast<uint64_t>(g_host_fpa_fail_at));
        } else if (rep < 0) {
            inject_fail = true;
        } else {
            inject_fail =
                (call < static_cast<uint64_t>(g_host_fpa_fail_at) +
                            static_cast<uint64_t>(rep));
        }
    }
    if (inject_fail) return g_host_fpa_fail_rc;
    void* p = nullptr;
    if (posix_memalign(&p, 4096, static_cast<size_t>(size)) != 0)
        return -ENOMEM;
    g_host_fpa_last_page_state = interval_type;
    g_host_fpa_last_alloc_size = size;
    g_host_fpa_last_exact_alloc = params.exact_alloc ? 1 : 0;
    if (g_host_fpa_alloc_log_count < 512) {
        host_fpa_alloc_log_entry& e =
            g_host_fpa_alloc_log[g_host_fpa_alloc_log_count++];
        e.size = size;
        e.bytes = size;
        e.page_state = interval_type;
        e.exact = params.exact_alloc ? 1 : 0;
    }
    __atomic_add_fetch(&g_host_fpa_frames_outstanding, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_host_fpa_outstanding_bytes, size, __ATOMIC_RELAXED);
    *out_base = static_cast<phyaddr_t>(reinterpret_cast<uintptr_t>(p));
    return 0;
}

int FreePagesAllocator::free(phyaddr_t base, uint64_t size, bool exact)
{
    if (base == 0) return 0;
    __atomic_add_fetch(&g_host_fpa_free_calls, 1, __ATOMIC_RELAXED);
    g_host_fpa_last_free_size = size;
    g_host_fpa_last_exact_free = exact ? 1 : 0;
    if (g_host_fpa_free_log_count < 512) {
        host_fpa_free_log_entry& e =
            g_host_fpa_free_log[g_host_fpa_free_log_count++];
        e.size = size;
        e.exact = exact ? 1 : 0;
    }
    if (size == 0) {
        __atomic_add_fetch(&g_host_fpa_bad_frees, 1, __ATOMIC_RELAXED);
        return -EINVAL;
    }
    const uint64_t ob =
        __atomic_load_n(&g_host_fpa_outstanding_bytes, __ATOMIC_RELAXED);
    if (ob < size) {
        __atomic_add_fetch(&g_host_fpa_bad_frees, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_host_fpa_outstanding_bytes, 0, __ATOMIC_RELAXED);
    } else {
        __atomic_sub_fetch(&g_host_fpa_outstanding_bytes, size, __ATOMIC_RELAXED);
    }
    std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(base)));
    __atomic_sub_fetch(&g_host_fpa_frames_outstanding, 1, __ATOMIC_RELAXED);
    return 0;
}

extern "C" uint64_t read_gs_u64(uint64_t index)
{
    (void)index;
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * 假 AddressSpace（多实例）
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

struct fake_as_ctx {
    std::recursive_mutex mu;
    std::unordered_map<uint64_t, uint64_t> ptes;   /* vpn -> ppn */
    std::unordered_map<uint64_t, pgaccess> prots;  /* vpn -> 当前 PTE 权限 */
    std::unordered_set<uint64_t> dirty;            /* D=1 vpn */
    std::unordered_set<uint64_t> accessed;         /* A=1 vpn */
    uint64_t reclaim_state = 0;                    /* 同真实 AS：bit63 dying */
};

std::mutex g_fake_registry_mu;
std::unordered_map<AddressSpace*, fake_as_ctx*> g_fake_as_ctxs;
char g_fake_as_sentinel_storage;
fake_as_ctx g_fake_as_default;

fake_as_ctx* fake_ctx_for(AddressSpace* as)
{
    if (as == nullptr) as = reinterpret_cast<AddressSpace*>(
        &g_fake_as_sentinel_storage);
    if (as == reinterpret_cast<AddressSpace*>(&g_fake_as_sentinel_storage)) {
        return &g_fake_as_default;
    }
    std::lock_guard<std::mutex> lk(g_fake_registry_mu);
    auto it = g_fake_as_ctxs.find(as);
    if (it != g_fake_as_ctxs.end()) return it->second;
    fake_as_ctx* ctx = new fake_as_ctx();
    g_fake_as_ctxs.emplace(as, ctx);
    return ctx;
}

int fake_as_success()
{
    return 0;
}

int fake_as_fail()
{
    return -EIO;
}

} // namespace

uint64_t g_host_fake_as_disable_calls = 0;
uint64_t g_host_fake_as_invalidate_calls = 0;
uint64_t g_host_fake_as_invalidate_pages = 0;
uint64_t g_host_fake_as_enable_pages = 0;
uint64_t g_host_fake_as_protect_calls = 0;
uint64_t g_host_fake_as_protect_pages = 0;
uint64_t g_host_fake_as_scan_calls = 0;
uint64_t g_host_fake_as_scan_cleared = 0;
uint64_t g_host_fake_as_scan_ad_calls = 0;
uint64_t g_host_fake_as_scan_ad_cleared = 0;
/* 0.2.3 阶段 2/6：host 侧等待队列 stub 计数 + pop hook */
uint64_t g_host_bq_pop_all_calls = 0;
uint64_t g_host_bq_flush_pending_calls = 0;
uint32_t g_host_bq_last_flushed = 0;
void (*g_host_bq_pop_all_hook)(task_wait_queue* q,
                               blocked_tasks_clamps_t* batch) = nullptr;
void (*g_host_fake_as_disable_hook)(uint64_t vpn, uint64_t npages) = nullptr;
/* 阶段6：带 AS 指针的钩子（多 AS 编排/顺序验证；旧钩子仍照常触发）。 */
void (*g_host_fake_as_disable_hook_as)(AddressSpace* as, uint64_t vpn,
                                       uint64_t npages) = nullptr;
void (*g_host_fake_as_invalidate_hook_as)(AddressSpace* as, uint64_t vpn,
                                          uint64_t npages) = nullptr;
/* 0.2.3 阶段 4：ummu_chunk_release_wait 的 block_if_equal 宿主桩观测/钩子。 */
uint64_t g_host_block_if_equal_calls = 0;
void (*g_host_block_if_equal_hook)(task_wait_queue* q, uint64_t* checker,
                                   uint64_t token) = nullptr;
/* 阶段6：真实阻塞版 block_if_equal（page_wait 谓词变化由 bq_pop_all 唤醒）。 */
bool g_host_block_if_equal_blocking = false;
uint64_t g_host_block_if_equal_sleep_entries = 0;
uint64_t g_host_block_if_equal_timeouts = 0;
std::mutex g_host_wait_mu;
std::condition_variable g_host_wait_cv;
/* 0.2.2.5 S1：假 scan_clear_pte_dirty 的大页模拟点 */
uint64_t g_host_fake_as_scan_huge_vpn = UINT64_MAX;
/* S1 premap 失败跳过测试：enable 命中该 VPN 时返回失败且不写任何 PTE。 */
uint64_t g_host_fake_as_fail_vpn = UINT64_MAX;

AddressSpace* host_fake_as_ptr()
{
    return reinterpret_cast<AddressSpace*>(&g_fake_as_sentinel_storage);
}

/* 阶段6：新建一个独立假 AS 实例（不复用默认实例的 PTE/回收引用）。 */
AddressSpace* host_fake_as_new()
{
    char* token = new char[1];
    AddressSpace* as = reinterpret_cast<AddressSpace*>(token);
    fake_as_ctx* ctx = new fake_as_ctx();
    {
        std::lock_guard<std::mutex> lk(g_fake_registry_mu);
        g_fake_as_ctxs.emplace(as, ctx);
    }
    return as;
}

void host_fake_as_reset_state(AddressSpace* as)
{
    fake_as_ctx* ctx = fake_ctx_for(as);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    ctx->ptes.clear();
    ctx->prots.clear();
    ctx->dirty.clear();
    ctx->accessed.clear();
    __atomic_store_n(&ctx->reclaim_state, 0, __ATOMIC_RELEASE);
}

void host_fake_as_reset()
{
    {
        std::lock_guard<std::recursive_mutex> lk(g_fake_as_default.mu);
        g_fake_as_default.ptes.clear();
        g_fake_as_default.prots.clear();
        g_fake_as_default.dirty.clear();
        g_fake_as_default.accessed.clear();
        __atomic_store_n(&g_fake_as_default.reclaim_state, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_host_fake_as_disable_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_invalidate_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_invalidate_pages, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_enable_pages, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_protect_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_protect_pages, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_scan_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_scan_cleared, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_scan_ad_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_scan_ad_cleared, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_bq_pop_all_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_bq_flush_pending_calls, 0, __ATOMIC_RELAXED);
    g_host_bq_last_flushed = 0;
    g_host_bq_pop_all_hook = nullptr;
    g_host_fake_as_disable_hook = nullptr;
    g_host_fake_as_disable_hook_as = nullptr;
    g_host_fake_as_invalidate_hook_as = nullptr;
    __atomic_store_n(&g_host_block_if_equal_calls, 0, __ATOMIC_RELAXED);
    g_host_block_if_equal_hook = nullptr;
    g_host_block_if_equal_blocking = false;
    __atomic_store_n(&g_host_block_if_equal_sleep_entries, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_block_if_equal_timeouts, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_fail_vpn, UINT64_MAX, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_fake_as_scan_huge_vpn, UINT64_MAX, __ATOMIC_RELAXED);
}

void host_fake_as_set_pte_dirty(uint64_t vpn, bool dirty)
{
    fake_as_ctx* ctx = fake_ctx_for(host_fake_as_ptr());
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    if (dirty) ctx->dirty.insert(vpn);
    else ctx->dirty.erase(vpn);
}

bool host_fake_as_pte_dirty(uint64_t vpn)
{
    fake_as_ctx* ctx = fake_ctx_for(host_fake_as_ptr());
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    return ctx->dirty.find(vpn) != ctx->dirty.end();
}

void host_fake_as_set_pte_accessed(uint64_t vpn, bool accessed)
{
    fake_as_ctx* ctx = fake_ctx_for(host_fake_as_ptr());
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    if (accessed) ctx->accessed.insert(vpn);
    else ctx->accessed.erase(vpn);
}

bool host_fake_as_pte_accessed(uint64_t vpn)
{
    fake_as_ctx* ctx = fake_ctx_for(host_fake_as_ptr());
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    return ctx->accessed.find(vpn) != ctx->accessed.end();
}

uint64_t host_fake_as_pte_count()
{
    fake_as_ctx* ctx = fake_ctx_for(host_fake_as_ptr());
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    return static_cast<uint64_t>(ctx->ptes.size());
}

/* 阶段6：按 AS 的只读/注入辅助（多 AS 测试用）。 */
uint64_t host_fake_as_pte_count_for(AddressSpace* as)
{
    fake_as_ctx* ctx = fake_ctx_for(as);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    return static_cast<uint64_t>(ctx->ptes.size());
}

void host_fake_as_set_pte_accessed_for(AddressSpace* as, uint64_t vpn,
                                       bool accessed)
{
    fake_as_ctx* ctx = fake_ctx_for(as);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    if (accessed) ctx->accessed.insert(vpn);
    else ctx->accessed.erase(vpn);
}

bool host_fake_as_pte_accessed_for(AddressSpace* as, uint64_t vpn)
{
    fake_as_ctx* ctx = fake_ctx_for(as);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    return ctx->accessed.find(vpn) != ctx->accessed.end();
}

bool host_fake_as_pte_dirty_for(AddressSpace* as, uint64_t vpn)
{
    fake_as_ctx* ctx = fake_ctx_for(as);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    return ctx->dirty.find(vpn) != ctx->dirty.end();
}

bool host_fake_as_get_ppn_for(AddressSpace* as, uint64_t vpn, uint64_t* out)
{
    if (out == nullptr) return false;
    fake_as_ctx* ctx = fake_ctx_for(as);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    auto it = ctx->ptes.find(vpn);
    if (it == ctx->ptes.end()) return false;
    *out = it->second;
    return true;
}

bool host_fake_as_get_ppn(uint64_t vpn, uint64_t* out)
{
    return host_fake_as_get_ppn_for(host_fake_as_ptr(), vpn, out);
}

bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out)
{
    if (out == nullptr) return false;
    fake_as_ctx* ctx = fake_ctx_for(host_fake_as_ptr());
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    auto it = ctx->prots.find(vpn);
    if (it == ctx->prots.end()) return false;
    *out = it->second;
    return true;
}

int AddressSpace::enable_low_half_vm_interval(vm_interval interval,
                                                 vm_map_stats_t* stats)
{
    if (stats != nullptr) *stats = vm_map_stats_t{};
    fake_as_ctx* ctx = fake_ctx_for(this);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    int ok = fake_as_success();
    const uint64_t fail_vpn =
        __atomic_load_n(&g_host_fake_as_fail_vpn, __ATOMIC_RELAXED);
    if (fail_vpn != UINT64_MAX &&
        interval.vpn <= fail_vpn &&
        fail_vpn < interval.vpn + interval.npages) {
        return fake_as_fail();
    }
    for (uint64_t i = 0; i < interval.npages; ++i) {
        const uint64_t vpn = interval.vpn + i;
        const uint64_t ppn = interval.ppn + i;
        auto it = ctx->ptes.find(vpn);
        if (it == ctx->ptes.end()) {
            ctx->ptes.emplace(vpn, ppn);
            ctx->prots[vpn] = interval.access;
            if (stats != nullptr) ++stats->pte_new;
            __atomic_add_fetch(&g_host_fake_as_enable_pages, 1,
                               __ATOMIC_RELAXED);
        } else if (it->second != ppn) {
            it->second = ppn;
            ctx->prots[vpn] = interval.access;
            if (stats != nullptr) ++stats->pte_new;
            __atomic_add_fetch(&g_host_fake_as_enable_pages, 1,
                               __ATOMIC_RELAXED);
        } else {
            ctx->prots[vpn] = interval.access;
        }
    }
    return ok;
}

void AddressSpace::release_deferred_pt_pages(vm_unmap_stats_t* stats)
{
    if (stats != nullptr) stats->deferred_pt_free_count = 0;
}

int AddressSpace::disable_low_half_vm_interval(vm_interval interval,
                                                  vm_unmap_stats_t* stats)
{
    if (stats != nullptr) *stats = vm_unmap_stats_t{};
    fake_as_ctx* ctx = fake_ctx_for(this);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    __atomic_add_fetch(&g_host_fake_as_disable_calls, 1, __ATOMIC_RELAXED);
    if (g_host_fake_as_disable_hook != nullptr) {
        g_host_fake_as_disable_hook(interval.vpn, interval.npages);
    }
    if (g_host_fake_as_disable_hook_as != nullptr) {
        g_host_fake_as_disable_hook_as(this, interval.vpn, interval.npages);
    }
    for (uint64_t i = 0; i < interval.npages; ++i) {
        const uint64_t vpn = interval.vpn + i;
        const uint64_t ppn = interval.ppn + i;
        auto it = ctx->ptes.find(vpn);
        if (it == ctx->ptes.end()) continue;   /* 未映射：跳过 */
        if (it->second != ppn) return fake_as_fail();   /* 一致性违例 */
        ctx->ptes.erase(it);
        ctx->prots.erase(vpn);
        ctx->dirty.erase(vpn);
        ctx->accessed.erase(vpn);
        if (stats != nullptr) ++stats->pte_cleared;
    }
    return fake_as_success();
}

int AddressSpace::protect_low_half_range(uint64_t vpn, uint64_t npages,
                                            pgaccess access)
{
    fake_as_ctx* ctx = fake_ctx_for(this);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    __atomic_add_fetch(&g_host_fake_as_protect_calls, 1, __ATOMIC_RELAXED);
    for (uint64_t i = 0; i < npages; ++i) {
        const uint64_t v = vpn + i;
        if (ctx->ptes.find(v) == ctx->ptes.end()) continue;
        ctx->prots[v] = access;
        __atomic_add_fetch(&g_host_fake_as_protect_pages, 1,
                           __ATOMIC_RELAXED);
    }
    return fake_as_success();
}

int AddressSpace::invalidate_low_half_range(uint64_t vpn, uint64_t npages)
{
    __atomic_add_fetch(&g_host_fake_as_invalidate_calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_host_fake_as_invalidate_pages, npages,
                       __ATOMIC_RELAXED);
    if (g_host_fake_as_invalidate_hook_as != nullptr) {
        g_host_fake_as_invalidate_hook_as(this, vpn, npages);
    }
    return fake_as_success();
}

int AddressSpace::scan_clear_pte_dirty(uint64_t vpn, uint64_t npages,
                                          uint64_t* out_vpns, uint32_t cap,
                                          uint64_t* cursor, uint32_t* out_count)
{
    fake_as_ctx* ctx = fake_ctx_for(this);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    __atomic_add_fetch(&g_host_fake_as_scan_calls, 1, __ATOMIC_RELAXED);
    if (out_count != nullptr) *out_count = 0;
    if (out_vpns == nullptr || cursor == nullptr || out_count == nullptr ||
        cap == 0) {
        return fake_as_fail();
    }
    if (npages == 0) {
        *cursor = vpn;
        return fake_as_success();
    }
    const uint64_t end_vpn = vpn + npages;
    uint64_t cur = *cursor;
    if (cur < vpn) cur = vpn;
    if (cur >= end_vpn) {
        *cursor = end_vpn;
        return fake_as_success();
    }

    const uint64_t huge_vpn =
        __atomic_load_n(&g_host_fake_as_scan_huge_vpn, __ATOMIC_RELAXED);
    uint32_t n = 0;
    bool huge = false;
    while (cur < end_vpn) {
        if (huge_vpn == cur) {
            huge = true;
            break;
        }
        if (ctx->ptes.find(cur) == ctx->ptes.end()) {
            ++cur;
            continue;
        }
        if (ctx->dirty.find(cur) == ctx->dirty.end()) {
            ++cur;
            continue;
        }
        if (n >= cap) break;
        ctx->dirty.erase(cur);
        out_vpns[n++] = cur;
        __atomic_add_fetch(&g_host_fake_as_scan_cleared, 1, __ATOMIC_RELAXED);
        ++cur;
    }

    *out_count = n;
    *cursor = cur;

    bool inv_failed = false;
    int inv_err = 0;
    uint32_t i = 0;
    while (i < n) {
        const uint64_t r_start = out_vpns[i];
        uint64_t r_len = 1;
        while (i + r_len < n && out_vpns[i + r_len] == r_start + r_len) {
            ++r_len;
        }
        const int ik = invalidate_low_half_range(r_start, r_len);
        if (!inv_failed && ik < 0) {
            inv_err = ik;
            inv_failed = true;
        }
        i += static_cast<uint32_t>(r_len);
    }
    if (huge) return fake_as_fail();
    return inv_failed ? inv_err : fake_as_success();
}

int AddressSpace::scan_clear_pte_ad(uint64_t vpn, uint64_t npages,
                                    uint64_t* out_vpns, uint8_t* out_bits,
                                    uint32_t cap, uint64_t* cursor,
                                    uint32_t* out_count)
{
    fake_as_ctx* ctx = fake_ctx_for(this);
    std::lock_guard<std::recursive_mutex> lk(ctx->mu);
    __atomic_add_fetch(&g_host_fake_as_scan_ad_calls, 1, __ATOMIC_RELAXED);
    if (out_count != nullptr) *out_count = 0;
    if (out_vpns == nullptr || out_bits == nullptr || cursor == nullptr ||
        out_count == nullptr || cap == 0) {
        return -EINVAL;
    }
    if (npages == 0) {
        *cursor = vpn;
        return fake_as_success();
    }
    const uint64_t end_vpn = vpn + npages;
    uint64_t cur = *cursor;
    if (cur < vpn) cur = vpn;
    if (cur >= end_vpn) {
        *cursor = end_vpn;
        return fake_as_success();
    }

    const uint64_t huge_vpn =
        __atomic_load_n(&g_host_fake_as_scan_huge_vpn, __ATOMIC_RELAXED);
    uint32_t n = 0;
    bool huge = false;
    while (cur < end_vpn) {
        if (huge_vpn == cur) {
            huge = true;
            break;
        }
        if (ctx->ptes.find(cur) == ctx->ptes.end()) {
            ++cur;
            continue;
        }
        const bool a = ctx->accessed.find(cur) != ctx->accessed.end();
        const bool d = ctx->dirty.find(cur) != ctx->dirty.end();
        if (!a && !d) {
            ++cur;
            continue;
        }
        if (n >= cap) break;
        ctx->accessed.erase(cur);
        ctx->dirty.erase(cur);
        out_vpns[n] = cur;
        out_bits[n] = static_cast<uint8_t>((a ? PTE_AD_ACCESSED : 0u) |
                                           (d ? PTE_AD_DIRTY : 0u));
        ++n;
        __atomic_add_fetch(&g_host_fake_as_scan_ad_cleared, 1,
                           __ATOMIC_RELAXED);
        ++cur;
    }

    *out_count = n;
    *cursor = cur;

    bool inv_failed = false;
    int inv_err = 0;
    uint32_t i = 0;
    while (i < n) {
        const uint64_t r_start = out_vpns[i];
        uint64_t r_len = 1;
        while (i + r_len < n && out_vpns[i + r_len] == r_start + r_len) {
            ++r_len;
        }
        const int ik = invalidate_low_half_range(r_start, r_len);
        if (!inv_failed && ik < 0) {
            inv_err = ik;
            inv_failed = true;
        }
        i += static_cast<uint32_t>(r_len);
    }

    if (huge) return -static_cast<int>(EOPNOTSUPP);
    return inv_failed ? inv_err : fake_as_success();
}

/* ── 阶段6：假 AS 回收保活引用（零锁原子，同真实 AddressSpace 契约）── */
bool AddressSpace::as_try_get_reclaim()
{
    fake_as_ctx* ctx = fake_ctx_for(this);
    uint64_t s = __atomic_load_n(&ctx->reclaim_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((s & kReclaimDyingBit) != 0) return false;
        if ((s & ~kReclaimDyingBit) == ~kReclaimDyingBit) return false;
        const uint64_t n = s + 1ull;
        if (__atomic_compare_exchange_n(&ctx->reclaim_state, &s, n, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

void AddressSpace::as_put_reclaim()
{
    fake_as_ctx* ctx = fake_ctx_for(this);
    (void)__atomic_sub_fetch(&ctx->reclaim_state, 1ull, __ATOMIC_ACQ_REL);
}

void AddressSpace::as_begin_destroy()
{
    fake_as_ctx* ctx = fake_ctx_for(this);
    __atomic_fetch_or(&ctx->reclaim_state, kReclaimDyingBit, __ATOMIC_ACQ_REL);
}

uint32_t AddressSpace::as_reclaim_refs() const
{
    fake_as_ctx* ctx = fake_ctx_for(const_cast<AddressSpace*>(this));
    const uint64_t s = __atomic_load_n(&ctx->reclaim_state, __ATOMIC_ACQUIRE);
    return static_cast<uint32_t>(s & ~kReclaimDyingBit);
}

bool AddressSpace::as_reclaim_dying() const
{
    fake_as_ctx* ctx = fake_ctx_for(const_cast<AddressSpace*>(this));
    const uint64_t s = __atomic_load_n(&ctx->reclaim_state, __ATOMIC_ACQUIRE);
    return (s & kReclaimDyingBit) != 0;
}

/* ── 等待队列 stub（真实原语在 scheduler/bq_system.cpp）── */
blocked_tasks_clamps_t::blocked_tasks_clamps_t()
    : batch_count(0), is_queue_empty(true)
{
    for (uint32_t i = 0; i < 64; ++i) arr[i] = nullptr;
}

void bq_pop_all(task_wait_queue* q, blocked_tasks_clamps_t* batch)
{
    __atomic_add_fetch(&g_host_bq_pop_all_calls, 1, __ATOMIC_RELAXED);
    if (batch == nullptr) return;
    batch->batch_count = 0;
    batch->is_queue_empty = (q == nullptr) || q->inner.empty();
    if (g_host_bq_pop_all_hook != nullptr) {
        g_host_bq_pop_all_hook(q, batch);
        batch->is_queue_empty = (q == nullptr) || q->inner.empty();
    }
    if (g_host_block_if_equal_blocking) {
        std::lock_guard<std::mutex> lk(g_host_wait_mu);
        g_host_wait_cv.notify_all();
    }
}

void bq_flush_pending(blocked_tasks_clamps_t* clamp)
{
    __atomic_add_fetch(&g_host_bq_flush_pending_calls, 1, __ATOMIC_RELAXED);
    g_host_bq_last_flushed = clamp != nullptr ? clamp->batch_count : 0;
}

extern "C" uint64_t block_if_equal(task_wait_queue* q, uint64_t* checker,
                                   uint64_t block_token,
                                   task::event_type_t wait_type)
{
    (void)q;
    (void)wait_type;
    __atomic_add_fetch(&g_host_block_if_equal_calls, 1, __ATOMIC_RELAXED);
    if (g_host_block_if_equal_hook != nullptr) {
        g_host_block_if_equal_hook(q, checker, block_token);
    }
    if (!g_host_block_if_equal_blocking) return 1;
    if (checker == nullptr) return 1;
    /* 阶段6 真实阻塞语义：谓词（page_seq）已变 → 不入队直接返回 0；否则
     * 入队等待完成方 content_page_wake_all → bq_pop_all notify_all。 */
    std::unique_lock<std::mutex> lk(g_host_wait_mu);
    if (__atomic_load_n(checker, __ATOMIC_ACQUIRE) != block_token) {
        return 0;
    }
    __atomic_add_fetch(&g_host_block_if_equal_sleep_entries, 1,
                       __ATOMIC_RELAXED);
    const bool ok = g_host_wait_cv.wait_for(
        lk, std::chrono::seconds(5), [&] {
            return __atomic_load_n(checker, __ATOMIC_ACQUIRE) != block_token;
        });
    if (!ok) {
        __atomic_add_fetch(&g_host_block_if_equal_timeouts, 1,
                           __ATOMIC_RELAXED);
        return 0;
    }
    return 1;
}

/* 0.2.3 阶段 7：kswapd 宿主桩（宿主测试不同步启动线程；直接调用
 * kswapd_shrink_cycle 验证预算/轮转/水位逻辑）。 */
uint64_t creat_kthread(kthread_creating_package* p, int* rc)
{
    (void)p;
    if (rc != nullptr) *rc = 0;
    return 1;
}

void kthread_yield() {}
