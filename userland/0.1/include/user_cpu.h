#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_cpu.h — 0.1 世代「取当前逻辑 CPU」用户侧声明
 *
 * 架构绑定，不新增系统调用：
 *   内核启动时把逻辑 CPU 号写入每核 IA32_TSC_AUX（MSR 0xC0000103）；
 *   用户态用 RDPID（CPUID.7.0:ECX[22]）读，不支持则回退 RDTSCP
 *   （CPUID.80000001H:EDX[27]，CR4.TSD 基线恒 0）；都无返回 (unsigned)-1。
 *   详见 Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §4。
 *
 * 纯用户态指令、无锁、无指针、不睡眠；任意线程/中断上下文可调用。
 * 0.0 runtime 冻结，不改；CPU 号只属于 0.1。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "user_runtime.h"        // 包含 0.1 自有 ABI 头（常量来自 abi/usercall_abi.h）

/* 返回当前所在逻辑 CPU 号（0..N-1，与内核 fast_get_processor_id 同值）；
 * 不支持（既无 RDPID 又无 RDTSCP）时返回 (unsigned)-1。 */
extern "C" unsigned user_cpu_id(void);
