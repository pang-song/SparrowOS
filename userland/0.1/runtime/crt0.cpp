/*
 * userland/0.1/runtime/crt0.cpp —— 0.1 程序入口 _start 与统一启动/收尾编排
 *
 * W4（Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §4）：
 *   _start: andq $-16,%rsp -> call __user_start -> ud2
 *   __user_start:
 *     .preinit_array 正序 -> .init_array 正序 -> user_main()
 *     -> 记录返回值(无参 void user_main，正常返回=0) -> u_exit(ret)
 *   u_exit: __cxa_finalize(NULL) -> .fini_array 逆序 -> user_exit(status)
 * 裸 user_exit/user_exit_group 仍由 syscall_abi.cpp 直接 syscall（双轨）。
 */

#include "user_runtime.h"
#include "user_exit.h"
#include "user_tls_runtime.h"

/* ------------------------------------------------------------------ */
/* 3. 入口                                                             */
/* ------------------------------------------------------------------ */
extern "C" void (*__preinit_array_start[])();
extern "C" void (*__preinit_array_end[])();
extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

extern "C" void __user_start()
{
    /* W5：主线程 TLS 必须在任何 preinit/init 构造器之前就绪（§5.2）。
     * 早期 mmap 建块 → 拷贝 .tdata / 清零 .tbss → ARCH_SET_FS(TP)；
     * 失败由 user_tls_init_main 写 fd2 并 exit(127)，不静默继续。 */
    user_tls_init_main();

    for (void (**fn)() = __preinit_array_start; fn != __preinit_array_end;
         ++fn)
        (*fn)();

    for (void (**fn)() = __init_array_start; fn != __init_array_end; ++fn)
        (*fn)();

    user_main();

    /* user_main 保持无参 void 签名（§8-4 拍板），正常返回即成功 0；
     * 测试程序自己调用 user_exit(N) 时走裸退出，不回到这里。 */
    const int ret = 0;
    u_exit(ret);
}

/*
 * _start 只做三件事：对齐栈、调 __user_start、兜底 ud2。
 * 入口契约（user_elf_abi §2.5）：初始 RSP = stack_vbase + 16K - 16，
 * 已是 16 对齐；这里再 andq 一次，保证 SysV 调用约定成立
 * （call 之后被调方看到 rsp % 16 == 8）。
 * 入口 rsp 不保存：argc/argv/envp/auxv 本轮不做（§8-4 拍板），
 * 将来需要时在此处先 mov %rsp, __entry_rsp 再对齐。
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
