/* ════════════════════════════════════════════════════════════════════════
 * scheduler/out_ring.cpp — per-process 用户输出环：预分配 / 销毁 / 单条写入
 *
 * 设计：Docs/SparrowOS_user_call/console_ring_0_1_draft.md §3/§5（0.1）。
 * 本文件只做数据结构与生命周期；write syscall 与 uexec 消费是后续 commit。
 *
 * 分配形态（两条环各自独立，两笔都是 kernel_pinned）：
 *   · out_ring 对象：FPA exact 8192 B（2 页）→ PHYACC_VA → placement new；
 *   · 数据块：FPA exact 2 MiB（256 × 8192）→ PHYACC_VA → 裸字节区。
 *   释放严格配对 `free(pbase, size, exact=true)`；凭据存环内，destroy 不重算。
 *
 * 构造纪律：out_ring 内含 spinlock_cpp_t，不是可清零即用的 POD——原始页上
 * 必须 placement new（宪法 §3.4.1 / -Werror=class-memaccess）。__builtin_memset
 * 只碰数据块这片真正的裸字节区。
 *
 * 锁：每条环一把 spinlock_cpp_t，IF=0 临界区；环满时写者经 `waiters`
 * （locked_list<task*>）阻塞，消费者 drain 让出槽后唤醒（M3.2）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/out_ring.h"

#include "Scheduler/process.h"
#include "Scheduler/scheduler_types.h"   // Scheduler::SCHEDULER（KURD 定位码）

#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA

#include "ktime.h"                       // ktime::get_microsecond_stamp
#include "log/printk.h"

namespace {

/* out_ring 对象按 2 页整块分配（descs[] 6 KiB + 头 <= 8 KiB）。 */
constexpr uint64_t kOutRingObjBytes = 8192;
constexpr uint64_t kOutRingDataBytes =
    static_cast<uint64_t>(OUT_RING_DEPTH) * OUT_DESC_DATA_MAX;   // 2 MiB

static_assert(sizeof(out_ring) <= kOutRingObjBytes,
              "out_ring 必须放得进 2 页（见 draft §3.1 的整对象按页分配）");
static_assert(sizeof(out_desc) == 24,
              "out_desc 字段布局 = 8+8+4+2+2，消费者按字节解析，不可漂移");

KURD_t out_ring_kurd(uint16_t result, uint16_t reason, uint8_t level)
{
    return KURD_t(result, reason, module_code::SCHEDULER, Scheduler::SCHEDULER,
                  0, level, err_domain::CORE_MODULE);
}

KURD_t out_ring_ok()
{
    return out_ring_kurd(result_code::SUCCESS, 0, level_code::INFO);
}

KURD_t out_ring_fail()
{
    return out_ring_kurd(result_code::FAIL, 0, level_code::ERROR);
}

/* 精确分配参数：exact_alloc + 永远重试拿锁（单进程路径，宁可等也不要抖动）。 */
buddy_alloc_params out_ring_alloc_params()
{
    buddy_alloc_params params = BUDDY_ALLOC_EXACT;
    params.try_lock_always_try = 1;
    return params;
}

/* 建一条环；失败返回 nullptr，k 填失败 KURD（保证 error_kurd(k)==true）。 */
out_ring* out_ring_create(uint16_t fd, KURD_t& k)
{
    const buddy_alloc_params params = out_ring_alloc_params();

    KURD_t self_k{};
    const phyaddr_t self_pbase = FreePagesAllocator::alloc(
        kOutRingObjBytes, params, page_state_t::kernel_pinned, self_k);
    if (self_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || self_pbase == 0 ||
        error_kurd(self_k)) {
        k = error_kurd(self_k) ? self_k : out_ring_fail();
        return nullptr;
    }

    KURD_t data_k{};
    const phyaddr_t data_pbase = FreePagesAllocator::alloc(
        kOutRingDataBytes, params, page_state_t::kernel_pinned, data_k);
    if (data_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || data_pbase == 0 ||
        error_kurd(data_k)) {
        (void)FreePagesAllocator::free(self_pbase, kOutRingObjBytes, /*exact=*/true);
        k = error_kurd(data_k) ? data_k : out_ring_fail();
        return nullptr;
    }

    /* 对象是原始页 + 非平凡类型：placement new 真构造（值初始化先把 descs 清零）。 */
    out_ring* r = new (reinterpret_cast<void*>(PHYACC_VA(self_pbase))) out_ring();

    /* 数据块是裸字节区（不是对象）：允许整片清零，便于消费者 hex 时无脏尾。 */
    __builtin_memset(reinterpret_cast<void*>(PHYACC_VA(data_pbase)), 0, kOutRingDataBytes);

    r->data       = reinterpret_cast<uint8_t*>(PHYACC_VA(data_pbase));
    r->fd         = fd;
    r->created_us = ktime::get_microsecond_stamp();

    r->self_pbase = self_pbase;
    r->self_bytes = kOutRingObjBytes;
    r->data_pbase = data_pbase;
    r->data_bytes = kOutRingDataBytes;

    k = out_ring_ok();
    return r;
}

/* 释放一条环：先析构对象，再归还数据块、对象页（均 exact）。幂等，safe on null。 */
void out_ring_free(out_ring* r)
{
    if (r == nullptr) return;

    /* 析构前把释放凭据抄下来——~out_ring() 之后不得再相信对象内容。 */
    const phyaddr_t self_pbase = r->self_pbase;
    const uint64_t  self_bytes = r->self_bytes;
    const uint64_t  data_pbase = r->data_pbase;
    const uint64_t  data_bytes = r->data_bytes;

    r->~out_ring();

    if (data_pbase != 0) {
        KURD_t fk = FreePagesAllocator::free(data_pbase, data_bytes, /*exact=*/true);
        if (error_kurd(fk)) {
            pr_warn("[out_ring] data pbase=0x%llx bytes=%llu: free failed raw=0x%llx\n",
                    static_cast<unsigned long long>(data_pbase),
                    static_cast<unsigned long long>(data_bytes),
                    static_cast<unsigned long long>(kurd_get_raw(fk)));
        }
    }
    if (self_pbase != 0) {
        KURD_t fk = FreePagesAllocator::free(self_pbase, self_bytes, /*exact=*/true);
        if (error_kurd(fk)) {
            pr_warn("[out_ring] self pbase=0x%llx bytes=%llu: free failed raw=0x%llx\n",
                    static_cast<unsigned long long>(self_pbase),
                    static_cast<unsigned long long>(self_bytes),
                    static_cast<unsigned long long>(kurd_get_raw(fk)));
        }
    }
}

}  // namespace

/* ════════════════════════════════════════════════════════════════════════
 * out_ring_init_all — 建好进程的两条环（[0]=stdout fd1，[1]=stderr fd2）
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t out_ring_init_all(process* p)
{
    if (p == nullptr) return out_ring_fail();

    static constexpr uint16_t ring_fds[OUT_RING_COUNT] = {
        static_cast<uint16_t>(OUT_FD_STDOUT),
        static_cast<uint16_t>(OUT_FD_STDERR),
    };

    for (uint32_t i = 0; i < OUT_RING_COUNT; ++i) {
        KURD_t k{};
        out_ring* r = out_ring_create(ring_fds[i], k);
        if (r == nullptr) {
            /* 已建的那条（以及本槽残留）走同一 destroy 路径，不泄漏。 */
            out_ring_destroy_all(p);
            return error_kurd(k) ? k : out_ring_fail();
        }
        p->out[i] = r;
    }
    return out_ring_ok();
}

/* ════════════════════════════════════════════════════════════════════════
 * out_ring_destroy_all — 拆两条环；幂等、safe on null（失败回滚 / 正常收尸同路径）
 * ════════════════════════════════════════════════════════════════════════ */
void out_ring_destroy_all(process* p)
{
    if (p == nullptr) return;

    for (uint32_t i = 0; i < OUT_RING_COUNT; ++i) {
        out_ring_free(p->out[i]);
        p->out[i] = nullptr;
    }
}

/* ════════════════════════════════════════════════════════════════════════
 * out_ring_write — 提交一条 desc（拷贝内核源缓冲；本里程碑不碰用户指针）
 *
 * 返回：实际接受的字节数（0 = 环满 / 参数非法 / len==0）——由调用方决定
 *       short write 或重试。单次最多 OUT_DESC_DATA_MAX 字节。
 * ════════════════════════════════════════════════════════════════════════ */
uint32_t out_ring_write(out_ring* r, const uint8_t* ksrc, uint32_t len)
{
    if (r == nullptr || ksrc == nullptr || len == 0) return 0;

    spinlock_interrupt_about_guard g(r->lock);

    /* head / tail 是单调计数（不取模），差值即环内条数。 */
    if (r->head - r->tail == OUT_RING_DEPTH) return 0;

    uint32_t n = len;
    if (n > OUT_DESC_DATA_MAX) n = OUT_DESC_DATA_MAX;

    const uint32_t slot = r->head % OUT_RING_DEPTH;
    uint8_t* const dst = r->data + static_cast<uint64_t>(slot) * OUT_DESC_DATA_MAX;
    __builtin_memcpy(dst, ksrc, n);

    out_desc& d = r->descs[slot];
    d.seq   = r->seq_next++;
    d.t_us  = ktime::get_microsecond_stamp();
    d.len   = n;
    d.fd    = r->fd;
    d.flags = 0;

    r->head = r->head + 1;
    ++r->stat_writes;
    r->stat_bytes += n;

    return n;
}

/* ════════════════════════════════════════════════════════════════════════
 * out_ring_free_slot / out_ring_commit_slot — write syscall 的槽直写通道
 *
 * 契约：调用方必须已持 r->lock（IF=0），两步在同一临界区内完成：
 *   slot = out_ring_free_slot(r);      // 环满 → nullptr
 *   user_mem::read_span(..., slot, n); // 直接把用户字节读进槽
 *   out_ring_commit_slot(r, n);        // 发布 desc + 推进 head
 * 中途失败不 commit ⇒ head 不动，槽视为未用，消费者看不到半条记录。
 * ════════════════════════════════════════════════════════════════════════ */
uint8_t* out_ring_free_slot(out_ring* r)
{
    if (r == nullptr) return nullptr;
    if (r->head - r->tail == OUT_RING_DEPTH) return nullptr;

    const uint32_t slot = r->head % OUT_RING_DEPTH;
    return r->data + static_cast<uint64_t>(slot) * OUT_DESC_DATA_MAX;
}

void out_ring_commit_slot(out_ring* r, uint32_t len)
{
    if (r == nullptr || len == 0) return;
    if (r->head - r->tail == OUT_RING_DEPTH) return;

    uint32_t n = len;
    if (n > OUT_DESC_DATA_MAX) n = OUT_DESC_DATA_MAX;

    const uint32_t slot = r->head % OUT_RING_DEPTH;
    out_desc& d = r->descs[slot];
    d.seq   = r->seq_next++;
    d.t_us  = ktime::get_microsecond_stamp();
    d.len   = n;
    d.fd    = r->fd;
    d.flags = 0;

    r->head = r->head + 1;
    ++r->stat_writes;
    r->stat_bytes += n;
}
