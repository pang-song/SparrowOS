/*
 * userland/0.0/apps/uwrite/uwrite.cpp —— v0.1 console-ring 验收程序
 *
 * 覆盖 Docs/SparrowOS_user_call/console_ring_0_1_draft.md §12.1 的最小一条：
 *   1. write(1, "hello\n", 6) 返回 6（stdout 环）；
 *   2. write(2, "oops\n",  5) 返回 5（stderr 环）；
 *   3. write(3, ...) 返回 -EBADF（非法 fd 不被吞成短写）；
 *   4. exit(7)。
 *
 * 退出码约定（reaper 记录 / 串口日志可见）：
 *   7 = 全部通过；1 = stdout 写失败；2 = stderr 写失败；3 = 非法 fd 未返回 EBADF。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK        = 7,
    EXIT_STDOUT    = 1,
    EXIT_STDERR    = 2,
    EXIT_BADFD     = 3,
};

/* constexpr：落在 .rodata，不需运行时构造。长度写死，避免 sizeof-1 噪音。 */
constexpr char msg[] = "hello\n";
constexpr char err[] = "oops\n";

/* 非空 .bss：v0.0.0 加载器拒绝 p_memsz == 0 的 RW 段（与 nanosleep 同理）。
 * 本程序无其它可写数据，留一个探针把 RW PT_LOAD 撑起来；user_main 顺手写一下，
 * 防止优化档把它打成未引用。 */
static unsigned long g_touch[8];

extern "C" void user_main()
{
    g_touch[0] = 1;

    /* 1) stdout：必须整段接收（short write 视为失败）。 */
    if (user_write(1, msg, 6) != 6)
        user_exit(EXIT_STDOUT);

    /* 2) stderr：独立环，必须整段接收。 */
    if (user_write(2, err, 5) != 5)
        user_exit(EXIT_STDERR);

    /* 3) 非法 fd：必须返回 -EBADF，而不是 0 / 正数 / -EFAULT。 */
    if (user_write(3, msg, 6) != -EBADF_V)
        user_exit(EXIT_BADFD);

    user_exit(EXIT_OK);
}
