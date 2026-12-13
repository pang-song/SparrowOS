#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/fault.h — #PF upcall 契约（唯一回调层；草案，未落地）
 *
 * 定位：缺页 handler 是 priv_ctx iret 的落点，不是被 `call` 出来的函数。
 *       raw #PF body 已经把用户现场存进 task->uctx，再从 RSP0 栈切到
 *       priv_stack；因此 handler 下面没有 raw body 的返回帧，
 *       **不能用返回值表达成功/失败**，也**不会返回**。
 *
 * handler 结尾只能落到两个 terminal 之一：
 *   · ummu_fault_resume_user()  —— 映射已建立，切回用户态重试故障指令；
 *   · ummu_fault_kill_current() —— 判决当前进程死刑，再切到下一个任务。
 *
 * 依赖方向：本头只前向声明 task / process / AddressSpace 等指针，
 *           不 include Scheduler / memory 头，避免与 UMMU 形成环。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include <abi/os_error_definitions.h>   /* KURD_t */

class task;
struct process;
class process_vm_table;
class AddressSpace;
struct ummu_interval_t;

/* 只读现场 + 归属链。raw body 已解析好；handler 自己操弄 interval/proxy/AS。 */
struct ummu_fault_ctx_t {
    /* ── 现场事实 ── */
    uint64_t vaddr;      /* CR2；故障线性地址 */
    uint64_t errcode;    /* 原始 #PF error code，不预解码；handler 自己拆位 */

    /* ── 归属链 ── */
    task*             t;         /* 当前用户任务（TCB；用户帧在 t->uctx） */
    process*          p;         /* 当前用户进程 PCB；ring3 缺页时非空 */
    process_vm_table* vm;        /* = p->vm（只读便捷） */
    AddressSpace*     as;        /* = vm->address_space（只读便捷） */
    ummu_interval_t*  interval;  /* vaddr 命中的 VMA；raw body 已保证 fault 非空 */
};

/* handler 契约：noreturn。成功/失败由 handler 自己调用 terminal helper 表达，
 * 不通过返回值。 */
using ummu_fault_fn = void (*)(const ummu_fault_ctx_t* ctx);

/* 成功：映射已建立，切回用户上下文重试故障指令（单条 iretq）。
 * 前置：不持任何锁；进入本函数后由它负责关中断、校验、atomic_load。 */
[[noreturn]] void ummu_fault_resume_user(const ummu_fault_ctx_t* ctx);

/* 失败：按 0.0.0.2 的终止语义（process.termination.kind=fault）收割当前进程，
 * 再切到下一个任务。why 只用于留证/日志，不参与控制流。 */
[[noreturn]] void ummu_fault_kill_current(const ummu_fault_ctx_t* ctx, KURD_t why);

/* 默认 interval handler：find_binding → chunk_load_or_found → ummu_chunk_map
 * → resume/kill。由 mmap / 文件 VMA 安装时写入 interval->fault；特殊 VMA
 * （如栈增长）可换成自己的实现。noreturn，失败经 ummu_fault_kill_current 表达。 */
[[noreturn]] void ummu_fault_default(const ummu_fault_ctx_t* ctx);

/* ── 测试专用故障注入（默认 -1 = 关）──────────────────────────────────────
 * page_index >= 0 时：若缺页地址在所属 VMA 内的页序号等于它，handler 在取页
 * 前直接判失败 → ummu_fault_kill_current（from_uctx 终止出口）。
 * 只由 kshell `ummu_inject` 设置/清除；生产路径永远 -1。页序号判据让注入
 * 只命中测试程序显式触碰的那一页，不会误伤栈的首页（各类 VMA 的 page 0）。
 * ──────────────────────────────────────────────────────────────────────── */
void    ummu_fault_inject_set(int32_t page_index);
int32_t ummu_fault_inject_get();

/* x86 #PF error code 便捷解码（handler 按需使用，不强制）。 */
inline bool ummu_pf_is_present(uint64_t e) { return (e & (1ull << 0)) != 0; }
inline bool ummu_pf_is_write(uint64_t e)   { return (e & (1ull << 1)) != 0; }
inline bool ummu_pf_is_user(uint64_t e)    { return (e & (1ull << 2)) != 0; }
inline bool ummu_pf_is_rsvd(uint64_t e)    { return (e & (1ull << 3)) != 0; }
inline bool ummu_pf_is_ifetch(uint64_t e)  { return (e & (1ull << 4)) != 0; }
