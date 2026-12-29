#include "abi/base_types.h"
#include "util/OS_utils.h"

void ksetmem_8(void* ptr, u8 value, u64 size_in_byte)
{
    u8* p = static_cast<u8*>(ptr);
    for (u64 i = 0; i < size_in_byte; ++i) {
        p[i] = value;
    }
}
