/**
 * nvme_prp.cpp — PRP1/PRP2 构建（单命令、物理连续、无 daisy-chain）
 *
 * 契约见 init/core_hardwares/nvme/nvme_prp.h：
 *   · 数据区物理连续、起点按 MPS 对齐；
 *   · 1 页 → 只填 PRP1；2 页 → PRP1 + PRP2；
 *   · ≥3 页 → PRP1 指向数据首地址，PRP2 指向 controller 在 init 时
 *     一次性 dma_alloc 的 List 页（正好一个 MPS 页）；
 *   · List 页最后一个 entry 按规范保留给链指针，本实现不组链，写 0。
 *
 * 这里不分配、不清零、不翻译地址：内存生命周期全部归 controller。
 */
#include "init/core_hardwares/nvme/nvme_prp.h"

namespace nvme {

blk::result prp_builder::build(uint64_t data_pa, uint32_t data_pages,
                               uint64_t& prp1_out, uint64_t& prp2_out) const
{
    prp1_out = 0;
    prp2_out = 0;

    if (!configured()) {
        return blk::result(blk::status::no_resource);
    }
    if (data_pages == 0) {
        return blk::result();          // 无数据命令（Flush / Write Zeroes）合法
    }
    if (data_pages > capacity_pages_) {
        return blk::result(blk::status::no_resource);
    }

    const uint64_t mps = 1ull << mps_shift_;
    if ((data_pa & (mps - 1ull)) != 0) {
        return blk::result(blk::status::bad_param);
    }

    if (data_pages == 1) {
        prp1_out = data_pa;
        return blk::result();
    }
    if (data_pages == 2) {
        prp1_out = data_pa;
        prp2_out = data_pa + mps;
        return blk::result();
    }

    // ≥3 页：PRP2 指向 List 页；PRP1 覆盖第 1 页，List[0] 对应第 2 页。
    auto* list = static_cast<uint64_t*>(list_.va);
    const uint32_t list_entries = data_pages - 1u;
    for (uint32_t i = 0; i < list_entries; ++i) {
        list[i] = data_pa + (uint64_t)(i + 1u) * mps;
    }
    // 末项保留给链指针（本实现不组链），显式写 0。
    // data_pages <= capacity_pages_ = N，故 list_entries <= N-1，list[list_entries] 不越界。
    list[list_entries] = 0;

    prp1_out = data_pa;
    prp2_out = list_.pa;
    return blk::result();
}

} // namespace nvme
