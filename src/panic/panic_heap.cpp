#include "panic/panic_heap.h"
#include "init/init_heap_v3.h"       // 与 init.elf 同一份分配器算法（类名带 init 是历史）
#include "panic/panic_pmem.h"        // 数据面 + 位图的页框来源
#include "panic/panic_printk.h"

#include <stddef.h>                  // size_t（operator new 签名）

// ════════════════════════════════════════════════════════════════
// panic_heap.cpp — panic 世界的 128 MiB 堆 + 全局 operator new/delete 接线
//
// 与 init.elf 的关系：
//   · 算法：`init_heap` 类（src/init/init_heap_v3.cpp）原样编进 panic.elf，
//     不复制、不改语义 —— 位图扫描/回收/对齐/0xFF canary 与 init 完全同源；
//   · 实例与接线：本 TU 独有（g_panic_heap + operator new/delete）。
//     operator new 是每个二进制唯一的符号，因此 init 侧的接线拆在
//     src/init/init_heap_new.cpp，不随算法一起链接进来。
//
// 内存从哪来：
//   · 数据面 128 MiB + 位图 2 MiB 一次向 panic_pmem 要连续页
//     （mark = panic_property，后续分配绝不会回抢）；
//   · 访问不经页表：init 已把 [0, dram_top) 整段铺进 panic_table，
//     panic 世界一律 `vbase + PA`。堆不新增任何映射（这是本模块存在的
//     前提：MMU 重建之前就要能 new）。
//
// 失败处理：
//   · init 失败（没有 128 MiB 连续页）= 没有堆 → 调用方整块降级；
//   · 运行期 OOM = 设计错误（屏幕矩阵有预算闸门）→ 打日志停住，
//     不返回 nullptr。
// ════════════════════════════════════════════════════════════════

// 物理访问窗基址（main.cpp 在自指引导里定格）。
extern vaddr_t g_pa_window_vbase;

namespace {

constexpr uint32_t kDataMiB     = 128u;                   // RavenFS 大卷位图预算
constexpr uint32_t kDataBytes   = kDataMiB * 1024u * 1024u; // 128 MiB
// init_heap 的 bitmap 粒度为 1 bit = 8 字节 ⇒ 位图字节 = 数据面 / 64。
constexpr uint32_t kBitmapBytes = kDataBytes / 64;       // 2 MiB
constexpr uint64_t kPageBytes   = 0x1000;
constexpr uint8_t  kDataAlignLog2 = 12;                  // 4K 对齐：不额外抬高碎片门槛

init_heap g_panic_heap;     // BSS；常量初始化，无全局 C++ 构造
bool      g_ready = false;
uint64_t  g_data_pa = 0;
uint64_t  g_data_va = 0;

[[noreturn]] void heap_halt(const char* why, uint64_t need)
{
    panic_log::printk("panic_heap: %s need=%lu size=%lu used=%lu free=%lu — halted\n",
                      why,
                      (unsigned long)need,
                      (unsigned long)g_panic_heap.total_size(),
                      (unsigned long)g_panic_heap.used_bytes(),
                      (unsigned long)g_panic_heap.free_bytes());
    for (;;) asm volatile("cli; hlt");
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// 建堆：MM（页框级）就绪后的第一条动作
// ════════════════════════════════════════════════════════════════
bool panic_heap_init(uint64_t vbase, uint64_t pa_limit)
{
    if (g_ready) return true;
    if (vbase == 0) {
        panic_log::printk("panic_heap: no physical window (vbase=0)\n");
        return false;
    }

    // 数据面与位图一次要下来：一条 journal 记录，取证时一眼看到边界。
    const uint64_t bytes = (uint64_t)kDataBytes + kBitmapBytes;
    const uint64_t npg   = (bytes + kPageBytes - 1) / kPageBytes;
    const phyaddr_t pa   = panic_pmem_alloc(npg, kDataAlignLog2,
                                            page_state_t::panic_property);
    if (pa == 0) {
        panic_log::printk("panic_heap: FAIL no %lu contiguous pages "
                          "(want %luMiB data + %luKiB bitmap)\n",
                          (unsigned long)npg,
                          (unsigned long)kDataMiB,
                          (unsigned long)(kBitmapBytes / 1024));
        return false;
    }

    // 窗校验：数据面 + 位图必须整段落在物理访问窗内（宁可失败，不写未映射地址）。
    if (pa_limit == 0 || pa >= pa_limit ||
        npg > (pa_limit - pa) / kPageBytes) {
        panic_log::printk("panic_heap: FAIL run pa=0x%lx np=%lu over window "
                          "limit=0x%lx\n",
                          (unsigned long)pa, (unsigned long)npg,
                          (unsigned long)pa_limit);
        return false;
    }

    g_data_pa = pa;
    g_data_va = vbase + pa;
    g_panic_heap.linktime_init((vaddr_t)g_data_va, kDataBytes,
                               (vaddr_t)(g_data_va + kDataBytes));

    g_ready = true;
    panic_log::printk("panic_heap: ready data=%luMiB bitmap=%luKiB "
                      "pa=0x%lx va=0x%lx pages=%lu\n",
                      (unsigned long)kDataMiB,
                      (unsigned long)(kBitmapBytes / 1024),
                      (unsigned long)g_data_pa,
                      (unsigned long)g_data_va,
                      (unsigned long)npg);
    return true;
}

bool panic_heap_ready() { return g_ready; }

uint64_t panic_heap_capacity()   { return g_panic_heap.total_size(); }
uint64_t panic_heap_free_bytes() { return g_panic_heap.free_bytes(); }
uint64_t panic_heap_used_bytes() { return g_panic_heap.used_bytes(); }

// ════════════════════════════════════════════════════════════════
// 全局 operator new/delete — 只接 panic 世界的堆
// ════════════════════════════════════════════════════════════════
// 不提供带 alloc_flags_t 的变体：panic 世界用不到；真要用了，链接会直接
// 报未定义，而不是静默走到别处的堆。
void* operator new(size_t n)
{
    if (n > 0xFFFFFFFFull) heap_halt("request exceeds 4GiB", n);
    void* p = g_panic_heap.alloc((uint32_t)n);
    if (p == nullptr) heap_halt(g_ready ? "OOM" : "heap not ready", n);
    return p;
}

void* operator new[](size_t n) { return ::operator new(n); }

/* ── 可失败入口（ravenfs 环境注入用；OOM 不停机）────────────────────
 * 与 operator new 共用同一块堆与同一条 free 路径，只是把失败翻译成 nullptr。
 * 注意：size 超 4GiB 也按失败处理（init_heap 的尺寸域是 u32）。 */
void* panic_heap_try_alloc(uint64_t size)
{
    if (!g_ready || size == 0 || size > 0xFFFFFFFFull) return nullptr;
    return g_panic_heap.alloc((uint32_t)size);
}

void panic_heap_free(void* p)
{
    if (p != nullptr) g_panic_heap.free(p);
}

// 归还真正回到堆：init_heap::free 会清位图 + 归并扫描游标，可复用。
void operator delete(void* p) noexcept      { g_panic_heap.free(p); }
void operator delete(void* p, size_t) noexcept { g_panic_heap.free(p); }
void operator delete[](void* p) noexcept    { g_panic_heap.free(p); }
void operator delete[](void* p, size_t) noexcept { g_panic_heap.free(p); }
