/*
 * sparrowOS_user_space/apps/ufault/ufault.cpp —— v0.0.0.2 用户态异常斩杀验收
 *
 * 同一份源码按 UF_KIND 编成三个程序，各触发一种 ring3 硬件异常：
 *   1 → #PF：写一个未映射的用户地址（0xdead0000，低半区、无 VMA）
 *   2 → #UD：执行 ud2
 *   3 → #DE：div %rcx，rcx = 0
 *   4 → #GP：执行特权指令 cli（CPL=3 且 IOPL=0 时 #GP(0)）
 *
 * 期望行为（v0.0.0.2）：异常入口留证 → task 变 zombie → 调度器切走，
 * 整机不停；uexec 观察到 zombie 后收尸，串口打印 termination=kind=fault。
 * 程序自己永远走不到下面的 user_exit。
 */

#include "user_runtime.h"

#ifndef UF_KIND
#error "UF_KIND must be defined (1=#PF 2=#UD 3=#DE 4=#GP)"
#endif

/* 非空 .bss：严格 ABI 加载器拒绝 p_memsz == 0 的 PT_LOAD，而本程序没有任何
 * 可写数据。写一个字节保证 RW 段非空（不影响故障触发）。 */
static volatile unsigned long g_fault_probe[2];

extern "C" void user_main()
{
    g_fault_probe[0] = 0xC0FFEEUL;

#if UF_KIND == 1
    volatile unsigned long* bad = (volatile unsigned long*)0xdead0000UL;
    *bad = 0x1234UL;                 /* 未映射 → #PF */
#elif UF_KIND == 2
    asm volatile("ud2");             /* #UD */
#elif UF_KIND == 3
    asm volatile("mov $1, %%rax\n\t"
                 "xor %%rdx, %%rdx\n\t"
                 "xor %%rcx, %%rcx\n\t"
                 "div %%rcx"        /* %rcx = 0 → #DE */
                 ::: "rax", "rdx", "rcx");
#elif UF_KIND == 4
    /* CLI（0F FA）是 IOPL 敏感指令：CPL(3) > IOPL(0) → #GP(0)。
     * 注意别用 wbinvd 测这条：QEMU TCG 对 WBINVD 不做 CPL 检查，ring3 执行
     * 会静默变成 no-op（实测进程正常 exit(0)），不能当 #GP 用例。
     * cli 的 errcode = 0（不是段选择子错误）；内核对用户态 #GP 一律斩杀，
     * 所以这条指令不会真的改变本核 IF。 */
    asm volatile("cli");
#else
#error "bad UF_KIND"
#endif

    /* 不可达：异常已经让本进程变 zombie。真走到这里说明斩杀链路坏了。 */
    user_exit(0);
}
