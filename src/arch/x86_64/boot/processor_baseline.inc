; ════════════════════════════════════════════════════════════════════════
; processor_baseline.inc — 处理器控制寄存器基线（CR0 / CR4）
;
; 为什么要单独一份
; ----------------
;   kernel_entry.asm 里 BSP 与 AP 各自手写过一遍 CR0/CR4 的置位，位掩码是
;   裸数字（0x668、1<<17|1<<16|...），既看不出意图，也容易在两边漂移。
;   这里把「哪些位必须为 1 / 必须为 0」写死成一份基线，BSP 与 AP 只调用
;   APPLY_PROCESSOR_BASELINE。
;
; 基线从哪来
; ----------
;   · CR0：SDM Vol.3A §2.5（CR0 位定义）+ Vol.1 ch.13（FPU 使能条件）。
;   · CR4：SDM Vol.3A §2.5（CR4 位定义）。FPU/xstate 部分的口径见
;     Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md §5.0 / §5.8。
;   · 只做 **读-改-写**，不写常量：本文件不拥有的位（例如 CR4.FRED bit32，
;     由 vec_demux 在支持时另行置位）必须原样保留。
;
; 前置条件（不满足就不该走到这里）
; --------------------------------
;   SMEP / SMAP / OSXSAVE / AVX2 直接写进 CR4 会 #GP，所以 init.elf 的
;   Phase 0 门槛必须先确认它们存在（缺一 init_fatal）。这是「硬门槛」而
;   不是运行时降级的原因：静态基线没有自我退让的余地。
; ════════════════════════════════════════════════════════════════════════

; ── CR0 位（SDM Vol.3A Table 2-5）──
%define CR0_PE      (1 << 0)     ; Protection Enable
%define CR0_MP      (1 << 1)     ; Monitor Coprocessor：与 TS 配合控制 WAIT/FWAIT
%define CR0_EM      (1 << 2)     ; Emulation：1 = 无 FPU，FPU 指令 #UD/#NM
%define CR0_TS      (1 << 3)     ; Task Switched：1 = 首次 FPU 指令 #NM（懒加载开关）
%define CR0_NE      (1 << 5)     ; Numeric Error：1 = x87 错误走原生 #MF
%define CR0_WP      (1 << 16)    ; Write Protect：内核也受只读页约束
%define CR0_AM      (1 << 18)    ; Alignment Mask：与 EFLAGS.AC 配合产生 #AC
%define CR0_PG      (1 << 31)    ; Paging

; ── CR4 位（SDM Vol.3A Table 2-6）──
%define CR4_TSD         (1 << 2)     ; Time Stamp Disable：1 = CPL3 RDTSC 受限 (#GP)
%define CR4_DE          (1 << 3)     ; Debugging Extensions（#DB 语义，沿用现状）
%define CR4_PSE         (1 << 4)     ; Page Size Extension（长模式忽略）
%define CR4_PAE         (1 << 5)     ; Physical Address Extension（长模式必须）
%define CR4_MCE         (1 << 6)     ; Machine Check Enable
%define CR4_PGE         (1 << 7)     ; Page Global Enable
%define CR4_PCE         (1 << 8)     ; Performance Counter Enable（CPL>0 的 RDPMC）
%define CR4_OSFXSR      (1 << 9)     ; FXSAVE/FXRSTOR 覆盖 XMM/MXCSR
%define CR4_OSXMMEXCPT  (1 << 10)    ; 未屏蔽 SIMD 异常走 #XM(19)
%define CR4_UMIP        (1 << 11)    ; 禁止 CPL3 执行 SGDT/SIDT/SLDT/STR/SMSW
%define CR4_LA57        (1 << 12)    ; 5 级页表（本内核用 4 级）
%define CR4_FSGSBASE    (1 << 16)    ; 允许 RDFSBASE/WRFSBASE 等
%define CR4_PCIDE       (1 << 17)    ; 允许 CR3 携带 PCID
%define CR4_OSXSAVE     (1 << 18)    ; 允许 XGETBV/XSETBV 与 XSAVE 族
%define CR4_SMEP        (1 << 20)    ; 内核态禁止执行用户页
%define CR4_SMAP        (1 << 21)    ; 内核态禁止访问用户页（除非 stac）
%define CR4_PKE         (1 << 22)    ; 保护键（PKRU 已从 XCR0 剪枝，故关闭）

; ── 64 位运行基线 ──────────────────────────────────────────────────────
; 置 1：
;   MP/NE —— FPU 正常工作（NE=1 让 x87 错误走 #MF 而不是 FERR#）
;   WP    —— 内核写只读页也要 fault（否则权限检查形同虚设）
;   AM    —— 保留 #AC 能力；EFLAGS.AC=0 时无副作用
;   PE/PG —— 已处于长模式，写上只是自证
;   PAE/MCE/PGE/PCIDE —— 长模式与 TLB 基础设施（PCIDE 见下）
;   OSFXSR/OSXMMEXCPT —— SSE 可用（FPU 能力释放的前提）
;   OSXSAVE —— XSAVE 族可用（FPU 保存的唯一实现路径）
;   SMEP/SMAP —— 内核不许执行/访问用户页（默认开启）
; 清 0：
;   EM/TS —— 有 FPU 且不处于任务切换态；TS 由切换逻辑按任务管理
;   TSD   —— 显式 0：用户态永远可执行 RDTSCP（以及 RDTSC），配合内核把
;            逻辑 CPU 号写 IA32_TSC_AUX 供 RDPID/RDTSCP 取当前核
;            （thread_cpu_mask_getcpu_draft.md §4；RDPID 不受 TSD 影响）
;   PSE   —— 长模式忽略，保持 0 以免歧义
;   PCE   —— 不向用户态开放 RDPMC（CPL0 的 RDPMC 不受影响）
;   UMIP  —— 不开（保持现状；它不影响 CPUID）
;   LA57  —— 本内核 4 级页表
;   FSGSBASE —— 关：用户态只能经 arch_prctl 改 FS/GS base（低频操作），
;                kernel 侧读 GS base 一律走 RDMSR IA32_GS_BASE，不依赖
;                RDFSBASE/RDGSBASE。关闭后 WRFSBASE/WRGSBASE 在用户态 #UD，
;                FS/GS base 的写入路径收敛成内核校验的唯一入口。
;   PKE   —— 纯 PKU 状态已剪枝，配套位一起关；WRPKRU 因此 #UD
;
; PCIDE 为什么保留：AddressSpace 的 CR3/INVPCID 路径已经在用 PCID 字段
; （src/memory/arch/x86_64/AddresSpace.cpp）。关掉它会让那套代码失去意义，
; 属于另一个话题，不在本次基线收敛范围内。
%define CR0_BASE_SET  (CR0_PE | CR0_MP | CR0_NE | CR0_WP | CR0_AM | CR0_PG)
%define CR0_BASE_CLR  (CR0_EM | CR0_TS)

%define CR4_BASE_SET  (CR4_DE | CR4_PAE | CR4_MCE | CR4_PGE | CR4_OSFXSR | \
                       CR4_OSXMMEXCPT | CR4_PCIDE | CR4_OSXSAVE | CR4_SMEP | CR4_SMAP)
%define CR4_BASE_CLR  (CR4_TSD | CR4_PSE | CR4_PCE | CR4_UMIP | CR4_LA57 | \
                       CR4_FSGSBASE | CR4_PKE)

; ── 32 位保护模式过渡基线 ─────────────────────────────────────────────
; AP 的 real → PE → 长模式要走两段：32 位段只需要 PAE（置 PG 的前提）
; 并清掉 LA57/PSE；SMEP/SMAP/OSXSAVE 等留给 64 位段，避免在 32 位上下文里
; 触碰与长模式相关的位。
%define CR4_PE_SET  (CR4_PAE)
%define CR4_PE_CLR  (CR4_PSE | CR4_LA57)

; ════════════════════════════════════════════════════════════════════════
; 宏：APPLY_PROCESSOR_BASELINE（64 位）
;   读-改-写 CR0/CR4，只动基线管辖的位。
; ════════════════════════════════════════════════════════════════════════
; 注意：clobbers rax / r11（两处调用点都在 64 位段且 r11 未在用）。
;
; 为什么用 r11 现算补码掩码，而不是 `and rax, ~MASK`：
;   64 位模式下 `mov cr0/cr4` 只接受 64 位 GPR（`mov eax, cr0` 不可编码），
;   而 `and rax, imm64` 也不可编码（只有 sign-extended imm32）。
;   `~MASK` 的高 32 位全 1，NASM 会报 number-overflow；用 not 在寄存器里算干净。
; 置位掩码也必须过寄存器：CR0_BASE_SET 含 bit31（PG），写成 imm32 时
; NASM 会按 signed dword 处理并告警，而 OR r64,imm32 是 sign-extend——
; 高 32 位被置 1 后写 CR0 会 #GP。用 mov 到寄存器（mov r32,imm32 零扩展）避开。
%macro APPLY_PROCESSOR_BASELINE 0
    mov r11, CR0_BASE_CLR
    not r11
    mov rax, cr0
    and rax, r11
    mov r11, CR0_BASE_SET
    or  rax, r11
    mov cr0, rax

    mov r11, CR4_BASE_CLR
    not r11
    mov rax, cr4
    and rax, r11
    mov r11, CR4_BASE_SET
    or  rax, r11
    mov cr4, rax
%endmacro

; ════════════════════════════════════════════════════════════════════════
; 宏：ENSURE_CR0_PE（32 位）
;   AP 从实模式进入 32 位保护模式后、以及在 CPUID 之后重新确认 PE。
;   历史事故：曾把 CPUID.0B.01 的 EAX（SHIFT_COUNT）当成 CR0 用，
;   SHIFT_COUNT 为偶数时 PE 被清 → 置 PG 时 #GP(0)，AP 永远进不了长模式。
;   见 Docs/Debug/BUG_ap_cr0_cpuid_shift_count.md。
; ════════════════════════════════════════════════════════════════════════
%macro ENSURE_CR0_PE 0
    mov eax, cr0
    or  eax, CR0_PE
    mov cr0, eax
%endmacro

; ════════════════════════════════════════════════════════════════════════
; 宏：APPLY_CR4_PE_TRANSITION（32 位）
;   仅 PAE + 清 LA57/PSE；64 位段再上完整基线。
; ════════════════════════════════════════════════════════════════════════
%macro APPLY_CR4_PE_TRANSITION 0
    mov eax, cr4
    and eax, ~CR4_PE_CLR
    or  eax, CR4_PE_SET
    mov cr4, eax
%endmacro
