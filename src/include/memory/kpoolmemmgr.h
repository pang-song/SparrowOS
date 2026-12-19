#pragma once

// kpoolmemmgr_t — kemalloc 的薄 facade（M4 辞旧后）。
//
// 外部 API（kalloc/kfree/realloc/clear、get_usage、multi_heap_enable）保持
// 不变，调用方零改动；实现全部转发到 kemalloc。旧 HCB_v2 / flat bitmap /
// data_meta / pbase→idx 反查表已删除（历史见 git log 与 Docs）。
//
// 只有 multi_heap_enable()（= kemalloc::enable()）之后才可分配；更早的
// new/kalloc 以 REASON_CODE_HEAP_NOT_ONLINE 失败（operator new → panic）。

#include "stdint.h"
#include <cerrno>
#include "abi/boot.h"
#include "memory/memory_base.h"

typedef uint64_t size_t;
typedef uint64_t phyaddr_t;
typedef uint64_t vaddr_t;

/// 堆分配器的只读汇总快照（kshell `meminfo` 用）。
///
/// 口径（M4 起由 kemalloc snapshot 映射）：
///   · used_bytes / total_bytes = slab region + extent 容量；
///   · heap_online = slab 数（无旧 HCB 逐堆概念）；
///   · stat_* 来自 kemalloc 原子计数，读取不加锁、为近似快照。
struct kpool_usage_t {
    uint32_t heap_capacity;
    uint32_t heap_online;
    uint64_t used_bytes;
    uint64_t total_bytes;
    uint64_t stat_alloc;
    uint64_t stat_free;
    uint64_t stat_alloc_fail;
    uint64_t stat_oom;
};

/// 保留类型（`meminfo -v` 路径）；kemalloc 无逐堆视图，明细返回 0。
struct kpool_heap_info_t {
    uint32_t idx;
    uint64_t used_bytes;
    uint64_t total_bytes;
    uint64_t stat_alloc;
    uint64_t stat_free;
    uint64_t stat_alloc_fail;
    uint64_t stat_oom;
};

class kpoolmemmgr_t {
public:
    static kpool_usage_t get_usage();
    /// 无逐堆视图：返回 0（meminfo -v 不再打印明细）。
    static uint32_t get_usage_detail(kpool_heap_info_t* out, uint32_t cap);

    /*
     * 内核堆分配（kemalloc）。
     * 返回：
     *   0        成功，*out 非空
     *   -EINVAL  out 空 / size==0 / align 非法
     *   -ENODEV  堆尚未上线（multi_heap_enable 未成功）
     *   -ENOMEM  内存不足
     * 失败副作用：无（*out 置 nullptr）。
     */
    static int kalloc(uint64_t size, void** out,
                      alloc_flags_t flags = default_flags);
    /*
     * 堆重分配。ptr 为空等价 kalloc；size==0 等价释放并成功返回 *out=nullptr。
     * 返回：
     *   0        成功，*out 为新指针（size==0 时为 nullptr）
     *   -EINVAL  out 空 / size==0 以外的参数非法 / ptr 非有效堆指针或重复释放
     *   -ENODEV  堆尚未上线
     *   -ENOMEM  内存不足，ptr 仍有效未释放
     * 失败副作用：无（原 ptr 未被修改）；force_new 路径分配失败同样保持 ptr。
     */
    static int realloc(void* ptr, void** out,
                       uint64_t size, alloc_flags_t flags = default_flags);
    static void  clear(void* ptr);
    /*
     * 上线内核堆（一次性初始化）。
     * 返回：
     *   0        成功
     *   -EINVAL  逻辑 CPU 数为 0
     *   -EBUSY   已上线（不可重复初始化）
     *   -ENOMEM  kemalloc 初始化/虚拟空间不足
     * 失败副作用：未上线（g_enabled 保持 false）。
     */
    static int multi_heap_enable();
    static void   kfree(void* ptr);

    kpoolmemmgr_t() = default;
    ~kpoolmemmgr_t() = default;
};

extern "C" {
    /* 中断安全包装（内部关中断）：契约同 kpoolmemmgr_t::kalloc。 */
    int   __wrapped_heap_alloc(uint64_t size, void** out,
                               alloc_flags_t flags = default_flags);
    void  __wrapped_heap_free(void* addr);
    /* 中断安全包装（内部关中断）：契约同 kpoolmemmgr_t::realloc。 */
    int   __wrapped_heap_realloc(void* addr, void** out,
                                 uint64_t size, alloc_flags_t flags);
}

// ── new/delete ──
void* operator new(size_t size);
void* operator new(size_t size, alloc_flags_t flags);
void* operator new[](size_t size);
void* operator new[](size_t size, alloc_flags_t flags);
void  operator delete(void* ptr) noexcept;
void  operator delete(void* ptr, size_t) noexcept;
void  operator delete[](void* ptr) noexcept;
void  operator delete[](void* ptr, size_t) noexcept;
void* operator new(size_t, void* ptr) noexcept;
void* operator new[](size_t, void* ptr) noexcept;
