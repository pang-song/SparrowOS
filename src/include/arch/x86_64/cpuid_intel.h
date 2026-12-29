#pragma once
#include "abi/base_types.h"
namespace MAIN_FUNID{
    
}
void cpuid(u32 *eax, u32 *ebx, u32 *ecx, u32 *edx);
class cpuid_tmp{
    public:
    u32 eax, ebx, ecx, edx;
    cpuid_tmp(u32 main_leaf,u32 sub_leaf)
    {
        eax = main_leaf;
        ecx = sub_leaf;
        cpuid(&eax, &ebx, &ecx, &edx);
    }
    void update(u32 main_leaf,u32 sub_leaf){
        eax = main_leaf;
        ecx = sub_leaf;
        cpuid(&eax, &ebx, &ecx, &edx);
    }
};
extern "C" 
{u8 query_apicid();
u32 query_x2apicid();
bool is_x2apic_supported();
bool is_avx_supported();
u64 rdmsr(u32 offset);
void wrmsr_func(u32 offset,u64 value);
u64 rdtsc();
u64 read_gs_u64(u64 index);
void gs_u64_write(u32 index, u64 value);
u32 fast_get_processor_id();//gs_slots[1]的[0:31]存processor_id, [32:63]存x2apicid
u32 fast_get_x2apic_id();
u32 tran_get_x2apic_id(u32 processor_id);
u32 tran_get_processor_id(u32 x2apic_id);
}