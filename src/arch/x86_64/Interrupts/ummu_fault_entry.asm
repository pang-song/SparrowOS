; ===================================================================
; ummu_fault_entry.asm — 懒 #PF upcall 的降落地（priv_stack 上的 asm 胶水）
;
; 定位：本 stub **不是被 call 出来的函数**，而是由 priv_ctx iret 落地的
;       「入口」。raw #PF body 已经把用户现场存进 task->uctx，并把 RSP0
;       栈切到 task 的 priv_stack；这里只是最后一次 ABI 转接。
;
; 入口约定（由 raw #PF body 保证，本 stub 不校验）：
;   · rsp = task->priv_stack 顶，**16 字节对齐**（RSP0 取出时已对齐）
;   · IF = 0（中断仍关着，判决由 handler 自己决定何时开）
;   · rdi = &t->pf_ctx（ummu_fault_ctx_t*，只读现场 + 归属链）
;   · rsi = handler 地址（ummu_fault_fn，noreturn）
;
; 职责边界：stub 只做 ABI 胶水，**不做任何判决** —— 是「重试用户指令」
;   还是「判死当前进程」全在 handler 里（契约见 ummu/fault.h）。
;   handler 按契约永不返回；一旦违约返回，这里 ud2 硬停，绝不带着
;   半截现场去跑后面的随机字节（静默损坏比 #UD 现场糟得多）。
;
; 栈对齐依据（SysV AMD64 ABI）：
;   入口 rsp ≡ 0 (mod 16)。push rbp → rsp ≡ 8；add rsp,8 把它补回 ≡ 0，
;   于是 call rax 压入 8 字节返回地址后，handler 看到的 rsp ≡ 8 (mod 16)
;   —— 正是「被 call 的 C++ 函数入口」的法定对齐（callee 视角 rsp+8 等于
;   16 对齐）。不这么补，handler 里的 movaps / xmm spill 会 #GP。
; ===================================================================

SECTION .text
bits 64

global ummu_fault_entry_stub
ummu_fault_entry_stub:
    cld                         ; DF 契约（宪法 §3.5）：priv_ctx iret 不经
                                ; 异常入口宏，必须在落地第一拍自己清 DF
    push rbp
    mov rbp, rsp
    add rsp, 8                  ; 栈对齐：见文件头「栈对齐依据」
    mov rax, rsi                ; handler 地址（rdi 已是 &t->pf_ctx，原地不动）
    call rax                    ; handler 契约 noreturn
    ud2                         ; 违约返回 = 契约破裂，硬停在现场
