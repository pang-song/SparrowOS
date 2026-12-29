#include "util/OS_utils.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "linker_symbols.h"
#include "abi/base_types.h"
#include "memory/memory_base.h"
#ifdef USER_MODE
#include <x86intrin.h>
#endif
#ifdef KERNEL_MODE 
#include "kintrin.h"
#endif
typedef u64 size_t;


u64 align_down(u64 x, u64 a){ return x & ~(a-1); }

// min/max 函数实现
u64 min(u64 a, u64 b) {
    return (a < b) ? a : b;
}

u64 max(u64 a, u64 b) {
    return (a > b) ? a : b;
}

// log2 函数实现：计算以2为底的对数（向上取整）
u8 log2(u64 value) {
    if (value == 0) return 0;
    if (value == 1) return 0;
    
    u8 result = 0;
    u64 temp = value - 1; // 减1后向下取整，等效于原值向上取整
    
    while (temp > 0) {
        temp >>= 1;
        result++;
    }
    
    return result;
}

// log2_up 函数实现：计算以2为底的对数（向下取整）
u8 log2_up(u64 value) {
    if (value == 0) return 0;
    u8 result = 0;
    while (value > 1) {
        value >>= 1;
        result++;
    }
    return result;
}
u64 alignup_and_shift_right(u64 value, u8 align_log2)
{
    return align_up(value, 1ull<<align_log2)>>align_log2;
}
u64 format_num_to_buffer(char* out, u64 raw, num_format_t format, numer_system_select radix)
{
    if (!out) return 0;

    u8 len_in_bytes = 8;
    bool is_signed = false;
    switch (format) {
        case num_format_t::u8_fmt:  len_in_bytes = 1; is_signed = false; break;
        case num_format_t::s8_fmt:  len_in_bytes = 1; is_signed = true;  break;
        case num_format_t::u16_fmt: len_in_bytes = 2; is_signed = false; break;
        case num_format_t::s16_fmt: len_in_bytes = 2; is_signed = true;  break;
        case num_format_t::u32_fmt: len_in_bytes = 4; is_signed = false; break;
        case num_format_t::s32_fmt: len_in_bytes = 4; is_signed = true;  break;
        case num_format_t::u64_fmt: len_in_bytes = 8; is_signed = false; break;
        case num_format_t::s64_fmt: len_in_bytes = 8; is_signed = true;  break;
        default: break;
    }

    u64 mask = ~0ULL;
    if (len_in_bytes < 8) {
        mask = (1ULL << (len_in_bytes * 8)) - 1;
    }
    u64 value = raw & mask;
    bool negative = false;
    if (radix == numer_system_select::DEC && is_signed) {
        const bool sign_bit_set = (value >> (len_in_bytes * 8 - 1)) & 1;
        if (sign_bit_set) {
            negative = true;
            value = (~value + 1) & mask;
        }
    }

    u32 base = 10;
    if (radix == numer_system_select::BIN) base = 2;
    else if (radix == numer_system_select::HEX) base = 16;

    char rev[70];
    u32 idx = 0;
    if (value == 0) {
        rev[idx++] = '0';
    } else {
        while (value > 0) {
            const u32 digit = value % base;
            value /= base;
            rev[idx++] = (digit < 10) ? static_cast<char>('0' + digit)
                                      : static_cast<char>('A' + (digit - 10));
        }
    }
    if (negative) {
        rev[idx++] = '-';
    }
    for (u32 i = 0; i < idx; ++i) {
        out[i] = rev[idx - 1 - i];
    }
    return idx;
}

void __kspace_stack_chk_fail(void)
{
    asm volatile ("int $0xc");
}

// 定义栈保护的canary值
uintptr_t __stack_chk_guard = 0x595e9f73bb9247cf;

// 使用链接器wrap选项重载__stack_chk_fail函数
extern "C" void __wrap___stack_chk_fail(void)
{
    __kspace_stack_chk_fail();
}

bool is_aligned(u64 value, u8 align_log2)
{
    return !(value & ((1ull << align_log2) - 1));
}
/**
 * @brief 通用函数：将虚拟 - 物理地址区间按照页面大小拆分为多个条目
 *
 * 根据虚拟地址和物理地址的同余关系（congruence），智能地将区间拆分为 1GB/2MB/4KB 的页面组合。
 * 拆分策略优先使用大页面以减少 TLB 条目数，边界不对齐部分使用小页面填充。
 *
 * @param result 输出参数，存储拆分后的页面信息包
 * @param vmentry VM 描述符，包含虚拟地址和物理地址信息
 * @return int 0 成功；-EINVAL 空区间（npages == 0）
 */
bool is_addr_kernel_address(void *addr)
{
    return (u64)addr >= (u64)&base_kernel_address;
}
int vm_interval_to_pages_info(seg_to_pages_info_pakage_t &result, vm_interval interval)
{
    // 统一走 vm_interval::to_pages_info()（三世界共用的唯一拆分实现）。
    result.clear();
    if (interval.npages == 0) {
        // 空区间与旧的 VM_DESC 版本保持同一判定：start >= end 视为非法。
        // （旧结构体已淘汰，这里保留行为口径，避免调用方悄然失去参数校验。）
        return -EINVAL;
    }
    result = interval.to_pages_info();
    return 0;
}

// 获取2bit宽度位图中指定索引的值（返回0-3）
u64 align_up(u64 value, u64 alignment) {
    // 检查alignment是否为2的幂
    if ((alignment & (alignment - 1)) != 0) {
        // 如果不是2的幂，可以返回0或者处理错误
        return 0; // 或者抛出错误/断言
    }
    // 计算对齐后的值
    return (value + alignment - 1) & ~(alignment - 1);
}
/* 带写屏障的8位原子写入（编译器原语，跨ISA） */
void atomic_write8_wmb(volatile void *addr, u8 val)
{
    __atomic_store_n((volatile u8 *)addr, val, __ATOMIC_RELEASE);
}

/* 带写屏障的16位原子写入（编译器原语，跨ISA） */
void atomic_write16_wmb(volatile void *addr, u16 val)
{
    __atomic_store_n((volatile u16 *)addr, val, __ATOMIC_RELEASE);
}

/* 带写屏障的32位原子写入（编译器原语，跨ISA） */
void atomic_write32_wmb(volatile void *addr, u32 val)
{
    __atomic_store_n((volatile u32 *)addr, val, __ATOMIC_RELEASE);
}

/* 带写屏障的64位原子写入（编译器原语，跨ISA） */
void atomic_write64_wmb(volatile void *addr, u64 val)
{
    __atomic_store_n((volatile u64 *)addr, val, __ATOMIC_RELEASE);
}

/* 带读屏障的8位原子读取（编译器原语，跨ISA） */
u8 atomic_read8_rmb(volatile void *addr)
{
    return __atomic_load_n((volatile u8 *)addr, __ATOMIC_ACQUIRE);
}

/* 带读屏障的16位原子读取（编译器原语，跨ISA） */
u16 atomic_read16_rmb(volatile void *addr)
{
    return __atomic_load_n((volatile u16 *)addr, __ATOMIC_ACQUIRE);
}

/* 带读屏障的32位原子读取（编译器原语，跨ISA） */
u32 atomic_read32_rmb(volatile void *addr)
{
    return __atomic_load_n((volatile u32 *)addr, __ATOMIC_ACQUIRE);
}

/* 带读屏障的64位原子读取（编译器原语，跨ISA） */
u64 atomic_read64_rmb(volatile void *addr)
{
    return __atomic_load_n((volatile u64 *)addr, __ATOMIC_ACQUIRE);
}

/* 带回读验证的8位原子写入（编译器原语，跨ISA） */
void atomic_write8_rdbk(volatile void *addr, u8 val)
{
    atomic_write8_wmb(addr, val);
    while (__atomic_load_n((volatile u8 *)addr, __ATOMIC_ACQUIRE) != val);
}

/* 带回读验证的16位原子写入（编译器原语，跨ISA） */
void atomic_write16_rdbk(volatile void *addr, u16 val)
{
    atomic_write16_wmb(addr, val);
    while (__atomic_load_n((volatile u16 *)addr, __ATOMIC_ACQUIRE) != val);
}

/* 带回读验证的32位原子写入（编译器原语，跨ISA） */
void atomic_write32_rdbk(volatile void *addr, u32 val)
{
    atomic_write32_wmb(addr, val);
    while (__atomic_load_n((volatile u32 *)addr, __ATOMIC_ACQUIRE) != val);
}

/* 带回读验证的64位原子写入（编译器原语，跨ISA） */
void atomic_write64_rdbk(volatile void *addr, u64 val)
{
    atomic_write64_wmb(addr, val);
    while (__atomic_load_n((volatile u64 *)addr, __ATOMIC_ACQUIRE) != val);
}





extern "C" void __cxa_pure_virtual()
{
    while (1) asm volatile("hlt");
}

