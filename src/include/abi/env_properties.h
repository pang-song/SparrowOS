#pragma once 
#include <stdint.h>
/*
为什么要做这个是为了让外部模块环境注入的时候不要单ctx,而是分门别类
刻意用回调函数表，是为了c/cpp兼容

本文件只交代：每个接口的标称功能、入参、出参、是否幂等。
*/
struct heap_env_t{//分配的是直接可用的线性地址
    void*ctx;
    /* 纯元数据操作：交出 size 字节，内容未定义。非幂等：每次调用都是新的一块。 */
    void*(*alloc)(void*ctx,uint64_t size);
    /* 同上，但返回内存在 alloc 成功之后整段清 0；失败同样返回 NULL。非幂等。 */
    void*(*calloc)(void*ctx,uint64_t size);
    /* 同 alloc；起点按 2^align_log2 字节对齐。非幂等。 */
    void*(*alloc_alignlog2)(void*ctx,uint64_t size,uint8_t align_log2);
    /* 同 calloc；起点按 2^align_log2 字节对齐。非幂等。 */
    void*(*calloc_alignlog2)(void*ctx,uint64_t size,uint8_t align_log2);
    /* 纯元数据操作，不清 0。入参 ptr 必须是 alloc 系的原返回值。 */
    void (*free)(void*ctx,void*ptr);
};
struct page_alloc_env_t{//分配的是物理地址
    void*ctx;
    uint8_t pg_size_log2;//页框大小通过1<<pg_size_log2获得
    /* 纯元数据操作：返回值是 ppn，通过 ppn<<pg_size_log2 合成地址，内容未定义；
       返回全 1 失败。非幂等。 */
    uint64_t(*alloc)(void*ctx,uint64_t pgcount);
    /* 同上，但在 alloc 成功之后把这 pgcount 页整段清 0；全 1 失败。非幂等。 */
    uint64_t(*calloc)(void*ctx,uint64_t pgcount);
    /* 同 alloc；此处的 align_log2 是在 ppn 坐标上的对齐。非幂等。 */
    uint64_t(*alloc_alignlog2)(void*ctx,uint64_t pgcount,uint8_t align_log2);
    /* 同 calloc；此处的 align_log2 是在 ppn 坐标上的对齐。非幂等。 */
    uint64_t(*calloc_alignlog2)(void*ctx,uint64_t pgcount,uint8_t align_log2);
    /* 纯元数据操作，不清 0。入参必须与某次 alloc 系的返回值完全对应。 */
    void (*free)(void*ctx,uint64_t base_ppn,uint64_t pgcount);
};
#if defined(__GNUC__) || defined(__clang__)
#  define ENV_PRINTF_LIKE(fmt_idx,arg_idx) __attribute__((format(printf,fmt_idx,arg_idx)))
#else
#  define ENV_PRINTF_LIKE(fmt_idx,arg_idx)
#endif
/*──── 日志 ───────────────────────────────────────────────
   level 取值与 abi/os_error_definitions.h 的 level_code 一致（C 侧不能 include
   那份 C++ 头，故在此重复定义）。 */
typedef uint8_t log_level_t;
#define LOG_LEVEL_INVALID 0
#define LOG_LEVEL_INFO    1
#define LOG_LEVEL_NOTICE  2
#define LOG_LEVEL_WARNING 3
#define LOG_LEVEL_ERROR   4
#define LOG_LEVEL_FATAL   5
/* 输出一条日志。入参 fmt 可带 printf 格式化，无出参。非幂等：每次调用都会输出。 */
struct log_env_t{
    void*ctx;
    void (*log)(void*ctx,log_level_t level,const char*fmt,...) ENV_PRINTF_LIKE(3,4);
};

/*──── 单调时基 ───────────────────────────────────────────
   只服务超时判定与忙等，不提供墙钟语义。 */
struct monotonic_env_t{
    void*ctx;
    /* 取当前微秒计数。入参 ctx；出参为单调递增的微秒值，起点无绝对意义，
       允许非 0，只比较差值。非幂等：每次调用返回新值。 */
    uint64_t (*now_us)(void*ctx);
    /* 忙等至少 us 微秒。入参 ctx / us；无出参。非幂等：每次调用都真的等待。 */
    void (*delay_us)(void*ctx,uint64_t us);
};

/*──── 墙钟 ───────────────────────────────────────────────
   与 monotonic_env_t 的分工：前者量区间，本表给"发生在什么时候"。 */
struct wall_clock_env_t{
    void*ctx;
    /* 取当前 POSIX 时刻。入参 ctx；出参 *posix_s（epoch 秒）与 *nanoseconds
       （秒内纳秒）来自同一次采样。非幂等：每次调用返回新值。
       *posix_s == 0 → 本次取不到墙钟，调用方应忽略 *nanoseconds；
       *nanoseconds == 0xFFFFFFFF（即 ~0）→ 只有秒级精度，不是"正好整秒"。 */
    void (*now)(void*ctx,uint64_t*posix_s,uint32_t*nanoseconds);
};

/*──── MMIO 映射 ──────────────────────────────────────────
   给设备寄存器 / ECAM / BAR 用；查既有 RAM 物理访问窗用 phys_window_env_t。 */
struct mmio_env_t{
    void*ctx;
    /* 把 [pa, pa+bytes) 映射为 UC 设备内存，返回 pa 对应的可访问 VA；
       失败返回 NULL。pa 未按页对齐时，返回值 = 映射起点 + 页内偏移。
       非幂等：重复调用会产生重复映射。 */
    volatile void*(*map)(void*ctx,uint64_t pa,uint64_t bytes);
    /* 归还 map 的映射。入参 va 必须是 map 的原返回值（不是映射起点），
       bytes 必须与 map 时一致。对已归还的 va 无意义。 */
    void (*unmap)(void*ctx,volatile void*va,uint64_t bytes);
};

/*──── 物理访问窗 ─────────────────────────────────────────
   查询"已经映射好的 RAM 窗口"，不建立新映射，也不做 va→pa 翻译。 */
struct phys_window_env_t{
    void*ctx;
    /* 取该 RAM 物理地址在窗口内对应的可访问 VA；窗口不覆盖时返回 NULL。
       幂等：同一 pa 多次调用返回同一 VA，不改变任何状态。
       不做 va→pa：那会让调用方拿任意 VA 往返，容易把非物理连续的缓冲喂给设备
       （裁定见 nvme_platform.h）。 */
    void*(*ram_va)(void*ctx,uint64_t pa);
};
