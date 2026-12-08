/*
 * userland/0.1/apps/ufpu_mf/ufpu_mf.cpp —— x87 未屏蔽异常斩杀验收（#MF / vec16）
 *
 * 行为（Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §3）：
 *   1. 先用一条正常 SSE 乘法触发首次 #NM，把 xstate 区分配出来
 *      —— 把「懒分配」与「异常斩杀」两个现场分开，失败时指向明确；
 *   2. fnclex 清 x87 异常状态，读控制字并把 IM/ZM 屏蔽位清掉（fldcw）；
 *   3. 1.0 / 0.0 → x87 divide-by-zero → #MF。
 *
 * 期望：内核 #MF(16) ring3 处理器把本进程斩杀（kind=fault vec=16），
 * 整机不停、无 PANIC。程序永远走不到 user_exit(99)。
 *
 * 为什么同时清 IM：路线的说法是「清 IM 位」，而 1/0 触发的是 ZE（bit2）。
 * 两位都清掉，既覆盖除零也覆盖可能的 0/0（invalid）形态，避免依赖
 * 具体生成的是哪一条异常——判据仍是「未屏蔽异常 → vec16 斩杀」。
 *
 * 纪律：无 libc/printf；只用 runtime 的 user_exit。
 */

#include "user_runtime.h"

namespace {

/* 非空 .bss：严格 ABI 自检拒绝 p_memsz == 0 的 RW PT_LOAD。 */
volatile unsigned long g_bss_probe[2];

/* x87 CW 位（SDM Vol 1 §8.1.5）：
 *   bit0 IM（invalid） bit2 ZM（divide-by-zero） bit3 OM bit4 UM bit5 PM
 *   bit1 DM（denormal）
 * 默认 0x037F = 屏蔽位全 1。 */
constexpr unsigned short kMaskZM = 0x0004u;
constexpr unsigned short kMaskIM = 0x0001u;

}  /* namespace */

extern "C" void user_main()
{
    g_bss_probe[0] = 1;

    /* 1. 先制造一次「已分配」现场：正常的 SSE 乘法（volatile 防止折叠）。 */
    volatile double warm = 1.5;
    warm = warm * 2.0;
    if (warm != 3.0)
        user_exit(98);

    /* 2. 清 x87 状态 → 读 CW → 清 IM/ZM 屏蔽位 → 写回。 */
    unsigned short cw;
    asm volatile("fnclex\n\t"
                 "fnstcw %0"
                 : "=m"(cw));
    cw = (unsigned short)(cw & ~(kMaskIM | kMaskZM));
    asm volatile("fldcw %0"
                 :
                 : "m"(cw)
                 : "memory");

    /* 3. st0=0.0(st 顶)、st1=1.0；要算 st1 / st0 = 1/0。
     *
     * ⚠ GAS 的 x87 除法助记符与 Intel 文档的直觉相反：
     *   fdivp  → DE F1，实测算的是 0/1（不触发）；
     *   fdivrp → DE F9，实测算的是 1/0（触发 ZE）。
     * 这里必须用 fdivrp 才制造除零；写成 fdivp 会静默得到 0 并 exit(99)
     * （2026-12-09 KVM 实测）。
     * 未屏蔽 → #MF，进程被内核斩杀。若内核漏了掩码处理，这里会得到
     * +inf 并继续往下走，用 exit(99) 作为「没有被斩杀」的标志。 */
    asm volatile("fld1\n\t"
                 "fldz\n\t"
                 "fdivrp\n\t"
                 "fstp %%st(0)"
                 :
                 :
                 : "memory");

    user_exit(99);
}
