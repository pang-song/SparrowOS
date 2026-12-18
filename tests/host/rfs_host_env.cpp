/**
 * rfs_host_env.cpp — 宿主测试专用的 `rfs_env_t` 实现（见头文件口径）
 *
 * 编译（单独验编译）：
 *   g++ -std=c++23 -I src/include -c tests/host/rfs_host_env.cpp
 *
 * 设计取舍：
 *   · 静态存储 + 进程生命周期：宿主测试一次挂载/多次重挂共享同一份 env，
 *     不引入「env 的 owner」这一层生命周期问题。
 *   · VA == PA：`page` 返回的 ppn 就是 malloc 指针右移 12；`window.ram_va`
 *     原样返回 pa。fake 设备因此可以直接把 pa 当 CPU 地址使用。
 *   · 所有分配走 libc，失败一律返回 nullptr / 全 1，绝不 abort —— 单测要靠
 *     「可失败」验证调用方的回滚路径。
 */
#include "rfs_host_env.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "init/ravenfs/rfs_platform.h"

namespace {

constexpr uint8_t  host_pg_log2  = 12;            /* 4K 页框 */
constexpr uint64_t host_pg_bytes = 1ULL << host_pg_log2;

/* ── log ─────────────────────────────────────────────────────────── */

void host_log(void*, log_level_t level, const char* fmt, ...)
{
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ── clock ───────────────────────────────────────────────────────── */

void host_clock_now(void*, uint64_t* posix_s, uint32_t* nanoseconds)
{
    if (posix_s == nullptr || nanoseconds == nullptr) return;
    struct timespec ts {};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        *posix_s = 0;
        *nanoseconds = 0;
        return;
    }
    *posix_s = (uint64_t)ts.tv_sec;
    *nanoseconds = (uint32_t)ts.tv_nsec;
}

/* ── page（4K 页框；VA == PA）────────────────────────────────────── */

void* host_page_raw(uint64_t pgcount, uint8_t ppn_align_log2, bool zero)
{
    if (pgcount == 0) return nullptr;
    if (pgcount > (~0ULL >> host_pg_log2)) return nullptr;
    if (ppn_align_log2 > 31) return nullptr;

    const uint64_t bytes = pgcount << host_pg_log2;
    const uint64_t align = host_pg_bytes << ppn_align_log2;
    void* p = nullptr;
    if (posix_memalign(&p, (size_t)align, (size_t)bytes) != 0) return nullptr;
    if (zero) memset(p, 0, (size_t)bytes);
    return p;
}

uint64_t host_page_alloc(void*, uint64_t pgcount)
{
    void* p = host_page_raw(pgcount, 0, false);
    return (p != nullptr) ? ((uint64_t)(uintptr_t)p >> host_pg_log2) : ~0ULL;
}

uint64_t host_page_calloc(void*, uint64_t pgcount)
{
    void* p = host_page_raw(pgcount, 0, true);
    return (p != nullptr) ? ((uint64_t)(uintptr_t)p >> host_pg_log2) : ~0ULL;
}

uint64_t host_page_alloc_alignlog2(void*, uint64_t pgcount, uint8_t align_log2)
{
    void* p = host_page_raw(pgcount, align_log2, false);
    return (p != nullptr) ? ((uint64_t)(uintptr_t)p >> host_pg_log2) : ~0ULL;
}

uint64_t host_page_calloc_alignlog2(void*, uint64_t pgcount, uint8_t align_log2)
{
    void* p = host_page_raw(pgcount, align_log2, true);
    return (p != nullptr) ? ((uint64_t)(uintptr_t)p >> host_pg_log2) : ~0ULL;
}

void host_page_free(void*, uint64_t base_ppn, uint64_t pgcount)
{
    (void)pgcount;                      /* malloc 不需要长度；契约只要求成对 */
    if (base_ppn == ~0ULL) return;
    free((void*)(uintptr_t)(base_ppn << host_pg_log2));
}

/* ── window（VA == PA）──────────────────────────────────────────── */

void* host_ram_va(void*, uint64_t pa)
{
    return (void*)(uintptr_t)pa;
}

/* ── heap（malloc / aligned_alloc）──────────────────────────────── */

void* host_heap_alloc(void*, uint64_t size)
{
    if (size == 0) size = 1;            /* 契约：返回可用块；0 字节也交一块 */
    return malloc((size_t)size);
}

void* host_heap_calloc(void*, uint64_t size)
{
    if (size == 0) size = 1;
    return calloc(1, (size_t)size);
}

void* host_heap_alloc_alignlog2(void*, uint64_t size, uint8_t align_log2)
{
    if (align_log2 > 31) return nullptr;
    if (size == 0) size = 1;
    const uint64_t align = 1ULL << align_log2;
    const uint64_t rounded = (size + align - 1) / align * align;
    return aligned_alloc((size_t)align, (size_t)rounded);
}

void* host_heap_calloc_alignlog2(void* ctx, uint64_t size, uint8_t align_log2)
{
    void* p = host_heap_alloc_alignlog2(ctx, size, align_log2);
    if (p != nullptr && size != 0) memset(p, 0, (size_t)size);
    return p;
}

void host_heap_free(void*, void* p)
{
    free(p);
}

/* ── 静态表（进程生命周期）──────────────────────────────────────── */

log_env_t        g_log{};
wall_clock_env_t g_clock{};
page_alloc_env_t g_page{};
phys_window_env_t g_window{};
heap_env_t       g_heap{};
rfs_env_t        g_env{};
bool             g_ready = false;

void host_env_init_once()
{
    if (g_ready) return;

    g_log.ctx = nullptr;
    g_log.log = host_log;

    g_clock.ctx = nullptr;
    g_clock.now = host_clock_now;

    g_page.ctx = nullptr;
    g_page.pg_size_log2 = host_pg_log2;
    g_page.alloc = host_page_alloc;
    g_page.calloc = host_page_calloc;
    g_page.alloc_alignlog2 = host_page_alloc_alignlog2;
    g_page.calloc_alignlog2 = host_page_calloc_alignlog2;
    g_page.free = host_page_free;

    g_window.ctx = nullptr;
    g_window.ram_va = host_ram_va;

    g_heap.ctx = nullptr;
    g_heap.alloc = host_heap_alloc;
    g_heap.calloc = host_heap_calloc;
    g_heap.alloc_alignlog2 = host_heap_alloc_alignlog2;
    g_heap.calloc_alignlog2 = host_heap_calloc_alignlog2;
    g_heap.free = host_heap_free;

    g_env.log = &g_log;
    g_env.clock = &g_clock;
    g_env.page = &g_page;
    g_env.window = &g_window;
    g_env.heap = &g_heap;

    g_ready = true;
}

} // namespace

const rfs_env_t* rfs_host_env()
{
    host_env_init_once();
    return &g_env;
}

/* ════════════════════════════════════════════════════════════════
 * rfs::platform_* 宿主桩（VA == PA）
 *
 * rfs 核心在 `env == nullptr` 的迁移期分支上仍引用这四个自由函数；宿主测试
 * 注入 env 之后运行期不会走这些分支，但链接期必须有人定义它们。放这里是为了
 * 让所有宿主测试共用一份，不再各 TU 复制（复制会撞符号）。
 * ════════════════════════════════════════════════════════════════ */
namespace rfs {

void platform_log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void platform_time_now(wall_clock_point_t* out)
{
    if (out == nullptr) return;
    host_clock_now(nullptr, &out->posix_s, &out->nanoseconds);
}

bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out)
{
    if (out == nullptr || bytes == 0) return false;
    *out = dma_mem{};

    uint64_t a = (align != 0) ? align : 4096;
    if (a < 4096) a = 4096;
    const uint64_t rounded = (bytes + a - 1) / a * a;
    void* p = aligned_alloc((size_t)a, (size_t)rounded);
    if (p == nullptr) return false;
    memset(p, 0, (size_t)rounded);      /* 旧路径契约：返回前整段清零 */

    out->va = p;
    out->pa = (uint64_t)(uintptr_t)p;
    out->bytes = rounded;
    return true;
}

void platform_dma_free(dma_mem m)
{
    if (m.valid()) free(m.va);
}

} // namespace rfs
