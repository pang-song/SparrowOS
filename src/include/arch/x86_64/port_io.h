#pragma once
#include <stdint.h>

// ============================================================================
// port_io.h — x86 端口 I/O 的唯一封装（inb/inw/inl/outb/outw/outl）
//
// 为什么不用 glibc <sys/io.h>：
//   1. 本树是 freestanding 内核（宪法 §3.1），init.elf / panic.elf 没有 libc；
//   2. glibc 的 inb/outb 是 `asm volatile` 但**没有 "memory" clobber**。
//      编译器因此可以把它周围的普通内存访问搬到端口 I/O 的另一侧——i8042
//      的命令/数据序列、串口的 THR 写、配置空间索引写都可能被重排。
//      端口 I/O 是有副作用的硬件操作，必须当内存屏障看待。
//
// 语义：
//   · asm volatile + "memory"：既不被删除/合并，也不允许普通内存访问跨越；
//   · 这是**编译器**屏障，不是 CPU 屏障。需要 CPU 侧顺序时（极少见）另加
//     mfence/sfence；x86 的端口 I/O 本身对 I/O 空间是强序的。
//   · 参数顺序照抄 glibc：outb(value, port) / inb(port)，替换调用点时
//     一个字都不用改。
// ============================================================================

inline void outb(uint8_t value, uint16_t port)
{
    asm volatile("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

inline void outw(uint16_t value, uint16_t port)
{
    asm volatile("outw %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

inline void outl(uint32_t value, uint16_t port)
{
    asm volatile("outl %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

inline uint16_t inw(uint16_t port)
{
    uint16_t value;
    asm volatile("inw %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

inline uint32_t inl(uint16_t port)
{
    uint32_t value;
    asm volatile("inl %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}
