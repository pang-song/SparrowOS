#pragma once

#include <stdint.h>

#include "memory/memory_base.h"   // vaddr_t / phyaddr_t

class AddressSpace;
class process_vm_table;
class task;

/* ────────────────────────────────────────────────────────────────────────
 * Scheduler/process.h — 用户进程 PCB（数据优先）
 *
 * 定位：只描述「这个进程持有什么」，不承载行为；默认成员全 public。
 * 执行流 / 调度 / 内核栈 / 用户 uctx 属于 task（TCB），这里不复制。
 *
 * v0.0.0 = 1 process : 1 task（main_task 是唯一 TCB）；
 * 后续能力代按需追加字段（线程列表 / fd 表 / parent / process 表链…）。
 *
 * 所有权：as / vm / image_pbase / main_task 都由 reaper（release_user_process）
 * 单点释放；本结构体禁止按值拷贝（拷贝 = 双释放）。
 * ──────────────────────────────────────────────────────────────────────── */

struct process {
    // ── 身份 ──
    uint64_t pid           = 0;       // v0.0.0: = main_task->get_tid()
    task*    main_task     = nullptr; // 唯一 TCB；解绑 / 回收前始终有效

    // ── 地址空间 ──
    AddressSpace*     as   = nullptr; // 拥有；reap 时先撤映射再销毁
    process_vm_table* vm   = nullptr; // 拥有；PT_LOAD + 栈 + mmap 的 interval/proxy
                                      // 用户 VA 的空洞分配由 vm->alloc_available_space() 吞噬

    // ── 解包镜像（文件 proxy 的背衬）──
    phyaddr_t image_pbase  = 0;       // FPA exact 物理基址；经 PHYACC_VA 访问
    uint64_t  image_size   = 0;       // 文件字节数
    uint64_t  image_pages  = 0;       // 4K 页数（exact 释放用）

    // ── 用户栈（独立 16 KiB interval + 唯一 anon proxy）──
    vaddr_t  stack_vbase   = 0;       // [stack_vbase, stack_vbase + 16K)
    uint64_t stack_pages   = 0;       // v0.0.0 固定 4

    // ── 退出 ──
    uint64_t exit_status   = 0;       // exit(rdi)；低 8 位为 wait 可见状态
};
