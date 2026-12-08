/*
 * userland/0.0/apps/ufault_prot/ufault_prot.cpp —— mprotect 只读保护负例
 *
 * 预期（配合内核 0.0.2 mprotect）：
 *   1. mmap 1 页匿名 RW → 写入成功；
 *   2. mprotect(R) → 读成功；
 *   3. 再向该页写一个字节 → 用户态写只读页 → #PF（向量 14，
 *      errcode 带 P=1 / W=1 / US=1）。
 *
 * 内核应把本进程斩杀成 zombie（uexec 打印 termination=kind=fault），
 * 整机继续运行。程序自己永远走不到 user_exit，因此**不会** exit(7)。
 *
 * 任何一步的 mmap / mprotect 提前返回负值，说明前置链路坏了，此时
 * 用 EXIT_PREREQ 退出（而不是等 #PF），便于和「保护生效」区分。
 */

#include "user_runtime.h"

/* 非空 .bss：check_elf.sh 拒绝 MemSiz == 0 的 RW PT_LOAD。 */
static volatile unsigned long g_probe[2];

enum : int
{
    EXIT_PREREQ = 1,   /* mmap / mprotect 没成功，负例前提不成立 */
};

extern "C" void user_main()
{
    g_probe[0] = 0x5A5AUL;

    constexpr unsigned long k_page = 4096UL;
    constexpr unsigned long k_anon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;
    constexpr unsigned long k_rw   = UABI_PROT_READ | UABI_PROT_WRITE;

    long map = user_mmap(nullptr, k_page, k_rw, k_anon, -1, 0);
    if (map < 0)
        user_exit(EXIT_PREREQ);

    volatile unsigned char* p = (volatile unsigned char*)map;
    p[0] = 0x11;
    if (p[0] != 0x11)
        user_exit(EXIT_PREREQ);

    if (user_mprotect((void*)map, k_page, UABI_PROT_READ) != 0)
        user_exit(EXIT_PREREQ);

    /* 只读页上的读仍然合法。 */
    if (p[0] != 0x11)
        user_exit(EXIT_PREREQ);

    /* 这一步必须触发 #PF：写只读页。 */
    p[0] = 0x22;

    /* 不可达：保护生效时进程已被斩杀。走到这里说明 mprotect 没落地。 */
    user_exit(0);
}
