#pragma once
#include "memory/memory_base.h"
#include "bl_to_init_abi.h" 

// panic BBS（big blackboard / 黑板）—— init.elf 预建、kernel 填遗言、panic.elf 消费。
// magic：panic.elf 入口自校验（mismatch = 不可信，fail-closed 停机）。
// version：布局版本；改字段顺序/含义必须 +1。
constexpr uint64_t PANIC_BBS_MAGIC   = 0x50414E4943424253ULL;   // "PANICBBS"
// v2：新增 kernel_dot_matrix_width_base / cell_matrix_arena（屏幕与字库交接）。
constexpr uint32_t PANIC_BBS_VERSION = 2;

struct interval_t {
    phyaddr_t base;               // 经全局 phymem_segments 解析（纯洁视图逐字拷贝）
    uint64_t numof4kbpgs;
    uint64_t baseidx_in_memmap;
};
struct panic_bbs_t{//这是一个由init.elf分配并准备，填写绝大部分字段的数据结构，占一个4k页，并且在pages_arr里面必须以一个专门的类型占地
    uint64_t magic;                 ///< PANIC_BBS_MAGIC
    uint32_t version;               ///< PANIC_BBS_VERSION
    uint32_t logical_processor_count;
    uint32_t whistle_blowser_x2apic_id;
    uint32_t pages_arr_segs_count;
    uint32_t COM1_port_addr;//0~0xffff有效，大于等于0x10000无效
    vm_interval kimg_4_sges[4];
    vm_interval paddr_access_window;
    vaddr_t panic_img_entry_addr;
    vaddr_t panic_img_paddr_access_img;
    phyaddr_t panic_table_root;
    vaddr_t   panic_stack_top;      ///< panic.elf 栈顶（栈 PT_LOAD 的最高 VA；蹦床切表后先装它）
    phyaddr_t GS_complex_base;      ///< GS 复合体物理基址
    phyaddr_t pages_arr_base;
    uint64_t segs_descriptor_off;//指向interval_t的数组，偏移是基于头部的偏移
    bootinfo_graphic_info_t screen;
    vm_interval gop;//init.elf得事先映射好
    phyaddr_t kernel_dot_matrix_base;//通过物理地址借用kernel.elf的.rodata里面塞进去的字符点阵文件
    // 全/半角位图：unifont_width 的 PA（1 bit/码点，8 KiB）。缺了它 CJK 只能按半角画
    // （右半截断），所以它和 font_bitmaps 一起交接，不靠"字库后面紧跟着"这种假设。
    phyaddr_t kernel_dot_matrix_width_base;
    // shell_screen 的 cell_matrix 空间：init 按实际分辨率预先分配（WB、恒等映射），
    // panic.elf 的 operator new[] 从这块里 bump —— panic 世界没有堆，也不允许在
    // 崩溃现场再分配。装不下时 panic.elf 自己减行数，绝不越界写。
    vm_interval cell_matrix_arena;
    char will[512];//发起panic者最后的遗言，从0开始最多512字节，超过自动截断
};