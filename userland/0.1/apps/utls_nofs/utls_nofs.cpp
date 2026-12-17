/*
 * userland/0.1/apps/utls_nofs/utls_nofs.cpp —— 0.1 TLS 负例 N1
 *
 * 目的（Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §4.2 的 N1）：
 *   把 FS base 显式清 0 后直接访问 %fs:0 —— 证明「%fs:0 的地址来自 MSR，
 *   而不是选择子的隐藏 base / 恒等映射」。
 *
 * W5 迁移（userland_runtime_wheels_draft.md §5.2 / §8-11 旧 app 按需迁移）：
 *   W5 起 0.1 runtime 的 _start 会在进入 user_main 前给主线程建立 TLS 块并
 *   设置非零 FS base（early mmap + ARCH_SET_FS）。因此本负例不能再假设
 *   「进 user_main 时 fs_base=0」，必须在开头显式
 *   arch_prctl(ARCH_SET_FS, 0) 把 base 清回 0，再读 %fs:0，才能保持原来的
 *   「base=0 时 %fs:0 触发 #PF 被斩杀」语义。
 *
 * 预期：SET_FS(0) 后 VA 0 不在本进程 AS 的任何 VMA 里 → ring3 #PF →
 *       异常路径斩杀该进程（uexec 打 kind=fault、无 exit=7），整机不 PANIC。
 *       SET_FS(0) 若失败则 exit(8) 明确报错。
 *
 * 若真的读回了一个值（说明 VA 0 被映射，或 base 不是 0），程序自己 exit(9)
 * —— 这不是通过，脚本判读时要求「被斩杀」而不是 exit。
 */

#include "user_runtime.h"
#include "user_tls.h"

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
    /* W5：先清掉 runtime 给主线程装的 TLS base，恢复本负例前提。 */
    if (user_arch_prctl(USER_ARCH_SET_FS, 0) != 0)
        user_exit(8);

    /* 不可达预期：VA 0 未映射 → #PF 斩杀。 */
    g_sink = read_fs0();
    user_exit(9);
}
