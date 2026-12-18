#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// debug_cap —— 调试桥能力探测（"当前 QEMU 是不是带补丁、有哪些能力？"）
//
// 背景：kshell_v2 的「魔法断点」前端依赖打过补丁的 QEMU
//   （dev_tools/tcg-trace/patches/：ioport80 写 0xDB → vm_stop）。
//   补丁【不随发行包走、易丢】——stock /bin/qemu 的 TCG/KVM 无此能力，实体机更没有。
//   故必须能【运行时查询】，否则误配的 boot.cfg 会把内核带进"等不到 host 的停机"。
//
// 查询手段：一个【只读能力端口】，返回 32-bit 能力位图。任何环境可读、无副作用。
//
// ── 端口选址（0x0F8）依据 ──
//   · MTL datasheet(792044 Rev007) §4.1.2：固定 I/O 表止于 0xCF9；未列出/未保留的地址
//     【不正向解码、内部终止】，写忽略、读回全 1 → 读确认安全。
//     0xF0–0xFF 整块不在表中（经典 PC 亦为 "FPU(0xF0/F1) + Reserved/未分配"）。
//   · stock QEMU(q35) 该块仅占 0xF0（ioportF0）；0xF8 空闲、4 字节对齐。
//   · 避开：0x80(POST/MTL 已解码)、0xF4–0xF7(pc-testdev 示例 iobase=0xf4,iosize=4)、
//           0xE8(pc-testdev 实际注册口)。
//
// ── 能力字：32-bit 位图（端口寸土寸金，全用位表达）──
//   bit0     : 恒 0 —— 「有效」标记。无设备时读回 0xFFFFFFFF（全 1），其 bit0=1 ⇒
//              于是 present ⟺ bit0==0（≙ 非全 1）。已双证：datasheet(Reserved→全1)
//              + stock QEMU 实测(未分配口 inl/inb 均回 0xffffffff)。
//   bit1     : 魔法断点能力
//   bit2..31 : 保留 0（将来能力）
//
// ⚠️ 端口号与位定义必须与 QEMU 补丁【逐字一致】（两端不得各自复现）。
// ════════════════════════════════════════════════════════════════

constexpr uint16_t DEBUG_CAP_PORT = 0x0F8;   // 只读能力端口（32-bit 位图）

constexpr uint32_t DEBUG_CAP_ABSENT      = 0xFFFFFFFFu;  // 无设备时的读回值（全 1）
constexpr uint32_t DEBUG_CAP_PRESENT_BIT = 1u << 0;      // 恒 0（区别于全 1）
constexpr uint32_t DEBUG_CAP_F_MAGICBP   = 1u << 1;      // bit1：魔法断点能力

struct debug_cap_t
{
    bool     present;   // 设备在：bit0==0（≙ 非全 1）
    uint32_t raw;       // 原始 32 位能力位图（上层可查其它位）
};

// 一次性探测（幂等、带缓存；首次会 inl(0x0F8) 一次）。
const debug_cap_t& debug_cap_probe();

// 便捷：魔法断点能力是否可用（= present && bit1）。
bool debug_cap_magicbp_supported();
