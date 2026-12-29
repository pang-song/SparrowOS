#include "abi/base_types.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/mem_init.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#ifdef USER_MODE
#include <sched.h>
#endif
void cpuid(u32 *eax, u32 *ebx, u32 *ecx, u32 *edx){
    asm volatile(
        "cpuid"
        : "=a"(*eax),
          "=b"(*ebx),
          "=c"(*ecx),
          "=d"(*edx)
        : "a"(*eax),
          "b"(*ebx),
          "c"(*ecx),
          "d"(*edx)
    );
}
u8 query_apicid(){
    u32 eax=1, ebx, ecx, edx;
    cpuid(&eax, &ebx, &ecx, &edx);
    return (ebx >> 24) & 0xFF;
}
u32 query_x2apicid(){
    u32 eax=0xB, ebx, ecx=1, edx;
    cpuid(&eax, &ebx, &ecx, &edx);
    return edx;
}
bool is_x2apic_supported(){
    u32 eax=1, ebx, ecx=0, edx;
    cpuid(&eax, &ebx, &ecx, &edx);
    return ecx & (1 << 21);
}
bool is_avx_supported(){
    u32 eax=1, ebx, ecx=0, edx;
    cpuid(&eax, &ebx, &ecx, &edx);
    return ecx & (1 << 28);
}

u64 rdmsr(u32 offset)
{
    u32 value_high, value_low; 
    asm volatile("rdmsr"
                 : "=a" (value_low),
                   "=d" (value_high)
                 : "c" (offset));
    return ((u64)value_high << 32) | value_low;
}
void wrmsr_func(u32 offset, u64 value)
{
    u32 value_high=(value>>32)&0xffffffff, value_low=value&0xffffffff; 
    asm volatile("wrmsr"
                 :
                 : "c" (offset),
                   "a" (value_low),
                   "d" (value_high));
}
u64 rdtsc() {
    unsigned int lo, hi;
    __asm__ volatile ("rdtsc" : "=a" (lo), "=d" (hi));
    return ((u64)hi << 32) | lo;
}
u64 read_gs_u64(u64 index)
{
    u64 value = 0;
    u64 offset = index * sizeof(u64);
    
    asm volatile(
        "movq %%gs:(%[offset]), %[value]"
        : [value] "=r" (value)
        : [offset] "r" (offset)
        : "memory"
    );
    return value;
}

void gs_u64_write(u32 index, u64 value)
{
    u64 offset = index * sizeof(u64);
    
    asm volatile(
        "movq %[val], %%gs:(%[offset])"
        :
        : [offset] "r" (offset),
          [val] "r" (value)
        : "memory"
    );
}

// fast_get_processor_id / fast_get_x2apic_id 已移至
// src/arch/x86_64/Processor/fast_get_ids.asm (NASM 裸汇编)

// ── 跨处理器 ID 翻译 ─────────────────────────────────────────────────
//
// gs_complex_t::slots[PROCESSOR_ID_GS_INDEX (=1)] 的编码规范:
//   bits [31: 0] = logical processor_id
//   bits [63:32] = x2APIC ID
//
// 两个视图:
//   conjucnt_GSs[processor_id]  → 按 processor_id 索引
//   g_gs_by_apicid[x2apic_id]   → 按 x2APIC ID 查表

extern "C" u32 tran_get_x2apic_id(u32 processor_id)
{
    if (processor_id >= logical_processor_count)
        return 0xFFFFFFFF;

    gs_complex_t* cx = (gs_complex_t*)(
        conjucnt_GSs.vbase() + processor_id * GS_COMPLEX_STRIDE);
    u64 slot = cx->slots[PROCESSOR_ID_GS_INDEX];
    return (u32)(slot >> 32);
}

extern "C" u32 tran_get_processor_id(u32 x2apic_id)
{
    gs_complex_t* cx = g_gs_by_apicid[x2apic_id];
    if (!cx)
        return 0xFFFFFFFF;

    u64 slot = cx->slots[PROCESSOR_ID_GS_INDEX];
    return (u32)(slot & 0xFFFFFFFF);
}