#pragma once
#include "abi/base_types.h"
#include "memory/memory_base.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "util/lock.h"
#include "lib/Ktemplats.h"
namespace gdtentry
{
    constexpr u8 execute_only_type = 0b1001;
    constexpr u8 read_write_type = 0b0011;
}
typedef u32 x2apicid_t;
struct x64_gdtentry {
	u16	limit0;
	u16	base0;
	u16	base1: 8, type: 4, s: 1, dpl: 2, p: 1;
	u16	limit1: 4, avl: 1, l: 1, d: 1, g: 1, base2: 8;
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
    .base2 = 0x00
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
    .base2 = 0x00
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
    .base2 = 0x00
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
    .base2 = 0x00
};
struct IDTEntry {
    u16 offset_low;      // 中断处理程序地址的低16位 (位 15-0)
    u16 segment_selector;// 代码段选择子 (位 15-0)
    // 属性字段 (位 31-16)
    union {
        struct {
            u8 ist_index : 3;   // 中断栈表索引 (位 2-0)
            u8 reserved1 : 5;   // 保留位 (位 7-3)
            u8 type : 4;        // 门类型 (位 11-8)
            u8 reserved2 : 1;   // 保留位 (位 12)
            u8 dpl : 2;         // 描述符特权级 (位 14-13)
            u8 present : 1;     // 存在标志 (位 15)
        } __attribute__((packed));
        u16 attributes;
    };
    u16 offset_mid;      // 中断处理程序地址的中16位 (位 31-16)
    u32 offset_high;     // 中断处理程序地址的高32位 (位 63-32)
    u32 reserved3;       // 保留位 (位 95-64/31-0)
}__attribute__((packed));
struct logical_idt{
    void*handler;
    u8 type;
    u8 ist_index;
    u8 dpl;
};

struct TSSentry
{
    u32 reserved0;
    u64 rsp0;
    u64 rsp1;
    u64 rsp2;
    u64 ist[8];//根据文档ist[0]不使用,必须分配为NULL
    u64 reserved2;
    u16 reserved3;
    u16 io_map_base_offset;
    //简化设计，不配置io_map，用户态不准用io_map只允许内核态使用
} __attribute__((packed));
static constexpr u64 base0_mask = 0xFFFF;
static constexpr u64 base1_mask = 0xFFULL;
static constexpr u64 base2_mask = 0xFFULL;
static constexpr u64 base3_mask = 0xFFFFFFFFULL;
struct TSSDescriptorEntry
{
    u16 limit;
    u16 base0;
    u8 base1;
    u8 type : 4, zero : 1, dpl : 2, p : 1;
    u8 limit1 : 4, avl : 1, reserved : 2, g : 1;
    u8 base2;
    u32 base3;
    u32 reserved2;
}__attribute__((packed));

struct GDTR
{
    u16 limit;
    u64 base;
}__attribute__((packed));
struct IDTR
{
    u16 limit;
    u64 base;
}__attribute__((packed));
static constexpr u8 gdt_headcount = 0x6;
struct x64GDT
{
    x64_gdtentry entries[gdt_headcount];
    TSSDescriptorEntry tss_entry;
}__attribute__((packed));
constexpr u32  GS_SLOT_MAX_ENTRY_COUNT = 0x40;
typedef u64 GS_struct[GS_SLOT_MAX_ENTRY_COUNT];
typedef u64 FS_struct[6];
constexpr u8  STACK_PROTECTOR_CANARY_IDX = 0x5;
constexpr u8 K_cs_idx = 0x1;
constexpr u8 K_ds_ss_idx = 0x2;
constexpr u8 U_cs_idx = 0x3;
constexpr u8 U_ds_ss_idx = 0x4;
constexpr u32  RSP0_STACKSIZE= 0x8000;
constexpr u32  DF_STACKSIZE= 0x8000;
constexpr u32  MC_STACKSIZE= 0x8000;
constexpr u32  NMI_STACKSIZE= 0x8000;
constexpr u32  IDLE_TASK_STACKSIZE= 0x8000;
constexpr u32  total_stack_size= IDLE_TASK_STACKSIZE+RSP0_STACKSIZE+DF_STACKSIZE+MC_STACKSIZE+NMI_STACKSIZE;
constexpr u32  L_PROCESSOR_GS_IDX= 0;
// 契约：AP bring-up。正常返回 0（全部 AP 已到岗）；任何阶段失败直接
// panic_v2 停机、不返回错误码。
extern "C" int ap_init_one_by_one();
/* ── x2APIC ID → gs_complex_t 映射表 ─────────────────────────────
 * 由 APs_bringup.cpp 的两遍扫描分配填写，ap_init (kinit.cpp) 查表
 * 注意不可直接引用 GS_complex.h（circular dep），仅作指针 */
struct gs_complex_t;
extern gs_complex_t** g_gs_by_apicid;
