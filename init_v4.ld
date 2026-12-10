ENTRY(_init_entry)

/* ============================================================================
 * init_v4.ld — init.elf 链接脚本（v4 布局候选，与 init.ld 并存）
 *
 * 老脚本 init.ld 原样保留（v3 世界：恒等映射、基线 0x101000000）。
 * 本脚本是 v4 世界的第一块落地：只改链接布局，不改代码，不进 CMake。
 * 试链接方式见文件末尾注释。
 *
 * 地址世界（见 Docs/init_init/init_v4_init_tmp_table.md / Docs/abi/ 页表切换图）：
 *
 *   [0, 32T)      uefi_loader 临时蹦床：loader 自己可执行、可寻址的那一段
 *   [32T, 128T)   init 活动区：本镜像整体落在活动区起点
 *
 * 段布局（低 → 高，五段；每段的基址与尺寸都按 4 KiB 对齐）：
 *
 *   .text     r-x    代码
 *   [4K 洞]          ← 栈下 guard
 *   .stack    rw-    512 KiB，NOLOAD（无文件内容）
 *   [4K 洞]          ← 栈上 guard
 *   .rodata   r--    只读数据
 *   .data     rw-    可写数据
 *   .bss      rw-    BSS（NOLOAD），.heap / .ringlog 挂在段尾
 *
 * 两条不显然但必须成立的约定：
 *
 *  1) guard 是「地址空洞」，不是「带 NOLOAD 的段」。
 *     它刻意不出现在程序头里：loader 只按 PT_LOAD 铺页，空洞因此天然不映射，
 *     栈溢出/下溢立刻 #PF。若给 guard 建段（哪怕 NOLOAD），loader 按 p_memsz
 *     一铺页就把 guard 也铺上了，guard 变成普通内存。
 *
 *  2) .heap / .ringlog 并入 .bss 段，但【顺序】保持 heap 在前、ringlog 在后。
 *     phase_4.5 自裁区间是 [__init_text_start, __init_heap_end)，
 *     ringlog 必须在 heap_end 之外：它的页在 phase_3b 已被置 kernel_persisit，
 *     不能被自裁循环再置 free（见 src/init/init_init.cpp:288 附近、
 *     src/init/phase_3b.cpp:89 附近）。
 *
 * 物理加载约定（v4）：
 *   本脚本只定义虚拟布局。p_paddr 与 p_vaddr 同值，仅是 ELF 的链接镜像；
 *   loader 不再把 p_paddr 当加载地址（AllocateAddress 撞保留区已踩过坑），
 *   而是 AllocateAnyPages 取一段连续物理区 P，按
 *   "P + (vaddr - INIT_BASE)" 放置内容、并建立
 *   [INIT_BASE, INIT_BASE+__init_image_size) → P 的映射。
 *   guard 空洞不在任何 PT_LOAD 里，因此保持不映射。
 * ========================================================================== */

INIT_BASE       = 0x200000000000;   /* 32 TiB：init 活动区基址 */
INIT_IMAGE_SIZE = 16M;              /* 活动区里留给 init 映像的上限 */
INIT_STACK_SIZE = 512K;
INIT_GUARD_SIZE = 4K;
INIT_HEAP_SIZE  = 2M;
INIT_RING_SIZE  = 2M;
INIT_ALIGN      = 4K;

/* is_addr_kernel_address() 的判据（src/utils/util.cpp:142）：
 * init 自己的世界全在低半，任何「≥ 此值」的地址都不是内核地址。
 * canonical 分界是 x86_64 架构事实，不是可调参数。
 * 注意：不能再写 INIT_BASE —— 那样 init 自己的映像会被判成内核地址。 */
base_kernel_address = 0x0000800000000000;

MEMORY {
    INIT_RAM (rwx) : ORIGIN = INIT_BASE, LENGTH = INIT_IMAGE_SIZE
}

/* 说明：每个输出段都写【显式地址】而不是靠 ". += 洞"。
 * 带 `> INIT_RAM` 的输出段由 region 游标定位，顶层 `. +=` 会被游标覆盖
 * （实测：gap 会被无声吃掉）。显式地址既能钉住 hole，又保留 region 溢出检查。 */
SECTIONS {
    /* ---------------- 1/5  .text (r-x) ---------------- */
    .text ORIGIN(INIT_RAM) : ALIGN(INIT_ALIGN) {
        __init_text_start = .;
        *(.text .text.*)
        /* clang -mcmodel=large 把函数/常量拆进 .l* 节（gcc 不拆）——
         * 两种工具链都要能链接，显式收进来，不留给 orphan 落位 */
        *(.ltext .ltext.*)
        . = ALIGN(INIT_ALIGN);
        __init_text_end = .;
    } > INIT_RAM :text

    /* ---------------- 栈下 guard（4 KiB 地址空洞，不属任何段） ---------------- */
    __init_stack_guard_lo_start = __init_text_end;
    __init_stack_guard_lo_end   = __init_stack_guard_lo_start + INIT_GUARD_SIZE;
    __init_stack_guard_lo_size  = __init_stack_guard_lo_end - __init_stack_guard_lo_start;

    /* ---------------- 2/5  .stack (rw-, NOLOAD) ---------------- */
    .stack __init_stack_guard_lo_end (NOLOAD) : ALIGN(INIT_ALIGN) {
        __init_stack_start = .;
        . += INIT_STACK_SIZE;
        __init_stack_end = .;
    } > INIT_RAM :stack

    /* ---------------- 栈上 guard（4 KiB 地址空洞，不属任何段） ---------------- */
    __init_stack_guard_hi_start = __init_stack_end;
    __init_stack_guard_hi_end   = __init_stack_guard_hi_start + INIT_GUARD_SIZE;
    __init_stack_guard_hi_size  = __init_stack_guard_hi_end - __init_stack_guard_hi_start;

    /* ---------------- 3/5  .rodata (r--) ---------------- */
    .rodata __init_stack_guard_hi_end : ALIGN(INIT_ALIGN) {
        __init_rodata_start = .;
        *(.rodata .rodata.*)
        *(.lrodata .lrodata.*)
        *(.eh_frame .eh_frame.*)
        . = ALIGN(INIT_ALIGN);
        __init_rodata_end = .;
    } > INIT_RAM :rodata

    /* ---------------- 4/5  .data (rw-) ---------------- */
    .data __init_rodata_end : ALIGN(INIT_ALIGN) {
        __init_data_start = .;
        *(.data .data.*)
        *(.ldata .ldata.*)
        *(.got .got.*)
        *(.*array)
        *(.note.*)
        *(.gnu.property)
        . = ALIGN(INIT_ALIGN);
        __init_data_end = .;
    } > INIT_RAM :data

    /* ---------------- 5/5  .bss (rw-, NOLOAD)：BSS + 堆 + 日志环 ---------------- */
    .bss __init_data_end (NOLOAD) : ALIGN(INIT_ALIGN) {
        __init_bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        *(.lbss .lbss.*)
        . = ALIGN(INIT_ALIGN);
        __init_bss_end = .;             /* BSS 正文末尾；heap/ringlog 在它之后 */

        /* 堆：linktime_init 的底座（src/init/init_init.cpp:79） */
        __init_heap_start = .;
        . += INIT_HEAP_SIZE;
        __init_heap_end = .;            /* phase_4.5 自裁区间上界 */

        /* 日志环 backing buffer（init_printk / DmesgRingBuffer_v2）：
         * NOLOAD，靠 init_ring_bind 清零；必须在自裁区间之外 */
        __init_ringlog_start = .;
        . += INIT_RING_SIZE;
        __init_ringlog_end = .;
    } > INIT_RAM :bss

    /* ---------------- 段尺寸 / 映像边界 ---------------- */
    /* 尺寸一律用 start/end 相减：SIZEOF(.bss) 会把 heap/ringlog 一起算进去，
     * 与 __init_bss_end 的语义对不上 */
    __init_text_size    = __init_text_end    - __init_text_start;
    __init_rodata_size  = __init_rodata_end  - __init_rodata_start;
    __init_data_size    = __init_data_end    - __init_data_start;
    __init_bss_size     = __init_bss_end     - __init_bss_start;
    __init_stack_size   = __init_stack_end   - __init_stack_start;
    __init_heap_size    = __init_heap_end    - __init_heap_start;
    __init_ringlog_size = __init_ringlog_end - __init_ringlog_start;

    __init_image_start = ORIGIN(INIT_RAM);
    __init_image_end   = __init_ringlog_end;
    __init_image_size  = __init_image_end - __init_image_start;
}

/* 段权限：五段各自独立 PT_LOAD，顺序与 VMA 递增一致。
 * .stack / .bss 是 NOLOAD ⇒ p_filesz = 0，p_memsz 按段尺寸，只有内存没有文件内容。 */
PHDRS {
    text   PT_LOAD FLAGS(5);   /* PF_R | PF_X  */
    stack  PT_LOAD FLAGS(6);   /* PF_R | PF_W  */
    rodata PT_LOAD FLAGS(4);   /* PF_R         */
    data   PT_LOAD FLAGS(6);   /* PF_R | PF_W  */
    bss    PT_LOAD FLAGS(6);   /* PF_R | PF_W  */
}

/* ---------------- 不变量断言：布局漂了就在链接期炸，不留到运行期 ---------------- */
ASSERT(__init_text_start == INIT_BASE && (__init_text_start & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: image base must be INIT_BASE and 4K aligned")
ASSERT((__init_text_size & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: .text size not 4K aligned")

ASSERT(__init_stack_start == __init_text_end + INIT_GUARD_SIZE,
       "init_v4.ld: lower stack guard must be exactly one 4K hole")
ASSERT((__init_stack_start & (INIT_ALIGN - 1)) == 0 && __init_stack_size == INIT_STACK_SIZE,
       "init_v4.ld: .stack must be 4K aligned with exactly INIT_STACK_SIZE")

ASSERT(__init_rodata_start == __init_stack_end + INIT_GUARD_SIZE,
       "init_v4.ld: upper stack guard must be exactly one 4K hole")
ASSERT((__init_rodata_start & (INIT_ALIGN - 1)) == 0 && (__init_rodata_size & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: .rodata base/size not 4K aligned")
ASSERT((__init_data_start & (INIT_ALIGN - 1)) == 0 && (__init_data_size & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: .data base/size not 4K aligned")
ASSERT((__init_bss_start & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: .bss base not 4K aligned")
ASSERT((SIZEOF(.bss) & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: .bss segment size not 4K aligned")
ASSERT((__init_heap_start & (INIT_ALIGN - 1)) == 0 && __init_heap_size == INIT_HEAP_SIZE,
       "init_v4.ld: .heap must be 4K aligned with exactly INIT_HEAP_SIZE")
ASSERT((__init_ringlog_start & (INIT_ALIGN - 1)) == 0 && __init_ringlog_size == INIT_RING_SIZE,
       "init_v4.ld: .ringlog must be 4K aligned with exactly INIT_RING_SIZE")
ASSERT(__init_ringlog_start >= __init_heap_end,
       "init_v4.ld: .ringlog must live outside the phase_4.5 self-erase range")

ASSERT((__init_image_end & (INIT_ALIGN - 1)) == 0,
       "init_v4.ld: image end not 4K aligned")
ASSERT(__init_image_size <= INIT_IMAGE_SIZE,
       "init_v4.ld: image exceeds INIT_IMAGE_SIZE, bump INIT_IMAGE_SIZE deliberately")

/* ============================================================================
 * 试链接（不动 CMake，不覆盖 init.elf）：
 *
 *   cd build
 *   SRC=$(realpath ..)
 *   CMD=$(ninja -t commands init.elf | tail -1)
 *   CMD=${CMD/-T"$SRC/init.ld"/-T"$SRC/init_v4.ld"}
 *   CMD=${CMD/-o init.elf/-o init_v4.elf}
 *   eval "$CMD"
 *
 * （先跑一次 ninja init.elf 保证对象文件是最新的；本脚本只替换 -T 与输出名。）
 * ========================================================================== */
