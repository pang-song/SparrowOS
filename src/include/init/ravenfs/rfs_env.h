#pragma once
#include "abi/base_types.h"
/**
 * rfs_env.h — 裁剪版 RavenFS 的环境装配体（构造期一次传入）
 *
 * ══════════════════════════════════════════════════════════════
 * 这个头是什么
 * ══════════════════════════════════════════════════════════════
 *   ravenfs_entity_t 构造函数要装的那一包能力，就是本文件的 `rfs_env_t`。
 *   子表本身各自独立、各自带 ctx（一模块一 ctx），定义在 abi/env_properties.h；
 *   聚合只发生在"某个消费者一次要装齐一包"的边界上——即本文件。
 *
 *   为什么要聚合成一个大结构体而不是散参：构造签名不随能力增减而变，
 *   加能力 = 尾部加字段，调用方按名初始化，不必回头改所有调用点。
 *
 * ══════════════════════════════════════════════════════════════
 * 与 rfs_platform.h 的关系
 * ══════════════════════════════════════════════════════════════
 *   platform_* 四个自由函数（dma_alloc / dma_free / log / time_now）是
 *   **注入之前**的形态：init / panic / kernel / 宿主各链接一份实现。
 *   本结构体是**注入之后**的形态：世界把自己的表填进来，rfs 核心不再链接
 *   任何世界 TU。
 *
 *   四个自由函数与本结构体字段的对应：
 *     platform_log        → log
 *     platform_time_now   → clock
 *     platform_dma_alloc  → page + window（一张表给不了 dma_mem）
 *     platform_dma_free   → page
 *
 * ══════════════════════════════════════════════════════════════
 * 本结构体**不**含的子表
 * ══════════════════════════════════════════════════════════════
 *   monotonic_env_t — rfs 核心全链路没有超时判定与忙等（无 now_us / delay_us
 *                     调用点）；超时是 blk::device 内部的事，已随设备注入。
 *   mmio_env_t      — rfs 不碰任何设备寄存器；它只跟一个已经探好的
 *                     blk::device* 打交道，映射工作在驱动里完成了。
 *   pci_scan / asset / lock / irq — 同理，rfs 核心没有对应调用点。
 *
 * 字段一律可空指针；每个字段"缺了会怎样"写在字段注释里。
 *
 * ══════════════════════════════════════════════════════════════
 * 接线条款
 * ══════════════════════════════════════════════════════════════
 *   · 入口：ravenfs_entity_t(blk::device* dev, int* res, const rfs_env_t* env)。
 *   · env 是**借入**：生命周期必须覆盖 entity 的整个生命周期。惯用法是调用方
 *     在栈上填一份、多个 entity 共享，entity 析构不会释放它。
 *   · env 传了就必须**整套**：构造函数用 rfs_env_complete() 校验，五张表
 *     任一缺失或任一回调为空 → 直接 RC_ERR_STATE，不进入挂载。
 *   · env == nullptr 是迁移期旧路径：核心退回 rfs_platform.h 的自由函数与
 *     链接期 operator new/delete，只为让尚未接线的世界继续可编译可运行。
 *   · 当前状态：**heap 已顶替核心的 new/delete**（mount / 分配器 / 节点缓冲
 *     / 待释放账本全部走 rfs_heap_alloc / rfs_heap_free）；log / clock /
 *     page / window 四张表已消费，核心不再直接调用平台自由函数（
 *     rfs_volume.cpp 的挂载前认卷阶段除外）。
 *   · heap 的 alloc 与 free 必须成对走同一张表：实现可以在返回指针前留私有
 *     头部（panic / kernel 世界就用前 8B 存 ::operator new 的 raw 指针），
 *     所以 `env->heap->alloc` 的结果**不能**交给 `::operator delete` 释放。
 */
#include <stddef.h>
#include "abi/env_properties.h"

struct rfs_env_t {
    /** 世界日志出口（替代 platform_log）。rfs 核心里 46 处调用点。 */
    const log_env_t* log = nullptr;

    /** 墙钟（替代 platform_time_now）。inode 的 mtime/ctime/atime 与挂载收据
     *  用它；*posix_s == 0 表示本世界没有墙钟，按"时间未知"写盘。 */
    const wall_clock_env_t* clock = nullptr;

    /** 物理连续页框，PA 源（替代 platform_dma_alloc 的 pa 半边）。
     *  返回 ppn，pa = ppn << pg_size_log2；全 1 = 失败。 */
    const page_alloc_env_t* page = nullptr;

    /** 物理访问窗，PA→VA 翻译（替代 platform_dma_alloc 的 va 半边）。
     *  这就是"device 只认 pa、驱动读写认 va"之间缺的那把翻译工具：
     *  设备 DMA 打到 scratch 的 PA，CPU 要从 scratch 的 VA 取数。
     *
     *  page 与 window 必须来自同一个世界、覆盖同一批页框——少了任何一个，
     *  dma_mem 都拼不出来：只有 page 拿得到 ppn 却解引用不了；只有 window
     *  没有页可翻。 */
    const phys_window_env_t* window = nullptr;

    /** 堆（替代 rfs 核心里的 new/delete）。
     *  核心只做「按字节要一块 / 还一块」，见 rfs_heap_alloc / rfs_heap_free。
     *  注入后 OOM 是可回滚的 NULL，不再是 init 世界那个 operator new panic。 */
    const heap_env_t* heap = nullptr;
};

/**
 * 完整性判定：五张表都在，且每张表里的回调指针全部非空 → true。
 *
 * 为什么不只看表指针：一张半空的表比没有表更危险——调用方会在某个分支上
 * 撞到 null 函数指针。所以「给了 env」就要求是整套。
 */
inline bool rfs_env_complete(const rfs_env_t* e)
{
    if (e == nullptr) return false;

    if (e->log == nullptr || e->log->log == nullptr) return false;

    if (e->clock == nullptr || e->clock->now == nullptr) return false;

    if (e->page == nullptr || e->page->alloc == nullptr ||
        e->page->calloc == nullptr || e->page->alloc_alignlog2 == nullptr ||
        e->page->calloc_alignlog2 == nullptr || e->page->free == nullptr)
        return false;

    if (e->window == nullptr || e->window->ram_va == nullptr) return false;

    if (e->heap == nullptr || e->heap->alloc == nullptr ||
        e->heap->calloc == nullptr || e->heap->alloc_alignlog2 == nullptr ||
        e->heap->calloc_alignlog2 == nullptr || e->heap->free == nullptr)
        return false;

    return true;
}

/**
 * 堆能力适配：rfs 核心只做「按字节要一块 / 还一块」两种动作。
 * 所有分配点的元素类型都是平凡可析构的 POD（u8 / extent_t / 指针数组），
 * 因此不需要类型感知的 operator new，直接走字节接口即可。
 *
 * h == nullptr 时退回链接期 operator new/delete —— 这是「env 未注入」的迁移期
 * 路径，见文末「接线条款」。一旦各世界都填了表，这条分支就该删掉。
 */
inline void* rfs_heap_alloc(const heap_env_t* h, u64 bytes)
{
    return (h != nullptr) ? h->alloc(h->ctx, bytes)
                          : ::operator new(static_cast<size_t>(bytes));
}

inline void rfs_heap_free(const heap_env_t* h, void* p)
{
    if (p == nullptr) return;
    if (h != nullptr) h->free(h->ctx, p);
    else ::operator delete(p);
}

