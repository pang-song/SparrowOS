/*
 * userland/0.1/apps/utls_nofs/utls_nofs.cpp —— 0.1 TLS 负例 N1
 *
 * 目的（Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §4.2 的 N1）：
 *   不调用 arch_prctl，直接访问 %fs:0 —— 证明「%fs:0 的地址来自 MSR，而不是
 *   选择子的隐藏 base / 恒等映射」。
 *
 * 预期：首次切入的用户任务 fs_base = 0（user_task_init + tls::switch_in），
 *       VA 0 不在本进程 AS 的任何 VMA 里 → ring3 #PF → 异常路径斩杀该进程
 *       （uexec 打 kind=fault、无 exit=7），整机不 PANIC。
 *
 * 若真的读回了一个值（说明 VA 0 被映射，或 base 不是 0），程序自己 exit(9)
 * —— 这不是通过，脚本判读时要求「被斩杀」而不是 exit。
 */

#include "user_runtime.h"

namespace {

inline unsigned long read_fs0()
{
    unsigned long v;
    asm volatile("movq %%fs:0, %0" : "=r"(v) : : "memory");
    return v;
}

volatile unsigned long g_sink;

}  // namespace

void user_main()
{
    /* 不可达预期：VA 0 未映射 → #PF 斩杀。 */
    g_sink = read_fs0();
    user_exit(9);
}
