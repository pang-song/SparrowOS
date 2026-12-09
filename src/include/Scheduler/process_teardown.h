#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/process_teardown.h — 用户进程资源拆除（单一实现）
 *
 * 拆分来源（2026-12-08）：
 *   · release_user_process（收尸）与 process_create 的 rollback 原本各有一份
 *     完全相同的拆除顺序。这里收成一份，由 PCB 字段判空驱动，幂等。
 *
 * 顺序（逆序、与文档一致）：
 *   VMA(interval/proxy/匿名页) → AddressSpace → process_vm_table →
 *   镜像 blob → uctx → 内核栈 → task 节点 → 输出环 → PCB
 *
 * 边界：
 *   · 本函数不检查/不修改 task 状态，调用方负责“已离核”与“只调用一次”；
 *   · 部分步骤失败不中断后续释放，首个失败写进 report（可为 nullptr）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

struct process;

struct process_release_report {
    bool     failed    = false;
    uint16_t reason    = 0;   // release_user_process_results::FAIL_REASONS
    uint64_t inner_raw = 0;   // 首个内层失败 KURD 的原始值（诊断用）
};

/* 拆掉 PCB 持有的全部资源；结束后 PCB 本身被 delete，指针失效。 */
void process_release_resources(process* p, process_release_report* report);
