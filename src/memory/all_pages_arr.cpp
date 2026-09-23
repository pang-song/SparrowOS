#include "memory/all_pages_arr.h"
#include "abi/os_error_definitions.h"
#include "util/OS_utils.h"
#include "memory/kpoolmemmgr.h"
#include "linker_symbols.h"
#include "memory/phyaddr_accessor.h"
#include "log/kout.h"
#include "panic.h"
#include "debug/kptrace.h"
uint64_t all_pages_arr::mem_map_entry_count;
page*all_pages_arr::mem_map;
all_pages_arr::phyinterval_t*all_pages_arr::mem_map_intervals;
uint64_t all_pages_arr::mem_map_intervals_count;

all_pages_arr::free_segs_t* all_pages_arr::free_segs_get()
{
    if (!mem_map || mem_map_entry_count == 0 || mem_map_intervals_count == 0) {
        return nullptr;
    }

    auto is_free_4kb = [](const page& p) -> bool {
        return p.state == page_state_t::free;
    };

    // First pass: count free runs within each interval.
    uint64_t seg_count = 0;
    for (uint64_t iv = 0; iv < mem_map_intervals_count; iv++) {
        const auto& interval = mem_map_intervals[iv];
        const uint64_t iv_end = interval.baseidx_in_memmap + interval.numof4kbpgs;
        const uint64_t safe_end = (iv_end < mem_map_entry_count) ? iv_end : mem_map_entry_count;
        bool in_run = false;
        for (uint64_t idx = interval.baseidx_in_memmap; idx < safe_end; ++idx) {
            if (is_free_4kb(mem_map[idx])) {
                if (!in_run) in_run = true;
            } else if (in_run) {
                seg_count++;
                in_run = false;
            }
        }
        if (in_run) seg_count++;
    }

    free_segs_t* result = new free_segs_t();
    result->count = seg_count;
    if (seg_count == 0) {
        result->entries = nullptr;
        return result;
    }

    result->entries = new free_segs_t::entry_t[seg_count];
    uint64_t out_idx = 0;
    for (uint64_t iv = 0; iv < mem_map_intervals_count; iv++) {
        const auto& interval = mem_map_intervals[iv];
        const uint64_t iv_end = interval.baseidx_in_memmap + interval.numof4kbpgs;
        // 防止区间跨越 mem_map 缓冲区尾部
        const uint64_t safe_end = (iv_end < mem_map_entry_count) ? iv_end : mem_map_entry_count;
        bool in_run = false;
        uint64_t run_start_idx = 0;
        for (uint64_t idx = interval.baseidx_in_memmap; idx < safe_end; ++idx) {
            if (is_free_4kb(mem_map[idx])) {
                if (!in_run) {
                    in_run = true;
                    run_start_idx = idx;
                }
            } else if (in_run) {
                const uint64_t run_len = idx - run_start_idx;
                const uint64_t offset = run_start_idx - interval.baseidx_in_memmap;
                result->entries[out_idx++] = {
                    .base = interval.base + (offset << 12),
                    .size = run_len << 12
                };
                in_run = false;
            }
        }
        if (in_run) {
            const uint64_t run_len = safe_end - run_start_idx;
            const uint64_t offset = run_start_idx - interval.baseidx_in_memmap;
            result->entries[out_idx++] = {
                .base = interval.base + (offset << 12),
                .size = run_len << 12
            };
        }
    }

    return result;
}
extern phymem_segment*phymem_segments;
extern uint64_t phymem_segments_count; 
KURD_t all_pages_arr::Init(vm_interval* pages_arr_interval)
{
    phymem_segment*segs=phymem_segments;
    uint64_t physegs_count=phymem_segments_count;
    if(!pages_arr_interval){
        return set_fatal_result_level(KURD_t());
    }
    mem_map=(page*)pages_arr_interval->vbase();
    mem_map_entry_count=pages_arr_interval->byte_cnt()/sizeof(page);

    // 先清零重置（page_allocator::relinquish_mem_map 已将缓冲区清零）
    // 此处确保所有页面初始为 reserved —— 然后只将 freeSystemRam 区间内的设为 free。
    for (uint64_t i = 0; i < mem_map_entry_count; i++) {
        mem_map[i].state = page_state_t::reserved;
    }

    for(int i=0;i<physegs_count;i++)
    {
        if(segs[i].type==PHY_MEM_TYPE::freeSystemRam){
            mem_map_intervals_count++;
        }
    }
    mem_map_intervals=new phyinterval_t[mem_map_intervals_count];
    
    int interval_idx = 0;
    uint64_t entry_base_idx=0;
    for(int i=0;i<physegs_count;i++)
    {
        if(segs[i].type==PHY_MEM_TYPE::freeSystemRam){
            mem_map_intervals[interval_idx].base = segs[i].start;
            mem_map_intervals[interval_idx].numof4kbpgs = segs[i].size >> 12;
            mem_map_intervals[interval_idx].baseidx_in_memmap = entry_base_idx;
            // 将该区间内的全部页面标记为 free
            for (uint64_t p = 0; p < mem_map_intervals[interval_idx].numof4kbpgs; p++) {
                uint64_t idx = entry_base_idx + p;
                if (idx < mem_map_entry_count) {
                    mem_map[idx].state = page_state_t::free;
                }
            }
            entry_base_idx += mem_map_intervals[interval_idx].numof4kbpgs;
            interval_idx++;
        }
    }
    bsp_kout << "[all_pages_arr::Init] intervals=" << (uint64_t)mem_map_intervals_count
             << " mem_map_entries=" << (uint64_t)mem_map_entry_count
             << " total_free_pages=" << (uint64_t)entry_base_idx << kendl;
    for (uint64_t i = 0; i < mem_map_intervals_count; i++) {
        bsp_kout << "  iv[" << (uint64_t)i << "] base=0x" << HEX << mem_map_intervals[i].base
                 << " pages=" << DEC << (uint64_t)mem_map_intervals[i].numof4kbpgs
                 << " baseidx=" << (uint64_t)mem_map_intervals[i].baseidx_in_memmap
                 << " end=0x" << HEX << (mem_map_intervals[i].base
                     + ((uint64_t)mem_map_intervals[i].numof4kbpgs << 12))
                 << DEC << kendl;
    }
    return KURD_t();
}
KURD_t all_pages_arr::simp_pages_set(phyaddr_t phybase, uint64_t _4kbpgscount, page_state_t TYPE)
{
    KURD_t success(
        result_code::SUCCESS,
        0,
        module_code::MEMORY,
        MEMMODULE_LOCATIONS::LOCATION_CODE_PAGES_ARR,
        MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::EVENT_CODE_SIMP_PAGES_SET,
        level_code::INFO,
        err_domain::CORE_MODULE
    );
    KURD_t fail = set_result_fail_and_error_level(success);

    if (_4kbpgscount == 0) {
        return success;
    }

    if (mem_map == nullptr || mem_map_intervals == nullptr || mem_map_intervals_count == 0) {
        fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
        return fail;
    }

    // 1) Locate start interval by binary search.
    uint64_t lo = 0;
    uint64_t hi = mem_map_intervals_count;
    uint64_t start_iv_idx = mem_map_intervals_count;
    while (lo < hi) {
        const uint64_t mid = lo + ((hi - lo) >> 1);
        const phyinterval_t& iv = mem_map_intervals[mid];
        if (phybase < iv.base) {
            hi = mid;
            continue;
        }
        const uint64_t delta_pages = (phybase - iv.base) >> 12;
        if (delta_pages >= iv.numof4kbpgs) {
            lo = mid + 1;
            continue;
        }
        start_iv_idx = mid;
        break;
    }
    if (start_iv_idx == mem_map_intervals_count) {
        fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
        return fail;
    }

    // 2) Validate full range coverage across intervals (must not cross a hole).
    uint64_t iv_idx = start_iv_idx;
    uint64_t page_off = (phybase - mem_map_intervals[iv_idx].base) >> 12;
    uint64_t remain = _4kbpgscount;
    phyaddr_t cursor = phybase;

    while (remain > 0) {
        if (iv_idx >= mem_map_intervals_count) {
            fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
            return fail;
        }
        const phyinterval_t& iv = mem_map_intervals[iv_idx];
        if (cursor < iv.base || page_off >= iv.numof4kbpgs) {
            fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
            return fail;
        }

        const uint64_t can_take = iv.numof4kbpgs - page_off;
        const uint64_t take = (remain < can_take) ? remain : can_take;
        remain -= take;
        if (take > (UINT64_MAX >> 12)) {
            fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
            return fail;
        }
        const phyaddr_t add = static_cast<phyaddr_t>(take << 12);
        if (cursor + add < cursor) {
            fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
            return fail;
        }
        cursor += add;
        if (remain == 0) {
            break;
        }

        ++iv_idx;
        page_off = 0;
        if (iv_idx >= mem_map_intervals_count || cursor != mem_map_intervals[iv_idx].base) {
            fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
            return fail;
        }
    }

    // 3) Write mem_map directly by interval mapping.
    iv_idx = start_iv_idx;
    page_off = (phybase - mem_map_intervals[iv_idx].base) >> 12;
    remain = _4kbpgscount;
    while (remain > 0) {
        const phyinterval_t& iv = mem_map_intervals[iv_idx];
        const uint64_t can_take = iv.numof4kbpgs - page_off;
        const uint64_t take = (remain < can_take) ? remain : can_take;
        const uint64_t mem_idx_base = iv.baseidx_in_memmap + page_off;
        if (mem_idx_base >= mem_map_entry_count || take > (mem_map_entry_count - mem_idx_base)) {
            fail.reason = MEMMODULE_LOCATIONS::PAGES_ARR_EVENTS::simp_pages_set_results::FAIL_REASONS::FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM;
            return fail;
        }
        for (uint64_t j = 0; j < take; ++j) {
            mem_map[mem_idx_base + j].state = static_cast<page_state_t>(TYPE);
        }
        remain -= take;
        ++iv_idx;
        page_off = 0;
    }
    return success;
}
page* all_pages_arr::operator[](phyaddr_t phyaddr){
    if (mem_map == nullptr || mem_map_intervals == nullptr || mem_map_intervals_count == 0) {
        return nullptr;
    }

    uint64_t lo = 0;
    uint64_t hi = mem_map_intervals_count; // [lo, hi)

    while (lo < hi) {
        const uint64_t mid = lo + ((hi - lo) >> 1);
        const phyinterval_t& iv = mem_map_intervals[mid];

        if (phyaddr < iv.base) {
            hi = mid;
            continue;
        }

        const uint64_t delta_pages = (phyaddr - iv.base) >> 12;
        if (delta_pages >= iv.numof4kbpgs) {
            lo = mid + 1;
            continue;
        }

        const uint64_t mem_idx = iv.baseidx_in_memmap + delta_pages;
        if (mem_idx >= mem_map_entry_count) {
            return nullptr;
        }
        return &mem_map[mem_idx];
    }

    return nullptr;
}
