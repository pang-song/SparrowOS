/*
 * swap_fragmented_fixture.h — 0.2.3 阶段3/5 碎片化多 interval swap 夹具
 *
 * 2026-12-22 设计方细化要求：把一大块 bdev 区域故意切成大小不一、顺序打乱
 * 的多个区间，模拟文件型碎片化 swap 布局；覆盖多 interval 自动拆 bio、逻辑
 * 槽映射、区间重叠/不合并、跨 interval 的 order>0 chunk 换出/换入与槽归还。
 *
 * 坐标系：模型页 = 4096B；lba 单位 = device limit logical_block_size。
 * 夹具输入按乱序 push 进 list_doubly；引擎必须自行按 in_blk_base_lba 排序并
 * 拼连续逻辑槽域（第一个排序区间起始 slot 0 保留头槽）。
 */
#pragma once

#include "ummu/swap.hpp"
#include "block_device.hpp"

namespace swap_frag_fixture {

struct frag_spec {
    uint64_t base_page; /* gendisk 页坐标（4K） */
    uint64_t pages;     /* 该区间 4K 页数 */
};

/* 故意乱序、大小不一、带空洞的非重叠区间（总 50 个 4K 页）。
 * 按 base_page 排序后第一项为 [0,1)（含槽 0 保留头）。 */
inline constexpr frag_spec kSpecs[] = {
    {52, 5}, {0, 1},  {80, 4},  {20, 7}, {4, 3},  {68, 8},
    {30, 4}, {9, 5},  {61, 3},  {16, 2}, {48, 2}, {37, 6},
};
inline constexpr uint32_t kSpecCount =
    static_cast<uint32_t>(sizeof(kSpecs) / sizeof(kSpecs[0]));
inline constexpr uint64_t kTotalPages = 50;
inline constexpr uint64_t kMaxDiskPage = 84; /* 80+4 */

inline uint64_t lbs_for(const kblk::block_device& dev)
{
    return dev.disk()->get_limits().logical_block_size;
}

inline uint64_t blocks_per_page(const kblk::block_device& dev)
{
    return 4096ull / lbs_for(dev);
}

/* 把乱序碎片区间投入 list_doubly（调用方负责生命周期；所有区间同一 dev）。 */
inline bool build_intervals(kblk::block_device& dev,
                            Ktemplats::list_doubly<swap_interval_t>& out)
{
    const uint64_t bpp = blocks_per_page(dev);
    for (uint32_t i = 0; i < kSpecCount; ++i) {
        const frag_spec& s = kSpecs[i];
        swap_interval_t iv{};
        iv.blk = &dev;
        iv.pages_count = s.pages;
        iv.in_blk_base_lba = s.base_page * bpp;
        if (!out.push_back(iv)) return false;
    }
    return true;
}

inline uint64_t total_pages()
{
    return kTotalPages;
}

/* 逻辑槽号（4K）→ gendisk 页坐标（4K）。排序按 base_page 升序后累加。 */
inline bool slot_to_disk_page(uint64_t slot, uint64_t* out_page)
{
    if (out_page == nullptr) return false;
    for (int pass = 0; pass < static_cast<int>(kSpecCount); ++pass) {
        /* 选择最小 base_page（简单选择排序索引），无需动态内存。 */
        uint64_t best_page = UINT64_MAX;
        uint64_t prefix = 0;
        for (uint32_t i = 0; i < kSpecCount; ++i) {
            /* 计算该 spec 在排序后的 base 与逻辑基址：直接按静态重算。 */
            const uint64_t b = kSpecs[i].base_page;
            uint64_t lbase = 0;
            for (uint32_t j = 0; j < kSpecCount; ++j) {
                if (kSpecs[j].base_page < b ||
                    (kSpecs[j].base_page == b && j < i)) {
                    lbase += kSpecs[j].pages;
                }
            }
            if (lbase <= slot && slot < lbase + kSpecs[i].pages) {
                *out_page = b + (slot - lbase);
                return true;
            }
            (void)best_page;
            (void)prefix;
        }
    }
    return false;
}

} // namespace swap_frag_fixture
