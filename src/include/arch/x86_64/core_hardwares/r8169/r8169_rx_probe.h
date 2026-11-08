#pragma once
/**
 * r8169_rx_probe.h — 对端激励帧的 payload 契约（一端定义，多个实验共用）
 *
 * 线上格式定义在 `real_mechain_test/tools/spdb_tx.py`，核内这份是它的
 * 逐字节镜像。**改字段必须两边同改**，且 `ver` 要抬版本（解析方按 ver 判
 * 可信字段）——所以它单独成一个头文件，而不是散在各个实验的匿名 namespace 里：
 * 复制一份就等于多一个悄悄漂移的地方。
 *
 * 出现顺序：W-R1/W-R2（`r8169_rx_window.cpp`）→ W-R3 → 9K 巨帧（W-J1）。
 *
 * 字段布局（46 B，线上小端）：
 *   偏移  类型      字段
 *     0   char[4]   magic "RXW2"
 *     4   u8        ver = 2
 *     5   u8        cls（B/M/U/X/L/R/J）
 *     6   u16       flags（bit0 = 本类预期被端侧 pad）
 *     8   u32       seq（每类自增，每次工具运行从 0 起）
 *    12   u16       payload_len（实载字节数；L/R/J 变长靠它）
 *    14   u16       rsv0
 *    16   u64       t_send_ns（对端 CLOCK_MONOTONIC）
 *    24   u32       interval_ns
 *    28   u32       run_id
 *    32   u8[14]    reserved
 */
#include <stdint.h>

namespace r8169 {
namespace rxprobe {

/// 以太网头长 / 每帧 FCS 长（判据要用；RTL8168 把 FCS 计入描述符长度）。
inline constexpr uint32_t kEthHeaderLen = 14;
inline constexpr uint32_t kFcsLen       = 4;

struct rx_probe {
    char     magic[4];      // "RXW2"
    uint8_t  ver;           // 2
    uint8_t  cls;           // 'B' 'M' 'U' 'X' 'L' 'R' 'J'
    uint16_t flags;         // bit0 = 本类预期被端侧 pad
    uint32_t seq;
    uint16_t payload_len;   // 本帧 payload 实载字节数
    uint16_t rsv0;
    uint64_t t_send_ns;     // 对端 CLOCK_MONOTONIC
    uint32_t interval_ns;
    uint32_t run_id;
    uint8_t  reserved[14];
} __attribute__((packed));
static_assert(sizeof(rx_probe) == 46, "rx_probe 必须与 spdb_tx.py 的 46B 对齐");

inline constexpr uint8_t kProbeVer = 2;

/// 读 t_send_ns 需要 payload 至少覆盖到偏移 24；再加 4B FCS 与 14B 头。
inline constexpr uint32_t kMinLenForTimestamp = kEthHeaderLen + 24 + kFcsLen;

/// 类别 → 下标（与 spdb_tx.py 的 CLASS_ORDER 一致）。
/// `J`（9K 巨帧）排在最后：它是 W-J1 新增的，老实验的前六位含义不变。
inline constexpr uint32_t kClassCount = 7;
inline constexpr char kClassChars[kClassCount] = { 'B', 'M', 'U', 'X', 'L', 'R', 'J' };

/// W-R1/W-R2 的"经典六类矩阵"边界。W-R2 的变体掩码/判据只在这六类上定义
/// （那批实验跑的时候没有 `J`）；`J` 属于 W-J1，单独一套判据。
inline constexpr uint32_t kMatrixClassCount = 6;

inline int class_index(uint8_t ch)
{
    for (uint32_t i = 0; i < kClassCount; ++i) {
        if (static_cast<uint8_t>(kClassChars[i]) == ch) return static_cast<int>(i);
    }
    return -1;
}

} // namespace rxprobe
} // namespace r8169
