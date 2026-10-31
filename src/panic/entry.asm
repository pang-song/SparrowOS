; ============================================================================
; entry.asm — panic.elf 入口 / 256 向量 IDT 桩
;
; 入口约定（蹦床 panic_trampoline 填好再 jmp 过来）：
;   rdi = bbs 的 panic 世界 VA = 物理访问窗基址 + bbs_pa（**唯一**参数 arg0）
;   rsp = bbs->panic_stack_top（蹦床已装好）
;   CR3 = panic_table 根
;
; 窗基址不再是独立参数：panic.elf 从 arg0 处的 bbs 里读出
; bbs->panic_img_paddr_access_window.vbase()（自指引导，详见 main.cpp），
; 因此 rsi 不参与约定；panic 世界也没有低端恒等窗（只有蹦床页）。
;
; 本文件只做三件事：
;   1. lgdt（表本身在 C 侧，用 kernel 的 x64_gdtentry 常量拼）+ 远跳重载 CS
;      —— kernel 的 GDT 在 panic_table 里不可译，必须换成 panic 自己的；
;   2. 装数据段选择子；
;   3. call panic_main —— IDT 由 panic_main 第一条语句用 IDTEntry 逐项填好并 lidt
;      （门项要把 256 个桩的 64 位地址拆进 offset_low/mid/high，C 侧按字段名
;       写比汇编拼位域可读得多；桩本身仍在这里，256 个全推向量号——这是纪律）。
;
; 本文件【不】定义 GDT 内容：那是 x64_gdtentry 的活，C 侧 g_panic_gdt 才是唯一
; 真源（含 kspace_CS_entry / kspace_DS_SS_entry 的位域与 Accessed 位）。
; ============================================================================

BITS 64

global _panic_entry
global vec_stub_table
extern panic_main
extern panic_vec_demux_cpp
extern panic_gdtr                  ; GDTR（C 侧 panic_gdtr，指向 g_panic_gdt）

section .text
align 16
_panic_entry:
    ; GDTR 由 C 侧给出：limit = 3*8-1，base = &g_panic_gdt[0]
    ; （表在 .data，可写：段寄存器重装会让 CPU 回写描述符的 Accessed 位，
    ;   只读映射下 mov ds 会直接 #PF(W=1) —— 2026-10-30 TCG 实测。）
    lgdt [rel panic_gdtr]

    ; 远跳重载 CS（0x08 = GDT[1] kspace_CS_entry）
    push strict qword 0x08
    lea rax, [rel .cs_ok]
    push rax
    retfq
.cs_ok:
    ; 0x10 = GDT[2] kspace_DS_SS_entry
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax

    and rsp, -16
    call panic_main

.hang:
    cli
    hlt
    jmp .hang

; ── 256 个统一入口桩：push 向量号 + jmp 公共解复用（每桩恰好 16B）──
%assign v 0
%rep 256
global panic_vec_stub_%+v
panic_vec_stub_%+v:
    push strict qword v
    jmp strict near panic_vec_common
    times 6 nop
%assign v v+1
%endrep

; ── 公共解复用：按内核 x64_standard_context_v2 的字段顺序压 GPR ──
; 压栈顺序（先压的被放在高地址）：rbp → r15 … → rax，压完后 rsp 正好指向
; rax，即结构体首字段；rbp 之后紧跟硬件压的 iret（rip/cs/rflags/rsp/ss），
; 与 core_ctx.idtctx 对齐。向量号已由桩压在 iret 之前 = core_ctx.num。
panic_vec_common:
    push rbp
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rdi, rsp                 ; 指向 x64_standard_context_v2 帧
    and rsp, -16
    call panic_vec_demux_cpp     ; [[noreturn]]：MVP 直接停机
.demux_hang:
    cli
    hlt
    jmp .demux_hang

; ── 桩地址表（256 项，顺序 = 向量号；C 侧 panic_idt_init 消费）──
section .rodata
align 8
vec_stub_table:
%assign v 0
%rep 256
    dq panic_vec_stub_%+v
%assign v v+1
%endrep
