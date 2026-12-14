/*
 * userland/0.0/link/user_relaxed.ld —— 宽松 congruence 专项链接脚本
 *
 * 注意（2026-12-14 P2 设计方拍板）：**本脚本已不是默认**。
 *   普通用户程序的默认布局 = link/user_std.ld（两个 4K 页对齐的 PT_LOAD，
 *   无页内 delta、无 prot 让位空档）。本脚本只给显式选用它的**宽松 ABI
 *   专项样本**使用：
 *     · ucongruent —— 段首 delta / 边界页零填充 / BSS 匿名零页；
 *                    &g_data 必须非页对齐，否则程序 exit(6)；
 *     · ucompat    —— 非页对齐 FileSiz / MemSiz 的部分页零填充验收。
 *   加载器继续接受 congruence（兼容旧镜像与专项测试），这只是构建 profile
 *   默认值的调整，不是 UABI 版本变更。
 *
 * 契约（见 Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md §1.1）：
 *   每个 PT_LOAD 只要求
 *     p_offset ≡ p_vaddr (mod 4096)      ← 唯一保留的对齐硬约束
 *     p_memsz >= p_filesz、p_memsz > 0
 *   不再要求 p_offset / p_vaddr / p_filesz / p_memsz 各自 4K 对齐。
 *   无 PT_INTERP；e_entry 落在可执行 LOAD 内。
 *
 * 本脚本刻意让两个 LOAD 的段首都带页内偏移 delta = 0x180（仅专项样本）：
 *   LOAD 0 (R+X) : .text 起 vaddr=0x401180 / offset=0x180（AT 让 LMA 同余）
 *                  .text 末尾 ALIGN(0x1000)
 *   LOAD 1 (R+W) : .data 紧接 .text 结束后的下一个整页 + 0x180（同余）
 *                  文件部分若干字节 + .bss → 段尾不整页
 *
 * 这样显式用本脚本的专项样本能持续验收内核的宽松 ABI 路径：
 * 页内前缀 / 整页文件 → blob；文件尾 → 私有 anon + 拷页首前缀；
 * 文件后 BSS → 匿名零页。普通程序已不再走这条布局（见 user_std.ld）。
 *
 * 为什么 .data 不写死地址（2026-12-14 改）：
 *   旧版把 .data 钉在 0x403180，等价于「.text 最多两页」的隐性预算；
 *   0.2.0.2 给 runtime 加 16 个 VFS shim 后 upc_futex 正好多出几十字节，
 *   ALIGN(0x1000) 把 .text 顶到第三页，.data 直接与 .text 的 LMA 重叠
 *   （ld: section .bss VMA overlaps section .text VMA）。现在是
 *   **.text 结束后的下一个整页 + 同样的 0x180**：
 *     VMA = text_end + 0x1000 + 0x180（text_end 已 4K 对齐）
 *     LMA = LOADADDR(.text) + SIZEOF(.text) + 0x1000 + 0x180
 *   两个表达式同增同减，congruence 恒成立；.text 页数变化不再需要改地址。
 *   专项样本仍可能长大，这条动态 .data 规则保留。
 *
 * 为什么 .data 与 .text 之间留一个整页空档：
 *   内核 VMA 粒度是 4K，同一页内 prot 不同的两个 LOAD 会被 layout 校验
 *   拒绝（比 Linux「MAP_FIXED 后者覆盖前者」更严格，是有意策略）。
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

  /* 段首页内偏移 0x180；VMA/LMA 同步偏移，保证 congruence。
   * .data 跟着 .text 的页数走（旧的固定 0x403180 是两页预算，见文件头）。 */
  .data . + 0x1180 : AT(LOADADDR(.text) + SIZEOF(.text) + 0x1000 + 0x180)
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
