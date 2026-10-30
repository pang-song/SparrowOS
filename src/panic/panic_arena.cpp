#include "panic/panic_arena.h"
#include <stddef.h>

// ════════════════════════════════════════════════════════════════
// panic_arena.cpp —— bump 分配器 + 全局 operator new 接线
//
// 为什么需要它：shell_screen_t 用 `new cell_t[]` 存 cell_matrix（滚动重绘的
// 依据），而 panic.elf 是 -nostdlib，没有 kpoolmemmgr。init 已经在 boot 期
// 把这块空间算好并映射进 panic_table（bbs->cell_matrix_arena），这里只做
// 指针运算 —— 一条加法，不会触发任何内核路径。
// ════════════════════════════════════════════════════════════════

namespace {

uint8_t* g_base = nullptr;
uint64_t g_size = 0;
uint64_t g_used = 0;

constexpr uint64_t kAlign = 16;   // x86_64 上最大的常规对齐需求

}  // namespace

extern "C" void panic_arena_bind(void* base, uint64_t bytes)
{
    g_base = static_cast<uint8_t*>(base);
    g_size = (base == nullptr) ? 0 : bytes;
    g_used = 0;
}

extern "C" uint64_t panic_arena_size() { return g_size; }
extern "C" uint64_t panic_arena_used() { return g_used; }

extern "C" void* panic_arena_alloc(uint64_t bytes)
{
    if (g_base == nullptr || bytes == 0) return nullptr;
    const uint64_t start = (g_used + (kAlign - 1)) & ~(kAlign - 1);
    if (start > g_size || bytes > g_size - start) return nullptr;   // 不越界
    void* p = g_base + start;
    g_used = start + bytes;
    return p;
}

// ── 全局 operator new/delete ────────────────────────────────────
// 只覆盖 shell_screen 需要的那几个；带 alloc_flags_t 的变体 panic 世界用不到
// （需要时链接会报未定义，而不是静默走到内核堆）。
void* operator new(size_t n)   { return panic_arena_alloc(n); }
void* operator new[](size_t n) { return panic_arena_alloc(n); }

void operator delete(void*) noexcept {}
void operator delete[](void*) noexcept {}
void operator delete(void*, size_t) noexcept {}
void operator delete[](void*, size_t) noexcept {}
