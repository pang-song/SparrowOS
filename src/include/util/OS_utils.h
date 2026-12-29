#pragma once
#include "abi/base_types.h"
#include "stddef.h"

#ifdef __cplusplus
enum numer_system_select : u8
{
    BIN,
    DEC,
    HEX
};
enum num_format_t : u8 {
    u8_fmt,
    s8_fmt,
    u16_fmt,
    s16_fmt,
    u32_fmt,
    s32_fmt,
    u64_fmt,
    s64_fmt,
};

enum class atomic_memory_order : int {
    relaxed = __ATOMIC_RELAXED,
    consume = __ATOMIC_CONSUME,
    acquire = __ATOMIC_ACQUIRE,
    release = __ATOMIC_RELEASE,
    acq_rel = __ATOMIC_ACQ_REL,
    seq_cst = __ATOMIC_SEQ_CST
};
/**
 * 慎用运算符重载语法糖，默认cst,可能会引入不必要的内存屏障，导致性能下降
 */
template <typename T>
class atomic_scalar_t {
private:
    volatile T value_;

public:
    atomic_scalar_t() : value_(0) {}
    explicit atomic_scalar_t(T initial) : value_(initial) {}

    T load(atomic_memory_order order = atomic_memory_order::seq_cst) const {
        return __atomic_load_n(&value_, static_cast<int>(order));
    }

    void store(T desired, atomic_memory_order order = atomic_memory_order::seq_cst) {
        __atomic_store_n(&value_, desired, static_cast<int>(order));
    }

    T xchg(T desired, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_exchange_n(&value_, desired, static_cast<int>(order));
    }

    bool cmpxchg_strong(
        T& expected,
        T desired,
        atomic_memory_order success = atomic_memory_order::seq_cst,
        atomic_memory_order failure = atomic_memory_order::seq_cst) {
        return __atomic_compare_exchange_n(
            &value_, &expected, desired, false, static_cast<int>(success), static_cast<int>(failure));
    }

    bool cmpxchg_weak(
        T& expected,
        T desired,
        atomic_memory_order success = atomic_memory_order::seq_cst,
        atomic_memory_order failure = atomic_memory_order::seq_cst) {
        return __atomic_compare_exchange_n(
            &value_, &expected, desired, true, static_cast<int>(success), static_cast<int>(failure));
    }

    T add_ka(T arg, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_fetch_add(&value_, arg, static_cast<int>(order));
    }

    T sub_ka(T arg, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_fetch_sub(&value_, arg, static_cast<int>(order));
    }

    T and_ka(T arg, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_fetch_and(&value_, arg, static_cast<int>(order));
    }

    T or_ka(T arg, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_fetch_or(&value_, arg, static_cast<int>(order));
    }

    T xor_ka(T arg, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_fetch_xor(&value_, arg, static_cast<int>(order));
    }

    T nand_ka(T arg, atomic_memory_order order = atomic_memory_order::seq_cst) {
        return __atomic_fetch_nand(&value_, arg, static_cast<int>(order));
    }

    T operator+=(T arg) {
        return static_cast<T>(__atomic_add_fetch(&value_, arg, static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator-=(T arg) {
        return static_cast<T>(__atomic_sub_fetch(&value_, arg, static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator&=(T arg) {
        return static_cast<T>(__atomic_and_fetch(&value_, arg, static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator|=(T arg) {
        return static_cast<T>(__atomic_or_fetch(&value_, arg, static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator^=(T arg) {
        return static_cast<T>(__atomic_xor_fetch(&value_, arg, static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator++() {
        return static_cast<T>(__atomic_add_fetch(&value_, static_cast<T>(1), static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator++(int) {
        return static_cast<T>(__atomic_fetch_add(&value_, static_cast<T>(1), static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator--() {
        return static_cast<T>(__atomic_sub_fetch(&value_, static_cast<T>(1), static_cast<int>(atomic_memory_order::seq_cst)));
    }

    T operator--(int) {
        return static_cast<T>(__atomic_fetch_sub(&value_, static_cast<T>(1), static_cast<int>(atomic_memory_order::seq_cst)));
    }
};

using i8ka = atomic_scalar_t<i8>;
using u8ka = atomic_scalar_t<u8>;
using i16ka = atomic_scalar_t<i16>;
using u16ka = atomic_scalar_t<u16>;
using i32ka = atomic_scalar_t<i32>;
using u32ka = atomic_scalar_t<u32>;
using i64ka = atomic_scalar_t<i64>;
using u64ka = atomic_scalar_t<u64>;



#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef u64 size_t;
#ifdef __cplusplus
/* 与 glibc string.h 的 `__THROW` 声明对齐：去掉 -fno-builtin 后两个声明会同时
 * 可见，异常说明符不一致会报错（宿主工具 json_parser 会碰到）。 */
void* memmove(void* dest, const void* src, size_t n) noexcept;
#else
void* memmove(void* dest, const void* src, size_t n);
#endif
/* 重叠安全；wheels.asm 提供 */
void linearTBSerialDelete(//这是一个对于线性表删除一段连续项,起始索引a,结束索引b的函数
    u64*TotalEntryCount,
    u64 a,
    u64 b,
    void*linerTbBase,
    u32 entrysize
);
void linearTBSerialInsert(
    u64* TotalEntryCount,
    u64 insertIndex,
    void* newEntry,
    void* linerTbBase,
    u32 entrysize,
    u64 entryCount = 1
) ;

extern "C" int strcmp_in_kernel(const char *str1, const char *str2,u32 max_strlen=4096);
extern "C" int strlen_in_kernel(const char *s);
extern "C" int strncmp_in_kernel(const char* str1, const char* str2, size_t n);
void ksetmem_8(void* ptr, u8 value, u64 size_in_byte);
void ksetmem_16(void* ptr, u16 value, u64 size_in_byte);
void ksetmem_32(void* ptr, u32 value, u64 size_in_byte);
void ksetmem_64(void* ptr, u64 value, u64 size_in_byte);
extern "C" void __wrap___stack_chk_fail(void);
u64 align_up(u64 value, u64 alignment);
extern const u8 bit_reverse_table[256];
u64 reverse_perbytes(u64 value) ;
void atomic_write8_wmb(volatile void *addr, u8 val);
void atomic_write16_wmb(volatile void *addr, u16 val);
void atomic_write32_wmb(volatile void *addr, u32 val);
void atomic_write64_wmb(volatile void *addr, u64 val);
u8 atomic_read8_rmb(volatile void *addr);
u16 atomic_read16_rmb(volatile void *addr);
u32 atomic_read32_rmb(volatile void *addr);
u64 atomic_read64_rmb(volatile void *addr);
void atomic_write8_rdbk(volatile void *addr, u8 val);
void atomic_write16_rdbk(volatile void *addr, u16 val);
void atomic_write32_rdbk(volatile void *addr, u32 val);
void atomic_write64_rdbk(volatile void *addr, u64 val);
u64 align_down(u64 value, u64 alignment);
bool is_aligned(u64 value, u8 align_log2);
bool is_addr_kernel_address(void* addr);
u64 format_num_to_buffer(char* out, u64 raw, num_format_t format, numer_system_select radix);
u64 min(u64 a, u64 b);
u64 max(u64 a, u64 b);
u8 log2_up(u64 value);
u64 alignup_and_shift_right(u64 value, u8 align_log2);
bool cmpxchg16_full(__uint128_t* ptr, __uint128_t*expected, __uint128_t*desiered,bool weak,
                                 int success_memorder, 
                                 int failure_memorder);
#ifdef USER_MODE
// 将内存描述符表从文本格式转换为gBaseMemMgr.Init函数所需的格式
void print_memory_descriptor_for_gbasememmgr(const char* input_file_path);
int convert_memory_descriptor_table(const char* input_file_path, const char* output_file_path);
#endif

#ifdef __cplusplus
}
#endif
