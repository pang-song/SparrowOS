ENTRY(_panic_entry)

/* ============================================================================
 * panic.ld — panic.elf 链接脚本（MVP，固定地址 / 非 PIE）
 *
 * 地址世界（与 Docs/Panic/panic_elf_draft.md §4 一致）：
 *   PANIC_BASE = 64 TiB —— panic.elf 自身五段
 *   低半 [0, MAXPHYADDR) 由 init 的 panic_table 预铺恒等映射（本脚本不关心）
 *
 * 五段（每段基址/尺寸 4 KiB 对齐）：
 *   .text    r-x
 *   [guard]        ← 栈下 guard（地址空洞，不属任何 PT_LOAD，永不映射）
 *   .stack   rw-   64 KiB，NOLOAD
 *   [guard]        ← 栈上 guard
 *   .rodata  r--
 *   .data    rw-
 *   .bss     rw-   NOLOAD
 *
 * 两个必须成立的约定：
 *   1) guard 是地址空洞，不是 NOLOAD 段。给 guard 建段 = loader 按 p_memsz
 *      一铺页就把它铺上了，guard 变普通内存。
 *   2) 入口 _panic_entry 必须在 .text 起点（ELF e_entry 由 init 拷进 bbs）。
 * ========================================================================== */

PANIC_BASE      = 0x400000000000;   /* 64 TiB */
PANIC_IMAGE_MAX = 16M;
/* 64 KiB，与 init.elf 的 INIT_STACK_SIZE 同量级：panic.ld 与 init.ld 跑的是
 * 同一份 RavenFS 核心（mount 的 4K SB 拷贝、B+tree RMW 的调用链），16 KiB
 * 在 mount::boot 就溢出到栈下 guard（2026-10-31 TCG：#PF → #DF → 三重故障，
 * CR2 落在 [__panic_stack_start-4K, __panic_stack_start) 的 guard 空洞）。
 * 栈是 NOLOAD，加大不占文件体积，只改映射范围。 */
PANIC_STACK_SIZE = 64K;
PANIC_GUARD_SIZE = 4K;
PANIC_ALIGN      = 4K;

/* is_addr_kernel_address() 判据：panic.elf 在低半（< 2^47），不是内核地址 */
base_kernel_address = 0x0000800000000000;

MEMORY {
    PANIC_RAM (rwx) : ORIGIN = PANIC_BASE, LENGTH = PANIC_IMAGE_MAX
}

SECTIONS {
    /* ---------------- 1/5 .text (r-x) ---------------- */
    .text ORIGIN(PANIC_RAM) : ALIGN(PANIC_ALIGN) {
        __panic_text_start = .;
        *(.text .text.*)
        *(.ltext .ltext.*)
        . = ALIGN(PANIC_ALIGN);
        __panic_text_end = .;
    } > PANIC_RAM :text

    /* 栈下 guard：4K 地址空洞 */
    __panic_stack_guard_lo_start = __panic_text_end;
    __panic_stack_guard_lo_end   = __panic_stack_guard_lo_start + PANIC_GUARD_SIZE;

    /* ---------------- 2/5 .stack (rw-, NOLOAD) ---------------- */
    .stack __panic_stack_guard_lo_end (NOLOAD) : ALIGN(PANIC_ALIGN) {
        __panic_stack_start = .;
        . += PANIC_STACK_SIZE;
        __panic_stack_end = .;
    } > PANIC_RAM :stack

    /* 栈上 guard：4K 地址空洞 */
    __panic_stack_guard_hi_start = __panic_stack_end;
    __panic_stack_guard_hi_end   = __panic_stack_guard_hi_start + PANIC_GUARD_SIZE;

    /* ---------------- 3/5 .rodata (r--) ---------------- */
    .rodata __panic_stack_guard_hi_end : ALIGN(PANIC_ALIGN) {
        __panic_rodata_start = .;
        *(.rodata .rodata.*)
        *(.lrodata .lrodata.*)
        *(.eh_frame .eh_frame.*)
        . = ALIGN(PANIC_ALIGN);
        __panic_rodata_end = .;
    } > PANIC_RAM :rodata

    /* ---------------- 4/5 .data (rw-) ---------------- */
    .data __panic_rodata_end : ALIGN(PANIC_ALIGN) {
        __panic_data_start = .;
        *(.data .data.*)
        *(.ldata .ldata.*)
        *(.got .got.*)
        *(.*array)
        *(.note.*)
        *(.gnu.property)
        . = ALIGN(PANIC_ALIGN);
        __panic_data_end = .;
    } > PANIC_RAM :data

    /* ---------------- 5/5 .bss (rw-, NOLOAD) ---------------- */
    .bss __panic_data_end (NOLOAD) : ALIGN(PANIC_ALIGN) {
        __panic_bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        *(.lbss .lbss.*)
        . = ALIGN(PANIC_ALIGN);
        __panic_bss_end = .;
    } > PANIC_RAM :bss

    __panic_image_start = ORIGIN(PANIC_RAM);
    __panic_image_end   = __panic_bss_end;
    __panic_image_size  = __panic_image_end - __panic_image_start;
}

PHDRS {
    text   PT_LOAD FLAGS(5);   /* PF_R | PF_X */
    stack  PT_LOAD FLAGS(6);   /* PF_R | PF_W */
    rodata PT_LOAD FLAGS(4);   /* PF_R        */
    data   PT_LOAD FLAGS(6);   /* PF_R | PF_W */
    bss    PT_LOAD FLAGS(6);   /* PF_R | PF_W */
}

/* ---------------- 不变量：布局漂了就在链接期炸 ---------------- */
ASSERT(__panic_text_start == PANIC_BASE, "panic.ld: text must start at PANIC_BASE")
ASSERT((__panic_text_end & (PANIC_ALIGN - 1)) == 0, "panic.ld: text size not 4K aligned")
ASSERT(__panic_stack_start == __panic_text_end + PANIC_GUARD_SIZE,
       "panic.ld: lower stack guard must be exactly one 4K hole")
ASSERT(__panic_rodata_start == __panic_stack_end + PANIC_GUARD_SIZE,
       "panic.ld: upper stack guard must be exactly one 4K hole")
ASSERT((__panic_rodata_start & (PANIC_ALIGN - 1)) == 0, "panic.ld: rodata base not aligned")
ASSERT((__panic_data_start & (PANIC_ALIGN - 1)) == 0, "panic.ld: data base not aligned")
ASSERT((__panic_bss_start & (PANIC_ALIGN - 1)) == 0, "panic.ld: bss base not aligned")
ASSERT((__panic_image_size <= PANIC_IMAGE_MAX), "panic.ld: image too large")
