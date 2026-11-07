#pragma once
/**
 * rfs_trimmed_handles.h — `rfs_trimmed` 命令自己的文件句柄表（M2）。
 *
 * 归属（草案 v2.1 D9/§5）：1024 个句柄是**本命令**的配额，所有盘符共用同一张表；
 * 不是系统级 fd 表，也不扩容。无锁——唯一使用者是 kshell 线程（§9）。
 *
 * 编码（§5.1）：
 *     handle = (generation << 10) | slot_index        slot ∈ [0, 1024)
 *     handle == 0                                     无效
 * slot 复用时 generation +1（首次分配从 1 起），旧 handle 报 stale_handle。
 *
 * 槽里存 `living_file_t` 原值（entity.open 的结果）+ 打开时的路径快照；
 * 路径只用于诊断/回显，动词不靠它定位（路径在 open 时已一次性解析）。
 */
#include <stdint.h>

#include "init/trimmed_ravenfs_driver.hpp"
#include "rfs_trimmed_state.h"   // hold_owner（卷租约 / 句柄钉共用 owner 编号）

namespace rfs_trimmed {

constexpr uint32_t kHandleSlotCount = 1024;
constexpr uint32_t kHandleSlotMask  = kHandleSlotCount - 1;  ///< 低 10 位
constexpr uint32_t kHandlePathMax   = 192;

struct handle_slot {
    bool          in_use;
    uint32_t      generation;   ///< 首次分配 = 1，槽复用 +1
    uint8_t       vol;          ///< volume_slot 下标（0..25）
    hold_owner     hold;         ///< 外部钉；非 none 时 close 拒绝（v2.2 D13）
    living_file_t file;         ///< entity.open 的返回值，原样保存
    char          path[kHandlePathMax];  ///< 打开时的卷内绝对路径快照
};

enum class handle_state : uint8_t {
    ok = 0,
    bad,        ///< 不是合法句柄编码（0 / generation 0）
    stale,      ///< 编码合法但槽已释放或 generation 不符
    held,       ///< 槽被别的 owner 钉住（handle_hold/release 用）
};

/// 编码一个（槽下标, 代次）为对外 u64。
inline uint64_t handle_number(uint32_t slot_index, uint32_t generation)
{
    return ((uint64_t)generation << 10) | (uint64_t)(slot_index & kHandleSlotMask);
}

/// 查表：`h` 合法且槽在用、代次匹配时写 *out 并返回 ok。
handle_state handle_lookup(uint64_t h, handle_slot** out);

/// 找一个空闲槽（0..1023）。表满返回 false（调用方报 handle_table_full）。
bool handle_find_free_slot(uint32_t* out_index);

/**
 * 在指定空闲槽入表。`slot_index` 必须来自 handle_find_free_slot()（或当前
 * 已确认 in_use == false 的槽）。generation：0 → 1，否则 +1。
 * @return ok / bad（参数非法）/ stale（槽被占，调用方 bug）
 */
handle_state handle_alloc(uint32_t slot_index, uint32_t vol,
                          living_file_t file, const char* path,
                          uint64_t* out_handle);

/// 释放（close 成功后调用）；无效/陈旧 handle 是 no-op。generation 不动。
void handle_free(uint64_t h);

/**
 * 句柄钉（v2.2 D13）。被钉句柄的命令面 `close` 拒绝（handle_held）。
 * who 不得为 none；同 owner 重复钉 = 幂等 ok；不同 owner → held；
 * handle 非法/陈旧 → bad/stale。
 */
handle_state handle_hold(uint64_t h, hold_owner who);

/// 解钉。who 必须是当前 owner（否则 held）；未钉 = 幂等 ok。
handle_state handle_release(uint64_t h, hold_owner who);

/// 只读查询；s 为空返回 none。
hold_owner handle_hold_owner(const handle_slot* s);

/// 某卷当前打开的句柄数。
uint32_t handle_count_for_vol(uint32_t vol);

/// 表内总句柄数（`handles` 的 `open=` 字段）。
uint32_t handle_total();

/**
 * 关闭某卷全部句柄（`umount --force` 用）。对每个槽调用 entity.close()，
 * 单条失败只计数（entity 析构仍会兜底提交），无论成败都清槽。
 * @param closed 成功 close 的条数（可为 nullptr）
 * @param failed close 返回负数的条数（可为 nullptr）
 * @return 处理的句柄总数
 */
uint32_t handles_close_vol(uint32_t vol, uint32_t* closed, uint32_t* failed);

/// 遍历用：槽下标 [0, kHandleSlotCount)。返回的槽可能 in_use == false。
const handle_slot* handle_slot_at(uint32_t index);

} // namespace rfs_trimmed
