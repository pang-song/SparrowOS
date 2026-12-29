#pragma once

#include "abi/base_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// 内核内存布局常量
extern const u64 __KImgSize;
extern const u64 PAGE_LEVEL_5;
extern const u64 PAGE_LEVEL_4;
extern const u64 init_sec_base;
extern const u64 init_sec_size;
extern const u64 KImgphybase;
extern const u64 KImgvbase;
extern const u64 Koffset;

// AP 引导段符号（初始化代码）
extern u8 ap_bootstrap_begin;
extern u8 ap_bootstrap_end;
extern u8 ap_bootstrap_text_begin;
extern u8 ap_bootstrap_text_end;
extern u8 ap_bootstrap_rodata_begin;
extern u8 ap_bootstrap_rodata_end;
extern u8 ap_bootstrap_data_begin;
extern u8 ap_bootstrap_data_end;
extern u8 ap_bootstrap_stack_begin;
extern u8 ap_bootstrap_stack_end;
// 主文本段符号
extern u8 text_begin;
extern u8 text_end;

// 数据段符号
extern u8 _data_start;
extern u8 _data_end;

// 只读数据段符号
extern u8 _rodata_start;
extern u8 _rodata_end;

// BSS 段符号
extern u8 _bss_begin;
extern u8 _bss_end;
extern u8 base_kernel_address;
// 获取地址的宏定义，方便使用
#define GET_SYMBOL_ADDR(symbol) ((void*)&symbol)

#ifdef __cplusplus
}
#endif
