#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * arch/x86_64/Interrupt_system/user_fault.h
 *   — ring3 硬件异常的终止策略入口（v0.0.0.2）
 *
 * 2026-12-08 从 exceptions_handler.cpp 拆出：留证 + 标死 task + 调度走。
 * 调用方（各向量 handler）只负责判 CS.RPL==3；内核态 / #DF 仍走 panic。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

struct x64_standard_context_v2;

/* tag        : 留证标签（PF-user / GP-user / DE-user / ...）
 * vec        : 向量号（日志与遗言都要，方便与 IDT/FRED 表对照）
 * errcode    : 硬件错误码；无错误码向量一律传 0
 * cr2        : 仅 #PF 有效；cr2_valid=false 时忽略
 * cr2_valid  : 仅 #PF 为 true */
[[noreturn]] void user_fault_kill(const char* tag, uint8_t vec,
                                  x64_standard_context_v2* frame,
                                  uint64_t errcode, uint64_t cr2,
                                  bool cr2_valid);
