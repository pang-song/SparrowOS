bits 64
%pragma limit rep 2000000
global bsp_init_gdt_descriptor
global bsp_init_idtr
global bsp_init_idt_entries
extern __init_stack_end
extern init_main
extern wrmsr_func
global _init_entry
global shift_kernel
; 256 个统一入口桩的地址表（Sysdef_exception_entries.asm，顺序 = 向量号）
extern vec_stub_table
section .data
; ── 初始化阶段 GDT（过渡用；phase 4.5 C 代码加载 proper GDT+TSS）──
; 索引 0: Null
; 索引 1 (K_cs_idx): 64-bit 内核代码段, selector 0x8
;    access = p(1), dpl(00), s(1), type(1001=execute_only) = 10011001b = 0x99
;    flags = limit1(1111), avl(0), l(1), d(0), g(1) = 10101111b = 0xAF
; 索引 2 (K_ds_ss_idx): 64-bit 内核数据段, selector 0x10
;    access = p(1), dpl(00), s(1), type(0011=read_write) = 10010011b = 0x93
;    flags = limit1(1111), avl(0), l(0), d(1), g(1) = 11001111b = 0xCF
bsp_init_gdt:
    dq 0                            ; Null
    ; 每个 code/data descriptor 固定 8B：limit0(2) base0(2) base1(1) access(1)
    ; flags(1) base2(1)。旧写法把单字节字段写成 dw，条目变成 12B → index 1 的
    ; access 落错位（=0），IDT 首次用 0x08 选择子即 #GP(0x08)。
    dw 0xFFFF, 0x0000
    db 0x00, 0x99, 0xAF, 0x00       ; K_cs 64-bit
    dw 0xFFFF, 0x0000
    db 0x00, 0x93, 0xCF, 0x00       ; K_ds_ss
bsp_init_gdt_end:

; ── GDT 描述符（10 字节：2B limit + 8B base，64-bit LGDT 格式）──
align 8
bsp_init_gdt_descriptor:
    dw bsp_init_gdt_end - bsp_init_gdt - 1
    dq bsp_init_gdt

; ── 初始化阶段 IDT 条目数组（256 项 × 16 字节 = 4096 字节）──
; FILL_IDT_ENTRIES 在启动时按 vec_stub_table 填满全部 256 项
align 4096
bsp_init_idt_entries:
    times 256 dq 0, 0

; ── IDTR（10 字节：2B limit + 8B base，64-bit LIDT 格式）──
align 8
bsp_init_idtr:
    dw (256 * 16) - 1       ; limit = 4095
    dq bsp_init_idt_entries ; base

section .text

; ── IDT 256 项填充 ────────────────────────────────────────────────────
; 每个 gate 16B：offset[15:0] / selector / IST / type_attr / offset[31:16]
;                / offset[63:32] / reserved
; v4 清算：旧版只写 12 个向量、且 selector 与 type_attr 留 0（等于全表
; 不 present，异常直接三重故障）。现在 256 项全填，selector = K_cs(0x08)，
; type_attr = 0x8E（P=1, DPL=0, 64-bit interrupt gate）。
; 入口：rbx = IDT 基址，rsi = 桩地址表
%macro FILL_IDT_ENTRIES 0
    xor ecx, ecx                               ; 向量号（也是表下标）
    xor edx, edx                               ; gate 字节偏移 = 向量号 × 16
%%fill:
    mov rax, [rsi + rcx * 8]
    mov word  [rbx + rdx + 0], ax
    mov word  [rbx + rdx + 2], 0x08            ; K_cs selector
    mov byte  [rbx + rdx + 4], 0               ; IST = 0
    mov byte  [rbx + rdx + 5], 0x8E            ; present / DPL0 / interrupt gate
    shr rax, 16
    mov word  [rbx + rdx + 6], ax
    shr rax, 16
    mov dword [rbx + rdx + 8], eax
    mov dword [rbx + rdx + 12], 0
    inc ecx
    add edx, 16
    cmp ecx, 256
    jb  %%fill
%endmacro

; ── init_jump_to_kernel ───────────────────────────────────────────────
; void init_jump_to_kernel(x64_standard_context_v2* ctx);
;
; 从 Phase 4.5 跳入 kernel.elf，等同于 idt_style_load 的语义。
; RDI 指向 x64_standard_context（含 15 个 GPR + iret_complex）。
; 该函数 pop 所有 GPR 后 iretq，永不返回。
global init_jump_to_kernel
init_jump_to_kernel:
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

shift_kernel:
    ; rdi = info_pbase (恒等映射内，可直接解引用)
    ; rsi = stack_bottom (kernel.elf 的 BSP 栈底)
    ; rdx = entry_vaddr (kernel.elf 入口高半虚拟地址)
    ; CR3 已由 Phase 4.5 C 代码切换到 KMMU 页表
    mov rsp, rsi
    call rdx

_init_entry:
    ; ── E1 入口契约（src/include/abi/bl_to_init_abi.h）──
    ;   CR3 已由 loader 切到 init_tmp_table（init 只 adopt、不自建，本函数
    ;   【不得】再 mov cr3）；rdi = arg0 = 包 VA；rsi = arg1 = init_main_window
    ;   的 vbase。IF=0、DF=0 由 loader 保证，这里补 cld 双保险。
    ;   GDT / IDT / 栈由 init 自建（栈在映像 .stack 段）。
    cli
    cld

    ; ── FPU/SSE 自证可用（一次性 BSP：没有上下文切换，不需要保存/恢复任何状态）──
    ;   init 的 C++ 侧从本笔起允许 xmm（构建层已给 init.elf 加 -msse2），
    ;   所以"FPU 可用"必须由我们自己保证，不能指望固件留给我们：
    ;     CR0.TS=1  → 任何 SSE/x87 指令 #NM
    ;     CR0.EM=1  → x87 指令 #UD
    ;     CR4.OSFXSR=0 / OSXMMEXCPT=0 → SSE 指令 #UD
    ;   x87/SSE 状态没有任何人需要保留，直接 fninit 重置。
    ;   位置：必须早于 call init_main（C++ 的第一条指令就可能用 xmm）。
    clts
    mov rax, cr0
    btr rax, 2                  ; CR0.EM = 0
    mov cr0, rax
    mov rax, cr4
    bts rax, 9                  ; CR4.OSFXSR = 1
    bts rax, 10                 ; CR4.OSXMMEXCPT = 1
    mov cr4, rax
    fninit

    mov r15, rdi            ; arg0 先存进 callee-saved —— 下面 rdi/rsi 都要被
    mov r14, rsi            ; arg1 同理：紧跟着 wrmsr 就用 rsi 传 MSR 值，会覆盖
    lea rax, [rel bsp_init_gdt_descriptor]
    lgdt [rax]
    mov rax, wrmsr_func
    mov rdi, 0x277
    mov rsi, 0x0407050600070106
    call rax
    
    lea rbx, [rel bsp_init_idt_entries]
    lea rsi, [rel vec_stub_table]
    FILL_IDT_ENTRIES

    lea rax, [rel bsp_init_idtr]
    lidt [rax]
    mov rdi, r15            ; arg0 = 包 VA
    mov rsi, r14            ; arg1 = init_main_window vbase
    lea rsp, [rel __init_stack_end]
    call init_main

init_hang:
    hlt
    jmp init_hang
