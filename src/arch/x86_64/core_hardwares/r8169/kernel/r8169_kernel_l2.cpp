/**
 * r8169_kernel_l2.cpp — L2 帧事件环的实现（M1a 第 1 笔）
 *
 * 这里只做四件事：
 *   1. 严格化：FS/LS 齐全、错误位为 0、长度落在缓冲区内；
 *   2. 去 FCS、分类（含一层 VLAN）、算 FNV-1a 32；
 *   3. 抓每类首帧到 capture 槽（描述符归还后就再也拿不到原字节）；
 *   4. 写槽 + 推进 published；唤醒由 drain 末尾统一做。
 *
 * 时间戳必须在这里取：`rx_ring::poll` 在回调返回后立刻归还描述符，
 * 下一帧随时会覆盖缓冲。搬运时补时间戳等于伪造。
 *
 * 纯解码（hash / EtherType / 帧尾测试头）在 `r8169_l2_codec.h`，
 * 与宿主单测共用同一份实现。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_l2.h"

#include "ktime.h"
#include "Scheduler/bq_system.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"

namespace r8169 {
namespace kernel {

namespace {

namespace D = r8169::defs;

/// 每类第一帧的完整字节；只写一次，写 data/len/flags 后再 release seq。
void capture_first(rx_l2_ring& l2, uint32_t cls,
                   const uint8_t* p, uint32_t len, uint64_t seq)
{
    if (cls >= kL2ClassCount) return;

    rx_l2_capture& c = l2.capture[cls];
    if (__atomic_load_n(&c.seq, __ATOMIC_ACQUIRE) != ~0ull)
        return;

    uint32_t n = (len <= kL2CaptureBytes) ? len : kL2CaptureBytes;
    for (uint32_t i = 0; i < n; ++i)
        c.data[i] = p[i];

    c.len = n;
    c.flags = (len > kL2CaptureBytes) ? kL2FlagCaptureTrunc : 0;
    __atomic_store_n(&c.seq, seq, __ATOMIC_RELEASE);
}

}  // namespace

void l2_init(rx_l2_ring& l2)
{
    l2.published   = 0;
    l2.wake_seq    = 0;
    l2.other       = 0;
    l2.strict_drop = 0;
    l2.drop_short  = 0;
    l2.drop_len    = 0;
    l2.drop_status = 0;
    l2.drop_frag   = 0;

    for (uint32_t i = 0; i < kL2Capacity; ++i)
        l2.slots[i].stamp = 0;

    for (uint32_t i = 0; i < kL2ClassCount; ++i) {
        l2.capture[i].seq   = ~0ull;
        l2.capture[i].len   = 0;
        l2.capture[i].flags = 0;
    }
}

l2_publish_result l2_publish_frame(rx_l2_ring& l2, const rx_frame_info& f)
{
    // ── 严格化 ────────────────────────────────────────────────
    if (f.data == nullptr || f.len_with_fcs < 4) {
        __atomic_add_fetch(&l2.strict_drop, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&l2.drop_short, 1ull, __ATOMIC_RELAXED);
        return l2_publish_result::dropped;
    }
    if (f.len_with_fcs > f.capacity) {
        __atomic_add_fetch(&l2.strict_drop, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&l2.drop_len, 1ull, __ATOMIC_RELAXED);
        return l2_publish_result::dropped;
    }

    const uint32_t len = f.len_with_fcs - 4;   // 去 FCS
    if (len < 14) {
        __atomic_add_fetch(&l2.strict_drop, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&l2.drop_short, 1ull, __ATOMIC_RELAXED);
        return l2_publish_result::dropped;
    }

    const uint32_t err_bits = D::RxRES | D::RxRUNT | D::RxCRC | D::RxRWT;
    if ((f.status & err_bits) != 0) {
        __atomic_add_fetch(&l2.strict_drop, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&l2.drop_status, 1ull, __ATOMIC_RELAXED);
        return l2_publish_result::dropped;
    }
    const uint32_t frag_bits = D::FirstFrag | D::LastFrag;
    if ((f.status & frag_bits) != frag_bits) {
        __atomic_add_fetch(&l2.strict_drop, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&l2.drop_frag, 1ull, __ATOMIC_RELAXED);
        return l2_publish_result::dropped;
    }

    // ── 组装事件 ──────────────────────────────────────────────
    const l2_decode d = l2_decode_frame(f.data, len);
    const l2_test_tag tag = l2_parse_test_tag(f.data, len);

    rx_l2_event ev{};
    ev.seq          = __atomic_load_n(&l2.published, __ATOMIC_RELAXED);
    ev.ktime_us     = ktime::get_microsecond_stamp();
    ev.len          = len;
    ev.status       = f.status;
    ev.hash         = l2_fnv1a32(f.data, len);
    ev.ethertype    = d.ethertype;
    ev.vlan_tci     = d.vlan_tci;
    ev.desc_index   = (uint16_t)f.desc_index;
    ev.test_run     = tag.run;
    ev.test_ordinal = tag.ordinal;
    ev.flags        = d.tagged ? kL2FlagVlan : 0;

    const uint32_t head_n = (len < kL2HeadBytes) ? len : kL2HeadBytes;
    for (uint32_t i = 0; i < kL2HeadBytes; ++i)
        ev.head[i] = (i < head_n) ? f.data[i] : 0;

    // 首帧 capture：必须在归还描述符之前拷走；data 之后 release seq。
    if (d.cls != rx_l2_class::other)
        capture_first(l2, (uint32_t)d.cls, f.data, len, ev.seq);
    else
        __atomic_add_fetch(&l2.other, 1ull, __ATOMIC_RELAXED);

    // ── 发布 ──────────────────────────────────────────────────
    // stamp=0（busy）→ 写事件 → stamp=seq+1（ready）→ published=seq+1。
    // 写入顺序由 x86 的 store-store 顺序保证；消费者用 stamp 复读防撕裂。
    rx_l2_slot& slot = l2.slots[ev.seq % kL2Capacity];
    __atomic_store_n(&slot.stamp, 0ull, __ATOMIC_RELEASE);
    slot.ev = ev;
    __atomic_store_n(&slot.stamp, ev.seq + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&l2.published, ev.seq + 1, __ATOMIC_RELEASE);

    return (d.cls == rx_l2_class::other) ? l2_publish_result::other
                                        : l2_publish_result::target;
}

void l2_wake_all(rx_l2_ring& l2)
{
    // 多写者安全的唤醒序号：worker 每批 +1，stop 路径也 +1。
    __atomic_add_fetch(&l2.wake_seq, 1ull, __ATOMIC_RELEASE);

    blocked_tasks_clamps_t clamps = {};
    {
        spinlock_interrupt_about_guard g(l2.waitq.lock);
        bq_pop_all(&l2.waitq, &clamps);
    }
    bq_flush_pending(&clamps);
}

l2_read_result l2_read_batch(rx_l2_ring& l2, uint64_t& cursor,
                             rx_l2_event* out, uint32_t max)
{
    l2_read_result r{};
    if (out == nullptr || max == 0)
        return r;

    const uint64_t pub = __atomic_load_n(&l2.published, __ATOMIC_ACQUIRE);
    if (cursor >= pub)
        return r;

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

}  // namespace kernel
}  // namespace r8169
