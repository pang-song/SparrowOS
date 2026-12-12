#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/page_index.h — content_tree 的页索引适配层
 *
 * 目的：把「页索引」的形状藏在接口后面，host / kswapd / teardown 只依赖
 * find / insert / erase / for_each，不直接摸 RBTree 或 XArray 的节点。
 *
 * H1.5-c1：后端仍是 RBTree，但节点里存的是 **chunk***（不是 chunk 值）。
 *          chunk 记录由调用方独立 new 出来，page_index **不拥有** entry：
 *          erase 只摘指针并把 chunk* 交回调用方，clear 只清树、不 delete。
 * H1.5-c2：摘下的 chunk 统一交给 ummu.cpp 的 retire_chunk 回收（物理页 + 记录）。
 * H1.5-d ：后端 = Ktemplats::XArray<chunk>（存 chunk*，所有权语义不变）；
 *          届时树节点本身改由 retire_node 回收（本层仍不拥有 entry）。
 *
 * 锁：本层不自带锁；调用方必须持 content_host_t::lock。
 * 遍历：回调参数是 chunk&；返回 bool，false = 提前停止。
 *       遍历期间不得 insert/erase（RB 节点/迭代器会失效）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <lib/Ktemplats.h>
#include "ummu/chunk.h"

/* 指针化红黑树的比较器：按 chunk 的窗口内偏移排序。
 * RBTree<chunk*> 的 T 是 chunk*，故比较器接受 chunk* const&。 */
inline int chunk_ptr_cmp(chunk* const& a, chunk* const& b)
{
    if (a->in_window_off < b->in_window_off) return -1;
    if (a->in_window_off > b->in_window_off) return 1;
    return 0;
}

struct page_index_t {
    /* 返回覆盖 off 的 chunk；没有返回 nullptr。 */
    chunk* find(uint64_t off)
    {
        chunk probe{};
        probe.in_window_off = off;
        chunk* key = &probe;
        chunk** hit = impl_.find(key);
        return hit ? *hit : nullptr;
    }

    const chunk* find(uint64_t off) const
    {
        chunk probe{};
        probe.in_window_off = off;
        chunk* key = &probe;
        chunk* const* hit = impl_.find(key);
        return hit ? *hit : nullptr;
    }

    /* 把已独立分配的 chunk 挂进树（key = c->in_window_off）。
     * 本层**不拥有** entry：只存指针；重复键或 c==nullptr 返回 false。 */
    bool insert(chunk* c)
    {
        if (c == nullptr) return false;
        if (!impl_.insert(c)) return false;
        ++count_;
        return true;
    }

    /* 摘掉覆盖 off 的 chunk，**返回被摘下的 chunk***（调用方负责 delete）。
     * 没有匹配返回 nullptr。 */
    chunk* erase(uint64_t off)
    {
        chunk* found = find(off);
        if (found == nullptr) return nullptr;
        if (!impl_.erase(found)) return nullptr;
        if (count_ > 0) --count_;
        return found;
    }

    /* 只清树、不 delete chunk：entry 生命周期归调用方。 */
    void clear()
    {
        impl_.clear();
        count_ = 0;
    }

    uint64_t nr_entries() const { return count_; }

    /* 按 in_window_off 升序；回调参数是 chunk&，返回 false 提前停止。 */
    template <typename Fn>
    void for_each(Fn fn)
    {
        for (auto it = impl_.begin(); it != impl_.end(); ++it) {
            chunk& c = **it;
            if (!fn(c)) break;
        }
    }

    /* RB 后端只能按 chunk 起始键过滤；H1.5-c1 的 chunk 仍为 order=0。 */
    template <typename Fn>
    void for_each_range(uint64_t start, uint64_t len, Fn fn)
    {
        if (len == 0) return;
        const uint64_t end = (len - 1 > UINT64_MAX - start)
                               ? UINT64_MAX : start + len - 1;
        for (auto it = impl_.begin(); it != impl_.end(); ++it) {
            const chunk& c = **it;
            if (c.in_window_off < start) continue;
            if (c.in_window_off > end) break;
            if (!fn(c)) break;
        }
    }

private:
    /* H1.5-c1：后端存 chunk*，entry 独立分配，本层不拥有。 */
    Ktemplats::RBTree<chunk*, chunk_ptr_cmp> impl_;
    uint64_t count_ = 0;
};
