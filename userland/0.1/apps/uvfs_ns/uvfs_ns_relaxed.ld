/*
 * userland/0.1/apps/uvfs_ns/uvfs_ns_relaxed.ld
 *   —— uvfs_ns 专用链接脚本（0.2.0.2 J4 起）
 *
 * 与 userland/0.0/link/user_relaxed.ld 同一份 ABI 契约（只保 congruence：
 * p_offset ≡ p_vaddr (mod 4096)，无 PT_INTERP，段首页内偏移 0x180），
 * 唯一区别是 **.data 的地址不再写死**：
 *
 *   · 共享脚本把 .data 钉在 0x403180（允许 .text 最多到页 0x403000）；
 *   · uvfs_ns 按 D-h 是「该版本 VFS 用户态面的完整自测」，S1..S4 会持续
 *     增长；J4 的 S3 已把 .text 顶到第三页（页 0x404000），写死的 .data
 *     会与 .text 的 LMA 重叠（ld: section .data LMA overlaps section .text）。
 *   · 这里把 .data 放在 **.text 结束后的下一个整页 + 同样 0x180 偏移**：
 *       VMA = text_end + 0x1000 + 0x180（text_end 已是 4K 对齐）
 *       LMA = LOADADDR(.text) + SIZEOF(.text) + 0x1000 + 0x180
 *     两个表达式同增同减，congruence 恒成立；text 页数变化不再需要
 *     改地址。
 *
 * 只改 uvfs_ns 一个程序：其它用户程序继续用 user_relaxed.ld，产物布局
 * 字节不变（0.1 世代默认链接布局不因本文件的出现而漂移）。
 */

ENTRY(_start)

PHDRS
{
  text  PT_LOAD FLAGS(5);   /* PF_R | PF_X */
  data  PT_LOAD FLAGS(6);   /* PF_R | PF_W */
  /* 不声明 PT_GNU_STACK：加载器只认 PT_LOAD，栈权限固定 RW+NX。 */
}

SECTIONS
{
  . = 0x400000 + SIZEOF_HEADERS;

  /* 段首页内偏移 0x180；AT() 让文件偏移同余。 */
  .text 0x401180 : AT(0x1180)
  {
    *(.text.start)
    *(.text .text.*)
    *(.rodata .rodata.*)
    /* .text 保持整页收尾（loader 的「整页 blob」路径）。 */
    . = ALIGN(0x1000);
  } :text

  /* .data 跟着 .text 的页数走（见文件头）。 */
  .data . + 0x1180 : AT(LOADADDR(.text) + SIZEOF(.text) + 0x1000 + 0x180)
  {
    *(.data .data.*)
    __init_array_start = .;
    KEEP(*(.init_array .init_array.*))
    __init_array_end = .;
    *(.got .got.*)
    /* 文件背衬数据末尾（不含 .bss）：后半页由加载器零填充。 */
    __file_data_end = .;
  } :data

  .bss :
  {
    *(.bss .bss.*)
    *(COMMON)
    /* 故意不做 4K pad → MemSiz 非页对齐。 */
  } :data

  /DISCARD/ :
  {
    *(.note .note.*)
    *(.comment)
    *(.eh_frame .eh_frame.*)
    *(.interp)
  }
}
