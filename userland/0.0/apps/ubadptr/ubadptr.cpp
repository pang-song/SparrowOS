/*
 * userland/0.0/apps/ubadptr/ubadptr.cpp —— M2 野指针验收
 *
 * 覆盖 Docs/SparrowOS_user_call/console_ring_0_1_draft.md §16 M2「野指针」：
 *   write(1, 0xdeadbeef, 16) 必须返回 -EFAULT（§4 用户内存安全读写生效），
 *   且**不触发 PANIC**。程序自身随后 exit(7)。
 *
 * 退出码约定：7 = 全部通过；1 = 野指针写入未返回 -EFAULT。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK   = 7,
    EXIT_FAULT = 1,
};

/* 非空 .bss：v0.0.0 加载器拒绝 p_memsz == 0 的 RW 段。 */
static unsigned long g_touch[8];

extern "C" void user_main()
{
    g_touch[0] = 1;

    const void* bad = (const void*)0xdeadbeefULL;
    long n = user_write(1, bad, 16);
    if (n != -EFAULT_V)
        user_exit(EXIT_FAULT);

    user_exit(EXIT_OK);
}
