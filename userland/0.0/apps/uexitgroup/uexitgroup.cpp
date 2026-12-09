/*
 * userland/0.0/apps/uexitgroup/uexitgroup.cpp —— M2 exit_group 验收
 *
 * 覆盖 Docs/SparrowOS_user_call/console_ring_0_1_draft.md §16 M2「退出即输出」：
 *   write(1, "bye\n", 4) 整段接收后立刻 exit_group(7)；uexec 必须在收尸前
 *   回放这条 desc，reaper 记 exit=7。
 *
 * 退出码约定：7 = 全部通过；1 = write 未整段接收。
 */

#include "user_runtime.h"

enum : int
{
    EXIT_OK    = 7,
    EXIT_WRITE = 1,
};

/* 非空 .bss：v0.0.0 加载器拒绝 p_memsz == 0 的 RW 段。 */
static unsigned long g_touch[8];

extern "C" void user_main()
{
    g_touch[0] = 1;

    if (user_write(1, "bye\n", 4) != 4)
        user_exit(EXIT_WRITE);

    /* 单进程 / 单线程模型下与 exit(7) 同义，走内核 do_exit。 */
    user_exit_group(EXIT_OK);
}
