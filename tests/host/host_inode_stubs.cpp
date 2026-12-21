// host_inode_stubs.cpp — 宿主单测共用最小桩（H-2 inode host 接线 + 0.2.2 失效基础）
//
// 被测 VFS TU（object.cpp / inode_host.cpp / inode_read.cpp）与 ummu.cpp 在
// kernel 侧链接真实 UMMU 注册表、FPA、PHYACC 与 AddressSpace；宿主单测不链
// 这些重量级模块，这里提供：
//   · main_window_vbase（PHYACC_VA 的基址；桩分配器返回 malloc 指针值当
//     paddr，main_window_vbase=0 时 PHYACC_VA(pa) == pa）；
//   · FreePagesAllocator::alloc/free（malloc 背衬，供 chunk_load 路径兜底）；
//   · read_gs_u64（ummu.cpp 宿主编译需要的符号）；
//   · 假 AddressSpace 叶方法（enable / disable / invalidate_low_half_range）：
//     用一个内存 map 模拟 PTE 表，按页统计 pte_new / pte_cleared 并记录调用
//     计数/hook，供 tmpfs/vfs host test 验证 R-05/R-06/R-07 记账与顺序；
//   · 不含任何内核状态依赖，两个宿主测试（vfs_host_test / tmpfs_host_test）共用。

#include <cstdlib>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/AddresSpace.h"
#include "ummu/ummu.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"

#include <cerrno>

uint64_t main_window_vbase = 0;

/* H-4：宿主 FPA 桩的未归还帧计数（private_file_t 懒播种/释放测试用）。 */
int g_host_fpa_frames_outstanding = 0;
uint64_t g_host_fpa_free_calls = 0;

/* 0.2.3 阶段 3 swap 引擎宿主测试：可控失败注入 + 观测（默认不生效）。 */
int g_host_fpa_fail_at = 0;                 /* 1 起第 N 次 alloc 失败；0=关 */
int g_host_fpa_fail_rc = -ENOMEM;
uint64_t g_host_fpa_alloc_calls = 0;
uint64_t g_host_fpa_outstanding_bytes = 0;
uint64_t g_host_fpa_bad_frees = 0;
page_state_t g_host_fpa_last_page_state = page_state_t::free;
uint64_t g_host_fpa_last_alloc_size = 0;
uint64_t g_host_fpa_last_free_size = 0;
uint8_t g_host_fpa_last_exact_alloc = 0;
uint8_t g_host_fpa_last_exact_free = 0;

int FreePagesAllocator::alloc(uint64_t size, buddy_alloc_params params,
                              page_state_t interval_type, phyaddr_t* out_base)
{
    if (out_base == nullptr) return -EINVAL;
    *out_base = 0;
    if (size == 0) return -EINVAL;
    const uint64_t call = __atomic_add_fetch(&g_host_fpa_alloc_calls, 1,
                                             __ATOMIC_RELAXED);
    if (g_host_fpa_fail_at > 0 &&
        call == static_cast<uint64_t>(g_host_fpa_fail_at)) {
        return g_host_fpa_fail_rc;
    }
    void* p = nullptr;
    if (posix_memalign(&p, 4096, static_cast<size_t>(size)) != 0)
        return -ENOMEM;
    g_host_fpa_last_page_state = interval_type;
    g_host_fpa_last_alloc_size = size;
    g_host_fpa_last_exact_alloc = params.exact_alloc ? 1 : 0;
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

/* ── 假 AddressSpace：PTE 存在性/ppn 映射 + 调用计数/hook ── */
namespace {

std::unordered_map<uint64_t, uint64_t> g_fake_ptes;   /* vpn -> ppn */
std::unordered_map<uint64_t, pgaccess> g_fake_prots;  /* vpn -> 当前 PTE 权限 */
std::unordered_set<uint64_t> g_fake_pte_dirty;        /* 0.2.2.5 S1：D=1 的 vpn */
std::unordered_set<uint64_t> g_fake_pte_accessed;     /* 0.2.3 R3.3：A=1 的 vpn */
char g_fake_as_sentinel_storage;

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
/* 0.2.3 阶段 2：host 侧等待队列 stub 计数 + pop hook（新测试探针用） */
uint64_t g_host_bq_pop_all_calls = 0;
uint64_t g_host_bq_flush_pending_calls = 0;
uint32_t g_host_bq_last_flushed = 0;
void (*g_host_bq_pop_all_hook)(task_wait_queue* q,
                               blocked_tasks_clamps_t* batch) = nullptr;
void (*g_host_fake_as_disable_hook)(uint64_t vpn, uint64_t npages) = nullptr;
/* 0.2.3 阶段 4：ummu_chunk_release_wait 的 block_if_equal 宿主桩观测/钩子。 */
uint64_t g_host_block_if_equal_calls = 0;
void (*g_host_block_if_equal_hook)(task_wait_queue* q, uint64_t* checker,
                                   uint64_t token) = nullptr;
/* 0.2.2.5 S1：假 scan_clear_pte_dirty 的大页模拟点（命中即模拟返回
 * CANT_SPLIT；此前已清/已记录的 vpn 保留，测试 mark_dirty 的错误停止）。 */
uint64_t g_host_fake_as_scan_huge_vpn = UINT64_MAX;
/* S1 premap 失败跳过测试：enable 命中该 VPN 时返回失败且不写任何 PTE。 */
uint64_t g_host_fake_as_fail_vpn = UINT64_MAX;

AddressSpace* host_fake_as_ptr()
{
    return reinterpret_cast<AddressSpace*>(&g_fake_as_sentinel_storage);
}

void host_fake_as_reset()
{
    g_fake_ptes.clear();
    g_fake_prots.clear();
    g_fake_pte_dirty.clear();
    g_fake_pte_accessed.clear();
    g_host_fake_as_disable_calls = 0;
    g_host_fake_as_invalidate_calls = 0;
    g_host_fake_as_invalidate_pages = 0;
    g_host_fake_as_enable_pages = 0;
    g_host_fake_as_protect_calls = 0;
    g_host_fake_as_protect_pages = 0;
    g_host_fake_as_scan_calls = 0;
    g_host_fake_as_scan_cleared = 0;
    g_host_fake_as_scan_ad_calls = 0;
    g_host_fake_as_scan_ad_cleared = 0;
    g_host_bq_pop_all_calls = 0;
    g_host_bq_flush_pending_calls = 0;
    g_host_bq_last_flushed = 0;
    g_host_bq_pop_all_hook = nullptr;
    g_host_fake_as_disable_hook = nullptr;
    g_host_block_if_equal_calls = 0;
    g_host_block_if_equal_hook = nullptr;
    g_host_fake_as_fail_vpn = UINT64_MAX;
    g_host_fake_as_scan_huge_vpn = UINT64_MAX;
}

void host_fake_as_set_pte_dirty(uint64_t vpn, bool dirty)
{
    if (dirty) {
        g_fake_pte_dirty.insert(vpn);
    } else {
        g_fake_pte_dirty.erase(vpn);
    }
}

bool host_fake_as_pte_dirty(uint64_t vpn)
{
    return g_fake_pte_dirty.find(vpn) != g_fake_pte_dirty.end();
}

void host_fake_as_set_pte_accessed(uint64_t vpn, bool accessed)
{
    if (accessed) {
        g_fake_pte_accessed.insert(vpn);
    } else {
        g_fake_pte_accessed.erase(vpn);
    }
}

bool host_fake_as_pte_accessed(uint64_t vpn)
{
    return g_fake_pte_accessed.find(vpn) != g_fake_pte_accessed.end();
}

uint64_t host_fake_as_pte_count()
{
    return static_cast<uint64_t>(g_fake_ptes.size());
}

bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out)
{
    if (out == nullptr) return false;
    auto it = g_fake_prots.find(vpn);
    if (it == g_fake_prots.end()) return false;
    *out = it->second;
    return true;
}

bool host_fake_as_get_ppn(uint64_t vpn, uint64_t* out)
{
    if (out == nullptr) return false;
    auto it = g_fake_ptes.find(vpn);
    if (it == g_fake_ptes.end()) return false;
    *out = it->second;
    return true;
}

int AddressSpace::enable_low_half_vm_interval(vm_interval interval,
                                                 vm_map_stats_t* stats)
{
    if (stats != nullptr) *stats = vm_map_stats_t{};
    int ok = fake_as_success();
    if (g_host_fake_as_fail_vpn != UINT64_MAX &&
        interval.vpn <= g_host_fake_as_fail_vpn &&
        g_host_fake_as_fail_vpn < interval.vpn + interval.npages) {
        return fake_as_fail();
    }
    for (uint64_t i = 0; i < interval.npages; ++i) {
        const uint64_t vpn = interval.vpn + i;
        const uint64_t ppn = interval.ppn + i;
        auto it = g_fake_ptes.find(vpn);
        if (it == g_fake_ptes.end()) {
            g_fake_ptes.emplace(vpn, ppn);
            g_fake_prots[vpn] = interval.access;
            if (stats != nullptr) ++stats->pte_new;
            ++g_host_fake_as_enable_pages;
        } else if (it->second != ppn) {
            it->second = ppn;
            g_fake_prots[vpn] = interval.access;
            if (stats != nullptr) ++stats->pte_new;
            ++g_host_fake_as_enable_pages;
        } else {
            /* 同 ppn 重映射也刷新权限（mprotect/恢复路径由 protect 负责，
             * 这里保持 fake PTE 权限与最后一次 enable 一致）。 */
            g_fake_prots[vpn] = interval.access;
        }
    }
    return ok;
}

int AddressSpace::disable_low_half_vm_interval(vm_interval interval,
                                                  vm_unmap_stats_t* stats)
{
    if (stats != nullptr) *stats = vm_unmap_stats_t{};
    ++g_host_fake_as_disable_calls;
    if (g_host_fake_as_disable_hook != nullptr) {
        g_host_fake_as_disable_hook(interval.vpn, interval.npages);
    }
    for (uint64_t i = 0; i < interval.npages; ++i) {
        const uint64_t vpn = interval.vpn + i;
        const uint64_t ppn = interval.ppn + i;
        auto it = g_fake_ptes.find(vpn);
        if (it == g_fake_ptes.end()) continue;   /* 未映射：跳过 */
        if (it->second != ppn) return fake_as_fail();   /* 一致性违例 */
        g_fake_ptes.erase(it);
        g_fake_prots.erase(vpn);
        g_fake_pte_dirty.erase(vpn);
        g_fake_pte_accessed.erase(vpn);
        if (stats != nullptr) ++stats->pte_cleared;
    }
    return fake_as_success();
}

int AddressSpace::protect_low_half_range(uint64_t vpn, uint64_t npages,
                                            pgaccess access)
{
    ++g_host_fake_as_protect_calls;
    for (uint64_t i = 0; i < npages; ++i) {
        const uint64_t v = vpn + i;
        if (g_fake_ptes.find(v) == g_fake_ptes.end()) continue;
        g_fake_prots[v] = access;
        ++g_host_fake_as_protect_pages;
    }
    return fake_as_success();
}

int AddressSpace::invalidate_low_half_range(uint64_t vpn, uint64_t npages)
{
    (void)vpn;
    ++g_host_fake_as_invalidate_calls;
    g_host_fake_as_invalidate_pages += npages;
    return fake_as_success();
}

/* 0.2.2.5 S1：宿主侧假 scan_clear_pte_dirty（与真实 AddressSpace::scan_clear_pte_dirty
 * 同签名/同 cursor-cap 语义；真实 4 级页表路径待 TCG/KVM 验证）。
 *   · 只处理 present 的 fake PTE；未映射页跳过；
 *   · D=1：清 D（erase dirty set）并记录 vpn；cap 满停在下一条脏页；
 *   · 出“AS 锁”后对连续已清 vpn 区间调 invalidate_low_half_range（计入既有
 *     invalidation 计数，验证 TLB 失效被调用）；
 *   · g_host_fake_as_scan_huge_vpn 命中时模拟大页错误（返回 -EOPNOTSUPP），
 *     此前已清 vpn 仍写入 out_vpns/out_count。 */
int AddressSpace::scan_clear_pte_dirty(uint64_t vpn, uint64_t npages,
                                          uint64_t* out_vpns, uint32_t cap,
                                          uint64_t* cursor, uint32_t* out_count)
{
    ++g_host_fake_as_scan_calls;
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

    uint32_t n = 0;
    bool huge = false;
    while (cur < end_vpn) {
        if (g_host_fake_as_scan_huge_vpn == cur) {
            huge = true;
            break;
        }
        if (g_fake_ptes.find(cur) == g_fake_ptes.end()) {
            ++cur;
            continue;
        }
        if (g_fake_pte_dirty.find(cur) == g_fake_pte_dirty.end()) {
            ++cur;
            continue;
        }
        if (n >= cap) break;
        g_fake_pte_dirty.erase(cur);
        out_vpns[n++] = cur;
        ++g_host_fake_as_scan_cleared;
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

/* 0.2.3 R3.3：宿主侧假 scan_clear_pte_ad（同签名/同 cursor-cap 语义）。
 * A/D 分别存在 g_fake_pte_accessed / g_fake_pte_dirty；两者都清，out_bits
 * 返回 PTE_AD_ACCESSED|PTE_AD_DIRTY 组合；cap 满停在下一条未清页；
 * 出锁后对已清连续 vpn 段调 invalidate_low_half_range（计入既有计数）。 */
int AddressSpace::scan_clear_pte_ad(uint64_t vpn, uint64_t npages,
                                    uint64_t* out_vpns, uint8_t* out_bits,
                                    uint32_t cap, uint64_t* cursor,
                                    uint32_t* out_count)
{
    ++g_host_fake_as_scan_ad_calls;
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

    uint32_t n = 0;
    bool huge = false;
    while (cur < end_vpn) {
        if (g_host_fake_as_scan_huge_vpn == cur) {
            huge = true;
            break;
        }
        if (g_fake_ptes.find(cur) == g_fake_ptes.end()) {
            ++cur;
            continue;
        }
        const bool a = g_fake_pte_accessed.find(cur) != g_fake_pte_accessed.end();
        const bool d = g_fake_pte_dirty.find(cur) != g_fake_pte_dirty.end();
        if (!a && !d) {
            ++cur;
            continue;
        }
        if (n >= cap) break;
        g_fake_pte_accessed.erase(cur);
        g_fake_pte_dirty.erase(cur);
        out_vpns[n] = cur;
        out_bits[n] = static_cast<uint8_t>((a ? PTE_AD_ACCESSED : 0u) |
                                           (d ? PTE_AD_DIRTY : 0u));
        ++n;
        ++g_host_fake_as_scan_ad_cleared;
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

/* 0.2.3 阶段 2 宿主等待队列 stub：真实实现在 scheduler/bq_system.cpp；
 * host 测试不链调度器，这里记录 pop/flush 调用供 content_page_wake_all
 * 探针验证「锁内 pop → 出锁 flush」的时序与批次数。 */
blocked_tasks_clamps_t::blocked_tasks_clamps_t()
    : batch_count(0), is_queue_empty(true)
{
    for (uint32_t i = 0; i < 64; ++i) arr[i] = nullptr;
}

void bq_pop_all(task_wait_queue* q, blocked_tasks_clamps_t* batch)
{
    ++g_host_bq_pop_all_calls;
    if (batch == nullptr) return;
    batch->batch_count = 0;
    batch->is_queue_empty = (q == nullptr) || q->inner.empty();
    if (g_host_bq_pop_all_hook != nullptr) {
        g_host_bq_pop_all_hook(q, batch);
        batch->is_queue_empty = (q == nullptr) || q->inner.empty();
    }
}

void bq_flush_pending(blocked_tasks_clamps_t* clamp)
{
    ++g_host_bq_flush_pending_calls;
    g_host_bq_last_flushed = clamp != nullptr ? clamp->batch_count : 0;
}

/* 0.2.3 阶段 4：宿主侧 block_if_equal 桩（不睡眠）。
 * 记录等待调用；测试可装 hook 在阻塞点清除 busy/latch，模拟完成方唤醒。
 * 返回 1（“阻塞后被唤醒”）让 ummu_chunk_release_wait 重查谓词。 */
extern "C" uint64_t block_if_equal(task_wait_queue* q, uint64_t* checker,
                                   uint64_t block_token,
                                   task::event_type_t wait_type)
{
    (void)checker;
    (void)wait_type;
    ++g_host_block_if_equal_calls;
    if (g_host_block_if_equal_hook != nullptr) {
        g_host_block_if_equal_hook(q, checker, block_token);
    }
    return 1;
}
