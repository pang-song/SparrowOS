#pragma once

// kemalloc 公共接口（Phase 0 + Phase 1）。
//
// 设计依据：Docs/MemoryManagement/kemalloc_design_draft.md §4.11-§4.13；
// 实施计划：Docs/MemoryManagement/kemalloc_wbs_draft.md Phase 0/1。
//
// 本阶段范围：
//   * 小对象（<= KEMALLOC_SMALL_MAX）走 size-class slab + region 位图；
//   * 大于 KEMALLOC_SMALL_MAX、且 <= KEMALLOC_MAX 的请求返回 unsupported
//     （extent 路径属 Phase 3）；
//   * 超过 KEMALLOC_MAX 返回 size_too_large；
//   * 无每分配头：尺寸由「地址 -> slab 元数据」反查。
//
// 核心库不自造 KURD：错误用 kemalloc::status 表达，内核 shim（M2）负责映射。

#include <stddef.h>
#include <stdint.h>

namespace kemalloc {

enum class status : uint8_t {
    ok = 0,
    not_enabled,      // 未 enable() 就分配
    already_enabled,  // 重复 enable()
    invalid_argument, // 零大小 / 空 out 指针等
    invalid_config,   // small_max / max 配置非法
    size_too_large,   // > KEMALLOC_MAX
    unsupported,      // (small_max, max]：Phase 3 extent 未实现
    out_of_memory,    // 页后端失败
    double_free,      // region 位图显示未占用
    invalid_pointer,  // 不属于任何 slab / 非 region 起点
    internal_error,   // 不变量自检失败
};

const char* status_name(status s);

// 分配对齐：align_log2 是 log2(字节对齐)，默认 3（8 B，与 LG_QUANTUM 一致）。
struct alloc_flags {
    uint8_t align_log2 = 3;
};

// ── 边界参数（BSS，enable() 读取一次）─────────────────────────────────────
// 可调范围受实现上限约束（见 sc.h KEMALLOC_SMALL_MAX_LIMIT）；enable() 之后
// 修改不生效（表是生成物，改边界需要重建且要求无存活分配，本阶段不支持）。
void set_small_max(uint32_t bytes);
uint32_t small_max();
void set_max(uint32_t bytes);
uint32_t max_allocation();

// ── 生命周期 ──────────────────────────────────────────────────────────────
status enable();                 // 主干初始化：sc 表 + 全局 bins + online 门
status per_cpu_init(uint32_t cpu);  // Phase 2 占位：本阶段仅登记返回 ok
bool is_enabled();

// ── 分配 ──────────────────────────────────────────────────────────────────
// 带明确 status 的版本：成功时 *out 写入指针并返回 ok；失败 *out 不被修改。
status alloc_impl(size_t bytes, const alloc_flags& flags, void** out);
status realloc_impl(void* ptr, size_t bytes, const alloc_flags& flags,
                    void** out);

// 便利包装（对外契约要求的最小签名）：失败返回 nullptr。
void* alloc(size_t bytes, const alloc_flags& flags = alloc_flags{});
void* realloc(void* ptr, size_t bytes, const alloc_flags& flags = alloc_flags{});

status free(void* ptr);  // free(nullptr) == ok

// ── 不变量巡检（测试期使用）────────────────────────────────────────────────
// 遍历所有 slab：magic、free_count 与位图零位数、region 数与 class 一致。
status validate();

// 汇总 slab 数 / 已分配 region 数；测试期用来对账「存活指针数 == 已分配 region」。
status debug_stats(uint32_t* out_slabs, uint32_t* out_allocated);

}  // namespace kemalloc
