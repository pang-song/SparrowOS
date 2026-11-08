/**
 * r8169_kernel_rx_sub.cpp — 四个固定 RX 订阅者（M1a）
 *
 * 线程主体（每个订阅者一份）：
 *
 *     cursor = published;                     // 跳过启动前的积压
 *     ready = 1;
 *     for (;;) {
 *         seen = wake_seq;                    // 先记谓词，再读数据
 *         while (published > cursor) {        // 把当前可见的事件读空
 *             n = l2_read_batch(...);
 *             for (ev in batch)
 *                 if (ev.ethertype == filter)
 *                     format_line → rx_text_push
 *         }
 *         if (stop) break;
 *         block_if_equal(&l2.waitq, &wake_seq, seen, wait_other);
 *         if (stop) break;
 *     }
 *
 * “先记 seen 再读数据”不能反过来：反过来会出现“数据已到、seen 已包含那次
 * 唤醒、随后睡死”的丢唤醒窗口。现在的顺序保证：数据到达若发生在 seen 之后，
 * 唤醒序号一定也变了，`block_if_equal` 的谓词检查会直接返回、不会睡。
 *
 * 线程里不分配、不加锁、不碰 FS、不打印；只做拷贝/过滤/格式化/写文本环。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_sub.h"

#include <arch/x86_64/cpuid_intel.h>        /* fast_get_processor_id */
#include "ktime.h"
#include "log/vprintkv2.h"
#include "Scheduler/bq_system.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/task.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_l2.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rxlog.h"

namespace r8169 {
namespace kernel {

namespace {

constexpr uint32_t kFaultNoBoard      = 1u << 0;
constexpr uint32_t kFaultSpawn        = 1u << 1;
constexpr uint32_t kFaultReadyTimeout = 1u << 2;
constexpr uint32_t kFaultReapTimeout  = 1u << 3;

constexpr uint64_t kReadyBudgetUs = 1000ull * 1000ull;
constexpr uint64_t kReapBudgetUs  = 1000ull * 1000ull;
constexpr uint64_t kPollSliceUs   = 1000ull;

uint32_t g_sub_faults = 0;

/// vprintkv2 的 varargs 包装（调用点保持 printf 风格）。
uint64_t vformat(char* dst, uint32_t cap, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const uint64_t r = klog::vprintkv2(fmt, ap, dst, cap);
    va_end(ap);
    return r;
}

/// 一行 16 B 帧头的 hex；`out` 至少 33 B。
void hex16(const uint8_t* p, char* out)
{
    static const char kHex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < 16; ++i) {
        out[i * 2]     = kHex[(p[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[p[i] & 0x0F];
    }
    out[32] = '\0';
}

/// VLAN 显示：无标签 = "none"；有标签 = 4 位 TCI hex。
void vlan_text(uint16_t tci, bool tagged, char* out)
{
    if (!tagged) {
        out[0] = 'n'; out[1] = 'o'; out[2] = 'n'; out[3] = 'e'; out[4] = '\0';
        return;
    }
    static const char kHex[] = "0123456789abcdef";
    out[0] = kHex[(tci >> 12) & 0x0F];
    out[1] = kHex[(tci >> 8) & 0x0F];
    out[2] = kHex[(tci >> 4) & 0x0F];
    out[3] = kHex[tci & 0x0F];
    out[4] = '\0';
}

/**
 * 单行格式（与对端字段名对齐）：
 *   rx n=<本类序号> seq=<L2 全局> len=<不含 FCS> i=<帧尾测试头序号或 ->
 *      head=<16B hex> hash=<8 hex> ktime_us=<ev 采样> wake_us=<订阅者醒来>
 *      desc=<RX 槽> st=<opts1> vlan=<none|tci>
 */
uint32_t format_line(char* dst, uint32_t cap, uint64_t n,
                     const rx_l2_event& ev, uint64_t wake_us,
                     bool* truncated)
{
    *truncated = false;
    if (cap == 0) return 0;

    char head[33];
    hex16(ev.head, head);

    char vlan[8];
    vlan_text(ev.vlan_tci, (ev.flags & kL2FlagVlan) != 0, vlan);

    uint64_t packed;
    if (ev.test_ordinal != kL2NoTestTag) {
        packed = vformat(
            dst, cap,
            "rx n=%lu seq=%lu len=%u i=%u head=%s hash=%08x "
            "ktime_us=%lu wake_us=%lu desc=%u st=%08x vlan=%s",
            (unsigned long)n, (unsigned long)ev.seq, (unsigned)ev.len,
            (unsigned)ev.test_ordinal, head, (unsigned)ev.hash,
            (unsigned long)ev.ktime_us, (unsigned long)wake_us,
            (unsigned)ev.desc_index, (unsigned)ev.status, vlan);
    } else {
        packed = vformat(
            dst, cap,
            "rx n=%lu seq=%lu len=%u i=- head=%s hash=%08x "
            "ktime_us=%lu wake_us=%lu desc=%u st=%08x vlan=%s",
            (unsigned long)n, (unsigned long)ev.seq, (unsigned)ev.len,
            head, (unsigned)ev.hash,
            (unsigned long)ev.ktime_us, (unsigned long)wake_us,
            (unsigned)ev.desc_index, (unsigned)ev.status, vlan);
    }

    *truncated = ((packed >> 63) & 1ull) != 0;
    uint32_t len = (uint32_t)(packed & 0xFFFFFFFFull);
    if (len >= cap) len = cap - 1;
    dst[len] = '\0';
    return len;
}

struct read_result {
    uint32_t n = 0;
    uint64_t lost = 0;
    uint64_t torn = 0;
};

/// 从 cursor 起读最多 max 条；套圈跳过并计 lost，stamp 复读不一致计 torn。
read_result l2_read_batch(rx_l2_ring& l2, uint64_t& cursor,
                          rx_l2_event* out, uint32_t max)
{
    read_result r{};

    const uint64_t pub = __atomic_load_n(&l2.published, __ATOMIC_ACQUIRE);
    if (cursor >= pub) return r;

    if (pub - cursor > kL2Capacity) {
        r.lost += pub - kL2Capacity - cursor;
        cursor = pub - kL2Capacity;
    }

    while (cursor < pub && r.n < max) {
        const rx_l2_slot& slot = l2.slots[cursor % kL2Capacity];
        const uint64_t s1 = __atomic_load_n(&slot.stamp, __ATOMIC_ACQUIRE);
        if (s1 != cursor + 1) {
            ++r.torn;          // 还没写好 / 已被套圈覆盖
            ++cursor;
            continue;
        }

        rx_l2_event ev = slot.ev;
        const uint64_t s2 = __atomic_load_n(&slot.stamp, __ATOMIC_ACQUIRE);
        if (s2 != s1 || ev.seq != cursor) {
            ++r.torn;
            ++cursor;
            continue;
        }

        out[r.n++] = ev;
        ++cursor;
    }
    return r;
}

KURD_t rx_sub_entry(void* arg)
{
    const uint32_t idx = (uint32_t)(uintptr_t)arg;
    r8169_board* b = board();
    if (b == nullptr || idx >= kRxSubCount) {
        g_sub_faults |= kFaultNoBoard;
        return KURD_t{};
    }

    rx_l2_ring&    l2   = b->l2;
    rx_sub_state&  st   = b->subs[idx];
    rx_text_ring&  ring = b->rx_text[idx];
    const uint16_t filter = kRxSubEtherTypes[idx];

    // 跳过启动前的积压：订阅者只看它 ready 之后发布的事件。
    // `start_seq`/`cursor` 都记进观测槽——启动前 kick 过的帧会在这里留下
    // “start_seq = published、matched = 0”的指纹，正是本次实机踩到的形态。
    uint64_t cursor = __atomic_load_n(&l2.published, __ATOMIC_ACQUIRE);
    __atomic_store_n(&st.start_seq, cursor, __ATOMIC_RELAXED);
    __atomic_store_n(&st.cursor, cursor, __ATOMIC_RELAXED);
    __atomic_store_n(&st.ready, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&st.alive, 1u, __ATOMIC_RELEASE);

    uint64_t n = 0;
    for (;;) {
        // 先记谓词，再读数据——顺序反了会丢唤醒（见文件头）。
        const uint64_t seen = __atomic_load_n(&l2.wake_seq, __ATOMIC_ACQUIRE);

        if (__atomic_load_n(&b->sub_stop, __ATOMIC_ACQUIRE) != 0)
            break;

        rx_l2_event batch[8];
        for (;;) {
            const read_result rr = l2_read_batch(l2, cursor, batch, 8);
            if (rr.lost != 0)
                __atomic_add_fetch(&st.lost, rr.lost, __ATOMIC_RELAXED);
            if (rr.torn != 0)
                __atomic_add_fetch(&st.torn, rr.torn, __ATOMIC_RELAXED);
            // 每批都报进度：stats 里 cursor vs published 一眼看出订阅者是否跟上。
            __atomic_store_n(&st.cursor, cursor, __ATOMIC_RELAXED);
            if (rr.n == 0)
                break;

            const uint64_t wake_us = ktime::get_microsecond_stamp();
            __atomic_store_n(&st.last_wake_us, wake_us, __ATOMIC_RELAXED);

            for (uint32_t k = 0; k < rr.n; ++k) {
                const rx_l2_event& ev = batch[k];
                if (ev.ethertype != filter)
                    continue;

                ++n;
                __atomic_store_n(&st.matched, n, __ATOMIC_RELAXED);
                __atomic_store_n(&st.last_seq, ev.seq, __ATOMIC_RELAXED);
                __atomic_store_n(&st.last_n, n, __ATOMIC_RELAXED);

                char line[kRxLineBytes];
                bool truncated = false;
                const uint32_t len =
                    format_line(line, (uint32_t)sizeof(line), n, ev, wake_us,
                                &truncated);
                if (truncated)
                    __atomic_add_fetch(&st.truncated, 1ull, __ATOMIC_RELAXED);
                if (len == 0) {
                    __atomic_add_fetch(&st.bad, 1ull, __ATOMIC_RELAXED);
                    continue;
                }
                if (rx_text_push(ring, line, len))
                    __atomic_add_fetch(&st.logged, 1ull, __ATOMIC_RELAXED);
            }

            if (__atomic_load_n(&b->sub_stop, __ATOMIC_ACQUIRE) != 0)
                goto out;
        }

        const uint64_t t0 = ktime::get_microsecond_stamp();
        block_if_equal(&l2.waitq, (uint64_t*)&l2.wake_seq, seen,
                       task::event_type_t::wait_other);
        const uint64_t t1 = ktime::get_microsecond_stamp();

        const uint64_t d = t1 - t0;
        if (d > __atomic_load_n(&st.max_block_us, __ATOMIC_RELAXED))
            __atomic_store_n(&st.max_block_us, d, __ATOMIC_RELAXED);
        __atomic_store_n(&st.last_wake_us, t1, __ATOMIC_RELAXED);

        if (__atomic_load_n(&b->sub_stop, __ATOMIC_ACQUIRE) != 0)
            break;
    }

out:
    __atomic_store_n(&st.alive, 0u, __ATOMIC_RELEASE);
    return KURD_t{};
}

/// 单个 tid 收尸；true = 已死（或本来就找不到）。
bool reap_one(uint64_t tid)
{
    const uint64_t deadline = ktime::get_microsecond_stamp() + kReapBudgetUs;
    for (;;) {
        zombie_observe_results_t zr = ZOMBIE_ALIVE;
        (void)zombie_observe(tid, &zr);
        if (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND)
            return true;
        if (ktime::get_microsecond_stamp() > deadline)
            return false;
        kthread_sleep(kPollSliceUs);
    }
}

/// 叫停并收尸当前已 spawn 的所有订阅者；失败保留 tid。
bool reap_all(platform& plat, bool verbose)
{
    r8169_board* b = board();
    if (b == nullptr) return false;

    bool ok = true;
    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        rx_sub_state& st = b->subs[i];
        const uint64_t tid = __atomic_load_n(&st.tid, __ATOMIC_ACQUIRE);
        if (tid == 0) continue;

        if (!reap_one(tid)) {
            ok = false;
            g_sub_faults |= kFaultReapTimeout;
            plat.log(log_level::error,
                     "sub[%u] %s: tid=%lu did not exit within %lu us — 保留现场",
                     i, rx_sub_name(i), (unsigned long)tid,
                     (unsigned long)kReapBudgetUs);
            continue;
        }

        (void)release_kthread(tid);
        __atomic_store_n(&st.tid, 0ull, __ATOMIC_RELEASE);
        if (verbose) {
            plat.log(log_level::info,
                     "sub[%u] %s: reaped tid=%lu matched=%lu logged=%lu "
                     "lost=%lu torn=%lu drop=%lu start=%lu cursor=%lu",
                     i, rx_sub_name(i), (unsigned long)tid,
                     (unsigned long)st.matched, (unsigned long)st.logged,
                     (unsigned long)st.lost, (unsigned long)st.torn,
                     (unsigned long)b->rx_text[i].dropped,
                     (unsigned long)st.start_seq, (unsigned long)st.cursor);
        }
    }
    if (ok)
        __atomic_store_n(&b->sub_started, 0u, __ATOMIC_RELEASE);
    return ok;
}

}  // namespace

const char* rx_sub_name(uint32_t idx)
{
    return l2_class_name(idx);
}

bool rx_sub_active()
{
    r8169_board* b = board();
    if (b == nullptr) return false;
    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        if (__atomic_load_n(&b->subs[i].tid, __ATOMIC_ACQUIRE) != 0)
            return true;
    }
    return false;
}

uint32_t rx_sub_active_count()
{
    r8169_board* b = board();
    if (b == nullptr) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        if (__atomic_load_n(&b->subs[i].tid, __ATOMIC_ACQUIRE) != 0)
            ++n;
    }
    return n;
}

uint32_t rx_sub_faults() { return g_sub_faults; }

loc_code_t rx_sub_start(platform& plat)
{
    r8169_board* b = board();
    if (b == nullptr) {
        plat.log(log_level::error,
                 "sub: no board — run `r8169 board on` first");
        g_sub_faults |= kFaultNoBoard;
        return SRC_LOC();
    }
    if (rx_sub_active()) {
        plat.log(log_level::error, "sub: already running (%u active)",
                 (unsigned)rx_sub_active_count());
        return SRC_LOC();
    }
    if (!rx_worker_active()) {
        plat.log(log_level::error,
                 "sub: rx_worker is not running — run `r8169 worker start` first");
        return SRC_LOC();
    }
    if (online_rx() == nullptr) {
        plat.log(log_level::error, "sub: device is not online");
        return SRC_LOC();
    }

    // 每轮 start 都从干净状态出发：环与计数归零，stop 标志清掉。
    g_sub_faults = 0;
    __atomic_store_n(&b->sub_stop, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&b->sub_started, 0u, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        rx_sub_state& st = b->subs[i];
        st.tid = 0;
        st.start_seq = 0;
        st.cursor = 0;
        st.ready = 0;
        st.alive = 0;
        st.matched = 0;
        st.logged = 0;
        st.lost = 0;
        st.torn = 0;
        st.bad = 0;
        st.truncated = 0;
        st.last_seq = 0;
        st.last_n = 0;
        st.max_block_us = 0;
        st.last_wake_us = 0;

        b->rx_text[i].head = 0;
        b->rx_text[i].tail = 0;
        b->rx_text[i].dropped = 0;
    }

    for (uint32_t i = 0; i < kRxSubCount; ++i) {
        KURD_t kurd{};
        kthread_creating_package pkg{};
        pkg.func_raw = (uint64_t)(uintptr_t)&rx_sub_entry;
        pkg.args[0] = (uint64_t)i;
        pkg.launch_pid = fast_get_processor_id();

        const uint64_t tid = creat_kthread(&pkg, &kurd);
        if (tid == INVALID_TID || error_kurd(kurd)) {
            g_sub_faults |= kFaultSpawn;
            plat.log(log_level::error,
                     "sub[%u] %s: creat_kthread failed", i, rx_sub_name(i));

            // 回滚已 spawn 的；不把半套线程留给调用方。
            __atomic_store_n(&b->sub_stop, 1ull, __ATOMIC_RELEASE);
            l2_wake_all(b->l2);
            (void)reap_all(plat, false);
            return SRC_LOC();
        }

        __atomic_store_n(&b->subs[i].tid, tid, __ATOMIC_RELEASE);
        __atomic_fetch_or(&b->sub_started, 1u << i, __ATOMIC_RELEASE);
        plat.log(log_level::info,
                 "sub[%u] %s: spawned tid=%lu launch_cpu=%lu (filter=0x%04x)",
                 i, rx_sub_name(i), (unsigned long)tid,
                 (unsigned long)pkg.launch_pid, (unsigned)kRxSubEtherTypes[i]);
    }

    // 等四个都把 cursor 对齐；超时则整体回滚。
    const uint64_t deadline = ktime::get_microsecond_stamp() + kReadyBudgetUs;
    for (;;) {
        bool all_ready = true;
        for (uint32_t i = 0; i < kRxSubCount; ++i) {
            if (__atomic_load_n(&b->subs[i].ready, __ATOMIC_ACQUIRE) == 0)
                all_ready = false;
        }
        if (all_ready)
            break;
        if (ktime::get_microsecond_stamp() > deadline) {
            g_sub_faults |= kFaultReadyTimeout;
            plat.log(log_level::error,
                     "sub: not all ready within %lu us — rolling back",
                     (unsigned long)kReadyBudgetUs);
            __atomic_store_n(&b->sub_stop, 1ull, __ATOMIC_RELEASE);
            l2_wake_all(b->l2);
            (void)reap_all(plat, false);
            return SRC_LOC();
        }
        kthread_sleep(kPollSliceUs);
    }

    // 启动前已经发布的事件会被 cursor 跳过（订阅者不追溯历史）。把这件事
    // 明说出来：实机最容易踩的坑就是「先 kick、后 start」，此时四个订阅者
    // 全部 matched=0 而 published 早已非 0，光看 counters 很难判断。
    const uint64_t start_seq =
        __atomic_load_n(&b->subs[0].start_seq, __ATOMIC_RELAXED);
    if (start_seq != 0) {
        plat.log(log_level::warn,
                 "sub: 4/4 ready — 跳过启动前已发布的 %lu 条事件；"
                 "要观测新帧请现在再发一包并 `r8169 worker kick`",
                 (unsigned long)start_seq);
    } else {
        plat.log(log_level::info,
                 "sub: 4/4 ready (ipv4/ipv6/arp/spdb) — 等 worker kick 或多播流量");
    }

    // 落盘是观测面，不是测试前提：卷不可用时 log=disabled，测试照跑。
    (void)rxlog_begin(plat);
    return 0;
}

loc_code_t rx_sub_stop(platform& plat)
{
    r8169_board* b = board();
    if (b == nullptr) {
        if (rx_sub_active()) {
            plat.log(log_level::error,
                     "sub: board gone but subscribers still tracked — 需要人工确认");
            return SRC_LOC();
        }
        return 0;
    }
    if (!rx_sub_active()) {
        plat.log(log_level::info, "sub: no subscribers (idempotent)");
        return 0;
    }

    __atomic_store_n(&b->sub_stop, 1ull, __ATOMIC_RELEASE);
    l2_wake_all(b->l2);   // bump wake_seq + pop/flush；stop 不伪造数据事件

    const bool ok = reap_all(plat, true);

    // 收尸成功才写 footer；失败保留“无 footer = 不完整”的证据。
    rxlog_finish(plat, ok);
    return ok ? 0 : SRC_LOC();
}

}  // namespace kernel
}  // namespace r8169
