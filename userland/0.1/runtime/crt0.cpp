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

/* 入口 rsp 快照：_start 第一条指令保存，供 user_argc()/user_argv() 读取
 * Linux x86_64 初始栈（[rsp]=argc，随后 argv[]/NULL/envp[]/NULL/auxv）。
 * 只读使用；不改变栈布局/ABI，既有程序不调用本接口时行为不变。 */
extern "C" unsigned long user_entry_rsp = 0;

extern "C" int user_argc()
{
    if (user_entry_rsp == 0) return 0;
    const unsigned long argc = *(const unsigned long*)user_entry_rsp;
    if (argc > 1024) return 0;   /* 损坏/非初始栈视为无参数 */
    return (int)argc;
}

extern "C" const char* user_argv(int index)
{
    if (index < 0) return nullptr;
    const int argc = user_argc();
    if (index >= argc) return nullptr;
    const char* const* argv =
        (const char* const*)(user_entry_rsp + sizeof(unsigned long));
    return argv[index];
}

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
 * _start 只做三件事：保存入口 rsp、对齐栈、调 __user_start（兜底 ud2）。
 * 入口契约（user_elf_abi §2.5）：初始 RSP = stack_vbase + 16K - 16，
 * 已是 16 对齐；这里再 andq 一次，保证 SysV 调用约定成立
 * （call 之后被调方看到 rsp % 16 == 8）。
 * 入口 rsp 在 andq 之前存入 user_entry_rsp，供 user_argc/user_argv 读取
 * 内核按 Linux 契约压入的 argc/argv（见 include/user_runtime.h）。
 */
asm(
    ".section .text.start,\"ax\",@progbits\n"
    ".globl _start\n"
    ".type  _start,@function\n"
    "_start:\n"
    "    movq %rsp, user_entry_rsp(%rip)\n"
    "    andq $-16, %rsp\n"
    "    xorl %ebp, %ebp\n"
    "    call __user_start\n"
    "    ud2\n"
    ".size _start, . - _start\n"
    ".text\n");
