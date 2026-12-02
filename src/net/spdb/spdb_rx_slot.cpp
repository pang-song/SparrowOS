/**
 * spdb_rx_slot.cpp — 单槽期待门实现（见 spdb_rx_slot.h）
 *
 * ISR 侧顺序（与草案 §5.3 逐条一致）：
 *   parse 失败                         → bad_frame++
 *   subtype == cmd && cmd_in_flight     → busy_cmd++
 *   expect != subtype                  → wrong_subtype++
 *   filled                             → cmd ? busy_cmd++ : duplicate++
 *   否则                               → 拷贝、filled=1、取走 consumer
 *
 * 唤醒纪律：锁内只取 task*，出锁后 bq_flush_pending；不在 ISR 里分配 / 打印。
 */
#include "net/spdb/spdb_rx_slot.h"

#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/task.h"
#include "util/lock.h"

namespace {

constexpr uint16_t kExpectNone = 0xFFFFu;

struct spdb_rx_slot_t {
    uint8_t  frame[kSpdbMaxL2];
    uint16_t len;
    uint16_t expect;      ///< 0xFFFF = 不收
    uint64_t filled;      ///< block_if_equal_slot 的谓词（0/1）
    bool     cmd_in_flight;
    task*    consumer;
    spdb_rx_slot_stats_t stats;
    spinlock_cpp_t lock;
};

// `{}` 让整块槽（含 constexpr 构造的 spinlock）走常量初始化，
// 不生成 .init_array 里的全局 C++ 构造函数（宪法 §3.4）。
spdb_rx_slot_t g_slot{};
bool           g_ready = false;
net::device*   g_dev = nullptr;

uint32_t deliver(void* ctx, const net::rx_frame_view_t* f);
void     quiesce(void* ctx);

const net::rx_sink_ops g_spdb_ops = {deliver, quiesce};

void wake(task* t)
{
    if (t == nullptr)
        return;
    blocked_tasks_clamps_t clamp;
    clamp.arr[0] = t;
    clamp.batch_count = 1;
    bq_flush_pending(&clamp);
}

uint32_t deliver(void* ctx, const net::rx_frame_view_t* f)
{
    auto* s = static_cast<spdb_rx_slot_t*>(ctx);
    if (s == nullptr || f == nullptr || f->data == nullptr)
        return 0;

    spdb_frame_view_t v{};
    const bool parsed = spdb_parse(f->data, f->len, &v);

    task* wake_task = nullptr;
    {
        spinlock_interrupt_about_guard g(s->lock);

        if (!parsed || f->len > kSpdbMaxL2) {
            ++s->stats.bad_frame;
        } else if (v.subtype == 1u && s->cmd_in_flight) {
            // 执行期间新到的 cmd：不排队、不覆盖，只计数等 run_end 后补发 busy。
            ++s->stats.busy_cmd;
        } else if (s->expect != v.subtype) {
            ++s->stats.wrong_subtype;
        } else if (s->filled != 0) {
            if (v.subtype == 1u)
                ++s->stats.busy_cmd;
            else
                ++s->stats.duplicate;
        } else {
            __builtin_memcpy(s->frame, f->data, f->len);
            s->len = f->len;
            s->filled = 1;
            ++s->stats.stored;
            wake_task = s->consumer;
            s->consumer = nullptr;
            if (wake_task != nullptr)
                ++s->stats.wake_calls;
        }
    }

    if (wake_task != nullptr) {
        wake(wake_task);
        return net::kRxSinkWoke;
    }
    return 0;
}

void quiesce(void* ctx)
{
    auto* s = static_cast<spdb_rx_slot_t*>(ctx);
    if (s == nullptr)
        return;
    task* t = nullptr;
    {
        spinlock_interrupt_about_guard g(s->lock);
        t = s->consumer;
        s->consumer = nullptr;
    }
    wake(t);
}

}  // namespace

loc_code_t spdb_rx_slot_start(net::device* dev)
{
    if (g_ready)
        return 0;
    if (dev == nullptr)
        return SRC_LOC();

    // 槽是静态对象（含 constexpr 构造的 spinlock）：只复位数据字段，
    // 不用 memset 代替构造（宪法 §3.4.1）。
    g_slot.len = 0;
    g_slot.expect = kExpectNone;
    g_slot.filled = 0;
    g_slot.cmd_in_flight = false;
    g_slot.consumer = nullptr;
    g_slot.stats = spdb_rx_slot_stats_t{};

    const loc_code_t rc =
        dev->rx_sink_register(net::rx_class_t::spdb, &g_spdb_ops, &g_slot);
    if (rc != 0)
        return rc;

    g_dev = dev;
    g_ready = true;
    return 0;
}

loc_code_t spdb_rx_slot_stop()
{
    if (!g_ready)
        return 0;

    // 注销与 ISR 的 deliver 在同一把 sink 锁内串行；本函数返回后没有在飞
    // deliver 还拿着 &g_slot，可以安全清槽。
    const loc_code_t rc =
        g_dev != nullptr ? g_dev->rx_sink_unregister(net::rx_class_t::spdb)
                         : loc_code_t{};
    if (rc != 0)
        return rc;

    {
        spinlock_interrupt_about_guard g(g_slot.lock);
        g_slot.len = 0;
        g_slot.filled = 0;
        g_slot.expect = kExpectNone;
        g_slot.cmd_in_flight = false;
        g_slot.consumer = nullptr;
    }
    g_ready = false;
    g_dev = nullptr;
    return 0;
}

bool spdb_rx_slot_ready()
{
    return g_ready;
}

void spdb_rx_slot_expect(uint16_t subtype)
{
    spinlock_interrupt_about_guard g(g_slot.lock);
    g_slot.expect = subtype;
}

bool spdb_rx_slot_wait()
{
    if (!g_ready)
        return false;

    uint64_t token = 0;
    {
        spinlock_interrupt_about_guard g(g_slot.lock);
        if (g_slot.filled != 0)
            return true;
        token = g_slot.filled;
        ++g_slot.stats.wait_calls;
    }

    (void)block_if_equal_slot(&g_slot.lock, &g_slot.consumer, &g_slot.filled,
                              token, task::event_type_t::wait_other);

    spinlock_interrupt_about_guard g(g_slot.lock);
    ++g_slot.stats.wait_wakes;
    return g_slot.filled != 0;
}

bool spdb_rx_slot_take(spdb_frame_view_t* out)
{
    if (out == nullptr)
        return false;

    spinlock_interrupt_about_guard g(g_slot.lock);
    if (g_slot.filled == 0)
        return false;

    const bool ok = spdb_parse(g_slot.frame, g_slot.len, out);
    g_slot.filled = 0;
    g_slot.expect = kExpectNone;
    if (ok && out->subtype == 1u)
        g_slot.cmd_in_flight = true;
    ++g_slot.stats.taken;
    return ok;
}

uint32_t spdb_rx_slot_take_busy()
{
    spinlock_interrupt_about_guard g(g_slot.lock);
    const uint32_t v = static_cast<uint32_t>(g_slot.stats.busy_cmd);
    g_slot.stats.busy_cmd = 0;
    return v;
}

void spdb_rx_slot_finish_cmd()
{
    spinlock_interrupt_about_guard g(g_slot.lock);
    g_slot.cmd_in_flight = false;
    g_slot.expect = 1u;
}

spdb_rx_slot_stats_t spdb_rx_slot_stats()
{
    spinlock_interrupt_about_guard g(g_slot.lock);
    return g_slot.stats;
}
