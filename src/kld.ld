ENTRY(_kernel_Init)
__KImgSize = 128M;
EXTERN(PAGE_LEVEL)
PAGE_LEVEL_5 = 0xFF00000000000000;
PAGE_LEVEL_4 = 0xFFFF800000000000;
ap_bootstrap_base = 0x4000;
init_sec_size   = 0x100000;
KImgphybase = 0x2000000;
PROVIDE(KImgphybase = 0x2000000);


KImgvbase = PAGE_LEVEL_4;
Koffset = KImgvbase - KImgphybase;
base_kernel_address = KImgvbase;

MEMORY {
    /* 虚拟内存内核主体区域 */
    VRAM (rwx) : ORIGIN = KImgvbase, LENGTH = __KImgSize
    /*物理内存初始化代码区 */
    init (rx) : ORIGIN = ap_bootstrap_base, LENGTH = init_sec_size
    /* panic 低半恒等蹦床页：VA == PA == 0x80000（<1MB，避开 IVT/BDA 与
       video/BIOS ROM；不参与高半映像）。E4/E5 切 CR3 的落点。
       独立 MEMORY 区是为了让 VA/PA 都被钉死成 0x80000——不是"某段之后"。 */
    tramp (rx) : ORIGIN = 0x80000, LENGTH = 0x1000
}

SECTIONS { 
    . = ap_bootstrap_base;
    .ap_bootstrap_text : {
        ap_bootstrap_begin = .;
        *(.ap_bootstrap_text)
        . = ALIGN(4096);
        ap_bootstrap_end = .;
    } > init : ap_bootstrap_text
    .ap_bootstrap_rodata : {
        ap_bootstrap_begin = .;
        *(.ap_bootstrap_rodata)
        . = ALIGN(4K);
        ap_bootstrap_end = .;
    } > init : ap_bootstrap_rodata
    .ap_bootstrap_data : {
        ap_bootstrap_begin = .;
        *(.ap_bootstrap_data)
        . = ALIGN(4K);
        ap_bootstrap_end = .;
    } > init : ap_bootstrap_data
    .ap_bootstrap_stack : {
        ap_bootstrap_begin = .;
        *(.ap_bootstrap_stack)
        . = ALIGN(4K);
        ap_bootstrap_end = .;
    } > init : ap_bootstrap_stack
    /* panic 蹦床：VA == PA == 0x80000（低半恒等）。
       装载者：init Phase 3a 在借用 kernel.elf 时校验 section 契约并把内容
       落到此处（与 ap_bootstrap_* 一起产出 kernel_low_segments 资产）；
       kernel 侧 mem_init::load_low_half_segments 只按该正式资产映射进
       kernel_table，不再读 ELF/拷贝。E4 在 mem_init 之前就要用它，所以
       init Phase 3a/4 必须先铺好。 */
    .panic_trampoline : {
        panic_trampoline_begin = .;
        *(.panic_trampoline)
        . = ALIGN(4K);
        panic_trampoline_end = .;
    } > tramp :panic_trampoline
    . = KImgvbase;
    .text : {
        text_begin = .;
         *(.text .text.*)
         . = ALIGN(2M);
         text_end = . ;
    } > VRAM :text
    /* 这里曾经有一行 `*(.*array)`：它把各 TU 的 .init_array/.fini_array 收进
       .data，于是"全局构造函数"被安静地吸收成几个函数指针躺在数据段里，
       永远不会被调用（宪法 §3.4 禁全局构造）。收与不收看起来一样，但收会
       让越界者以为"已经初始化了"。现在改为显式 /DISCARD/（见文件末尾），
       出现即在此签名，不再有"看起来处理过"的假象。
       同理 `*(.gnu.property)` 是 `.note.gnu.property` 的错拼，从来匹配不到，
       已删——那一段的真实去向在下面的 note 讨论里说明。 */
    .data : {
        _data_start = .;
        *(.data .data.*)
         *(.got .got.*)
        *(COMMON)
    . = ALIGN(4096); 
    _data_end = . ;
    } > VRAM :data
    .rodata : {
        . = ALIGN(2M);
        _rodata_start = . ;
         *(.rodata .rodata.*)
         /* `.eh_frame` 的兜底位：主路径下（-fno-asynchronous-unwind-tables）
            CFI 走 .debug_frame，这里收不到东西。留着是为了万一某个 TU 仍产出
            .eh_frame：折进 .rodata 只会让 gdb 看不见它（无害），而放开成独立
            alloc 段则会变成一个没有 PT_LOAD 归属的孤儿段（地址编造、更糟）。 */
         *(.eh_frame)
    . = ALIGN(2M);
    _rodata_end = . ;
    } > VRAM :rodata
    . = ALIGN(4096);
    
 
    .bss :  {
        . = ALIGN(2M);
        _bss_begin = .;
        *(.bss .bss.*)
        *(.lbss .lbss.*)
        _bss_end = .;
        . = ALIGN(2M);
    } > VRAM :bss

    /* NOTE 段（PT_NOTE，非 PT_LOAD；但仍可经文件镜像访问）。
       同时挂一个只读 PT_LOAD：ld 对 SHF_ALLOC 段只认 PT_LOAD，只挂
       PT_NOTE 会报 "allocated section .note not in segment"。
       notes_load 不改变加载语义——init 只搬四个命名段，note 不进 DRAM。 */
    .note : {
        *(.note.gnu.build-id)
        *(.note.*)
    } > VRAM :notes :notes_load

    /* ── 调试信息段（非装载，只存在于文件里）─────────────────────────────
       为什么显式列举而不是继续靠 orphan：这些段此前一个字都没写在脚本里，
       全靠 ld 的孤儿规则被顺手追加到文件末尾。孤儿落点由 ld 版本决定，而且
       消失时不报错——症状是"gdb 什么都看不见"，不是链接失败。
       （已经被这么丢掉过一次：`.note.gnu.property` 现在就在 map 的
        "舍弃的输入节"里，`*(.note.*)` 抓不到它。）
       sh_addr = 0、不属任何 PT_LOAD：init 只搬 .text/.data/.rodata/.bss
       四个命名段，这些字节永不进 DRAM、不占 RAM、不改内核映像。
       `.debug_frame` 是其中的关键项：CFI 的唯一载体（见 cmake 的
       -fno-asynchronous-unwind-tables），段名必须原样保留，gdb 是按段名找的。 */
    .debug_info    0 : { *(.debug_info) }
    .debug_abbrev  0 : { *(.debug_abbrev) }
    .debug_line    0 : { *(.debug_line) *(.debug_line_str) }
    .debug_str     0 : { *(.debug_str) *(.debug_str_offsets) }
    .debug_aranges 0 : { *(.debug_aranges) }
    .debug_ranges  0 : { *(.debug_ranges) *(.debug_rnglists) }
    .debug_frame   0 : { *(.debug_frame) }
    .debug_loc     0 : { *(.debug_loc) *(.debug_loclists) }
    .debug_addr    0 : { *(.debug_addr) }

    /* ── 明确拒绝的段 ──────────────────────────────────────────────────
       下面这些段一旦出现，就是纪律被破坏的证据（宪法 §3.4 禁止清单）。
       丢弃是显式的：谁把它们带进来，段内容就在这里被吞掉，而不是像过去那样
       混进 .data 让人以为"已经处理过了"。
       ⚠ `.ltext` / `.lrodata` / `.ldata` **故意不在这里**：那是 clang++ 的
       orphan 陷阱（宪法 §1.2 的三重故障事故），必须让它以"没有归属的孤儿段"
       形式暴露出来，而不是被 DISCARD 盖上一层土。 */
    /DISCARD/ : {
        *(.init_array) *(.fini_array) *(.preinit_array)
        *(.ctors) *(.dtors)
        *(.tdata) *(.tdata.*) *(.tbss) *(.tbss.*)
        *(.gcc_except_table) *(.gcc_except_table.*)
        *(.plt) *(.plt.*) *(.iplt) *(.igot) *(.got.plt)
        *(.interp) *(.dynamic) *(.dynsym) *(.dynstr)
    }
}
/* 定义段权限 */
PHDRS {
    ap_bootstrap_text PT_LOAD FLAGS(5);
    ap_bootstrap_rodata PT_LOAD FLAGS(4);
    ap_bootstrap_data PT_LOAD FLAGS(6);
    ap_bootstrap_stack PT_LOAD FLAGS(6);
    panic_trampoline PT_LOAD FLAGS(5);   /* PF_R | PF_X：panic 蹦床恒等页 */
    text PT_LOAD FLAGS(5 | 0x100);      /* PF_R | PF_X (RX) */
    data PT_LOAD FLAGS(6 | 0x100);      /* PF_R | PF_W (RW) */   
    rodata PT_LOAD FLAGS(4 | 0x100);    /* PF_R (R) */
    bss PT_LOAD FLAGS(6 | 0x100);
    notes PT_NOTE;
    notes_load PT_LOAD FLAGS(4);   /* 仅为消除 alloc section 不在 PT_LOAD 的告警 */
}
