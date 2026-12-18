// ════════════════════════════════════════════════════════════════
// BCB_16g_stress_stubs.cpp — 宿主压测的内核依赖垫片
//
// BCB 的构造 / 分配 / 释放只依赖两个外部面：
//   1) page_frame_state_mgr：构造期批量读账本（region_of 给出连续入口），
//      逐页状态由 1B/页的字节数组表达；
//   2) klog::printk：BCB 的 print_* 辅助函数（压测路径不调用，但需要符号）。
//
// 账本是一块 1B/页的字节数组（默认全 free==0），压测期间状态不变
// （BCB 自己维护位图，不反写账本；与当前 FreePagesAllocator_BCB.cpp 一致）。
// host_pfsm_fill_state() 供构造期专项测试在构造前刷脏状态。
// ════════════════════════════════════════════════════════════════

#include "memory/page_frame_state_mgr.h"
#include "log/printk.h"

#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <vector>

// ── 账本垫片 ────────────────────────────────────────────────────
namespace {
uint64_t          g_base  = 0;
uint64_t          g_pages = 0;
std::vector<page> g_ledger;      // 1B/页，下标 0 对应 g_base
} // namespace

void host_pfsm_set_region(uint64_t base, uint64_t pages)
{
    g_base  = base;
    g_pages = pages;
    g_ledger.assign(pages, page{page_state_t::free});
}

// 构造前刷脏：把 [idx, idx+count) 页设为 st（越界部分忽略，便于测试造图）
void host_pfsm_fill_state(uint64_t idx, uint64_t count, page_state_t st)
{
    if (idx >= g_ledger.size()) return;
    const uint64_t end = (count > g_ledger.size() - idx)
                             ? g_ledger.size() : idx + count;
    for (uint64_t i = idx; i < end; ++i) g_ledger[i].state = st;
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

loc_code_t page_frame_state_mgr::region_of(phyaddr_t phyaddr,
                                           region_desc_t* out)
{
    if (out == nullptr || g_ledger.empty()) return 1;
    uint64_t idx = 0;
    if (phyaddr_to_page_idx(phyaddr, &idx) != 0) return 1;
    out->base              = g_base;
    out->numof4kbpgs       = g_pages;
    out->baseidx_in_memmap = 0;
    out->pages             = g_ledger.data();
    return 0;
}

loc_code_t page_frame_state_mgr::state_query(phyaddr_t phyaddr,
                                             page_state_t* out_state)
{
    if (out_state == nullptr) return 1;
    uint64_t idx = 0;
    if (phyaddr_to_page_idx(phyaddr, &idx) != 0) return 1;
    *out_state = g_ledger[idx].state;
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
