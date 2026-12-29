#pragma once
#include <stdint.h>

// 定宽整数的项目简写：必须 alias 到 <stdint.h> 的同名类型，
// 不能另写 unsigned long long 等——否则类型不同会改变重载决议与 mangling。
// 用 typedef 而非 using：本头会被 UEFI loader 的 C 源文件间接包含。
typedef uint64_t u64;
typedef int64_t  i64;
typedef uint32_t u32;
typedef int32_t  i32;
typedef uint16_t u16;
typedef int16_t  i16;
typedef uint8_t  u8;
typedef int8_t   i8;
