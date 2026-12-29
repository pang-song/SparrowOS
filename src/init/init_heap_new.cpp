#include "abi/base_types.h"
#include "init/init_heap_v3.h"
#include <cstddef>

// ════════════════════════════════════════════════════════════════
// init_heap_new.cpp — init.elf 的堆接线（单例 + 全局 operator new/delete）
//
// init_heap_v3.cpp 只留分配器算法本体（单堆、无锁、freestanding），
// 这样 panic.elf 也能原样链接那份算法，再用自己的接线文件把 new/delete
// 指到它自己的堆实例（见 src/panic/panic_heap.cpp）。
//
// 为什么必须拆开：`operator new/delete` 与单例都是 **每个二进制各自唯一**
// 的符号。同一个 TU 既定义算法又定义 new/delete，另一个世界就只能复制
// 一份算法源码（两份实现迟早分叉），或者被迫复用 init 的单例名。
// ════════════════════════════════════════════════════════════════

// ── 全局单例 ──
init_heap g_init_heap;

// ════════════════════════════════════════════════════════════════
// new/delete — 委托给 g_init_heap
// ════════════════════════════════════════════════════════════════

void* operator new(size_t size)
{
    void* p = g_init_heap.alloc((u32)size);
    if (!p) __builtin_trap();
    return p;
}

void* operator new(size_t size, alloc_flags_t flags)
{
    void* p = g_init_heap.alloc((u32)size, flags);
    if (!p) __builtin_trap();
    return p;
}

void* operator new[](size_t size)
{
    return ::operator new(size);
}

void* operator new[](size_t size, alloc_flags_t flags)
{
    return ::operator new(size, flags);
}

void operator delete(void* ptr) noexcept
{
    g_init_heap.free(ptr);
}

void operator delete(void* ptr, size_t) noexcept
{
    g_init_heap.free(ptr);
}

void operator delete[](void* ptr) noexcept
{
    g_init_heap.free(ptr);
}

void operator delete[](void* ptr, size_t) noexcept
{
    g_init_heap.free(ptr);
}

// 放置 new
void* operator new(size_t, void* ptr) noexcept
{
    return ptr;
}

void* operator new[](size_t, void* ptr) noexcept
{
    return ptr;
}

// ════════════════════════════════════════════════════════════════
// C++ ABI 桩 — freestanding 环境
// ════════════════════════════════════════════════════════════════
extern "C" {
    void* __dso_handle = 0;
    int __cxa_atexit(void (*)(void*), void*, void*) { return 0; }
}
