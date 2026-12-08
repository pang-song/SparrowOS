/*
 * userland/0.0/apps/ufault_hole/ufault_hole.cpp —— 部分 munmap 空洞负例
 *
 * 预期（配合内核 0.0.2 部分 munmap / binding 子窗口）：
 *   1. mmap 2 页匿名 RW；
 *   2. munmap 第 2 页（addr + 4 KiB，长度 4 KiB）成功返回 0；
 *   3. 写第 2 页 → 该 VA 已不在任何 VMA 里 → #PF（向量 14，
 *      errcode P=0，即「不存在」而非「权限不足」）。
 *
 * 内核应把本进程斩杀成 zombie（uexec 打印 termination=kind=fault），
 * 整机继续运行。程序自己永远走不到 user_exit，因此**不会** exit(7)。
 *
 * 前置失败用 EXIT_PREREQ 退出，便于和「空洞真的挖出来了」区分。
 */

#include "user_runtime.h"

/* 非空 .bss：check_elf.sh 拒绝 MemSiz == 0 的 RW PT_LOAD。 */
static volatile unsigned long g_probe[2];

enum : int
{
    EXIT_PREREQ = 1,   /* mmap / munmap 没成功，负例前提不成立 */
};

extern "C" void user_main()
{
    g_probe[0] = 0xA5A5UL;

    constexpr unsigned long k_page = 4096UL;
    constexpr unsigned long k_anon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;
    constexpr unsigned long k_rw   = UABI_PROT_READ | UABI_PROT_WRITE;

    long map = user_mmap(nullptr, 2UL * k_page, k_rw, k_anon, -1, 0);
    if (map < 0)
        user_exit(EXIT_PREREQ);

    unsigned char* base = (unsigned char*)map;

    /* 第 1 页仍可用（顺带证明映射本体活着）。 */
    volatile unsigned char* p0 = base;
    p0[0] = 0x33;
    if (p0[0] != 0x33)
        user_exit(EXIT_PREREQ);

    /* 挖掉第 2 页。 */
    if (user_munmap(base + k_page, k_page) != 0)
        user_exit(EXIT_PREREQ);

    /* 这一步必须触发 #PF：访问已被 munmap 的页。 */
    volatile unsigned char* hole = base + k_page;
    hole[0] = 0x44;

    /* 不可达：空洞生效时进程已被斩杀。走到这里说明部分 munmap 没落地。 */
    user_exit(0);
}
