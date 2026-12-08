/*
 * userland/0.1/apps/ufpu_xm/ufpu_xm.cpp —— SSE 未屏蔽异常斩杀验收（#XM / vec19）
 *
 * 行为（Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §3）：
 *   1. 先用一条正常 SSE 乘法触发首次 #NM，确保 xstate 区已分配；
 *   2. stmxcsr 读 MXCSR，清掉 ZM(bit9) 与 IM(bit7) 屏蔽位，ldmxcsr 写回；
 *   3. volatile 0.0 / 0.0 → SSE invalid-operation，未屏蔽 → #XM。
 *
 * 期望：内核 #XM(19) ring3 处理器把本进程斩杀（kind=fault vec=19），
 * 整机不停、无 PANIC。程序永远走不到 user_exit(99)。
 *
 * 与 roadmap 的差异（实测口径）：0.0/0.0 触发的是 IE（invalid-operation），
 * 不是 ZE（divide-by-zero）。所以除 ZM 外必须同时清 IM，否则默认屏蔽下
 * 根本不会产生 #XM。判据仍是「未屏蔽 SSE 异常 → vec19 斩杀」。
 *
 * 纪律：无 libc/printf；只用 runtime 的 user_exit。
 */

#include "user_runtime.h"

namespace {

/* 非空 .bss：严格 ABI 自检拒绝 p_memsz == 0 的 RW PT_LOAD。 */
volatile unsigned long g_bss_probe[2];

/* MXCSR 屏蔽位（SDM Vol 1 §10.2.3）：
 *   bit7 IM  bit8 DM  bit9 ZM  bit10 OM  bit11 UM  bit12 PM
 * 默认 0x1F80 = 全屏蔽。 */
constexpr unsigned int kMxcsrZM = 1u << 9;
constexpr unsigned int kMxcsrIM = 1u << 7;

}  /* namespace */

extern "C" void user_main()
{
    g_bss_probe[0] = 1;

    /* 1. 先制造一次「已分配」现场：正常的 SSE 乘法（volatile 防止折叠）。 */
    volatile double warm = 1.5;
    warm = warm * 2.0;
    if (warm != 3.0)
        user_exit(98);

    /* 2. 清 ZM/IM 屏蔽位。 */
    unsigned int mxcsr;
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    mxcsr &= ~(kMxcsrZM | kMxcsrIM);
    asm volatile("ldmxcsr %0"
                 :
                 : "m"(mxcsr)
                 : "memory");

    /* 3. volatile 0.0 / 0.0 → divsd，未屏蔽 IE → #XM。
     * 若内核漏了掩码处理，结果是 NaN 并继续，用 exit(99) 标记「没被斩杀」。 */
    volatile double zero_a = 0.0;
    volatile double zero_b = 0.0;
    volatile double sink = zero_a / zero_b;

    user_exit((sink == sink) ? 99 : 98);
}
