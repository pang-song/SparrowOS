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

  /* RW 段从 .text 结束后的下一个整页开始：VMA 页对齐，文件偏移同步对齐。
   * 显式推进 dot 而不是只靠输出段上的 ALIGN()：若 .data 为空（纯代码 app），
   * 空输出段会被 ld 省略，后续 .tdata 会按自身对齐落在 .text 页内，导致
   * 数据 PT_LOAD 起点不再是整页。显式 `. = ALIGN(0x1000)` 保证 .data（空时
   * 消失也不影响 dot）/ .tdata / .tbss / .bss 中第一个落盘段从整页起。 */
  . = ALIGN(0x1000);
  .data :
  {
    *(.data .data.*)
    *(.got .got.*)
    /* 文件背衬数据的末尾（不含 .bss）。ucongruent/ucompat 用它，
     * 普通程序不依赖；保留以维持链接期符号接口不变。 */
    __file_data_end = .;
  } :data

  /* ── TLS 模板（.tdata / .tbss）────────────────────────────────────
   * W5（Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.2）：
   *   · .tdata（非零初值）必须进 RW PT_LOAD（:data）成为文件背衬数据；
   *     .tbss（零初值）为 NOBITS，只占 VMA，不占文件。
   *   · 两者紧邻、中间不夹任何输出段：x86_64 Variant II 的 Local-Exec
   *     重定位由 ld 按「.tdata 偏移 0 → .tbss 紧随其后」计算 tpoff，
   *     运行时把模板按同样相对布局复制/清零到线程块（块首对应
   *     __tdata_start，TP 在块末）。
   *   · 不在这里写固定 ALIGN(0x1000)（那会把 TLS 对齐抬高到 4K，
   *     每线程白耗 4K，且 tpoff 变成 -0x1000）；输出段对齐由输入段
   *     最大对齐决定（如 alignas(64) __thread），__tls_align 取两者。
   *   · 用 sizeof/边界看到的真实 GCC 产物校准（GCC 16.2.1 / ld 2.47，
   *     -std=c++23 -ffreestanding -nostdlib -static -fno-PIC）：
   *       __thread int a0=1 (alignas32), int a1=2, char a2 alignas64,
   *       __thread char b0, char b1 alignas128：
   *         __tdata_start=0x402000, __tdata_end=0x402041,
   *         __tbss_start=0x402080,  __tbss_end=0x402101
   *         __tls_size=0x101, __tls_align=0x80
   *         align_up(__tls_size, __tls_align)=0x180
   *         objdump:  mov %fs:0xfffffffffffffe80,%eax  (= -0x180)
   *     即 tpoff(sym) = (sym tls offset) - align_up(__tls_size, __tls_align)；
   *     运行时 TP = block_base + align_up(__tls_size, __tls_align)。
   *   · 若程序没有任何 TLS 输入，两个输出段省略，边界符号同址
   *     （__tls_size=0），运行时不会越界复制/清零。 */
  .tdata :
  {
    __tdata_start = .;
    *(.tdata .tdata.*)
    __tdata_end = .;
  } :data

  .tbss :
  {
    __tbss_start = .;
    *(.tbss .tbss.*)
    __tbss_end = .;
  } :data

  /* TLS 模板跨度（含 .tdata 与 .tbss 间的对齐洞）和对齐；ABS 符号。
   * 运行时按 (unsigned long)__tls_align / __tls_size 取地址即数值。 */
  __tls_align = MAX(8, MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)));
  __tls_size = __tbss_end - __tdata_start;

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
