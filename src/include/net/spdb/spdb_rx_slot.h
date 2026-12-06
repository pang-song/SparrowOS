#pragma once
/**
 * spdb_rx_slot.h — SpDB 生产接收：单槽「期待门」（不是队列）
 *
 * 设计正本：`Docs/kshell_v2/SPDB_NET_FRONTEND_DRAFT.md` §5。
 *
 * 为什么是单槽而不是队列
 * ----------------------
 *   v1 的 SUT 同一时刻只等一种帧（hello / cmd / confirm_rsp），而「执行期间
 *   新到的 cmd」按协议必须**丢弃并回 busy**，不能排队到下一轮。深度 1 +
 *   显式忙碌门正是这个协议的语义；深槽环（spdb_rx）只保留给 D1/D2 测量。
 *
 * 接口纪律
 * --------
 *   · `take` 是**非阻塞**的：握手 / confirm 的超时用「take 失败 +
 *     kthread_sleep_hres」实现（`block_if_equal_slot` 没有超时出口）；
 *   · `wait` 是阻塞的（有帧 / quiesce 才返回）；
 *   · sink 的 `deliver` 在 ISR（IF=0）：锁内只拷贝 / 推游标 / 取 task*，
 *     出锁后 `bq_flush_pending`，不分配、不打印、不睡眠；
 *   · 槽是 9014 B 静态数组，不用 FreePagesAllocator / PHYACC。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "net/net_device.h"
#include "net/spdb/spdb_frame_common.h"

struct spdb_rx_slot_stats_t {
    uint64_t stored;        ///< 进槽（被消费者取走的帧数见 taken）
    uint64_t taken;         ///< 被消费者取走
    uint64_t bad_frame;     ///< spdb_parse 失败（魔数/版本/子头越界）
    uint64_t wrong_subtype; ///< 不在期待里（方向反了 / 未实现 / 未期待）
    uint64_t busy_cmd;      ///< 忙时丢弃的 cmd（汇总进 busy 帧）
    uint64_t duplicate;     ///< 期待的帧重复到达（非 cmd）
    uint64_t wait_calls;    ///< 落槽等待次数
    uint64_t wait_wakes;    ///< 从 block 返回次数
    uint64_t wake_calls;    ///< ISR 取走等待者的次数
};

/// 在 `dev` 上注册 spdb sink。线程上下文；重复 start 幂等返回 0。
loc_code_t spdb_rx_slot_start(net::device* dev);

/// 注销 sink 并清槽。幂等；返回后保证没有在飞 deliver 还拿着本模块。
loc_code_t spdb_rx_slot_stop();

bool spdb_rx_slot_ready();

/// 设置唯一期待的 subtype（0xFFFF = 不收）。take 之后自动变成 0xFFFF。
void spdb_rx_slot_expect(uint16_t subtype);

/// 阻塞到「有帧」或 quiesce。返回 true = 槽里有帧（仍需 take）。
bool spdb_rx_slot_wait();

/// 非阻塞取帧：有帧才返回 true，并清空期待。`out` 指向槽内静态缓冲，
/// 只在下一次 take/覆盖前有效（消费者应立刻拷走正文）。
bool spdb_rx_slot_take(spdb_frame_view_t* out);

/// 读走并清零「忙时丢弃的 cmd」计数。
uint32_t spdb_rx_slot_take_busy();

/// 结束一次命令：清 cmd_in_flight，重新期待 cmd。
void spdb_rx_slot_finish_cmd();

/// 只读统计快照。
spdb_rx_slot_stats_t spdb_rx_slot_stats();
