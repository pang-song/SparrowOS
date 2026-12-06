// ════════════════════════════════════════════════════════════════
// BCB_16g_stress_stubs.cpp — 宿主压测的内核依赖垫片
//
// BCB 的构造 / 分配 / 释放只依赖两个外部面：
//   1) page_frame_state_mgr：构造期逐页查账本，决定 order-0 叶子初始状态；
//   2) klog::printk：BCB 的 print_* 辅助函数（压测路径不调用，但需要符号）。
// 这里给出最小实现：账本是一块全 free 的字节数组，压测期间状态不变
// （BCB 自己维护位图，不反写账本；与当前 FreePagesAllocator_BCB.cpp 一致）。
// ════════════════════════════════════════════════════════════════

#include "memory/page_frame_state_mgr.h"
#include "log/printk.h"

#include <cstdarg>
#include <cstdio>
#include <cstdint>

// ── 账本垫片 ────────────────────────────────────────────────────
namespace {
uint64_t g_base  = 0;
uint64_t g_pages = 0;
} // namespace

void host_pfsm_set_region(uint64_t base, uint64_t pages)
{
    g_base  = base;
    g_pages = pages;
}

loc_code_t page_frame_state_mgr::phyaddr_to_page_idx(phyaddr_t phyaddr,
                                                     uint64_t* out_idx)
{
    if (out_idx == nullptr) return 1;
    if (phyaddr < g_base)   return 1;
    const uint64_t off = phyaddr - g_base;
    if ((off & 0xfffull) != 0) return 1;
    const uint64_t idx = off >> 12;
    if (idx >= g_pages) return 1;
    *out_idx = idx;
    return 0;
}

loc_code_t page_frame_state_mgr::state_query(phyaddr_t phyaddr,
                                             page_state_t* out_state)
{
    if (out_state == nullptr) return 1;
    uint64_t idx = 0;
    if (phyaddr_to_page_idx(phyaddr, &idx) != 0) return 1;
    *out_state = page_state_t::free;   // 压测区间初始化即全空闲
    return 0;
}

// ── 日志垫片：BCB 的 print_* 需要符号 ──────────────────────────
namespace klog {
void printk(level_t /*level*/, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}
} // namespace klog
