/*
 * userland/0.1/link/user_std.ld —— 0.1 世代默认链接脚本（标准页对齐布局）
 *
 * 契约（见 Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md §1.1）：
 *   · 两个 PT_LOAD，段首 / 文件偏移都 4K 对齐：
 *       LOAD 0 (R+X) : .text/.rodata/.preinit_array/.init_array/.fini_array 等
 *                      只读与代码，p_offset = p_vaddr 页对齐
 *       LOAD 1 (R+W) : .data/.got/.bss，紧接 .text 页末后的下一个整页
 *   · 不写 AT() 偏移、不留 0x180 页内 delta、不为 prot 让出半个空页；
 *   · 加载器仍接受 congruence（旧镜像 / ucongruent / ucompat 照常加载），
 *     本脚本只是把**构建 profile 的默认布局**切回标准形态。
 *
 * 为什么 .text 从 0x400000 + ALIGN(SIZEOF_HEADERS, 0x1000) 起：
 *   ELF/程序头只占文件开头不足一页，.text 从下一个整页开始 → p_offset 与
 *   p_vaddr 同时页对齐（0x401000 / 0x1000），读起来就是正常 ELF 布局。
 *
 * 为什么固定基址 0x400000、非 PIE：0.1 只支持 ET_EXEC 静态镜像，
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
  . = 0x400000 + ALIGN(SIZEOF_HEADERS, 0x1000);

  .text :
  {
    /* 入口桩固定排最前，e_entry 落在本段内且正好是段首。 */
    *(.text.start)
    *(.text .text.*)
    *(.rodata .rodata.*)
  } :text

  /* 运行时数组由 crt0 显式遍历；指针只读，全部放 R+X 段。
   *
   * GCC 产物校准（g++ -std=c++23 -ffreestanding）：
   *   · __attribute__((constructor/destructor)) 默认进 .init_array/.fini_array；
   *   · 带 priority(N) 的进 .init_array.00NNN / .fini_array.00NNN；
   *   · C++ 全局对象析构不直接进 .fini_array，而是由 .init_array 里的
   *     初始化函数调用 __cxa_atexit(&dtor, &obj, &__dso_handle) 注册。
   * 排序：init/preinit 按优先级升序、默认（无 priority）最后；
   *       fini 同向排（低优先级在前），运行时从 end 往 start 逆序调用，
   *       于是默认先跑、高优先级次之、低优先级最后（与构造镜像对称）。
   * 段已显式收进 :text，不产生 orphan，不改变两个 PT_LOAD 的页对齐。 */
  .preinit_array :
  {
    __preinit_array_start = .;
    KEEP(*(SORT_BY_INIT_PRIORITY(.preinit_array.*)))
    KEEP(*(.preinit_array))
    __preinit_array_end = .;
  } :text

  .init_array :
  {
    __init_array_start = .;
    KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
    KEEP(*(.init_array))
    __init_array_end = .;
  } :text

  .fini_array :
  {
    __fini_array_start = .;
    KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
    KEEP(*(.fini_array))
    __fini_array_end = .;
  } :text

  /* RW 段从 .text 结束后的下一个整页开始：VMA 页对齐，文件偏移同步对齐。 */
  .data ALIGN(0x1000) :
  {
    *(.data .data.*)
    *(.got .got.*)
    /* 文件背衬数据的末尾（不含 .bss）。ucongruent/ucompat 用它，
     * 普通程序不依赖；保留以维持链接期符号接口不变。 */
    __file_data_end = .;
  } :data

  .bss :
  {
    *(.bss .bss.*)
    *(COMMON)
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
