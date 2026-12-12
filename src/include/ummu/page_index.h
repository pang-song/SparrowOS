#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/page_index.h — content_tree 的页索引适配层
 *
 * 目的：把「页索引」的形状藏在接口后面，host / kswapd / teardown 只依赖
 * find / insert / erase / for_each，不直接摸 XArray 的节点。
 *
 * H1.5-c1：节点里存的是 **chunk***（不是 chunk 值）。chunk 记录由调用方
 *          独立 new 出来，page_index **不拥有** entry：
 *          erase 只摘指针并把 chunk* 交回调用方，clear 只清树、不 delete。
 * H1.5-c2：摘下的 chunk 统一交给 ummu.cpp 的 retire_chunk 回收（物理页 + 记录）。
 * H1.5-d ：后端 = Ktemplats::XArray<chunk, chunk_key>（存 chunk*，所有权
 *          语义不变）；树节点本身由 XArray::retire_node 统一回收（本层仍
 *          不拥有 entry）。
 *
 * 锁：本层不自带锁；调用方必须持 content_host_t::lock。
 * 遍历：回调参数是 chunk&；返回 bool，false = 提前停止。
 *       遍历期间不得 insert/erase。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include "lib/xarray.h"
#include "ummu/chunk.h"

/* XArray 的 KeyOf：key = chunk 在窗口内的 4K 偏移。 */
struct chunk_key {
    static uint64_t key(const chunk& c) noexcept { return c.in_window_off; }
};

struct page_index_t {
    /* 返回覆盖 off 的 chunk；没有返回 nullptr。 */
    chunk* find(uint64_t off) { return impl_.find(off); }

    const chunk* find(uint64_t off) const { return impl_.find(off); }

    /* 把已独立分配的 chunk 挂进树（key = c->in_window_off，order 对齐）。
     * 本层**不拥有** entry：只存指针；重复/重叠键或 c==nullptr 返回 false。
     * 多 order 由调用方保证 c->in_window_off 已按 c->order 对齐；
     * 当前 chunk 仍为 order=0。 */
    bool insert(chunk* c)
    {
        if (c == nullptr) return false;
        return impl_.insert(c, c->order);
    }

    /* 摘掉覆盖 off 的整块，**返回被摘下的 chunk***（调用方负责回收）。
     * 没有匹配返回 nullptr。 */
    chunk* erase(uint64_t off) { return impl_.erase(off); }

    /* 只清树、不 delete chunk：entry 生命周期归调用方。 */
    void clear() { impl_.clear(); }

    uint64_t nr_entries() const { return impl_.nr_entries(); }

    /* 按 in_window_off 升序；回调参数是 chunk&，返回 false 提前停止。 */
    template <typename Fn>
    void for_each(Fn fn)
    {
        impl_.for_each(fn);
    }

    /* 访问与 [start, start+len) 相交的 entry；回调返回 false 提前停止。 */
    template <typename Fn>
    void for_each_range(uint64_t start, uint64_t len, Fn fn)
    {
        impl_.for_each_range(start, len, fn);
    }

private:
    /* H1.5-d：后端存 chunk*，entry 独立分配，本层不拥有。 */
    Ktemplats::XArray<chunk, chunk_key> impl_;
};
