SECTION .text
global idt_style_load
extern sched_commit_publish      ; [FIX-H1] 由 per_processor_scheduler.cpp 提供（extern "C"）
bits 64
%define kthread_call_ivec 226
%define KTHREAD_CALL_EXIT   0
%define KTHREAD_CALL_SLEEP  1
%define KTHREAD_CALL_YIELD  2
%define KTHREAD_CALL_WAIT   3
%define KTHREAD_CALL_BLOCK  4
%define KTHREAD_CALL_BLOCK_QUEUE  5
%define KTHREAD_CALL_BLOCK_QUEUE_IF_EQUAL  6
%define KTHREAD_CALL_BLOCK_IF_EQUAL  7
idt_style_load:
    ;这里还要根据特权级是不是ring 3进行swapgs
    mov rsp, rdi
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    pop rbp  
    add rsp, 8
    iretq
global fred_uctx_load
fred_uctx_load:
    mov rsp, rdi
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    pop rbp  
    eretu
    ud2
global fred_pctx_load
fred_pctx_load:
    mov rsp, rdi
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    pop rbp  
    erets
    ud2
global allkthread_true_enter
allkthread_true_enter:
    push rbp ;这一瞬间保证rsp%64==0
    mov rbp, rsp
    add rsp, 8 ;必须加上这个保证rsp%16==0
    mov rax, rdi
    mov rdi, rsi
    mov rsi, rdx
    mov rdx, rcx
    mov rcx, r8
    mov r8, r9
    call rax
    mov rdi, rax
    mov rax, KTHREAD_CALL_EXIT
    int kthread_call_ivec
    ud2

%macro KTREAD_CALL_TEMPLATE 1
mov rax, %1
int kthread_call_ivec
ret 
nop
%endmacro

global kthread_yield
kthread_yield:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_YIELD


global kthread_exit
kthread_exit:
    mov rax, KTHREAD_CALL_EXIT
    int kthread_call_ivec
    ud2


global kthread_self_blocked
kthread_self_blocked:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_BLOCK

global kthread_sleep
kthread_sleep:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_SLEEP

global kthread_wait_truly_wait
kthread_wait_truly_wait:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_WAIT


global block_queue
block_queue:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_BLOCK_QUEUE


; 旧句柄版：arg0 = bq_id_t（经全局容器查表）。待句柄系统退役后随 6 号一并删除。
global block_if_equal_byqid
block_if_equal_byqid:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_BLOCK_QUEUE_IF_EQUAL

; 指针版：arg0 = Ktemplats::locked_list<task*>*，第 4 参 wait_type。
; 本模板只置 rax=调用号后 int 226，参数寄存器原样进入帧（第 4 参 rcx，
; x64_standard_context_v2 布局与 vec_demux_common 压栈序一致）。
global block_if_equal
block_if_equal:
KTREAD_CALL_TEMPLATE KTHREAD_CALL_BLOCK_IF_EQUAL

global gs_offsetptr_dumper
gs_offsetptr_dumper:
    rdgsbase rax
    add rax, rdi
    ret
global common_idle
common_idle:
.loop_idle:
    sti
    hlt
    mov rax, KTHREAD_CALL_YIELD
    int kthread_call_ivec
    jmp .loop_idle

; ─────────────────────────────────────────────────────────────────────────────
; [FIX-H1] sched_commit_and_iret —— 在静态提交栈上完成发布，再从静态帧 iretq
;
; C 侧约定（详见 Docs/Debug/sched_handoff_commit_fix_draft.md）：
;   rdi = &sched_commit_area（frame 是首字段 ⇒ &area 即帧指针）
;   rsi = 静态提交栈顶（16 字节对齐）
;   调用前已 cli；本函数不返回。
;
; 为什么必须这样：旧实现发布之后仍会 call atomic_load_from —— call 压返回地址、
; 被调用者把入参溢出到 -0x8(%rbp)，全都写在 prev 的栈上；样本 fx004/005/007/008
; 的 atomic_load_from 正是把这些槽重载成 0/野值（CR2=0xf0/0x5d2b361/0x1d71）。
; 本 stub 用 mov rsp 一次切断旧栈，之后旧栈只剩读语义（frame 在静态区）。
; ─────────────────────────────────────────────────────────────────────────────
global sched_commit_and_iret
sched_commit_and_iret:
    mov r12, rdi            ; r12 = area（= &frame）；callee-saved，跨 call 保留
    mov rsp, rsi            ; ① 切到静态提交栈：此后旧栈不再被任何指令触碰
    xor rbp, rbp            ; 切断旧栈帧链（避免误从旧栈回溯/取局部）
    mov rdi, r12
    call sched_commit_publish   ; ② 在静态栈上发布（登记换人/补投/清 leaving+门）
    mov rsp, r12            ; ③ rsp = &area->frame（静态区）
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    pop rbp
    add rsp, 8              ; 与 idt_style_load 的帧布局一致（core_ctx 首 8 字节是 vec/errcode）
    iretq                   ; ④ RFLAGS 来自帧 ⇒ IF 在这里恢复



