#pragma once
#include <stdint.h>
constexpr uint8_t PROCESSOR_RSP0_STACK_BTM_IDX=0x0;
constexpr uint8_t PROCESSOR_ID_GS_INDEX=1;
constexpr uint8_t TIME_COMPLEX_GS_INDEX=2;
constexpr uint8_t PROCESSOR_NOW_RUNNING_TASK_GS_INDEX=3;
constexpr uint8_t PROCESSOR_USER_RSP_TMP=4;
constexpr uint8_t PROCESSOR_SCHEDULER_GS_INDEX=5;
// 每核调度域结构体（收归工程跳 1）：each_cpu_sched_cmplx*，给 commit / running /
// leaving / in_sched 的本核快路径用；写入点只有 kinit.cpp 的 BSP 与 AP 两处。
constexpr uint8_t EACH_CPU_SCHED_CMPLX_GS_INDEX=6;
constexpr uint8_t SLOT_IS_SLOT_MAX_IDX=0xFF;
