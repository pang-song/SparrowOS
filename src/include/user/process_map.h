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
 * 只建 VMA / 宿主，不写任何字节；成功写 *vma_top（栈区间顶端，独占边界）。
 * 初始栈内容由 process_build_initial_stack 另行写入并把 rsp 指向 argc。 */
KURD_t process_map_stack(process* p, uint64_t* vma_top);

/* ── D2（2026-12-18）：Linux x86_64 初始栈契约（argv + envp + auxv）──
 * 上限已拍板：argv ≤ 16 条、envp ≤ 32 条、单串 ≤ 256 B（含 NUL），
 * argv 与 envp 共享总字节预算 ≤ 16 KiB；超限在写用户栈页前拒绝。 */
inline constexpr uint32_t INIT_STACK_MAX_ARGV         = 16;
inline constexpr uint32_t INIT_STACK_MAX_ENVP         = 32;
inline constexpr uint32_t INIT_STACK_MAX_STRING_BYTES = 256;   /* 含 NUL */
inline constexpr uint64_t INIT_STACK_ARG_ENV_BUDGET   = 16 * 1024;

/* 初始栈输入（全部借用，仅本次调用期间有效；内容拷进用户栈后不共享）。 */
struct initial_stack_spec {
    /* view 内绝对路径：默认 argv[0] 与 AT_EXECFN 串来源。 */
    const char* path = nullptr;
    /* argv == nullptr 或 argc == 0 → 默认 argc=1、argv[0]=path。
     * 显式传入时按数组原样落栈（调用方负责 argv[0] 惯例）。 */
    const char* const* argv = nullptr;
    uint32_t argc = 0;
    /* envp == nullptr 或 envc == 0 → 空环境（栈上仍写 8 B NULL）。 */
    const char* const* envp = nullptr;
    uint32_t envc = 0;
};

/* 在目标进程 AS 里构造初始栈（纯算术布局 + 16 字节对齐），返回 *rsp_out。
 *   · 布局：字符串区（高）→ AT_RANDOM 16B（16 对齐）→ auxv[]（含 AT_NULL）
 *           → envp[]+NULL → argv[]+NULL → argc（低，rsp 指向它）；
 *   · 只经 user_mem::write_span 触碰 [rsp, vma_top) 覆盖的栈顶页（底层
 *     走 anon 宿主懒补页 + PHYACC_VA 写入），其余 8 MiB 保持懒分配；
 *   · 写入后自检：rsp%16==0、argc、argv/envp NULL、auxv AT_NULL、所有栈内
 *     指针落在 [rsp, vma_top)；
 *   · 参数超限在写任何用户栈页之前拒绝；失败由调用方统一
 *     process_release_resources 回滚（预置页随 anon 宿主 refcount 归零释放）。 */
KURD_t process_build_initial_stack(process* p, const elf_image* img,
                                   const initial_stack_spec& spec,
                                   uint64_t* rsp_out);
