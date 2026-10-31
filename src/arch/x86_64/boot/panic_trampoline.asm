; ============================================================================
; panic_trampoline.asm — 低半恒等蹦床（panic 世界入口跳板）
;
; 链接地址 = 物理地址 = 0x80000（kld.ld 的 TRAMP 区，固定 4K 页）。
; 它在三张根里都必须是 va==pa 的可执行映射：
;   kernel_tmp_table（E4，init 预铺） / kernel_table（E5，mem_init 低半装载）
;   / panic_table（init 的 P4 预铺）。
;
; 进入约定（由 panic_v2.cpp 填好再 jmp 过来）：
;   rdi = bbs 的 panic 世界 VA = panic_img_paddr_access_window.vbase() + bbs_pa
;         （panic.elf **唯一**入口参数 arg0；vbase 藏在 arg0 里，由 panic.elf
;          从 bbs 的窗口描述反解 —— 自指引导，见 panic/main.cpp）
;   rax = panic_table 根（CR3）
;   rcx = panic.elf 入口 VA（64TB）
;
; 纪律：
;   · 切 CR3 前清 CR4.PGE（global TLB 条目不随 CR3 刷新）；
;   · mov cr3 到下一条指令必须在同一页（本页），中间不得 push/call；
;   · 切表后栈在 kernel 高半（panic_table 高半为空）→ 必须立刻把 rsp 装成
;     panic.elf 自己的栈顶；该值从 bbs（窗内 VA，arg0）读，偏移是契约：
;     panic_bbs_t::panic_stack_top @ 208（init 侧有 static_assert）。
;
; panic_trampoline 的 C 侧符号由 boot/panic_v2.h 声明、panic_v2.cpp 取地址。
; ============================================================================

BITS 64

global panic_trampoline

SECTION .panic_trampoline progbits alloc exec nowrite align=4096

panic_trampoline:
    cli

    ; ── 清 CR4.PGE（bit7）：否则 global 条目在换 CR3 后残留 ──
    mov r8, cr4
    and r8, 0xFFFFFF7F
    mov cr4, r8

    ; ── 换页表：纯加载，不读页表 ──
    mov cr3, rax

    ; ── 装 panic.elf 栈顶（bbs 在物理访问窗内；rdi 已经是它的 panic 世界 VA）──
    ; offsetof(panic_bbs_t, panic_stack_top) == 208（init 侧 static_assert 钉住）
    mov rsp, [rdi + 208]

    ; ── 跳 64TB 入口（panic_table 已映射）──
    jmp rcx

    ; 填充到整页：保证切表后的下一条指令永远落在本页内。
    times 4096 - ($ - panic_trampoline) nop
