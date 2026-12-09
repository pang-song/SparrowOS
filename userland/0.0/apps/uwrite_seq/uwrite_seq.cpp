/*
 * userland/0.0/apps/uwrite_seq/uwrite_seq.cpp —— M2 连续写入验收
 *
 * 覆盖 Docs/SparrowOS_user_call/console_ring_0_1_draft.md §16 M2：
 *   三次独立 write 到 fd1（"A" / "BC" / "DEF"，长度 1/2/3），各自整段接收。
 *   用于验证每环 seq 递增 0,1,2 且回放顺序与写入一致。
 *
 * 退出码约定：7 = 全部通过；1/2/3 = 第 1/2/3 次写失败。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK  = 7,
    EXIT_W1  = 1,
    EXIT_W2  = 2,
    EXIT_W3  = 3,
};

/* 非空 .bss：v0.0.0 加载器拒绝 p_memsz == 0 的 RW 段。 */
static unsigned long g_touch[8];

extern "C" void user_main()
{
    g_touch[0] = 1;

    if (user_write(1, "A", 1) != 1)
        user_exit(EXIT_W1);

    if (user_write(1, "BC", 2) != 2)
        user_exit(EXIT_W2);

    if (user_write(1, "DEF", 3) != 3)
        user_exit(EXIT_W3);

    user_exit(EXIT_OK);
}
