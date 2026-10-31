#include "panic/panic_arena.h"
#include "panic/panic_pmem.h"
#include <stddef.h>

// ════════════════════════════════════════════════════════════════
// panic_arena.cpp —— 页框喂出来的 bump 分配器 + 全局 operator new 接线
//
// 为什么需要它：shell_screen_t 用 `new cell_t[]` 存 cell_matrix（滚动重绘的
// 依据），而 panic.elf 是 -nostdlib，没有 kpoolmemmgr。panic 侧的页框 MM
// （panic_pmem）就绪后，这里按**调用方申报的字节数**要一块连续页，块内 bump。
//
// 设计取舍：
//  · 容量是"算出来的"，不是"探出来的"：屏幕矩阵大小由 GOP 分辨率决定，
//    attach 只负责把这块要下来，不做容量查询/减行重试；
//  · 物理访问窗保证 VA = vbase + PA，因此分配器只做指针加法，不碰页表；
//  · 一块到底（panic 只走一次），块内用尽返回 nullptr，不偷偷再要页。
// ════════════════════════════════════════════════════════════════

namespace {

constexpr uint64_t kPageBytes  = 0x1000;
constexpr uint64_t kAlign      = 16;   // x86_64 上最大的常规对齐需求
// 对象头/对齐余量：一次（含以后几笔）小分配不必再要页。
// console 对象在 cell_matrix 之前 new，量级几十字节。
constexpr uint64_t kHeadroom   = kPageBytes;
// 病态请求闸门：8K 屏的 cell_matrix 也只有几 MB，超过这条线一定是几何坏了。
constexpr uint64_t kMaxRequest = 64ull * 1024 * 1024;

uint8_t* g_base  = nullptr;
uint64_t g_size  = 0;   // 块总字节（页对齐）
uint64_t g_used  = 0;   // bump 游标（只增）

}  // namespace

extern "C" bool panic_arena_attach(uint64_t vbase, uint64_t va_limit, uint64_t bytes)
{
    if (bytes == 0 || bytes > kMaxRequest) return false;

    // 已有块且剩余容量够 → 直接复用，不重开。
    //   MMU 台账（几十条 RBTree 节点）与屏幕矩阵（几十万字节）是两个量级；
    //   先要小块、后要大块时这里应该"换新块"而不是"把游标重置到同一块上"
    //   （后者会让后来的分配覆盖先前的对象）。旧块一律不回收：panic 世界
    //   不归还物理页，已分配对象的地址永远有效。
    if (g_base != nullptr && g_size >= g_used && g_size - g_used >= bytes) {
        return true;
    }

    g_base = nullptr;
    g_size = 0;
    g_used = 0;

    const uint64_t npg = (bytes + kHeadroom + kPageBytes - 1) / kPageBytes;
    const phyaddr_t pa = panic_pmem_alloc(npg, 12, page_state_t::panic_property);
    if (pa == 0) return false;
    // 窗校验：pa 越界 / run 尾巴越界都拒绝（宁可失败，不写未映射地址）。
    if (va_limit == 0 || pa >= va_limit ||
        npg > (va_limit - pa) / kPageBytes) {
        return false;
    }

    g_base = reinterpret_cast<uint8_t*>(vbase + pa);
    g_size = npg * kPageBytes;
    return true;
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
