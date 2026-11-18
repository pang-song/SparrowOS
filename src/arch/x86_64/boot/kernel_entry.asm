; 物理地址类型 (MAXPHYADDR ≤ 52)
%define phys_addr_t dq
%include "check_point.inc"
; 页大小数组
%define PAGE_SIZE_IN_LV_0 (1 << 12)    ; NORMAL_4kb_MASK_OFFSET
%define PAGE_SIZE_IN_LV_1 (1 << 21)    ; NORMAL_2MB_MASK_OFFSET
%define PAGE_SIZE_IN_LV_2 (1 << 30)    ; NORMAL_1GB_MASK_OFFSET
%define PAGE_SIZE_IN_LV_3 (1 << 39)    ; NORMAL_512GB_MASK_OFFSET
%define PAGE_SIZE_IN_LV_4 (1 << 48)    ; NORMAL_256TB_MASK_OFFSET

; 页偏移掩码数组
%define PAGE_OFFSET_MASK_0 ((1 << 12) - 1)   ; NORMAL_4kb_MASK_OFFSET
%define PAGE_OFFSET_MASK_1 ((1 << 21) - 1)   ; NORMAL_2MB_MASK_OFFSET
%define PAGE_OFFSET_MASK_2 ((1 << 30) - 1)   ; NORMAL_1GB_MASK_OFFSET
%define PAGE_OFFSET_MASK_3 ((1 << 39) - 1)   ; NORMAL_512GB_MASK_OFFSET
%define PAGE_OFFSET_MASK_4 ((1 << 48) - 1)   ; NORMAL_256TB_MASK_OFFSET

; 物理地址宽度（假设为52位）
%define PHYS_ADDR_WIDTH 52
%define PHYS_ADDR_MASK ((1 << PHYS_ADDR_WIDTH) - 1)

; 页表项位字段偏移和掩码
%define P_BIT    0   ; Present 位偏移
%define RW_BIT   1   ; Read/Write 位偏移
%define US_BIT   2   ; User/Supervisor 位偏移
%define PS_BIT  7

; 通用掩码
%define P_MASK   (1 << P_BIT)
%define RW_MASK  (1 << RW_BIT)
%define US_MASK  (1 << US_BIT)
%define PS_MASK  (1 << PS_BIT)

extern KImgphybase 
extern _stack_top
extern kernel_start
extern ap_init
extern bsp_init_gdt_entries
extern bsp_init_gdt_descriptor
extern bsp_init_idt_entries
extern ap_init_patch_idt_rm
extern ap_init_patch_idt_lm
extern idt_table_rm
extern idt_descriptor_rm
extern idt_descriptor_pe
extern global_idtr
extern ap_bootstrap_init
extern exec_env_prepare
extern basic_init
extern truly_start
extern panic_v2_prepare


global g_gs_by_apicid
global gs_complex_load_gdt_tss
global gs_complex_load_get_rsp0_bottom 
global x2apic_core_init

global realmode_enter_checkpoint

global pemode_enter_checkpoint
global _kernel_Init
global pml4_table_init
global pml5_table_init
global assigned_cr3
global AP_realmode_start
global assigned_processor_id

SECTION .ap_bootstrap_data


; 定义两个check_point结构体
realmode_enter_checkpoint:
    times check_point_size db 0

pemode_enter_checkpoint:
    times check_point_size db 0
assigned_processor_id:
    dd 0
assigned_cr3:
    dd 0
ap_tmp_gs_slots:
    times 64 dq 0
SECTION .ap_bootstrap_text

AP_realmode_start:
.ap_start:
align 0x1000
bits 16
cli
    mov eax, [assigned_processor_id]
    mov [realmode_enter_checkpoint+check_point.success_word], eax

    ; 加载GDT
    lgdt [gdt_descriptor]
    ; 设置CR0寄存器，启用保护模式
    mov eax, cr0
    or eax, 1                           ; Set PE (Protection Enable) bit
    
    mov cr0, eax
    
    ; 长跳转到保护模式代码段
    jmp 0x8:.ap_start_pe               ; 使用代码段选择子0x08 (代码段在GDT中的偏移)

.ap_start_pe:
bits 32
    ; 设置数据段寄存器
    mov ax, 0x10                        ; 数据段选择子0x10 (数据段在GDT中的偏移)
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, init_stack_end
    mov eax, 0xB
    mov ecx, 1
    cpuid
    mov [pemode_enter_checkpoint+check_point.success_word], edx
    lidt [idt_descriptor_pe]
    ; ── CR0 必须重新读，不能沿用上面的 cpuid 结果 ─────────────────────
    ; CPUID.0B.01 的 EAX 是 SHIFT_COUNT（把 x2APIC ID 右移到 package 的位数，
    ; SDM Vol.1 Ch.21 Table 21-31），与 CR0 无任何关系；它的 bit0 恰是 CR0.PE。
    ; 实测：LpVice i5-1135G7(4C8T)=4（偶）→ PE 被清；
    ;       PSLaptop Ultra7-155H(22T)=7、QEMU -smp 6=3（奇）→ 侥幸保住 PE。
    ; 随后 :134 置 PG 时 PE=0 且 PG=1 → #GP(0)，AP 永远进不了长模式。
    ; （2026-11-03 LpVice 取证：AP 栈实模式异常帧 IP=0x407b 正落在置 PG 的那条
    ;   mov cr0 上；详见 Docs/Debug/BUG_ap_cr0_cpuid_shift_count.md）
    mov eax, cr0
    or eax, 1                           ; 保住/重置 PE，别让 cpuid 的 EAX 生效
    mov cr0, eax
    mov eax, cr4
    or eax, 1<<5
    and eax, ~(((1 << 12)))    ; 修复位运算表达式语法
    and eax, ~(((1 << 4)))     ; 修复位运算表达式语法
    mov cr4, eax
    mov eax, [assigned_cr3]
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1<<11)|(1<<8)|1
    wrmsr
    mov eax, cr0
    or eax, (1<<31)
    mov cr0, eax
    jmp 0x18:.ap_start_64          ; 使用代码段选择子0x08 (代码段在GDT中的偏移)
; 32个中断处理例程

.ap_start_64:
bits 64

    mov rax, cr0
    or rax, (1<<5)|(1<<16)
    mov cr0, rax

    mov rax, cr4
    or rax, 0x668| (1<<17)|(1<<16)|(1<<8)|(1<<7)|(1<<18)
    mov cr4, rax
    
    mov rax, ap_bootstrap_init
    call rax                                                             
    mov rsp, rax                  ; 切到 hdstacks 硬件栈   
    mov rax, global_idtr                                                                 
    lidt [rax]            ; 加载 IDT（仍在 ASM 侧，保持可见性）      

    mov rax, wrmsr_func
    mov rdi, 0x277
    mov rsi, 0x0407050600070106
    call rax

    mov rax, ap_init
    call rax
    ; 添加跳转指令，防止执行下面的数据部分
    
    
    

SECTION .ap_bootstrap_rodata
align 0x1000

; GDT定义
gdt_start:
    dq 0                                ; Nullwan quan bu yi yang descriptor
gdt_code:
    dw 0xFFFF                           ; Limit
    dw 0                                ; Base (low)
    db 0                                ; Base (middle)
    db 10011010b                        ; Access byte (Present, Ring 0, Code, Exec Read)
    db 11001111b                        ; Flags (Granularity 4KB, 32-bit mode)
    db 0                                ; Base (high)
gdt_data:
    dw 0xFFFF                           ; Limit
    dw 0                                ; Base (low)
    db 0                                ; Base (middle)
    db 10010010b                        ; Access byte (Present, Ring 0, Data, Read Write)
    db 11001111b                        ; Flags (Granularity 4KB, 32-bit mode)
    db 0                                ; Base (high)
gdt_longmode_code:
    dw 0xFFFF                           ; Limit
    dw 0                                ; Base (low)
    db 0                                ; Base (middle)
    db 10011000b                        ; Access byte (Present, Ring 0, Code, Exec Read)
    db 10101111b                        ; Flags (Granularity 4KB, 64-bit mode)
    db 0  
gdt_end:

gdt_descriptor:
    dw gdt_end - gdt_start - 1          ; GDT limit
    dd gdt_start                        ; GDT base address
; 实模式下的中断处理例程标签（用于模拟实模式，实际实模式使用向量跳转表）

SECTION .ap_bootstrap_stack
align 0x1000
times 2048 dq 0
init_stack_end:                         ; 为AP初始栈分配空间
SECTION .text
bits 64
global secure_hlt
global ap_final_work
extern get_current_processor_rsp0
extern wrmsr_func
extern vec_demux_init

_kernel_Init:
    ; 换乘参数（D2，见 Docs/init_v2/init_v4_init_tmp_table.md
    ; 「补充：换乘参数 —— arg0 / arg1」）：
    ;   rdi = arg0 = 信息包在 kernel 世界页表下的 VA（落地即可解引用）
    ;   rsi = arg1 = kernel 世界 identical_window 的基址
    ; 两者先落到 callee-saved 寄存器（r15/r14）里——下面的 wrmsr 调用要拿
    ; rsi 传 MSR 值，arg1 会被就地覆盖；而中间的 C 函数按 ABI 必须保留
    ; r14/r15，故此处存进去可安全穿越到 exec_env_prepare。
    mov r15, rdi
    mov r14, rsi
    mov rax, wrmsr_func
    mov rdi, 0x277
    mov rsi, 0x0407050600070106
    call rax
    mov rax, vec_demux_init
    call rax
    ; ── panic 早初始化：必须在 lidt [global_idtr] 之前 ──
    ; 此刻 IDTR 仍是 init 的 bsp_init_idtr：本函数失败走 init_fatal（init 屏幕/
    ; 串口）；成功则 kernel 已经握有 bbs PA / panic 世界窗口基址。
    ; rdi = r15 = 信息包 VA；rsi = r14 = kernel 世界窗口基址。
    mov rax, panic_v2_prepare
    mov rdi, r15
    mov rsi, r14
    call rax
    mov rax, global_idtr
    lidt [rax]
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1<<11)|(1<<8)|1
    wrmsr
    mov rax, cr0
    or rax, (1<<16)
    mov cr0, rax
    mov rax, cr4
    or rax, 0x668| (1<<17)|(1<<16)|(1<<8)|(1<<7)|(1<<18)
    mov cr4, rax
    ; 注意：ap_init_patch_idt_pe 不在这里调用。它补的是低半 .ap_bootstrap_data
    ; 的 idt_table_pe（AP real→pe 用），其内容由 mem_init::load_low_half_segments
    ; 从 kimg 装载并映射；在 _kernel_Init 阶段低半尚未就位，写了必炸。
    ; 该调用已移到 kernel_start() 里、APs_bringup 之前。
    mov rax, exec_env_prepare
    mov rdi, r15                    ; arg0 = 包 VA
    mov rsi, r14                    ; arg1 = kernel 世界窗口基址
    call rax
    mov rax, basic_init
    call rax
    mov rax, kernel_start
    call rax
    hlt
secure_hlt:
    sti 
    hlt
    jmp secure_hlt

; AP final parking work:
; 1) read current x64_local_processor* from GS slot 0
; 2) use struct offset to load tss.rsp0
; 3) switch to rsp0 and halt with interrupts enabled
ap_final_work:
    sti 
    hlt
    jmp ap_final_work
;todo 这里改成跳入一个extern "C" 入口 ap_norm_start
