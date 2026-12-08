/*
 * userland/0.0/link/user_relaxed.ld —— 0.0 世代默认链接脚本（只保 congruence）
 *
 * 契约（见 Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md §1.1）：
 *   每个 PT_LOAD 只要求
 *     p_offset ≡ p_vaddr (mod 4096)      ← 唯一保留的对齐硬约束
 *     p_memsz >= p_filesz、p_memsz > 0
 *   不再要求 p_offset / p_vaddr / p_filesz / p_memsz 各自 4K 对齐。
 *   无 PT_INTERP；e_entry 落在可执行 LOAD 内。
 *
 * 本脚本刻意让两个 LOAD 的段首都带页内偏移 delta = 0x180：
 *   LOAD 0 (R+X) : .text 起 vaddr=0x401180 / offset=0x180（AT 让 LMA 同余）
 *                  .text 末尾 ALIGN(0x1000) → filesz=0xE80，
 *                  delta+filesz = 0x1000 恰好整页 → 一整页 blob。
 *   LOAD 1 (R+W) : .data 起 vaddr=0x403180 / offset=0x1180（delta=0x180）
 *                  文件部分 0x100 字节 + .bss 5003 字节 →
 *                  delta+filesz=0x280（边界页），delta+memsz 跨两页。
 *
 * 这样每个用户程序都会走到内核的宽松 ABI 路径（所有程序都是验收样本，
 * 而不只是专门的 ucongruent）：页内前缀 / 整页文件 → blob；文件尾 →
 * 私有 anon + 拷页首前缀；文件后 BSS → 匿名零页。
 *
 * 为什么 .data 放在 0x403180（页 0x403000）而不是紧贴 .text 的 0x402xxx：
 * 内核 VMA 粒度是 4K，同一页内 prot 不同的两个 LOAD 会被 layout 校验
 * 拒绝（比 Linux「MAP_FIXED 后者覆盖前者」更严格，是有意策略）。
 *
 * 为什么固定基址 0x400000、非 PIE：0.0 只支持 ET_EXEC 静态镜像，
 * 无 ASLR；入口地址固定便于日志和调试对齐。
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

  /* 段首故意页内偏移 0x180；AT() 让文件偏移同余。 */
  .text 0x401180 : AT(0x1180)
  {
    /* 入口桩固定排最前，e_entry 落在 [vaddr, vaddr+memsz) 内且第一条
     * 取指地址就是段首（此段首非页对齐，正好检验 loader 的 offset 修正）。 */
    *(.text.start)
    *(.text .text.*)
    *(.rodata .rodata.*)
    /* ← filesz 到此为止；delta(0x180)+filesz = 0x1000，整页 blob。 */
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
     * 后半页（…3280..…4000）必须由加载器零填充，验收程序据此核对。 */
    __file_data_end = .;
  } :data

  .bss :
  {
    *(.bss .bss.*)
    *(COMMON)
    /* 故意不做 4K pad → MemSiz 非页对齐。 */
  } :data

  /* 这些段不是加载契约的一部分，且 .note 若成独立 LOAD 会产生
   * FileSiz 非 4K 的段（kernel.elf 踩过这个坑），一律丢弃。 */
  /DISCARD/ :
  {
    *(.note .note.*)
    *(.comment)
    *(.eh_frame .eh_frame.*)
    *(.interp)
  }
}
