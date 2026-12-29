#pragma once

#include "abi/base_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// 初始化内存布局常量
extern const u64 INIT_BASE;
extern const u64 INIT_IMAGE_SIZE;
extern const u64 INIT_STACK_SIZE;
extern const u64 INIT_HEAP_SIZE;

// 初始化代码段符号
extern u8 __init_text_start;
extern u8 __init_text_end;
extern const u64 __init_text_size;

// 初始化只读数据段符号
extern u8 __init_rodata_start;
extern u8 __init_rodata_end;
extern const u64 __init_rodata_size;

// 初始化数据段符号
extern u8 __init_data_start;
extern u8 __init_data_end;
extern const u64 __init_data_size;

// 初始化 BSS 段符号
extern u8 __init_bss_start;
extern u8 __init_bss_end;
extern const u64 __init_bss_size;

// 初始化栈段符号
extern u8 __init_stack_start;
extern u8 __init_stack_end;
extern const u64 __init_stack_size;

// 栈上下两个 4K guard 洞（init_v4.ld 的地址空洞，不在任何 PT_LOAD 内）。
// T1 adopt 时 P1.reserve() 圈地，防止后续 arena 分配把洞当空闲。
extern u8 __init_stack_guard_lo_start;
extern u8 __init_stack_guard_lo_end;
extern u8 __init_stack_guard_hi_start;
extern u8 __init_stack_guard_hi_end;

// 初始化堆段符号
extern u8 __init_heap_start;
extern u8 __init_heap_end;
extern const u64 __init_heap_size;

// 日志环 backing buffer 段符号（NOLOAD；由 init_ring_bind 负责清零）
// 长度请用 __init_ringlog_end - __init_ringlog_start 相减，勿把链接器符号当值读。
extern u8 __init_ringlog_start;
extern u8 __init_ringlog_end;

// 初始化镜像信息
extern const u64 __init_image_start;
extern const u64 __init_image_end;
extern const u64 __init_image_size;

// 获取地址的宏定义，方便使用
#define GET_INIT_SYMBOL_ADDR(symbol) ((void*)&symbol)

#ifdef __cplusplus
}
#endif
