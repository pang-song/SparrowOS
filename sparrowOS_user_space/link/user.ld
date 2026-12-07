/*
 * sparrowOS_user_space/link/user.ld —— v0.0.0 用户程序独立链接脚本
 *
 * 契约（见 Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md §1）：
 *   每个 PT_LOAD:
 *     Offset   % 4096 == 0
 *     VirtAddr % 4096 == 0
 *     FileSiz  % 4096 == 0
 *     MemSiz   % 4096 == 0
 *     MemSiz   >= FileSiz
 *   无 PT_INTERP；e_entry 落在可执行 LOAD 内。
 *
 * 怎么做到 FileSiz 4K 对齐（这是本脚本存在的唯一理由）：
 *   ld 的 p_filesz 是「段内最后一个字节在文件里的位置」决定的，光靠
 *   ALIGN() 抬高位置计数器对 **PROGBITS** 段会把 pad 字节真的写进文件
 *   （输出段被拉长，且非 NOBITS 段的空洞用 fill 填充落盘）。所以在每个
 *   LOAD 的最后一个输出段末尾显式 `. = ALIGN(0x1000)`，FileSiz 就恰好
 *   是 4K 的整数倍。.bss 是 NOBITS，不影响 FileSiz，但 MemSiz 同样要
 *   pad 到 4K。
 *
 * 布局（两个 LOAD，RX + RW，无 W+X）：
 *   LOAD 0 (R+X) : ELF header + phdr + .text + .rodata + 4K pad
 *   LOAD 1 (R+W) : .data(+ .init_array) + .bss + 4K pad
 *   基址 0x400000（低半区、ET_EXEC、非 PIE）。
 */

ENTRY(_start)

PHDRS
{
  text  PT_LOAD FLAGS(5);   /* PF_R | PF_X */
  data  PT_LOAD FLAGS(6);   /* PF_R | PF_W */
  /* 不声明 PT_GNU_STACK：v0.0.0 加载器只认 PT_LOAD，少一类 phdr 就少一处
   * 「p_align 是不是 4K」的歧义（GNU_STACK 的 align 天然是 8/16）。 */
}

SECTIONS
{
  /* 文件头 + 程序头落进第一个 LOAD 的头部，保证 Offset/VirtAddr 同余且
   * 都为 0 / 0x400000。SIZEOF_HEADERS 之后对齐到 4K，让 .text 的
   * VirtAddr 也是页对齐的。 */
  . = 0x400000 + SIZEOF_HEADERS;

  /* 可选 ADDR：入口固定 0x401000（见下面 ALIGN）。
   *
   * 注意：显式 PHDRS 下，ELF header + phdr 留在文件偏移 0，但**不映射**
   * 进任何 LOAD——第一个 LOAD 从 0x1000 开始。这是有意的：
   *   - 严格 ABI 只约束 LOAD 自身，不要求 header 可见；
   *   - v0.0.0 加载器从解包镜像里读 phdr，不靠 AT_PHDR；
   *   - 若硬要 header 页进 LOAD（ld 会因为段首落在 0x4000e8 而破坏
   *     VirtAddr 4K 对齐），反而牺牲 Strict ABI。将来需要 AT_PHDR 时
   *     单独加一个 PT_PHDR + 段首填充，不要在这里偷偷改。 */
  .text : ALIGN(0x1000)
  {
    /* 入口桩固定排最前，e_entry 落在 [vaddr, vaddr+memsz) 内且第一条
     * 取指地址就是段首，便于加载器/调试对齐。 */
    *(.text.start)
    *(.text .text.*)
    *(.rodata .rodata.*)
    . = ALIGN(0x1000);          /* ← FileSiz 4K pad（PROGBITS 会落盘） */
  } :text

  .data : ALIGN(0x1000)
  {
    *(.data .data.*)
    __init_array_start = .;
    KEEP(*(.init_array .init_array.*))
    __init_array_end = .;
    *(.got .got.*)
    . = ALIGN(0x1000);          /* ← FileSiz 4K pad */
  } :data

  .bss : ALIGN(0x1000)
  {
    *(.bss .bss.*)
    *(COMMON)
    . = ALIGN(0x1000);          /* ← MemSiz 4K pad（NOBITS，不落盘） */
  } :data

  /* 这些段不是加载契约的一部分，且 .note 若成独立 LOAD 会产生
   * FileSiz 非 4K 的段（内核 kernel.elf 踩过这个坑），一律丢弃。 */
  /DISCARD/ :
  {
    *(.note .note.*)
    *(.comment)
    *(.eh_frame .eh_frame.*)
    *(.interp)
  }
}
