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
 * H1.5-d ：后端 = Ktemplats::XArray<chunk>（显式键 API；存 chunk*，所有权
 *          语义不变）；树节点本身由 XArray::retire_node 统一回收（本层仍
 *          不拥有 entry）。
 * H1.5-e ：**键单位 = 4 KiB 页号**（字节偏移 >> 12），`chunk.order()`
 *          = 伙伴 order = 覆盖 2^order 个页。对外接口仍收字节偏移，单位
 *          换算只在本层做。为什么必须改成页号：XArray 的多 index entry
 *          覆盖 `[key, key + 2^order)` 个**索引**，若键是字节偏移，
 *          order=3 只覆盖 8 字节而不是 8 页（H1.5-e 之前的隐性单位错误）。
 *
 * 去自描述化：chunk 不再携带窗口偏移，键是唯一偏移真值；遍历回调把
 * entry 起始页号换算为字节偏移 (key << 12) 一并交出。
 *
 * 锁：本层不自带锁；调用方必须持 content_host_t::lock。
 * 遍历：回调参数 (uint64_t off, chunk&)；返回 bool，false = 提前停止。
 *       遍历期间不得 insert/erase。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include "lib/xarray.h"
#include "ummu/chunk.h"

struct page_index_t {
    /* 返回覆盖 off（4K 对齐字节偏移）的 chunk；没有返回 nullptr。 */
    chunk* find(uint64_t off) { return find_with_key(off, nullptr); }
    const chunk* find(uint64_t off) const { return find_with_key(off, nullptr); }

    /* 返回覆盖 off 的 chunk，并把该 entry 的实际起始字节偏移写入 *out_off。
     * off 参数与 out_off 均为字节偏移；out_off 指向 chunk 基址（4K 对齐）。 */
    chunk* find_with_key(uint64_t off, uint64_t* out_off)
    {
        uint64_t key = 0;
        chunk* c = impl_.find_with_key(off >> 12, &key);
        if (c != nullptr && out_off != nullptr) *out_off = key << 12;
        return c;
    }
    const chunk* find_with_key(uint64_t off, uint64_t* out_off) const
    {
        uint64_t key = 0;
        const chunk* c = impl_.find_with_key(off >> 12, &key);
        if (c != nullptr && out_off != nullptr) *out_off = key << 12;
        return c;
    }

    /* 插入：off 必须是 4K 对齐的 chunk 基址；c->order() 参与多 index 覆盖。
     * 本层**不拥有** entry：只存指针；失败（键冲突/分配失败/非法对齐）
     * 返回 false，树不变。多 order 由调用方保证 off 按 2^order 页对齐。 */
    bool insert(uint64_t off, chunk* c)
    {
        if (c == nullptr || (off & 0xFFFull) != 0) return false;
        return impl_.insert(c, off >> 12, c->order());
    }

    /* [off, off + 2^order 页) 内是否已有 entry（含邻块相交）。
     * 供按需分配选 order 用：调用方在分配物理页前先探路。 */
    bool has_conflict(uint64_t off, unsigned order) const
    {
        return impl_.find_conflict(off >> 12, order);
    }

    /* 摘掉覆盖 off 的整块，**返回被摘下的 chunk***（调用方负责回收）。
     * 没有匹配返回 nullptr。 */
    chunk* erase(uint64_t off) { return impl_.erase(off >> 12); }

    /* 只清树、不 delete chunk：entry 生命周期归调用方。 */
    void clear() { impl_.clear(); }

    uint64_t nr_entries() const { return impl_.nr_entries(); }

    /* 按 entry 起始偏移升序；回调参数 (uint64_t off, chunk&)，
     * 返回 false 提前停止。off 为 chunk 起始字节偏移（key << 12）。 */
    template <typename Fn>
    void for_each(Fn fn)
    {
        impl_.for_each([&](uint64_t key, chunk& c) {
            return fn(key << 12, c);
        });
    }

    /* 访问与 [start, start+len) 相交的 entry；回调返回 false 提前停止。 */
    template <typename Fn>
    void for_each_range(uint64_t start, uint64_t len, Fn fn)
    {
        if (len == 0) return;
        const uint64_t first = start >> 12;
        const uint64_t pages = ((len + 0xFFFull) >> 12);
        impl_.for_each_range(first, pages, [&](uint64_t key, chunk& c) {
            return fn(key << 12, c);
        });
    }

private:
    /* H1.5-d：后端存 chunk*，entry 独立分配，本层不拥有。 */
    Ktemplats::XArray<chunk> impl_;
};
