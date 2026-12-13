/*
 * userland/0.0/apps/upf_order/upf_order.cpp —— anon 预取 order 的 #PF A/B 探路
 *
 * 目的：给「每次缺页补 2^order 页」策略一个可复现的对照面。
 * 程序只做一件事：mmap 一段连续匿名内存，**每 4 KiB 只触碰首字节一次**，
 * 然后退出。页序连续、每页恰好一次首次触碰，所以：
 *
 *   · order=0（逐页补页）→ 用户态 #PF 次数 ≈ k_pages；
 *   · order=3（32 KiB 预取）→ 用户态 #PF 次数 ≈ k_pages / 8。
 *
 * 计数由 kshell 侧 `excstat` 的 vec14 user 字段提供（硬入口自增，不依赖日志）。
 * 用法（A/B 两臂）：
 *   ummu_order_max 0            # A：关预取
 *   excstat reset
 *   uexec /tests/upf_order 400000
 *   excstat                     # 读 [14] Page Fault user=N
 *   ummu_order_max 3            # B：32 KiB 预取
 *   excstat reset
 *   uexec /tests/upf_order 400000
 *   excstat
 *
 * 正确性同时验收（不靠外部工具）：
 *   · 每页首次读必须为 0（匿名零初始化，预取块里“搭便车”的页也必须为 0）；
 *   · 写一个页内标记后读回一致；
 *   · 回扫每页最后一个字节仍为 0，防止预取把相邻页写出界。
 *
 * 纪律：freestanding、无 libc/STL/TLS/FPU；所有访问走 volatile，避免 -O2 折叠。
 */

#include "user_runtime.h"

namespace {

constexpr unsigned long k_page  = 4096UL;
constexpr unsigned long k_pages = 8192UL;   /* 32 MiB：8 页一组时约 1024 次 #PF */

enum : int
{
    EXIT_MMAP    = 1,
    EXIT_NOT_ZERO = 2,
    EXIT_READBACK = 3,
    EXIT_TAIL    = 4,
};

}  /* namespace */

static volatile unsigned long g_sink;

extern "C" void user_main()
{
    constexpr unsigned long k_rw   = UABI_PROT_READ | UABI_PROT_WRITE;
    constexpr unsigned long k_anon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;

    const long map = user_mmap(nullptr, k_pages * k_page, k_rw, k_anon, -1, 0);
    if (map < 0)
        user_exit(EXIT_MMAP);

    unsigned char* region = (unsigned char*)map;
    if (((unsigned long)region & (k_page - 1UL)) != 0)
        user_exit(EXIT_MMAP);

    /* 第一轮：每页恰好一次首次触碰（读→写→读回），决定 #PF 次数。 */
    for (unsigned long i = 0; i < k_pages; ++i)
    {
        volatile unsigned char* p = region + i * k_page;
        if (*p != 0)
            user_exit(EXIT_NOT_ZERO);
        const unsigned char v = (unsigned char)(i & 0xFFUL);
        *p = v;
        if (*p != v)
            user_exit(EXIT_READBACK);
        g_sink = *p;
    }

    /* 第二轮：整段回扫末字节，验证预取没有越界写、块内其余页确实是 0。
     * 此时所有页都已映射，本轮回扫不应再产生新的 #PF。 */
    for (unsigned long i = 0; i < k_pages; ++i)
    {
        volatile unsigned char* p = region + i * k_page;
        if (p[k_page - 1] != 0)
            user_exit(EXIT_TAIL);
        g_sink = p[k_page - 1];
    }

    user_exit(0);
}
