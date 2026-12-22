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
class task;

/* tag        : 留证标签（PF-user / PF-retry / GP-user / DE-user / ...）
 * vec        : 向量号（日志与遗言都要，方便与 IDT/FRED 表对照）
 * errcode    : 硬件错误码；无错误码向量一律传 0
 * cr2        : 仅 #PF 有效；cr2_valid=false 时忽略
 * cr2_valid  : 仅 #PF 为 true
 * why        : 故障 kill 诊断码（负 errno 或分类码；0 = 无 errno 语义），
 *              只用于留证/日志，不参与控制流 */
[[noreturn]] void user_fault_kill(const char* tag, uint8_t vec,
                                  x64_standard_context_v2* frame,
                                  uint64_t errcode, uint64_t cr2,
                                  bool cr2_valid, int32_t why = 0);

/* 同一终止语义的「无 raw frame」入口（UMMU #PF 上呼）。
 *
 * 前置：用户现场已由 raw #PF body 存进 t->uctx->xtd_ctx；本函数从
 *       iret 帧取 rip/rsp/cs/ss/rflags，不伪造帧、不调 wraith::log_exc_frame。
 * 与 user_fault_kill 的差异只在现场来源；记账 / 写 PCB / 标死 / 调度一致。
 *
 * tag        : 留证标签（PF-user / ...）
 * t          : 当前用户任务；nullptr 或 t->uctx == nullptr → panic
 * vec        : 向量号（#PF = 14）
 * errcode    : 硬件错误码；无错误码向量一律传 0
 * cr2        : 仅 #PF 有效；cr2_valid=false 时忽略
 * cr2_valid  : 仅 #PF 为 true
 * why        : 故障 kill 诊断码（负 errno 或分类码；0 = 无 errno 语义），
 *              只用于留证/日志，不参与控制流 */
[[noreturn]] void user_fault_kill_from_uctx(const char* tag, task* t, uint8_t vec,
                                            uint64_t errcode, uint64_t cr2,
                                            bool cr2_valid, int32_t why = 0);
