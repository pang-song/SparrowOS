/*
 * userland/0.0/apps/uwrite_big/uwrite_big.cpp —— M2 大写入验收
 *
 * 覆盖 Docs/SparrowOS_user_call/console_ring_0_1_draft.md §16 M2「大写入」：
 *   一次 write(1, buf, 20000) 必须返回 20000；内核把它拆成 3 条 desc
 *   （8192 / 8192 / 3616），seq 连续、内容逐字节正确。
 *
 * 程序侧**不打印逐字节**——输出由内核 uexec 回放的 hex 证明。这里只做
 * 「写满 20000 B + exit(7)」两件事，填缓冲区用确定性图样，方便人工对照 hex。
 *
 * 退出码约定：7 = 全部通过；1 = write 返回值不是 20000。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK    = 7,
    EXIT_WRITE = 1,
};

constexpr unsigned long BIG_BYTES = 20000;

/* 非空 .bss：v0.0.0 加载器拒绝 p_memsz == 0 的 RW 段（与 uwrite / nanosleep 同理）。
 * 这块也是本次大写入的缓冲区，天然是 .bss。 */
static unsigned char g_buf[BIG_BYTES];

extern "C" void user_main()
{
    /* 确定性图样：byte[i] = (i*37 + 11) & 0xff。 */
    for (unsigned long i = 0; i < BIG_BYTES; ++i)
        g_buf[i] = (unsigned char)((i * 37u + 11u) & 0xffu);

    long n = user_write(1, g_buf, BIG_BYTES);
    if (n != (long)BIG_BYTES)
        user_exit(EXIT_WRITE);

    user_exit(EXIT_OK);
}
