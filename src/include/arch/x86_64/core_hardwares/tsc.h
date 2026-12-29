#pragma once
#include "abi/base_types.h"
extern    u32 tsc_fs_per_cycle;
extern   bool is_tsc_ddline_avaliabe;
extern   bool is_tsc_reliable;
struct time_complex{
    u32 lapic_fs_per_cycle;
};
void tsc_regist();//创建本CPU的time_complex后立马tsc能力测量，由于架构特性刻意设计complex创建和tsc能力测量是串行绑定的

// ── IA32_UMWAIT_CONTROL ──────────────────────────────────────────
constexpr u32 MSR_IA32_UMWAIT_CONTROL = 0xE1;
extern u32 g_umwait_control_value;   // 0 = 未配置
void apply_umwait_control(void);          // 给当前处理器写 MSR
