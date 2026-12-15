#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/process_map.h — 用户地址空间铺设（PT_LOAD 三宿主 + 8 MiB 用户栈）
 *
 * 拆分来源：process_create.cpp（2026-12-08）。
 * 输入是 elf_image 的校验产物（load_seg 数组）+ 装载文件 inode；输出是
 * process::vm / process::as 上的 interval + binding：所有 PT_LOAD 文件部分
 * 统一绑 private_file_t（PRIVATE），纯 BSS / 只读 BSS 尾巴绑 pure_mem_t。
 * 绑定后对文件整页做预先保护性映射（源 inode 已驻留页只读 BORROWED alias，
 * 可写段写时 CoW）；非驻留/partial 页留给 #PF 懒加载。不建 chunk、不读盘。
 *
 * 本层不创建 PCB / task，不启动任务；失败时由调用方走统一 teardown。
 * 锁序：process_vm_table.lock > content_host_t.lock。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t
#include "user/elf_image.h"             // load_seg

struct process;
struct inode_t;

/* 逐 PT_LOAD：interval + 宿主 binding（文件部分 private_file / BSS 尾巴
 * zero），并对 private_file 文件整页做只读借用提前映射；image_inode 是装载
 * 文件的 VFS inode（调用方保活）。 */
KURD_t process_map_segments(process* p, const load_seg* segs, uint32_t nload,
                            inode_t* image_inode);

/* 8 MiB 用户栈：独立 interval + 唯一 anon host，懒分配。
 * 成功写 *stack_top（16 字节对齐的栈顶）。 */
KURD_t process_map_stack(process* p, uint64_t* stack_top);
