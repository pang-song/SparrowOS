/*
 * userland/0.0/apps/uwrite_flood/uwrite_flood.cpp —— M3.2 环满阻塞验收
 *
 * 覆盖 Docs/SparrowOS_user_call/console_ring_0_1_draft.md §6（环满阻塞 / 唤醒）：
 *   连续 300 次 write(1, "x", 1)。环深度只有 256，因此写者必然在中途遇到满环，
 *   进入 waiters 等待队列；kshell `uexec` 每轮 drain 让出槽后把它唤醒继续。
 *
 * 期望串口锚点：
 *   · stat stdout:writes=300 bytes=300
 *   · sh=300（每次 write 走一次影子入口）
 *   · stat_blocks 非 0（writer 真的被环满挡住过；取决于调度时序）
 *
 * 退出码约定：7 = 300 次全部整段返回 1；1 = 某次 write 返回值不是 1。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK   = 7,
    EXIT_W    = 1,
};

/* 非空 .bss：v0.0.0 加载器拒绝 p_memsz == 0 的 RW 段。 */
static unsigned long g_touch[8];

extern "C" void user_main()
{
    g_touch[0] = 1;

    for (int i = 0; i < 300; ++i) {
        if (user_write(1, "x", 1) != 1)
            user_exit(EXIT_W);
    }

    user_exit(EXIT_OK);
}
