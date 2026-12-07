#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/process_map.h — 用户地址空间铺设（PT_LOAD + 16 KiB 用户栈）
 *
 * 拆分来源：process_create.cpp（2026-12-08）。
 * 输入是 elf_image 的校验产物（load_seg 数组 / image_pbase），
 * 输出是 process::vm / process::as 上的 interval + proxy + 逐页 PTE。
 *
 * 本层不创建 PCB / task，不启动任务；失败时由调用方走统一 teardown。
 * 锁序：process_vm_table.lock > mem_access_proxy_t.lock。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t
#include "user/elf_image.h"             // load_seg

struct process;

/* 逐 PT_LOAD：interval / blob+anon proxy / bind / insert / 逐页 PTE。 */
KURD_t process_map_segments(process* p, const load_seg* segs, uint32_t nload,
                            uint64_t image_pbase);

/* 16 KiB 用户栈：独立 interval + 唯一 anon proxy，4 页 eager。
 * 成功写 *stack_top（16 字节对齐的栈顶）。 */
KURD_t process_map_stack(process* p, uint64_t* stack_top);
