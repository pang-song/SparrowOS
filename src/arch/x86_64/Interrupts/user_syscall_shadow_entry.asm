; ===================================================================
; user_syscall_shadow_entry.asm — class 1 SHADOW 系统调用的 priv_stack 降落地
;
; 定位：本 stub **不是被 call 出来的函数**，而是由 priv_ctx iret 落地的
;       「入口」。int 227 入口在 IF=0 临界区内把用户现场存进 task->uctx，
;       配置好 priv_ctx 后 atomic_load() 切到 task 的 priv_stack；这里只做
;       最后一次 ABI 转接，跳到影子业务函数。
;
; 入口约定（由 user_abi_cpp_enter_v2 的 class 1 分支保证，本 stub 不校验）：
;   · rsp = task->priv_stack 顶，**16 字节对齐**（栈顶向下留 64 字节）
;   · IF = 1（priv_ctx.rflags = INIT_DEFAULT_RFLAGS，影子内可被抢占）
;   · rdi = task*（影子业务第 1 参）
;   · rsi = 业务入口地址（user_syscall_shadow_main，noreturn）
;
; 职责边界：stub 只做 ABI 胶水，**不做任何判决**。业务函数按契约永不
;   返回；一旦违约返回，ud2 硬停，绝不带着半截现场去跑后面的随机字节。
;
; 栈对齐依据（SysV AMD64 ABI）与 ummu_fault_entry.asm 同段推导：
;   入口 rsp ≡ 0 (mod 16)。push rbp → rsp ≡ 8；add rsp,8 把它补回 ≡ 0，
;   于是 call rax 压入 8 字节返回地址后，callee 看到的 rsp ≡ 8 (mod 16)
;   —— 正是「被 call 的 C++ 函数入口」的法定对齐。
; ===================================================================

SECTION .text
bits 64

global user_syscall_shadow_entry
user_syscall_shadow_entry:
    cld                         ; DF 契约（宪法 §3.5）：priv_ctx iret 不经
                                ; 异常入口宏，必须在落地第一拍自己清 DF
    push rbp
    mov rbp, rsp
    add rsp, 8                  ; 栈对齐：见文件头「栈对齐依据」
    mov rax, rsi                ; 业务入口地址（rdi 已是 task*，原地不动）
    call rax                    ; 业务契约 noreturn
    ud2                         ; 违约返回 = 契约破裂，硬停在现场
