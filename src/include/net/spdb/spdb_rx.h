#pragma once
/**
 * spdb_rx.h — SpDB RX 前端（设备无关：只依赖 net::device）
 *
 * 设计正本：`Docs/NIC_I219/e1000e_rx_formal_draft.md` §4。
 *
 * 驱动（e1000e / r8169）只把通过帧级校验的 0x88B5 帧以 `net::rx_frame_view_t`
 * 投递进来；
 * 本模块负责：
 *   · 自己分配/释放槽环（depth × stride，驱动不再硬编码 spdb_buff）；
 *   · ISR 侧 deliver：锁内判满 → 拷贝 → head++ → 取走单消费者；
 *   · 消费者侧 `spdb_rx_take` / `spdb_rx_wait`（复用 D2 的
 *     `block_if_equal_slot` 单槽语义）；
 *   · `rx_stop` 时 quiesce：叫醒等待者，避免消费者永久阻塞。
 *
 * 本模块不解析 SpDB 载荷、不做 seq 位图；那是消费者的对账工具。
 */
#include "abi/base_types.h"

#include "abi/src_loc.h"
#include "net/net_device.h"   // net::device / 共享 view / class

/// 槽环深度/步长上限（只防误输入；实际由调用方决定）。
inline constexpr u32 kSpdbRxDepthMax  = 1u << 20;
inline constexpr u32 kSpdbRxStrideMax = 16384u;

struct spdb_rx_stats_t {
    u64 depth;
    u64 stride;
    u64 head;          ///< 生产者游标（ISR）
    u64 tail;          ///< 消费者游标
    u64 enqueued;      ///< 成功进槽
    u64 consumed;      ///< 被消费者取走
    u64 dropped;       ///< 槽满丢最新
    u64 oversize;      ///< len > stride
    u64 wait_calls;    ///< 真正落槽等待的次数
    u64 wait_wakes;    ///< 从 block 返回的次数
    u64 wake_calls;    ///< ISR 取走等待者的次数
    u64 wake_safety;   ///< 安全网补唤醒次数（应为 0）
};

/// 在 `dev` 上分配槽环并注册 spdb sink（`net::rx_class_t::spdb`）。
/// 线程上下文；允许设备 RX 正在运行（注册/注销与 deliver 串行）。
/// `dev` 必须活到 `spdb_rx_stop()`；推荐先 `spdb_rx_stop()` 再
/// `dev->rx_stop()`（与驱动 quiesce 同序），注销返回后前端才可以释放槽环。
loc_code_t spdb_rx_start(net::device* dev, u32 depth, u32 stride);

/// 注销 sink 并释放槽环。驱动 RX 已停止后调用；幂等。
loc_code_t spdb_rx_stop();

/// 是否已 start。
bool spdb_rx_ready();

/// 取下一槽：最多拷 `cap` 字节到 `dst`，`*len_out` 是完整 L2 长度。
/// 返回 false = 空环 / 未 start。
bool spdb_rx_take(u8* dst, u32 cap, u16* len_out);

/// 在槽环上阻塞，直到 `head != tail` 或被 quiesce 唤醒。单消费者。
void spdb_rx_wait();

/// 只读统计快照。
spdb_rx_stats_t spdb_rx_stats();
