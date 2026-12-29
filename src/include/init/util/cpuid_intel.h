#pragma once
#include "abi/base_types.h"
namespace MAIN_FUNID{
    
}
void cpuid(u32 *eax, u32 *ebx, u32 *ecx, u32 *edx);
u8 query_apicid();
u32 query_x2apicid();
bool is_x2apic_supported();
bool is_avx_supported();