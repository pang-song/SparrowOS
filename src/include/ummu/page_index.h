#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/page_index.h — content_tree 的页索引适配层
 *
 * 目的：把「页索引」的形状藏在接口后面，host / kswapd / teardown 只依赖
 * find / insert / erase / for_each，不直接摸 RBTree 或 XArray 的节点。
 *
 * H1.5-b：后端 = RBTree<chunk>（行为与 H1 完全一致）
 * H1.5-d：后端 = Ktemplats::XArray<chunk>（指针化留到 c1）
 *
 * 锁：本层不自带锁；调用方必须持 content_host_t::lock。
 * 遍历：回调返回 bool；false = 提前停止。遍历期间不得 insert/erase。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <lib/Ktemplats.h>
#include "ummu/chunk.h"

struct page_index_t {
    /* 返回覆盖 off 的 chunk；没有返回 nullptr。 */
    chunk* find(uint64_t off)
    {
        chunk probe{};
        probe.in_window_off = off;
        return impl_.find(probe);
    }

    const chunk* find(uint64_t off) const
    {
        chunk probe{};
        probe.in_window_off = off;
        return impl_.find(probe);
    }

    /* 插入 chunk（值拷贝；key = in_window_off）。重复键返回 false。 */
    bool insert(const chunk& c)
    {
        if (!impl_.insert(c)) return false;
        ++count_;
        return true;
    }

    /* 删除键 off 对应的 chunk。 */
    bool erase(uint64_t off)
    {
        chunk probe{};
        probe.in_window_off = off;
        if (!impl_.erase(probe)) return false;
        if (count_ > 0) --count_;
        return true;
    }

    void clear()
    {
        impl_.clear();
        count_ = 0;
    }

    uint64_t nr_entries() const { return count_; }

    /* 按 in_window_off 升序；回调返回 false 提前停止。 */
    template <typename Fn>
    void for_each(Fn fn)
    {
        for (auto it = impl_.begin(); it != impl_.end(); ++it) {
            if (!fn(*it)) break;
        }
    }

    /* RB 后端只能按 chunk 起始键过滤；H1.5-b 的 chunk 仍为 order=0。 */
    template <typename Fn>
    void for_each_range(uint64_t start, uint64_t len, Fn fn)
    {
        if (len == 0) return;
        const uint64_t end = (len - 1 > UINT64_MAX - start)
                               ? UINT64_MAX : start + len - 1;
        for (auto it = impl_.begin(); it != impl_.end(); ++it) {
            const chunk& c = *it;
            if (c.in_window_off < start) continue;
            if (c.in_window_off > end) break;
            if (!fn(c)) break;
        }
    }

private:
    Ktemplats::RBTree<chunk, chunk_cmp> impl_;
    uint64_t count_ = 0;
};
