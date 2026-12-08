/*
 * userland/0.0/link/user_unpadded.ld —— 非页对齐 FileSiz/MemSiz 的验收用链接脚本
 *
 * 以 link/user.ld 为底，唯一目的：故意产出 FileSiz / MemSiz 非 4K 对齐的
 * RW PT_LOAD，用来验证内核侧的「懒分配 + 部分页零填充」路径：
 *   · 文件尾不足一页：私有 anon 页 + 拷文件尾 + 其余零；
 *   · BSS / 文件后部分：匿名零页；
 *   · p_vaddr / p_offset 仍 4K 对齐，p_align 仍 0x1000。
 *
 * 与 user.ld 的差异（只改这三处）：
 *   1. .data 末尾的 ` . = ALIGN(0x1000);` 删除 → FileSiz 非 4K；
 *   2. .bss  末尾的 ` . = ALIGN(0x1000);` 删除 → MemSiz  非 4K；
 *   3. .data 结束前加全局符号 `__file_data_end = .;`，供程序侧拿到
 *      「文件背衬数据的最后一个字节之后」的地址，进而逐字节核对
 *      该地址到所在 4K 页末尾必须全 0。
 *   .text 的 ALIGN 保留（LOAD0 仍页对齐），其余布局 / PHDRS / DISCARD 不变。
 *
 * 布局（两个 LOAD，RX + RW，无 W+X）：
 *   LOAD 0 (R+X) : ELF header + phdr + .text + .rodata + 4K pad
 *   LOAD 1 (R+W) : .data(+ .init_array) + .bss（无 pad → 非页对齐）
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
    /* 文件背衬数据的末尾（不含 .bss）。故意不做 4K pad：
     * 后半页必须由加载器零填充，程序侧据此核对。 */
    __file_data_end = .;
  } :data

  .bss : ALIGN(0x1000)
  {
    *(.bss .bss.*)
    *(COMMON)
    /* 故意不做 4K pad → MemSiz 非页对齐。 */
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
