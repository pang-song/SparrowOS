#pragma once
/**
 * nvme_prp.h — PRP（Physical Region Page）构建器
 *
 * 只服务“单命令在飞、缓冲区物理连续、单条命令 ≤ PRP 容量”的场景：
 *   · 不实现 PRP List 的 daisy-chain —— 一个 MPS 页可容纳
 *     (MPS/8 - 1) 个数据页，加上 PRP1/PRP2 共 2 + (MPS/8 - 1) 页；
 *     4 KiB MPS 时为 513 页 ≈ 2 MiB。
 *     单条命令的实际上限由 controller 在 Identify 后按
 *     min(MDTS 折算值, 本构建器的 capacity_bytes()) 现场计算。
 *   · PRP List 最后一个 entry 按规范保留给链指针，本实现不使用它，
 *     但容量计算仍然扣掉，保证与规范一致。
 *   · 构建器不分配内存：List 页由 controller 在 init 时一次性 dma_alloc。
 *
 * 调用约定：
 *   · data_pa 是**物理地址**，必须按 MPS 对齐；
 *   · data_pages 必须等于 ceil(bytes / MPS)，且整段物理连续；
 *   · 上层必须保证 bytes 是 MPS 的整数倍（init/panic 只跑 4K 粒度
 *     文件系统 I/O；512B 扇区的设备也由 RavenFS 层按 4K 提交）；
 *   · 本构建器只服务**一条**命令的数据段。上层请求不限长度，
 *     由 namespace_device 按 controller::max_io_bytes() 切片后逐片调用；
 *     每片都满足上面的 MPS 对齐/整倍数条件。
 */
#include <stdint.h>
#include "init/core_hardwares/block_device.h"
#include "init/core_hardwares/nvme/nvme_hw_contract.h"
#include "init/core_hardwares/nvme/nvme_platform.h"

namespace nvme {

class prp_builder {
public:
    /**
     * 绑定一块 DMA List 页。
     *
     * @param list_page 必须恰好是一个 MPS 页（bytes == 1 << mps_shift），
     *                  物理连续、全零、按 MPS 对齐。
     * @param mps_shift 设备页框大小指数（CC.MPS 固化后取值，通常 12）。
     *
     * 条件不满足时 configured() 为 false，后续 build() 返回 no_resource。
     */
    void configure(dma_buffer list_page, uint32_t mps_shift)
    {
        list_ = list_page;
        mps_shift_ = mps_shift;
        capacity_pages_ = 0;

        const uint64_t mps = 1ull << mps_shift;
        if (!list_.valid() || list_.bytes != mps || (list_.pa & (mps - 1)) != 0) {
            return;
        }
        if (mps < 16) {   // 至多需要 1 个数据项 + 1 个链指针
            return;
        }
        // PRP1 覆盖第 1 页；List 页 entries 0..(N-2) 覆盖第 2..N 页，
        // 末项（entry N-1）按规范保留给链指针。故单条命令最多 N 页（4K MPS → 512）。
        const uint32_t entries_per_page = (uint32_t)(mps / sizeof(uint64_t));
        capacity_pages_ = entries_per_page;
    }

    bool configured() const { return list_.valid() && capacity_pages_ != 0; }

    uint32_t mps_shift() const { return mps_shift_; }

    /// 单条命令可覆盖的最大数据页数（含 PRP1/PRP2）。
    uint32_t capacity_pages() const { return capacity_pages_; }

    /// 单条命令可覆盖的最大字节数。
    uint64_t capacity_bytes() const
    {
        return (uint64_t)capacity_pages_ << mps_shift_;
    }

    /**
     * 为一笔物理连续传输填 PRP1 / PRP2。
     *
     * @param data_pa    数据缓冲区物理基址（必须 MPS 对齐）
     * @param data_pages 数据页数（1 页 → 仅 PRP1；2 页 → PRP1+PRP2；
     *                   ≥3 页 → PRP2 = List 页）
     * @param prp1_out   输出 PRP1
     * @param prp2_out   输出 PRP2（1 页时为 0）
     */
    blk::result build(uint64_t data_pa, uint32_t data_pages,
                      uint64_t& prp1_out, uint64_t& prp2_out) const;

private:
    dma_buffer list_{};
    uint32_t   mps_shift_ = 12;
    uint32_t   capacity_pages_ = 0;
};

} // namespace nvme
