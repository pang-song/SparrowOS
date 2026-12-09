global runtime_processor_regist
section .text
runtime_processor_regist:
    ; rdi = &load_resources_struct

    ; ---- load GDT ----
    mov rax, [rdi + 0x00]       ; gdtr*
    lgdt [rax]

    ; ---- reload CS ----
    mov ax, [rdi + 0x10]        ; K_CS_selector (16-bit)
    push rax
    mov rax, .load_cs_finish
    push rax
    retfq

.load_cs_finish:
    ; ---- reload data segments ----
    mov ax, [rdi + 0x18]        ; K_DS_selector
    mov ds, ax
    mov es, ax
    mov ss, ax
    ; FS 选择子单独给（0.1 TLS 实验：A=0 / B=0x23 / C=0x10 三档）。
    ; base 不从这里来：用户 FS base 由任务切换写 IA32_FS_BASE。
    ; GS 选择子**不装**（保持既有值），理由见 tls_experiment.h 头注。
    mov ax, [rdi + 0x20]        ; FS_selector
    mov fs, ax

    ; ---- load TSS ----
    mov ax, [rdi + 0x28]
    ltr ax

    ret