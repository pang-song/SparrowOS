#include "init/page_allocator_v2.h"
#include "init/pages_alloc.h"           // basic_allocator：纯洁视图 / mem_map 缓冲自举
#include "init/occupied_property_table.h" // 占用声明单（消费 + 补登 mem_map 缓冲）
#include "init/init_v4_adopt.h"         // g_init_ledger：3c 按账本 5 段 PA 区间验覆盖
#include "init/kernel_mmu.h"            // PHYACC_VA：mem_map 缓冲经窗口访问
#include "util/OS_utils.h"               // align_up / ksetmem_8
#include "init/util/printk.h"              // init_printk（init.elf 侧输出）
#include <new>

// ════════════════════════════════════════════════════════════════
// page_allocator_v2 实现
//
// 核心不变量：
//   - 纯洁视图（basic_allocator 的 pure_mem_view）是唯一物理内存描述表：一次生成、
//     升序固定、Init 后不可变。free_seg_descriptor_t.in_pure_memview_idx 就是它的下标，
//     kernel 侧 phymem_segments 是它的逐字拷贝 → 下标两世界解析一致。
//   - mem_map（page[]）是唯一状态账本：free/非-free 由 page_state_t 表达，
//     pages_set 是唯一写入口；free_ram_explore 只勘探不改状态。
//   - 勘探成功即推进 scan_base（单调，不回落）；调用方必须随后 pages_set 提交，
//     否则该区域被跳过且穿越账本错误。
// ════════════════════════════════════════════════════════════════

// ---------- 静态数据成员定义（纯静态类：全局唯一账本） ----------
page*                page_allocator_v2::mem_map               = nullptr;
uint64_t             page_allocator_v2::mem_map_page_count    = 0;
phyaddr_t            page_allocator_v2::mem_map_pbase         = 0;
uint64_t             page_allocator_v2::mem_map_bytes         = 0;
free_seg_descriptor_t* page_allocator_v2::mem_map_intervals   = nullptr;
uint64_t             page_allocator_v2::mem_map_intervals_count = 0;
uint64_t             page_allocator_v2::free_pages            = 0;
phyaddr_t            page_allocator_v2::dram_top_addr         = 0;
phyaddr_t            page_allocator_v2::scan_base             = 0;

namespace {
// 纯洁视图缓存（basic_allocator 的静态快照，Init 后不可变，不持有所有权）
phymem_segment* g_pure_view       = nullptr;
uint64_t        g_pure_view_count = 0;

// 由 free_seg_descriptor_t 解析出 [base, pages)。
// in_pure_memview_idx 指向纯洁视图中对应的 freeSystemRam 段——唯一性来源，
// base/长度不再自携带，消除双份拷贝漂移。
void resolve_seg(const free_seg_descriptor_t* iv, phyaddr_t& base, uint64_t& pages) {
    const phymem_segment& seg = g_pure_view[iv->in_pure_memview_idx];
    base  = seg.start;
    pages = seg.size >> 12;
}
} // namespace

// ================================================================
// init — 建立 mem_map，并按占用声明单物化每页状态
// ================================================================
// 分工（设计方 2026-10-25 拍板）：
//   调用方       声明一切已知占用（init 映像 / BootInfoHeader / loaded files），
//                并先 basic_allocator::pages_set_from_table 给 pages_alloc 导航
//   本函数       挖缓冲 → 补登唯一一块只有它知道的占用（mem_map 缓冲本身）→
//                按声明单物化 mem_map
// 本函数不再自己声明 init 映像，也【只验不补】：漏了就是漏了，直接失败。
// 低 1MB 不归这里也不归声明单：它是硬件事实，已在 basic_allocator::Init 冻结
// pure view 之前落成 OS_RESERVED_MEMORY，mem_map 根本不覆盖那些页。
int page_allocator_v2::init(occupied_property_table& occ) {
    // 1. 纯洁视图（唯一物理内存描述表）
    uint64_t view_count = 0;
    phymem_segment* view = basic_allocator::get_pure_memory_view(&view_count);
    if (!view || view_count == 0) return -1;
    g_pure_view       = view;
    g_pure_view_count = view_count;

    // 2. 仅统计 freeSystemRam 段（mem_map 只覆盖可分配物理内存）
    uint64_t total_pages  = 0;
    uint64_t free_iv_count = 0;
    phyaddr_t free_max    = 0;
    for (uint64_t i = 0; i < view_count; i++) {
        if (view[i].type != PHY_MEM_TYPE::freeSystemRam) continue;
        total_pages += view[i].size >> 12;
        free_iv_count++;
        const phyaddr_t end = view[i].start + view[i].size;
        if (end > free_max) free_max = end;
    }
    if (total_pages == 0 || free_iv_count == 0) return -2;

    mem_map_page_count      = total_pages;
    mem_map_bytes           = total_pages * sizeof(page);
    mem_map_intervals_count = free_iv_count;

    // 3. 挖 mem_map 缓冲（4KB 对齐；物理内存经 init 世界窗口访问——v4 非恒等，
    //    PA 不能当指针，mem_map 指针必须是窗口 VA；pbase 仍按 PA 记账穿越）
    const uint64_t buf_pages = align_up(mem_map_bytes, 0x1000) >> 12;
    const phyaddr_t buf_phys = basic_allocator::pages_alloc(buf_pages << 12, 12);
    if (buf_phys == ~0ull || buf_phys == 0) return -3;

    // 3b. 自检：缓冲不得与任何已声明占用相交。
    //     撞上说明调用方漏了 pages_set_from_table（pages_alloc 因此没躲开），
    //     或声明漏了。这是最后一道能拦住"把自己的账本挖进活页"的地方。
    const phyaddr_t buf_end = buf_phys + (buf_pages << 12);
    for (auto it = occ.m_tree.cbegin(); it != occ.m_tree.cend(); ++it) {
        if (it->end() <= buf_phys) continue;
        if (it->base() >= buf_end) break;
        init_printk("page_allocator_v2: mem_map buffer 0x%lx 撞上声明 [0x%lx,+0x%lx)",
                    (unsigned long)buf_phys, (unsigned long)it->base(),
                    (unsigned long)(it->end() - it->base()));
        return -6;
    }

    // 3c. 自检：调用方必须已声明 init 映像（账本 5 段的 PA 区间，含 init heap ——
    //     区间数组就 new 在那里）。v4 下映像物理不连续（破坏性分段加载），
    //     不再拿 &__init_text_start 等链接符号当 PA，改按 g_init_ledger 的
    //     5 条账本区间逐段验证"被声明单完整覆盖"。否则分配器会把自己脚下的
    //     页交出去，4.5 自裁后 kernel 直接踩空。
    //     用"覆盖字节求和"而不是"找一个整段包住"，允许调用方把映像拆成多段声明。
    {
        for (int s = 0; s < 5; s++) {
            const vm_interval& seg = g_init_ledger.image[s];
            if (seg.npages == 0) {
                init_printk("page_allocator_v2: init 账本 image[%d] 为空（adopt 未跑？）", s);
                return -7;
            }
            const phyaddr_t img_lo = seg.pbase();
            const phyaddr_t img_hi = img_lo + seg.byte_cnt();
            uint64_t covered = 0;
            for (auto it = occ.m_tree.cbegin(); it != occ.m_tree.cend(); ++it) {
                if (it->end() <= img_lo) continue;
                if (it->base() >= img_hi) break;
                const phyaddr_t a = (img_lo > it->base()) ? img_lo : it->base();
                const phyaddr_t b = (img_hi < it->end()) ? img_hi : it->end();
                covered += b - a;
            }
            if (covered != img_hi - img_lo) {
                init_printk("page_allocator_v2: init 映像段[%d] PA [0x%lx,0x%lx) 未被声明单完整覆盖",
                            s, (unsigned long)img_lo, (unsigned long)img_hi);
                return -7;
            }
        }
    }

    mem_map_pbase = buf_phys;
    mem_map       = reinterpret_cast<page*>(static_cast<uintptr_t>(PHYACC_VA(buf_phys)));

    // 4. 补登唯一一块只有本类知道的占用：mem_map 缓冲（穿越资产 → 内核持久元数据）。
    //    区间描述数组是从 init heap 上 new 的，落在 init 映像区间内，已由调用方
    //    声明 —— 这里再登记会因重叠而失败，这是刻意的防重。
    if (occ.regist(buf_phys, buf_pages << 12, page_state_t::kernel_persisit) != 0) return -5;

    // 5. 区间描述数组（每 freeSystemRam 段一个，索引式引用纯洁视图）
    mem_map_intervals = new free_seg_descriptor_t[free_iv_count];
    if (!mem_map_intervals) return -4;

    // 6. 物化 —— 这是"建账"，不是"改账"：直接写 mem_map，pages_set 的角色从建账之后开始。
    //    6a. 默认全 free（账本口径 = pure view 的 freeSystemRam；低 1MB 已在冻结视图里
    //        出局，init 映像等占用由调用方写进声明单，本函数不持有任何特例）
    uint64_t page_idx = 0;
    uint64_t iv_idx   = 0;
    for (uint64_t i = 0; i < view_count; i++) {
        if (view[i].type != PHY_MEM_TYPE::freeSystemRam) continue;
        free_seg_descriptor_t& d = mem_map_intervals[iv_idx];
        d.in_pure_memview_idx = i;
        d.baseidx_in_memmap   = page_idx;

        const uint64_t pages = view[i].size >> 12;
        for (uint64_t p = 0; p < pages; p++)
            mem_map[page_idx + p].state = page_state_t::free;
        page_idx += pages;
        iv_idx++;
    }

    //    6b. 叠加声明单。声明可能跨区间（且可能有一部分落在 mem_map 覆盖之外，
    //        例如跨到 ACPI 段的区间）：覆盖部分落地，未覆盖部分计数并报警 ——
    //        那是调用方口径可疑，不是树的职责。
    uint64_t uncovered_bytes = 0;
    for (auto it = occ.m_tree.cbegin(); it != occ.m_tree.cend(); ++it) {
        const phyaddr_t lo = it->base();
        const phyaddr_t hi = it->end();
        uint64_t covered = 0;
        for (uint64_t k = 0; k < mem_map_intervals_count; k++) {
            free_seg_descriptor_t& iv = mem_map_intervals[k];
            phyaddr_t base; uint64_t pages;
            resolve_seg(&iv, base, pages);
            const phyaddr_t iv_end = base + (pages << 12);
            if (hi <= base || lo >= iv_end) continue;      // 不相交

            const phyaddr_t s = (lo > base) ? lo : base;
            const phyaddr_t e = (hi < iv_end) ? hi : iv_end;
            const uint64_t start_idx = iv.baseidx_in_memmap + ((s - base) >> 12);
            const uint64_t count     = (e - s) >> 12;
            for (uint64_t j = 0; j < count; j++)
                mem_map[start_idx + j].state = it->state;
            covered += e - s;
        }
        if (covered != hi - lo) {
            uncovered_bytes += (hi - lo) - covered;
            init_printk("page_allocator_v2: decl [0x%lx,+0x%lx) state=%x 有 0x%lx 字节落在可分配区外",
                        (unsigned long)lo, (unsigned long)(hi - lo),
                        (unsigned)it->state, (unsigned long)((hi - lo) - covered));
        }
    }

    // 7. 单光标初值 = 首个 free 页。
    //    兜底断言：低 1MB 已由 basic_allocator::Init 在冻结视图前置为
    //    OS_RESERVED_MEMORY。若这里仍看到 <1MB 的空闲页，说明 pure view 被改坏了
    //    （或有人把低 1MB 又当成了可分配区）——拒绝继续，而不是把 IVT 交出去。
    bool     found    = false;
    phyaddr_t first_free = 0;
    for (uint64_t k = 0; k < mem_map_intervals_count && !found; k++) {
        free_seg_descriptor_t& iv = mem_map_intervals[k];
        phyaddr_t base; uint64_t pages;
        resolve_seg(&iv, base, pages);
        for (uint64_t p = 0; p < pages; p++) {
            if (mem_map[iv.baseidx_in_memmap + p].state != page_state_t::free) continue;
            first_free = base + (p << 12);
            found = true;
            break;
        }
    }
    if (!found) return -8;                      // 一个空闲页都没有
    if (first_free < 0x100000ULL) {             // 冻结视图被改坏 → 拒绝继续
        init_printk("page_allocator_v2: 首个空闲页 0x%lx < 1MB，低 1MB 不在可分配区之外",
                    (unsigned long)first_free);
        return -9;
    }
    scan_base = first_free;

    // 8. dram_top（freeSystemRam 物理上界）
    dram_top_addr = free_max;

    // 9. free_pages 重算（建账后一次性数一遍，不靠增量维护——物化阶段没有增量语义）
    free_pages = 0;
    for (uint64_t i = 0; i < mem_map_page_count; i++)
        if (mem_map[i].state == page_state_t::free) free_pages++;

    init_printk("page_allocator_v2 init done: intervals=%lx total_pages=%lx free=%lx mem_map@0x%lx dram_top=0x%lx uncovered=0x%lx",
                (unsigned long)free_iv_count, (unsigned long)mem_map_page_count,
                (unsigned long)free_pages, (unsigned long)mem_map_pbase,
                (unsigned long)dram_top_addr, (unsigned long)uncovered_bytes);
    return 0;
}

// ================================================================
// free_ram_explore — 勘探（非消费）：找到满足的连续空闲段，推进 scan_base
// ================================================================
phyaddr_t page_allocator_v2::free_ram_explore(uint64_t page_count, uint8_t align_log2) {
    if (page_count == 0 || !mem_map_intervals || mem_map_intervals_count == 0) return 0;
    if (align_log2 < 12) align_log2 = 12;

    // 跨区间自下而上 first-fit：跳过完全位于光标之下的区间
    for (uint64_t i = 0; i < mem_map_intervals_count; i++) {
        free_seg_descriptor_t& iv = mem_map_intervals[i];
        phyaddr_t base; uint64_t pages;
        resolve_seg(&iv, base, pages);
        if (base + (pages << 12) <= scan_base) continue;

        const phyaddr_t result = interval_bottom_to_top_ff_scan(&iv, page_count, align_log2);
        if (result) {
            // 勘探成功即推进单光标（单调，不回落）
            scan_base = result + (page_count << 12);
            init_printk("page_allocator_v2 explore: base=0x%lx end=0x%lx pages=%lu",
                        (unsigned long)result, (unsigned long)scan_base, (unsigned long)page_count);
            return result;
        }
    }
    return 0;
}

// ================================================================
// interval_bottom_to_top_ff_scan — 单区间内自下而上 first-fit
// ================================================================
phyaddr_t page_allocator_v2::interval_bottom_to_top_ff_scan(
    free_seg_descriptor_t* iv, uint64_t page_count, uint8_t align_log2)
{
    phyaddr_t base; uint64_t pages;
    resolve_seg(iv, base, pages);
    const uint64_t align_mask = (1ull << align_log2) - 1;
    const uint64_t top_excl   = iv->baseidx_in_memmap + pages;

    // 从单光标起扫，而不是从区间头起扫。
    // 旧实现少了这一步：勘探成功只推进 scan_base，但区间内扫描仍从 baseidx 重来，
    // 于是"未提交的勘探"会反复返回同一个地址，与"光标单调、该区域被跳过"的
    // 契约矛盾（宿主测试 init_mem_pipeline_test 的 explore 单调性用例抓到）。
    uint64_t idx = iv->baseidx_in_memmap;
    if (scan_base > base) {
        const uint64_t skip_pages = (scan_base - base) >> 12;
        if (skip_pages >= pages) return 0;          // 光标已越过本区间
        idx += skip_pages;
    }

    while (idx < top_excl) {
        if (mem_map[idx].state != page_state_t::free) { idx++; continue; }

        const phyaddr_t paddr = base + ((idx - iv->baseidx_in_memmap) << 12);
        // 对齐前跳：候选起点必须满足物理对齐
        if (paddr & align_mask) {
            const phyaddr_t aligned = (paddr + align_mask) & ~align_mask;
            idx = iv->baseidx_in_memmap + ((aligned - base) >> 12);
            continue;
        }

        if (top_excl - idx < page_count) break;   // 本区间剩余不足，放弃

        // 连续 page_count 页全 free 校验
        bool ok = true;
        for (uint64_t j = 0; j < page_count; j++) {
            if (mem_map[idx + j].state != page_state_t::free) {
                idx += (j + 1);
                ok = false;
                break;
            }
        }
        if (!ok) continue;

        return base + ((idx - iv->baseidx_in_memmap) << 12);
    }
    return 0;
}

// ================================================================
// pages_set — 状态写入（mem_map 唯一写入口），跨区间遍历
// ================================================================
int page_allocator_v2::pages_set(mem_interval interval, page_state_t state) {
    if (interval.size == 0) return -1;
    if ((interval.start & 0xFFF) != 0 || (interval.size & 0xFFF) != 0) return -1;
    if (!mem_map_intervals || mem_map_intervals_count == 0) return -1;

    const phyaddr_t start = interval.start;
    const phyaddr_t end   = start + interval.size;
    if (end <= start) return -1;   // 溢出

    // 遍历相交区间；覆盖不足（空洞/越界）= 账本无法表达 → -1
    uint64_t covered = 0;
    for (uint64_t i = 0; i < mem_map_intervals_count; i++) {
        free_seg_descriptor_t& iv = mem_map_intervals[i];
        phyaddr_t base; uint64_t pages;
        resolve_seg(&iv, base, pages);
        const phyaddr_t iv_end = base + (pages << 12);
        if (end <= base || start >= iv_end) continue;   // 不相交

        const phyaddr_t seg_lo    = (start > base) ? start : base;
        const phyaddr_t seg_hi    = (end < iv_end) ? end : iv_end;
        const uint64_t  start_idx = iv.baseidx_in_memmap + ((seg_lo - base) >> 12);
        const uint64_t  count     = (seg_hi - seg_lo) >> 12;
        if (interval_set(&iv, start_idx, count, state) != 0) return -1;
        covered += count << 12;
    }
    if (covered != interval.size) return -1;
    return 0;
}

// ================================================================
// interval_set — 单区间内 [start_idx, +page_count) 条目置状态 + free_pages 记账
// ================================================================
int page_allocator_v2::interval_set(free_seg_descriptor_t* iv, uint64_t start_idx,
                                    uint64_t page_count, page_state_t state)
{
    phyaddr_t base; uint64_t pages;
    resolve_seg(iv, base, pages);
    const uint64_t iv_start = iv->baseidx_in_memmap;
    const uint64_t iv_end   = iv_start + pages;
    if (start_idx < iv_start) return -1;
    if (start_idx + page_count > iv_end) return -1;

    for (uint64_t j = 0; j < page_count; j++) {
        const page_state_t old = mem_map[start_idx + j].state;
        mem_map[start_idx + j].state = state;
        if (old == page_state_t::free && state != page_state_t::free) free_pages--;
        else if (old != page_state_t::free && state == page_state_t::free) free_pages++;
    }
    return 0;
}

// ================================================================
// get_interval_by_addr — 物理地址定位所属区间（线性扫描；区间数少）
// ================================================================
free_seg_descriptor_t* page_allocator_v2::get_interval_by_addr(phyaddr_t addr) {
    if (!mem_map_intervals || mem_map_intervals_count == 0) return nullptr;
    for (uint64_t i = 0; i < mem_map_intervals_count; i++) {
        free_seg_descriptor_t& iv = mem_map_intervals[i];
        phyaddr_t base; uint64_t pages;
        resolve_seg(&iv, base, pages);
        if (addr >= base && addr < base + (pages << 12)) return &iv;
    }
    return nullptr;
}

// ================================================================
// 查询
// ================================================================
uint64_t page_allocator_v2::free_page_count()  { return free_pages; }
uint64_t page_allocator_v2::total_page_count() { return mem_map_page_count; }
phyaddr_t page_allocator_v2::dram_top()        { return dram_top_addr; }
phyaddr_t page_allocator_v2::get_mem_map_pbase() { return mem_map_pbase; }
free_seg_descriptor_t* page_allocator_v2::get_free_segs() { return mem_map_intervals; }
uint64_t               page_allocator_v2::get_free_segs_count() { return mem_map_intervals_count; }
