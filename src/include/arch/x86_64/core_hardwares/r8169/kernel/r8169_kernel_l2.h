#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_l2.h — L2 帧事件环（worker → 订阅者的唯一缝）
 *
 * 契约（Docs/r8169/interrupt_test_draft.md §10.3 / §13.5a）
 * ------------------------------------------------------
 *   · **单生产者**：只有 `rx_worker` 写；它同时是 RX 描述符的唯一消费者。
 *   · **多消费者**：每个订阅者持独立 cursor，只读、不互斥；慢订阅者自己丢。
 *   · **不做协议过滤**：四类 EtherType 的过滤在订阅者里做；L2 只发布
 *     “严格化后的完整帧事件”。这样 L2 不需要认识 IPv4/IPv6/ARP/SpDB。
 *
 * 为什么不用锁
 * ------------
 *   单生产者在 poll 回调里逐条写槽；消费者按 seq 读。槽上有一枚 stamp：
 *       stamp == 0        → 正在写
 *       stamp == seq + 1  → 已就绪
 *   消费者读 stamp → 读事件 → 复读 stamp，前后不一致就丢弃/重试；
 *   生产者在 `published` 推进后才唤醒（release/acquire）。
 *   这样“写槽”与“读槽”不需要自旋锁；唯一的锁是等待者队列的 `waitq.lock`，
 *   与 i8042 / NVMe 的两段式唤醒同构。
 *
 * 为什么事件里只放 64 B 帧头
 * --------------------------
 *   描述符在 poll 回调返回后立即归还硬件，帧数据随时可能被下一帧覆盖。
 *   所以事件必须在回调内把“以后还要用的字节”拷走：16 B 判别头 + hash +
 *   帧尾测试头。完整帧只抓**每类第一帧**到 capture 槽（2 KiB），
 *   供 kshell 渲染 `full` 行；其余帧靠 hash 对账。
 *
 * 与文本环的关系
 * --------------
 *   本文件只负责“发布事件 + 唤醒”；订阅者收到后自己格式化成文本行，
 *   写进 `rx_text_ring`（§10.3）。L2 不碰日志、不分配、不格式化。
 */
#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_l2_codec.h"
#include "util/locked_list.h"

class task;

namespace r8169 {

struct rx_frame_info;

namespace kernel {

constexpr uint32_t kL2Capacity = 256;   ///< 与一次 poll 的最大描述符数一致

/**
 * 一帧的 L2 事件（定长）。
 *
 * 字段顺序按“对账时一起读”排列：seq / 时间 / 长度 / status / hash /
 * ethertype / 测试头；head 放最后。
 */
struct rx_l2_event {
    uint64_t seq;           ///< L2 全局发布序号（= 槽 stamp - 1）
    uint64_t ktime_us;      ///< worker 在**归还描述符之前**采样的时刻
    uint32_t len;           ///< **不含 FCS** 的 L2 长度
    uint32_t status;        ///< opts1 原始值（RxRES/RxRUNT/RxCRC/RxRWT/FS/LS）
    uint32_t hash;          ///< FNV-1a 32，覆盖 [0, len)
    uint16_t ethertype;     ///< 有效 EtherType（VLAN 取内层）
    uint16_t vlan_tci;      ///< 0 = 无标签；否则线上 TCI
    uint16_t desc_index;    ///< RX 环下标（诊断用）
    uint16_t test_run;      ///< 帧尾测试头 run_id；缺失 = kL2NoTestTag
    uint16_t test_ordinal;  ///< 帧尾测试头序号；缺失 = kL2NoTestTag
    uint16_t flags;         ///< kL2Flag*
    uint8_t  head[kL2HeadBytes]; ///< 前 64 B 快照（不足补 0）
};

/// 槽：stamp 是“是否可读”的唯一判据，事件本体不带锁。
struct rx_l2_slot {
    volatile uint64_t stamp;  ///< 0 = 正在写；seq+1 = 已就绪
    rx_l2_event       ev;
};

/// 每类第一帧的完整字节（最多 2 KiB）；seq = ~0 表示还没抓到。
struct rx_l2_capture {
    volatile uint64_t seq;
    volatile uint32_t len;
    volatile uint32_t flags;
    uint8_t           data[kL2CaptureBytes];
};

/// L2 环本体（放进画板，随画板一次堆分配）。
struct rx_l2_ring {
    volatile uint64_t published;   ///< 下一个要分配的 seq（= 已发布条数）
    volatile uint64_t wake_seq;    ///< 唤醒序号（worker 每批 +1；stop 路径也 +1）
    rx_l2_slot        slots[kL2Capacity];
    rx_l2_capture     capture[kL2ClassCount];

    // ── 计数（单写者 worker；kshell 只读）──────────────────────
    volatile uint64_t other;         ///< 非四类、但仍发布的帧
    volatile uint64_t strict_drop;   ///< 严格化失败总数
    volatile uint64_t drop_short;    ///< len < 14 或 len_with_fcs < 4
    volatile uint64_t drop_len;      ///< 长度越界
    volatile uint64_t drop_status;   ///< RxRES/RxRUNT/RxCRC/RxRWT 非 0
    volatile uint64_t drop_frag;     ///< FirstFrag/LastFrag 不齐

    /// 订阅者等待队列（唯一需要锁的地方）。
    Ktemplats::locked_list<task*> waitq;
};

/// 布板时调用：清空环与 capture（capture.seq = ~0）。
void l2_init(rx_l2_ring& l2);

/// `l2_publish_frame` 的结果：前两类都“已发布”，第三类被丢弃。
enum class l2_publish_result : uint8_t {
    target  = 0,   ///< 四类之一，已发布（可能同时抓了首帧）
    other   = 1,   ///< 非四类，已发布但只计数
    dropped = 2,   ///< 严格化失败，未发布
};

/// `l2_read_batch` 的结果（订阅者/控制通道共用）。
struct l2_read_result {
    uint32_t n = 0;      ///< 本次读到的事件数
    uint64_t lost = 0;   ///< 被套圈跳过的事件数
    uint64_t torn = 0;   ///< stamp 复读不一致/槽未就绪的次数
};

/**
 * 从 `cursor` 起读最多 `max` 条事件。
 *
 * 单生产者、多消费者：`cursor` 由调用方持有（每个消费者一份），本函数
 * 只读不写共享状态。套圈（落后超过 kL2Capacity）会跳过并计 `lost`；
 * 槽 stamp 前后不一致计 `torn`，都**不阻塞**。
 */
l2_read_result l2_read_batch(rx_l2_ring& l2, uint64_t& cursor,
                             rx_l2_event* out, uint32_t max);

/**
 * 在 worker 的 `rx_consumer::on_frame` 里调用。
 *
 * 严格化：FS/LS 齐全、RxRES/RxRUNT/RxCRC/RxRWT 全 0、长度在
 * `[14, capacity-4]`；失败按原因计数并返回 `dropped`。
 * 成功：去 FCS、分类（一层 VLAN）、算 FNV-1a 32、抓首帧、写槽、推进
 * `published`。**不唤醒**——批量发布完由 `l2_wake_all` 统一唤醒。
 */
l2_publish_result l2_publish_frame(rx_l2_ring& l2, const rx_frame_info& f);

/**
 * 一次 drain 结束后调用：**先 bump `wake_seq`**，再锁内 `bq_pop_all` →
 * 出锁 `bq_flush_pending`。
 *
 * 为什么用独立的 `wake_seq` 而不是 `published` 作等待谓词：
 *   `published` 只有 worker 一个写者；stop 路径也要唤醒订阅者，如果它去
 *   改 `published` 就会变成第二个写者（和 worker 的 store 竞争、还会在数据
 *   序列里留一个没有槽的洞）。独立 `wake_seq` 只做原子 +1，worker 与 stop
 *   都可以安全推进；数据游标仍然是 `published`。
 */
void l2_wake_all(rx_l2_ring& l2);

}  // namespace kernel
}  // namespace r8169
