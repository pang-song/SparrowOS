#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/process_map.h — 用户地址空间铺设（PT_LOAD 三宿主 + 8 MiB 用户栈）
 *
 * 拆分来源：process_create.cpp（2026-12-08）。
 * H-5：输入是 elf_image 的校验产物（load_seg 数组）+ 装载文件 inode；
 * 输出是 process::vm / process::as 上的 interval + 三宿主 binding（Inode /
 * private_file_t / pure_mem_t），装载期不建 PTE / chunk / 不读段内容，
 * 首次访问由 #PF 懒加载。
 *
 * 本层不创建 PCB / task，不启动任务；失败时由调用方走统一 teardown。
 * 锁序：process_vm_table.lock > content_host_t.lock。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t
#include "user/elf_image.h"             // load_seg

struct process;
struct inode_t;

/* 逐 PT_LOAD：interval + 三窗口 binding（inode / private_file / zero），
 * 只建元数据不建 PTE；image_inode 是装载文件的 VFS inode（调用方保活）。 */
KURD_t process_map_segments(process* p, const load_seg* segs, uint32_t nload,
                            inode_t* image_inode);

/* 8 MiB 用户栈：独立 interval + 唯一 anon host，懒分配。
 * 成功写 *stack_top（16 字节对齐的栈顶）。 */
KURD_t process_map_stack(process* p, uint64_t* stack_top);
