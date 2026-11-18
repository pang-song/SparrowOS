; =====================================================================
; init.elf — IDT 全向量入口（256 × 统一 16B 序言）+ 公共解复用
;
; 设计要点（v4 清算「handler 不完备」）：
;   1) 256 个向量一个不落，全部使用同一段 16 字节序言：
;        push strict qword __vec        ; 5B: 68 imm32（strict 阻止退化成 6A imm8）
;        jmp  strict near vec_demux_common ; 5B: E9 rel32
;        times 6 nop                    ; 6B 填充到 16B
;      序言只做一件事：把向量号压栈。上下文保存/分发/打印全部下沉到
;      vec_demux_common，避免 256 份重复代码各自漂移。
;   2) 解复用器复用 src/include/init/pt_regs.h 的既有 ABI：
;        x64_context_no_errcode : self | GPR×15 | canary | rip cs rflags rsp ss
;        x64_context            : self | GPR×15 | canary | errcode | rip cs ...
;      self_specify_magic = 向量号 | (有错误码 ? 1<<32 : 0)
;      interrupt_context_specify_magic = 0x8000...0000(无错) / ...0001(有错)
;      → C++ 侧据此判定该用哪个结构体，不再靠 handler 名字猜。
;   3) 错误码由 CPU 压入，不归桩管。向量号→是否有错误码用 64 位位图判定
;      （x86-64 全部带错向量都 < 64；≥64 的向量不可能由 CPU 异常路径产生，
;       软件 int n 也永远不带错误码）。
;
; 栈布局推导（R = CPU 压完 iret 帧后的 rsp）：
;   桩:        push vec                 → rsp = R-8  ([R-8] = vec)
;   demux:     PUSH_GPRS                → rsp = R-128, GPR 占 [R-128, R-16]
;              push self(vec|flag)      → rsp = R-136 = 帧基址 B
;   于是：
;     B+0        self_specify_magic
;     B+8..120   rax rbx rcx rdx rsi rdi r8..r15 rbp
;     B+128      canary（就是桩压入 vec 的那个槽，被 canary 覆写）
;     B+136      errcode（有错向量）/ rip（无错向量）
;     B+144..    rip cs rflags rsp ss（有错向量整体后移一格）
;   与 pt_regs.h 逐字段对齐，无需搬动 iret 帧。
; =====================================================================

bits 64

extern vec_demux_cpp

%define GP_GPR_COUNT 15
%define GP_GPR_BYTES (GP_GPR_COUNT * 8)

; CPU 会压错误码的向量：8 #DF, 10 #TS, 11 #NP, 12 #SS, 13 #GP,
; 14 #PF, 17 #AC, 21 #CP, 29 #VC, 30 #SX。全部 < 64 → 单 qword 位图。
%assign ERRCODE_VEC_MASK ((1 << 8) | (1 << 10) | (1 << 11) | (1 << 12) | (1 << 13) \
                          | (1 << 14) | (1 << 17) | (1 << 21) | (1 << 29) | (1 << 30))

; canary：与 pt_regs.h 的 interrupt_context_specify_* 常量同值。
%define CTX_CANARY_NO_ERRCODE 0x8000000000000000
%define CTX_CANARY_ERRCODE    0x8000000000000001

section .text

; ── 256 个统一入口桩（每个恰好 16 字节；地址即 IDT gate offset）────────
%assign vec_i 0
%rep 256
global vec_stub_%+vec_i
vec_stub_%+vec_i:
    push strict qword vec_i
    jmp strict near vec_demux_common
    times 6 nop
%assign vec_i vec_i+1
%endrep

; ── 桩地址表：init_entry 启动时循环填 IDT（256 项，顺序 = 向量号）────
section .rodata
align 8
global vec_stub_table
vec_stub_table:
%assign vec_i 0
%rep 256
    dq vec_stub_%+vec_i
%assign vec_i vec_i+1
%endrep

section .text

%macro PUSH_GPRS 0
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
%endmacro

; ── 公共解复用：保存全部 GPR → 标好 self/canary → 交给 C++ 打印并停机 ──
vec_demux_common:
    ; DF 契约：memset/memcpy/memmove 可能临时 std（wheels.asm），中断/异常
    ; 落在该区间内时这里必须先把 DF 清掉，否则后续 rep 串操作方向错误。
    cld
    ; 入口栈：[rsp] = 向量号（桩压入），[rsp+8] = errcode 或 rip
    PUSH_GPRS
    ; 此刻：[rsp+0..119] = GPR，[rsp+120] = 向量号槽，[rsp+128] = errcode/rip
    mov  rax, [rsp + GP_GPR_BYTES]     ; 向量号（rax 已入栈，可安全借用）
    cmp  rax, 64                       ; bt 的位下标会 mod 64；≥64 的软件
    jae  .no_errcode                   ; int n 一律没有错误码，先挡掉
    mov  rbx, ERRCODE_VEC_MASK
    bt   rbx, rax                      ; CF=1 → 该向量有 CPU 错误码
    jnc  .no_errcode
    mov  rbx, CTX_CANARY_ERRCODE
    bts  rax, 32                       ; self 高 32 位非 0 = 有错误码
    jmp  .tagged
.no_errcode:
    mov  rbx, CTX_CANARY_NO_ERRCODE
.tagged:
    mov  [rsp + GP_GPR_BYTES], rbx     ; 向量号槽 → canary（push 后即 B+128）
    push rax                           ; self_specify_magic → 帧基址 B+0
    mov  rdi, rsp                      ; 唯一参数：帧指针
    mov  rax, rsp
    and  rsp, -16                      ; SysV：调用点 16B 对齐
    sub  rsp, 8
    push rax
    call vec_demux_cpp                 ; [[noreturn]]：打印上下文 + 栈回溯后停机
    ; 兜底：任何“返回”都视为不可恢复，原地停机
    cli
.halt:
    hlt
    jmp .halt
