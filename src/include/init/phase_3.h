#pragma once
#include "abi/base_types.h"
#include "abi/bl_to_init_abi.h"    // BootInfoHeader_v2（loader ↔ init 唯一事实源）
#include "abi/src_loc.h"
#include "init/init_asset_registry.h"
#include "init/init_phase_ctx.h"
#include "init/init_fatal.h"
#include "init/init_linker_symbols.h"
#include "init/kernel_mmu.h"

// ============================================================================
// Phase 3a / Phase 3b — kernel.elf 装载与区间分配
// ============================================================================
// 原 init_init.cpp 内的两个串行阶段拆出到独立实现文件（phase_3a.cpp / phase_3b.cpp）。
// 共享状态：
//   - kernel_vaddr_top_out：Phase 3a 产出的"四段最高 VA（2MB 对齐）"，由 init_main
//     转交 Phase 3b 去 set_arena（P3 的 arena 起点）。VA 分配不再有全局 bump 指针——
//     真源是 kernel_partition 的台账（gap search 走 vbase_alloc_map）。
//   - asset_reg_add：登记资产进 init 侧资产树（handoff 清单）

// Phase 3a (串行): kernel.elf 解包 → 精确狙击 4 段 map 进 kernel_partition →
// 产出进资产容器。
// entry_vaddr_out（可空）接收 kernel.elf 入口点（init 内部 phase_4.5 消费，不进资产树）。
// kernel_vaddr_top_out（可空）接收四段最高 VA（2MB 对齐，即 P3 arena 起点）。
loc_code_t phase_3a_load_kernel(mmu_partition* kernel_partition, const ctx_early_mem* em,
                                const BootInfoHeader_v2* header, u64* entry_vaddr_out,
                                vaddr_t* kernel_vaddr_top_out);

// Phase 3b (串行): 高半资产（kernel_partition=P3）+ 架构信息收集 → 产出进资产容器
// + ctx_intervals。
// kernel_vaddr_top = phase_3a 产出的四段最高 VA（2MB 对齐）→ P3 arena 起点。
// kernel_root 用于一致性自检（P3 必须挂在 kernel_tmp_table 上）；
// 真正换 CR3 的根 PA 由 init_main 在 phase_4.5 自裁前经 get_root() 取出。
// 【v4】不再有 init_partition / 低段恒等映射：init 世界的窗口来自 loader 的
// init_tmp_table（P1），E2 由 P2 全量深拷贝带走。
loc_code_t phase_3b(mmu_root* kernel_root, mmu_partition* kernel_partition,
                    vaddr_t kernel_vaddr_top,
                    const BootInfoHeader_v2* header, const ctx_early_mem* em,
                    ctx_intervals* iv_out);

// 登记资产进 init 侧资产树（handoff 清单）。多arg name 的 arg1 指示路由类型，
// 树键 = arg0（本名）。返回 false 表示同名冲突（arg0 重复）。
inline bool asset_reg_add(const char* name, void* data) {
    if (!g_asset_registry) return false;
    // 浅拷贝账本铁律：registry 只存 name/data 指针值，栈上对象在作用域结束后必然悬垂。
    // 用 init_v4.ld .stack 段链接符号做区间检查，命中即收尸（编程错误，不该静默吞掉）。
    const uintptr_t st_lo = (uintptr_t)&__init_stack_start;
    const uintptr_t st_hi = (uintptr_t)&__init_stack_end;
    const uintptr_t nm    = (uintptr_t)name;
    const uintptr_t dt    = (uintptr_t)data;
    if ((nm >= st_lo && nm < st_hi) || (dt >= st_lo && dt < st_hi)) {
        init_fatal::halt(SRC_LOC());
    }
    return g_asset_registry->add({ const_cast<char*>(name), data });
}
