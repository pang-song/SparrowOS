/**
 * spdb_rx.cpp — SpDB RX 前端实现（见 spdb_rx.h）
 *
 * 这里只做「驱动 sink → 槽环 → 单消费者」这一段。D2 已经踩出来的
 * 丢唤醒修复原样保留：
 *   1. 一次 ISR drain 只取走一个 consumer（第二次入槽时 consumer 已是
 *      nullptr，不能覆盖已取到的 task*）；
 *   2. drain 末尾若「有帧 + 仍有 consumer 登记」则补一次安全唤醒。
 */
#include "net/spdb/spdb_rx.h"

#include "net/net_device.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/memory_base.h"
#include "util/lock.h"

namespace {

struct spdb_rx_ring_t {
    uint16_t*      len;
    uint8_t*       buf;
    phyaddr_t      len_pa;
    phyaddr_t      buf_pa;
    uint32_t       depth;
    uint32_t       stride;
    uint64_t       head;
    uint64_t       tail;
    uint64_t       enqueued;
    uint64_t       consumed;
    uint64_t       dropped;
    uint64_t       oversize;
    uint64_t       wait_calls;
    uint64_t       wait_wakes;
    uint64_t       wake_calls;
    uint64_t       wake_safety;
    task*          consumer;
    spinlock_cpp_t lock;
};

spdb_rx_ring_t g_ring;
bool           g_ready = false;
net::device*   g_dev = nullptr;   ///< 注册方；stop 时用它注销

bool alloc_region(uint64_t bytes, phyaddr_t* pa_out, uint8_t** va_out)
{
    if (pa_out == nullptr || va_out == nullptr || bytes == 0)
        return false;
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        bytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd))
        return false;
    *pa_out = pa;
    *va_out = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    return true;
}

uint32_t deliver(void* ctx, const net::rx_frame_view_t* f)
{
    auto* r = static_cast<spdb_rx_ring_t*>(ctx);
    if (r == nullptr || f == nullptr)
        return 0;

    task* wake = nullptr;
    {
        spinlock_interrupt_about_guard g(r->lock);
        if (f->len > r->stride) {
            ++r->oversize;
        } else if (r->head - r->tail >= r->depth) {
            ++r->dropped;
        } else {
            const uint32_t slot = static_cast<uint32_t>(r->head % r->depth);
            r->len[slot] = f->len;
            __builtin_memcpy(r->buf + static_cast<uint64_t>(slot) * r->stride,
                             f->data, f->len);
            ++r->head;
            ++r->enqueued;
            if (wake == nullptr) {
                wake = r->consumer;
                r->consumer = nullptr;
            }
        }
    }
    if (wake != nullptr) {
        ++g_ring.wake_calls;
        blocked_tasks_clamps_t clamp;
        clamp.arr[0] = wake;
        clamp.batch_count = 1;
        bq_flush_pending(&clamp);
        return net::kRxSinkWoke;
    }
    return 0;
}

void quiesce(void* ctx)
{
    auto* r = static_cast<spdb_rx_ring_t*>(ctx);
    if (r == nullptr)
        return;
    task* wake = nullptr;
    {
        spinlock_interrupt_about_guard g(r->lock);
        wake = r->consumer;
        r->consumer = nullptr;
    }
    if (wake != nullptr) {
        blocked_tasks_clamps_t clamp;
        clamp.arr[0] = wake;
        clamp.batch_count = 1;
        bq_flush_pending(&clamp);
    }
}

const net::rx_sink_ops g_spdb_ops{deliver, quiesce};

}  // namespace

loc_code_t spdb_rx_start(net::device* dev, uint32_t depth, uint32_t stride)
{
    if (g_ready || dev == nullptr)
        return SRC_LOC();
    if (depth == 0 || depth > kSpdbRxDepthMax)
        return SRC_LOC();
    if (stride < 64 || stride > kSpdbRxStrideMax)
        return SRC_LOC();

    const uint64_t len_bytes  = uint64_t(depth) * sizeof(uint16_t);
    const uint64_t buf_bytes  = uint64_t(depth) * uint64_t(stride);
    if (buf_bytes / stride != depth)
        return SRC_LOC();

    phyaddr_t len_pa = 0, buf_pa = 0;
    uint8_t* len_va = nullptr;
    uint8_t* buf_va = nullptr;
    if (!alloc_region(len_bytes, &len_pa, &len_va)) {
        return SRC_LOC();
    }
    if (!alloc_region(buf_bytes, &buf_pa, &buf_va)) {
        (void)FreePagesAllocator::free(len_pa, len_bytes);
        return SRC_LOC();
    }

    __builtin_memset(static_cast<void*>(len_va), 0, len_bytes);
    __builtin_memset(static_cast<void*>(buf_va), 0, buf_bytes);

    g_ring.len       = reinterpret_cast<uint16_t*>(len_va);
    g_ring.buf       = buf_va;
    g_ring.len_pa    = len_pa;
    g_ring.buf_pa    = buf_pa;
    g_ring.depth     = depth;
    g_ring.stride    = stride;
    g_ring.head      = 0;
    g_ring.tail      = 0;
    g_ring.enqueued  = 0;
    g_ring.consumed  = 0;
    g_ring.dropped   = 0;
    g_ring.oversize  = 0;
    g_ring.wait_calls = 0;
    g_ring.wait_wakes = 0;
    g_ring.wake_calls = 0;
    g_ring.wake_safety = 0;
    g_ring.consumer  = nullptr;

    const loc_code_t rc = dev->rx_sink_register(
        net::rx_class_t::spdb, &g_spdb_ops, &g_ring);
    if (rc != 0) {
        g_ring.len = nullptr;
        g_ring.buf = nullptr;
        (void)FreePagesAllocator::free(buf_pa, buf_bytes);
        (void)FreePagesAllocator::free(len_pa, len_bytes);
        return rc;
    }

    g_dev = dev;
    g_ready = true;
    return 0;
}

loc_code_t spdb_rx_stop()
{
    if (!g_ready)
        return 0;

    // 注销与 ISR 的 deliver 在同一把 sink 锁内串行：本函数返回后
    // 不会有在飞 deliver 还拿着 &g_ring，因此下面可以直接释放槽环。
    // RX 是否仍在跑不影响安全性（online 常开时 rx 不会停）。
    const loc_code_t rc =
        g_dev != nullptr ? g_dev->rx_sink_unregister(net::rx_class_t::spdb)
                         : loc_code_t{};
    if (rc != 0)
        return rc;

    const uint64_t len_bytes = uint64_t(g_ring.depth) * sizeof(uint16_t);
    const uint64_t buf_bytes = uint64_t(g_ring.depth) * uint64_t(g_ring.stride);
    const phyaddr_t len_pa = g_ring.len_pa;
    const phyaddr_t buf_pa = g_ring.buf_pa;

    g_ring.len = nullptr;
    g_ring.buf = nullptr;
    g_ring.len_pa = 0;
    g_ring.buf_pa = 0;
    g_ring.consumer = nullptr;
    g_ready = false;
    g_dev = nullptr;

    if (len_pa != 0 && len_bytes != 0)
        (void)FreePagesAllocator::free(len_pa, len_bytes);
    if (buf_pa != 0 && buf_bytes != 0)
        (void)FreePagesAllocator::free(buf_pa, buf_bytes);
    return rc;
}

bool spdb_rx_ready()
{
    return g_ready;
}

bool spdb_rx_take(uint8_t* dst, uint32_t cap, uint16_t* len_out)
{
    if (!g_ready || dst == nullptr || len_out == nullptr)
        return false;

    spinlock_interrupt_about_guard g(g_ring.lock);
    if (g_ring.tail == g_ring.head)
        return false;

    const uint32_t slot = static_cast<uint32_t>(g_ring.tail % g_ring.depth);
    const uint16_t len = g_ring.len[slot];
    *len_out = len;

    uint32_t copy = len;
    if (copy > cap)
        copy = cap;
    __builtin_memcpy(dst, g_ring.buf + static_cast<uint64_t>(slot) * g_ring.stride,
                     copy);

    ++g_ring.tail;
    ++g_ring.consumed;
    return true;
}

void spdb_rx_wait()
{
    if (!g_ready)
        return;

    uint64_t empty_token = 0;
    {
        spinlock_interrupt_about_guard g(g_ring.lock);
        if (g_ring.head != g_ring.tail)
            return;
        empty_token = g_ring.tail;
    }

    ++g_ring.wait_calls;
    (void)block_if_equal_slot(&g_ring.lock, &g_ring.consumer,
                              &g_ring.head, empty_token,
                              task::event_type_t::wait_other);
    ++g_ring.wait_wakes;
}

spdb_rx_stats_t spdb_rx_stats()
{
    spdb_rx_stats_t s{};
    s.depth = g_ring.depth;
    s.stride = g_ring.stride;
    s.head = g_ring.head;
    s.tail = g_ring.tail;
    s.enqueued = g_ring.enqueued;
    s.consumed = g_ring.consumed;
    s.dropped = g_ring.dropped;
    s.oversize = g_ring.oversize;
    s.wait_calls = g_ring.wait_calls;
    s.wait_wakes = g_ring.wait_wakes;
    s.wake_calls = g_ring.wake_calls;
    s.wake_safety = g_ring.wake_safety;
    return s;
}
