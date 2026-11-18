; ============================================================================
; entry.asm — panic.elf 入口 / 256 向量 IDT 桩
;
; 入口约定（蹦床 panic_trampoline 填好再 jmp 过来）：
;   rdi = bbs 的 panic 世界 VA = 物理访问窗基址 + bbs_pa（**唯一**参数 arg0）
;   rsp = bbs->panic_stack_top（蹦床已装好；= panic.ld .stack 段的高地址端）
;   CR3 = panic_table 根
;
; 窗基址不再是独立参数：panic.elf 从 arg0 处的 bbs 里读出
; bbs->panic_img_paddr_access_window.vbase()（自指引导，详见 main.cpp），
; 因此 rsi 不参与约定；panic 世界也没有低端恒等窗（只有蹦床页）。
;
; 本文件做四件事：
;   1. lgdt（表本身在 C 侧，用 kernel 的 x64_gdtentry 常量拼）+ 远跳重载 CS
;      —— kernel 的 GDT 在 panic_table 里不可译，必须换成 panic 自己的；
;   2. 装数据段选择子；
;   3. call panic_stage1 —— 用**起始小栈**做环境准备（IDT/GDT/bbs/串口/页框
;      账本/堆/MMU 重建），返回"大业务栈的进入 RSP"（0 = 没有大栈）；
;   4. 有返回值就切栈（**全程序唯一一次切栈**，借鉴 kernel_entry.asm 的
;      ap_bootstrap_init 返回新 RSP 的写法），然后 call panic_stage2 ——
;      大业务（时间源/NVMe/RavenFS/屏幕/遗言），[[noreturn]]。
;
; 为什么切栈必须在这里而不是某个 C++ 函数里：C++ 帧、返回地址、异常帧
; （panic_vec_common 按当前 RSP 压 GPR）都对"栈被换掉"一无所知；语言层面
; 换 RSP 等于让编译器对局部变量位置的所有假设失效。汇编切栈则等价于一次
; 全新的调用入口：旧栈帧已经在 stage1 返回时全部弹掉，rbx（callee-saved）
; 带着 bbs_va 直接进 stage2。
;
; 本文件【不】定义 GDT 内容：那是 x64_gdtentry 的活，C 侧 g_panic_gdt 才是唯一
; 真源（含 kspace_CS_entry / kspace_DS_SS_entry 的位域与 Accessed 位）。
; ============================================================================

BITS 64

global _panic_entry
global vec_stub_table
extern panic_stage1
extern panic_stage2
extern panic_vec_demux_cpp
extern panic_gdtr                  ; GDTR（C 侧 panic_gdtr，指向 g_panic_gdt）

section .text
align 16
_panic_entry:
    cld                              ; panic 世界从 DF=0 起步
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

    ; bbs_va 跨两次 call 保存：rbx 是 SysV 的 callee-saved 寄存器，
    ; panic_stage1 的代码生成必须原样保留它。
    mov rbx, rdi

    and rsp, -16
    call panic_stage1              ; ← 起始小栈：环境准备
    test rax, rax
    jz .no_big_stack

    mov rsp, rax                   ; ← 唯一一次切栈：进入大业务栈
    xor rbp, rbp                   ;   栈底帧清零，展开器到此为止

.no_big_stack:
    mov rdi, rbx
    and rsp, -16
    call panic_stage2              ; ← [[noreturn]]：时间源/NVMe/RavenFS/屏幕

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
    ; DF 契约：memmove 重叠路径会临时 std；panic 世界的 IDT 入口同样
    ; 必须先把 DF 清掉（与 kernel 侧入口一致）。
    cld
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
