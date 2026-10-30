; ============================================================================
; entry.asm — panic.elf 入口 / GDT / 256 向量 IDT 桩
;
; 入口约定（蹦床 panic_trampoline 填好再 jmp 过来）：
;   rdi = bbs_pa（物理地址；经 arg1 窗口换算后读）
;   rsi = panic 世界物理访问窗口基址（MVP = 0 恒等）
;   rsp = bbs->panic_stack_top（蹦床已装好）
;   CR3 = panic_table 根
;
; 本文件只做三件事：
;   1. lgdt + 远跳重载 CS（kernel 的 GDT 在 panic_table 里不可译）
;   2. 装数据段选择子
;   3. call panic_main —— IDT 由 panic_main 第一条语句建好并 lidt
;      （门项需要 256 个桩的 64 位地址，用汇编静态构造要跨字段拼地址，
;       不如 C 侧逐项填；桩本身仍在这里，256 个全推向量号——这是纪律。）
; ============================================================================

BITS 64

global _panic_entry
global vec_stub_table
extern panic_main
extern panic_vec_demux_cpp

section .text
align 16
_panic_entry:
    ; ── GDT：null / 0x08 64-bit code / 0x10 data ──
    ; GDT 放在 .data（可写）：段寄存器重装会让 CPU 回写描述符的 Accessed 位，
    ; .rodata 只读映射下 mov ds 会直接 #PF(W=1)（实测：CR2=GDT+0x14）。
    lgdt [rel panic_gdtr]

    ; 远跳重载 CS（返回栈用 rsp = panic 栈，已由蹦床装好）
    push strict qword 0x08
    lea rax, [rel .cs_ok]
    push rax
    retfq
.cs_ok:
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

; ── 公共解复用：保存全部 GPR → 上下文指针交给 C（MVP：推完就停机）──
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

    mov rdi, rsp                 ; 指向 GPR 快照（与 pt_regs 同序）
    and rsp, -16
    call panic_vec_demux_cpp     ; [[noreturn]]：MVP 直接停机
.demux_hang:
    cli
    hlt
    jmp .demux_hang

; ── GDT（可写：段重装会回写 Accessed 位）──
section .data
align 8
panic_gdt:
    dq 0
panic_gdt_code:
    dq 0x00AF9B000000FFFF        ; present, DPL0, code, L=1, accessed=1
panic_gdt_data:
    dq 0x00CF93000000FFFF        ; present, DPL0, data, RW, accessed=1
panic_gdt_end:
panic_gdtr:
    dw panic_gdt_end - panic_gdt - 1
    dq panic_gdt

section .rodata
align 8
vec_stub_table:
%assign v 0
%rep 256
    dq panic_vec_stub_%+v
%assign v v+1
%endrep
