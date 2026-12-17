/*
 * userland/0.1/runtime/crt0.cpp —— 0.1 程序入口 _start 与早期启动编排
 *
 * W1 先把 0.0 runtime.cpp 的旧 _start 原样迁入 0.1 自有 runtime；
 * W4 再在这里升级统一 _start（preinit/init -> user_main -> atexit/fini -> exit）。
 */

#include "user_runtime.h"

/* ------------------------------------------------------------------ */
/* 3. 入口                                                             */
/* ------------------------------------------------------------------ */
extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

extern "C" void __user_start()
{
    for (void (**fn)() = __init_array_start; fn != __init_array_end; ++fn)
        (*fn)();

    user_main();

    /* user_main 正常返回 = 成功；测试程序自己 exit(N) 时走不到这里。 */
    user_exit(0);
}

/*
 * _start 只做三件事：对齐栈、调 __user_start、兜底 ud2。
 * 入口契约（user_elf_abi §2.5）：初始 RSP = stack_vbase + 16K - 16，
 * 已是 16 对齐；这里再 andq 一次，保证 SysV 调用约定成立
 * （call 之后被调方看到 rsp % 16 == 8）。
 */
asm(
    ".section .text.start,\"ax\",@progbits\n"
    ".globl _start\n"
    ".type  _start,@function\n"
    "_start:\n"
    "    andq $-16, %rsp\n"
    "    xorl %ebp, %ebp\n"
    "    call __user_start\n"
    "    ud2\n"
    ".size _start, . - _start\n"
    ".text\n");
