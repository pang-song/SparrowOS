; ===================================================================
; 异常入口 — IDT vectors 0–31（每个独立 bare_enter 符号 + C handler）
; 向量解复用器 — IDT vectors 32–255（vec_demux_table trampoline）
; FRED 入口 — fred_user_enter / fred_supervisor_entry
; ===================================================================

; ── 异常取证冻结钩子（默认关闭；WRAITH 取证档打开）───────────────────
;   在 #PF/#GP「入口」执行 —— 故障已发生、损坏已落定，故本钩子不影响
;   故障前的竞态时间线（零观测效应）。
;   作用：① 串口打记号 #WF#（host 侧立即停；零轮询开销）；
;         ② outb(0x80,0xDB) → 打过补丁的 QEMU vm_stop(DEBUG) 暂停整机，
;            QEMU 仍活着 → QMP 可 dump 全 RAM + 全 CPU 寄存器；
;         ③ cli;hlt 兜底（断点缺失时也停在原地，IF=0 不被拉走）。
;   启用：取消下一行注释；或 nasm 命令行加 -DSPDB_FAULT_FREEZE。
;   串口基址不写死 COM1：读 g_uart_base_port（exec_env_prepare 从
;   "uart_base scalar" 资产落账）。0 = 无串口 → 跳过 #WF#，只打魔法断点。
;   ⚠ 2026-10 起默认关闭：它在 #PF/#GP 的 asm 桩里就地 cli;hlt，
;     会拦掉 panic 世界（异常永远到不了 panic_v2）。WRAITH 取证档用
;     nasm -DSPDB_FAULT_FREEZE 显式打开。
; %define SPDB_FAULT_FREEZE
extern g_uart_base_port
%macro FAULT_FREEZE 1
%ifdef SPDB_FAULT_FREEZE
    push rax
    push rdx
    mov dx, [rel g_uart_base_port]
    test dx, dx                     ; 无串口：别去轮询不存在的 LSR
    jz %%bp
    mov ecx, 200000                 ; 有界 THRE 轮询（UART 未就绪时不至于卡死）
    add dx, 5                       ; LSR = base + 5
%%thre:
    in al, dx
    test al, 0x20
    jnz %%ser
    dec ecx
    jnz %%thre
    jmp %%bp
%%ser:
    mov dx, [rel g_uart_base_port]
    mov al, '#'
    out dx, al
    mov al, 'W'
    out dx, al
    mov al, 'F'
    out dx, al
    mov al, '#'
    out dx, al
%%bp:
    mov dx, 0x80
    mov al, 0xDB
    out dx, al                      ; 魔法断点：QEMU(vm_stop) 暂停；无补丁时为空操作
    pop rdx
    pop rax
    cli
%%halt:
    hlt
    jmp %%halt
%endif
%endmacro

; ── panic 公共门闩（boot/panic_v2.cpp）：已 panic 且本核不是赢家 → 原地停车 ──
extern panic_gate
; ── NMI 自锁存快捷停车（不压异常帧，避免 IST 栈叠爆）──
extern panic_nmi_park_fast
extern g_panic_park_latched

; --- 异常入口宏（无错误码） ---
; cld 必须在最前面：memmove 的重叠后向路径会临时 std，若异常/中断
; 落在 rep movsb 区间内（例如 #PF），这里不先清 DF，后续 rep 串操作
; 就会按倒序执行。Linux 的 idtentry 宏同样以 cld 开头。
%macro EXCEPTION_ENTRY 2
    cld
    sub rsp, 8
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
    ; swapgs if from user mode
    ;   帧布局: 15 GPR(120) + RIP(8) + CS(8)  → CS 在 [rsp+136]
    ;   （原写 [rsp+120]=RIP，漏算 RIP；参照 vec_demux_common 的正确取法）
    mov rax, [rsp + 15 * 8 + 16]    ; CS = [rsp+136]
    test al, 3
    jz %%skip_gs
    swapgs
%%skip_gs:
    ; ── panic 公共门闩（已 panic 且本核不是赢家 → 原地停车，永不返回）──
    ;   必须放在 swapgs 之后：门闩里取 processor_id 会读 GS 区，
    ;   而用户态出错时此刻 GS 还是用户的。放在这里 = 已切回内核 GS。
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, panic_gate
    call rax
    pop rsp
    mov rdi, rsp
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, %2
    call rax
    pop rsp
    ; reverse swapgs if needed
    mov rax, [rsp + 15 * 8 + 16]    ; CS = [rsp+136]
    test al, 3
    jz %%skip_gs_back
    swapgs
%%skip_gs_back:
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
%endmacro

; --- 异常入口宏（带错误码） ---
%macro EXCEPTION_ENTRY_WITH_ERRCODE 2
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
    ; swapgs if from user mode
    ;   帧布局: 15 GPR(120) + errcode(8) + RIP(8) + CS(8)  → CS 在 [rsp+136]
    ;   （原写 [rsp+128]=RIP，漏算 RIP）
    mov rax, [rsp + 15 * 8 + 16]    ; CS = [rsp+136]
    test al, 3
    jz %%skip_gs
    swapgs
%%skip_gs:
    ; ── panic 公共门闩（同上：必须在 swapgs 之后）──
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, panic_gate
    call rax
    pop rsp
    mov rdi, rsp
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, %2
    call rax
    pop rsp
    ; reverse swapgs if needed
    mov rax, [rsp + 15 * 8 + 16]    ; CS = [rsp+136]
    test al, 3
    jz %%skip_gs_back
    swapgs
%%skip_gs_back:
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
    add rsp, 8                  ; 弹出硬件压入的错误码
    iretq
%endmacro

; ========== IDT vectors 0–31: per-exception entries ==========
global div_by_zero_bare_enter
extern div_by_zero_cpp_enter
div_by_zero_bare_enter:
    EXCEPTION_ENTRY 0, div_by_zero_cpp_enter

global breakpoint_bare_enter
extern breakpoint_cpp_enter
breakpoint_bare_enter:
    EXCEPTION_ENTRY 3, breakpoint_cpp_enter

global nmi_bare_enter
extern nmi_cpp_enter
nmi_bare_enter:
    ; NMI 可能在 memmove 的 std 区间内到来；自锁存快捷路径不经过
    ; EXCEPTION_ENTRY 宏，所以这里单独清 DF。
    cld
    ; ── NMI 自锁存：已有一个停车者时，不压异常帧，直接记录并停 ──
    ;   不压帧是关键：否则每次 NMI 都在 IST 栈上再叠一层，~186 次就溢出。
    cmp byte [rel g_panic_park_latched], 0
    je  .nmi_normal
    and rsp, -16
    sub rsp, 8
    call panic_nmi_park_fast        ; 永不返回
.nmi_normal:
    EXCEPTION_ENTRY 2, nmi_cpp_enter

global overflow_bare_enter
extern overflow_cpp_enter
overflow_bare_enter:
    EXCEPTION_ENTRY 4, overflow_cpp_enter

global invalid_opcode_bare_enter
extern invalid_opcode_cpp_enter
invalid_opcode_bare_enter:
    EXCEPTION_ENTRY 6, invalid_opcode_cpp_enter

; #NM(7)：不是内核碰 FPU（那边 panic），就是用户首次/切回后首次执行 FPU 指令
; （CR0.TS=1）→ C handler 懒分配 + XRSTOR + 清 TS，iretq 重试原指令。
global device_not_available_bare_enter
extern device_not_available_cpp_enter
device_not_available_bare_enter:
    EXCEPTION_ENTRY 7, device_not_available_cpp_enter

global general_protection_bare_enter
extern general_protection_cpp_enter
general_protection_bare_enter:
    FAULT_FREEZE 0x0D
    EXCEPTION_ENTRY_WITH_ERRCODE 0x0D, general_protection_cpp_enter

global double_fault_bare_enter
extern double_fault_cpp_enter
double_fault_bare_enter:
    EXCEPTION_ENTRY_WITH_ERRCODE 0x08, double_fault_cpp_enter

global page_fault_bare_enter
extern page_fault_cpp_enter
page_fault_bare_enter:
    FAULT_FREEZE 0x0E
    EXCEPTION_ENTRY_WITH_ERRCODE 0x0E, page_fault_cpp_enter

global machine_check_bare_enter
extern machine_check_cpp_enter
machine_check_bare_enter:
    EXCEPTION_ENTRY 18, machine_check_cpp_enter

; #MF(16)：x87 未屏蔽异常（用户态斩杀；内核态 panic）。
global x87_fpu_error_bare_enter
extern x87_fpu_error_cpp_enter
x87_fpu_error_bare_enter:
    EXCEPTION_ENTRY 16, x87_fpu_error_cpp_enter

global invalid_tss_bare_enter
extern invalid_tss_cpp_enter
invalid_tss_bare_enter:
    EXCEPTION_ENTRY_WITH_ERRCODE 0x0A, invalid_tss_cpp_enter

global simd_floating_point_bare_enter
extern simd_floating_point_cpp_enter
simd_floating_point_bare_enter:
    EXCEPTION_ENTRY 19, simd_floating_point_cpp_enter

global virtualization_bare_enter
extern virtualization_cpp_enter
virtualization_bare_enter:
    EXCEPTION_ENTRY_WITH_ERRCODE 20, virtualization_cpp_enter

; ========== FRED 入口 ==========

global fred_user_enter
extern fred_user_cpp_enter
extern fred_base
align 4096
fred_base:
    cld                              ; DF 契约：见 EXCEPTION_ENTRY 注释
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
    mov rdi, rsp
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, fred_user_cpp_enter
    call rax
    pop rsp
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
    times (256 - ($ - fred_base)) db 0xcc

global fred_supervisor_entry
extern fred_supervisor_cpp_entry
fred_supervisor_entry:
    cld                              ; DF 契约：见 EXCEPTION_ENTRY 注释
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
    mov rdi, rsp
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, fred_supervisor_cpp_entry
    call rax
    pop rsp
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

; ===================================================================
; 向量解复用器 (Vector Demux) — 16B trampoline 表 + 公共主体
; 224 个入口，每个 16 字节。IDT 地址 = vec_demux_table + (vec-32)*16
; 栈布局 (C 入口收到时)：
;   [rax..rbp]  ← RSP, 15 GPR × 8 = 120B (common push)
;   [vec]                       8B (trampoline push qword N)
;   [rip..ss]                  40B (硬件压入)
; C 入口: vec_demux_entry(x64_vec_demux_frame*) — 内部转标准帧
; ===================================================================

extern idt_vec_demux_entry
global vec_demux_table
vec_demux_table:
%assign __vec 32
%rep 224
    push strict qword __vec   ; 5B — 向量号入栈 (68 imm32)
    jmp strict near vec_demux_common ; 5B — near jmp (E9 rel32)
    times 6 nop                ; pad to 16B
%assign __vec __vec + 1
%endrep

; --- 距栈顶偏移 (15 GPR) ---
VEC_OFFSET equ 15 * 8          ; vec 在 15 个 GPR 之下

vec_demux_common:
    cld                              ; DF 契约：见 EXCEPTION_ENTRY 注释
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
    ; CS = [rsp + VEC_OFFSET + vec(8) + rip(8)]
    mov rax, [rsp + VEC_OFFSET + 16]
    test al, 3
    jz .skip_gs
    swapgs
.skip_gs:
    mov rdi, rsp               ; rdi = x64_vec_demux_frame*
    mov rax, rsp
    and rsp, -16
    sub rsp, 8
    push rax
    mov rax, idt_vec_demux_entry
    call rax
    pop rsp
    mov rax, [rsp + VEC_OFFSET + 16]   ; CS
    test al, 3
    jz .skip_gs_back
    swapgs
.skip_gs_back:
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
    add rsp, 8                 ; 弹出 trampoline push 的 vec
    iretq
global cacheline_wait
cacheline_wait:
    ; bool cacheline_wait(void* addr);
    ; UMONITOR + UMWAIT, 返回 false=store 唤醒, true=超时/其他
    umonitor rdi
    xor     eax, eax
    xor     edx, edx
    not     rax             ; EDX:EAX = ~0ULL → 忽略 UMWAIT 指令级 deadline
    not     rdx             ;   实际时限由 IA32_UMWAIT_CONTROL (50μs) 约束
    xor     ecx, ecx        ; ECX=0 → C0.2 状态
    umwait  ecx
    setc    al              ; CF→AL (0=store, 1=timeout)
    movzx   eax, al
    ret
    
