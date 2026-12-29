#pragma once

#include "abi/base_types.h"

namespace gdtentry {
constexpr u8 execute_only_type = 0b1001;
constexpr u8 read_write_type = 0b0011;
}

struct x64_gdtentry {
    u16 limit0;
    u16 base0;
    u16 base1 : 8, type : 4, s : 1, dpl : 2, p : 1;
    u16 limit1 : 4, avl : 1, l : 1, d : 1, g : 1, base2 : 8;
} __attribute__((packed));

static constexpr x64_gdtentry kspace_DS_SS_entry = {
    .limit0 = 0xFFFF,
    .base0 = 0x0000,
    .base1 = 0x00,
    .type = gdtentry::read_write_type,
    .s = 1,
    .dpl = 0,
    .p = 1,
    .limit1 = 0b1111,
    .avl = 0,
    .l = 0,
    .d = 1,
    .g = 1,
    .base2 = 0x00,
};

static constexpr x64_gdtentry kspace_CS_entry = {
    .limit0 = 0xFFFF,
    .base0 = 0x0000,
    .base1 = 0x00,
    .type = gdtentry::execute_only_type,
    .s = 1,
    .dpl = 0,
    .p = 1,
    .limit1 = 0b1111,
    .avl = 0,
    .l = 1,
    .d = 0,
    .g = 1,
    .base2 = 0x00,
};

static constexpr x64_gdtentry userspace_DS_SS_entry = {
    .limit0 = 0xFFFF,
    .base0 = 0x0000,
    .base1 = 0x00,
    .type = gdtentry::read_write_type,
    .s = 1,
    .dpl = 3,
    .p = 1,
    .limit1 = 0b1111,
    .avl = 0,
    .l = 0,
    .d = 1,
    .g = 1,
    .base2 = 0x00,
};

static constexpr x64_gdtentry userspace_CS_entry = {
    .limit0 = 0xFFFF,
    .base0 = 0x0000,
    .base1 = 0x00,
    .type = gdtentry::execute_only_type,
    .s = 1,
    .dpl = 3,
    .p = 1,
    .limit1 = 0b1111,
    .avl = 0,
    .l = 1,
    .d = 0,
    .g = 1,
    .base2 = 0x00,
};

struct IDTEntry {
    u16 offset_low;
    u16 segment_selector;
    union {
        struct {
            u8 ist_index : 3;
            u8 reserved1 : 5;
            u8 type : 4;
            u8 reserved2 : 1;
            u8 dpl : 2;
            u8 present : 1;
        } __attribute__((packed));
        u16 attributes;
    };
    u16 offset_mid;
    u32 offset_high;
    u32 reserved3;
} __attribute__((packed));

struct GDTR {
    u16 limit;
    u64 base;
} __attribute__((packed));

struct IDTR {
    u16 limit;
    u64 base;
} __attribute__((packed));

class x64_local_processor {
  public:
    static constexpr u8 K_cs_idx = 0x1;
};

// init.elf 的 IDT 全向量入口：
//   · vec_stub_table[256] = 256 个统一 16B 序言的入口桩（顺序 = 向量号）
//   · 各桩由 Sysdef_exception_entries.asm 生成；init_entry 启动时据此填满 IDT
// 旧的 12 个 div_by_zero_bare_enter 之类“按名字拆”的入口已随 v4 清算退场。
extern "C" u64 vec_stub_table[256];
