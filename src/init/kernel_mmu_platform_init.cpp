#include "abi/base_types.h"
#include "init/kernel_mmu.h"
#include "init/page_allocator_v2.h"   // free_ram_explore / pages_set（页表页记账）

// ============================================================================
// kernel_mmu_platform_init.cpp — mmu_root / mmu_partition 的 init.elf 平台
// ============================================================================
// 为什么单独一个 TU：kernel_mmu.cpp 现在是平台中立的（只认 mmu_platform 回调），
// 同一个 .cpp 会被 init.elf 和 panic.elf 各编一份。两个世界对"页表页从哪来、
// PA 怎么变指针"的答案不同，所以平台实现必须按二进制分开：
//   · init.elf  —— page_allocator_v2（free_ram_explore / pages_set，
//                  状态一律 kernel_pgtable）+ 非恒等物理窗口 g_phy_window_vbase；
//   · panic.elf —— panic_pmem（mark = kernel_pgtable），窗基址来自 bbs
//                  （见 src/panic/panic_mmu.cpp）。
// 两份实现导出同一个符号 mmu_platform_current()，每个二进制只链接一份。
//
// 记账纪律（与改造前逐字一致）：
//   · 新建页表页一律记 kernel_pgtable，**包括 panic 表**——内存里都是页表，
//     kernel.elf 的 BFS 会统一回收，不按世界分流状态（world_kind 已废弃）；
//   · pages_set 失败时返回 0：那页维持 free_ram_explore 时的状态，调用方走
//     SRC_LOC 上抛，不会留下"已清零但不入账"的野页。
// ============================================================================

namespace {

constexpr u64 kPageBytes = 0x1000;

phyaddr_t init_mmu_alloc_page(void* /*ctx*/)
{
    const phyaddr_t p = page_allocator_v2::free_ram_explore(1, 12);
    if (p == 0) return 0;
    if (page_allocator_v2::pages_set({p, kPageBytes},
                                     page_state_t::kernel_pgtable) != 0) {
        return 0;
    }
    return p;
}

void init_mmu_free_page(void* /*ctx*/, phyaddr_t p)
{
    if (p == 0) return;
    // 已从页表树摘除的 init 侧空页表页：标 init_tmp_use_mem，由 kernel adopt 回收。
    (void)page_allocator_v2::pages_set({p, kPageBytes},
                                       page_state_t::init_tmp_use_mem);
}

void* init_mmu_pa_to_va(void* /*ctx*/, phyaddr_t pa)
{
    // init 世界自始至终用 loader 交付的物理窗口（基址 = arg1），E2 之后依然
    // 有效（P2 是 P1 的全量深拷贝），所以这里不需要"按世界切换窗口"。
    return reinterpret_cast<void*>(PHYACC_VA(pa));
}

// 常量初始化 ⇒ .rodata，不产生全局构造函数（工程纪律 §3.4）。
const mmu_platform kInitMmuPlatform = {
    .ctx       = nullptr,
    .alloc_page = init_mmu_alloc_page,
    .free_page  = init_mmu_free_page,
    .pa_to_va   = init_mmu_pa_to_va,
};

}  // namespace

const mmu_platform* mmu_platform_current()
{
    return &kInitMmuPlatform;
}
