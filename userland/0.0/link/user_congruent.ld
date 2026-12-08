/*
 * userland/0.0/link/user_congruent.ld —— 「只保 congruence」的验收用链接脚本
 *
 * 以 link/user.ld 为底，唯一目的：故意产出 **p_offset / p_vaddr 都不是 4K
 * 对齐、但二者同余** 的 PT_LOAD，用来验证内核侧「宽松 ABI + 懒加载」路径：
 *   · p_vaddr ≡ p_offset (mod 4K)  —— 唯一保留的 ELF 硬约束（Linux 同款）；
 *   · 段首非页对齐：页内前缀是文件内容（映射基址 = page_align(p_vaddr)）；
 *   · 文件部分结束在页中间：边界页 = 私有 anon + 拷文件前缀 + 其余零；
 *   · 文件后的 BSS / 尾巴：匿名零页。
 *
 * 本脚本刻意让两个 LOAD 都带页内偏移：
 *   LOAD 0 (R+X) : .text 起 vaddr=0x401180 / offset=0x1180（delta=0x180）
 *                  .text 末尾 ALIGN(0x1000) → filesz=0xE80，
 *                  于是 delta+filesz = 0x1000 恰好整页 → 只有一整页 blob。
 *   LOAD 1 (R+W) : .data 起 vaddr=0x403180 / offset=0x3180（delta=0x180，
 *                  VMA 与 LMA 用 AT() 同步偏移）；
 *                  文件部分 0x100 字节 + .bss 5003 字节 →
 *                  delta+filesz=0x280（边界页），delta+memsz 跨两页。
 *
 * 之所以把 .data 放在 0x403180 而不是紧贴 .text 的 0x402xxx：内核的 VMA
 * 粒度是 4K，两个段若共用同一页（页内 prot 冲突）会被 layout 校验拒绝
 * ——这与 Linux「MAP_FIXED 后者覆盖前者」不同，是有意的更严格策略。
 *
 * 其余布局 / PHDRS / DISCARD 与 user.ld 相同；基址 0x400000。
 */

ENTRY(_start)

PHDRS
{
  text  PT_LOAD FLAGS(5);   /* PF_R | PF_X */
  data  PT_LOAD FLAGS(6);   /* PF_R | PF_W */
}

SECTIONS
{
  . = 0x400000 + SIZEOF_HEADERS;

  /* 段首故意页内偏移 0x180；AT() 让文件偏移同余（0x1180）。 */
  .text 0x401180 : AT(0x1180)
  {
    *(.text.start)
    *(.text .text.*)
    *(.rodata .rodata.*)
    /* ALIGN 到 0x402000：filesz = 0xE80，delta(0x180)+filesz = 0x1000，
     * 正好一整页文件背衬 → 验证「blob 页 + 非零 delta」。
     * 这里的 pad 仍会落盘（PROGBITS），是有意的。 */
    . = ALIGN(0x1000);
  } :text

  /* 段首页内偏移 0x180；VMA/LMA 同步偏移，保证 congruence。 */
  .data 0x403180 : AT(0x3180)
  {
    *(.data .data.*)
    __init_array_start = .;
    KEEP(*(.init_array .init_array.*))
    __init_array_end = .;
    *(.got .got.*)
    /* 文件背衬数据的末尾（不含 .bss）。故意不做 4K pad：
     * 后半页（0x3280..0x4000）必须由加载器零填充，程序侧据此核对。 */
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
