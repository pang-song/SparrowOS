/**
 * nvme_io.cpp — namespace_device 的块设备语义（分片 / 边界 / 可选命令）
 *
 * 本文件只做“上层请求 → 单条 NVMe 命令”的翻译：
 *   · 上层 read/write 无长度上限，这里按 min(max_io_bytes, 65536 块) 切片；
 *   · 每片都必须满足 dma_alignment 的起点对齐与长度整倍数（block_device.h 契约）；
 *   · count == 0 是合法空操作；
 *   · 越界在读第一块之前就返回 out_of_range，绝不发半条越界命令；
 *   · 设备层面的错误原样保留 detail（15-bit 完成状态字段），只有
 *     LBA_OUT_OF_RANGE 映射成通用 out_of_range，方便上层分类。
 *
 * 真正的命令构造、PRP、门铃、轮询在 nvme_controller.cpp；这里不碰寄存器。
 */
#include "init/core_hardwares/nvme/nvme_controller.h"
#include "init/core_hardwares/nvme/nvme_hw_contract.h"

namespace nvme {

namespace {

constexpr uint32_t NLB_MAX_BLOCKS = 65536u;          // READ/WRITE 的 16-bit NLB 上限
constexpr uint64_t DSM_MAX_BLOCKS = 0xFFFFFFFFull;   // DSM Length 是 32-bit 0's based

} // namespace

/// 把不限长度的请求切成单命令能装下的片，逐片调用 controller 的单命令出口。
static blk::result slice_io(controller* owner, uint32_t nsid,
                            uint32_t block_bytes, uint64_t block_count,
                            uint32_t align, uint64_t max_bytes, bool is_write,
                            uint64_t lba, uint64_t count, uint64_t pa)
{
    if (count == 0) {
        return blk::result();
    }
    if (owner == nullptr || block_bytes == 0 || align == 0) {
        return blk::result(blk::status::bad_param);
    }
    if (lba >= block_count || count > block_count - lba) {
        return blk::result(blk::status::out_of_range);
    }
    if ((pa & (static_cast<uint64_t>(align) - 1ull)) != 0) {
        return blk::result(blk::status::bad_param);
    }
    if (count > (~0ull) / block_bytes) {
        return blk::result(blk::status::out_of_range);
    }

    const uint64_t bytes = count * block_bytes;
    if ((bytes & (static_cast<uint64_t>(align) - 1ull)) != 0) {
        return blk::result(blk::status::bad_param);
    }

    if (max_bytes == 0) {
        return blk::result(blk::status::no_resource);
    }
    uint64_t max_blocks = max_bytes / block_bytes;
    if (max_blocks > NLB_MAX_BLOCKS) {
        max_blocks = NLB_MAX_BLOCKS;
    }
    if (block_bytes < align) {
        // 让每片的字节数仍是 align 的整数倍（例如 512B 扇区 + 4K MPS）。
        const uint64_t gran = static_cast<uint64_t>(align) / block_bytes;
        max_blocks -= max_blocks % gran;
    }
    if (max_blocks == 0) {
        return blk::result(blk::status::no_resource);
    }

    uint64_t remaining = count;
    uint64_t cur_lba = lba;
    uint64_t cur_pa = pa;
    while (remaining != 0) {
        const uint32_t n = static_cast<uint32_t>(
            remaining < max_blocks ? remaining : max_blocks);
        const blk::result r = is_write
            ? owner->write(nsid, block_bytes, cur_lba, n, cur_pa)
            : owner->read(nsid, block_bytes, cur_lba, n, cur_pa);
        if (!r.ok()) {
            return r;   // 已完成片不回滚；失败片之前的数据保持设备语义
        }
        remaining -= n;
        cur_lba += n;
        cur_pa += static_cast<uint64_t>(n) * block_bytes;
    }
    return blk::result();
}

blk::result namespace_device::read(uint64_t lba, uint64_t count, uint64_t pa)
{
    if (count == 0) {
        return blk::result();
    }
    if (owner_ == nullptr || owner_->state() != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    return slice_io(owner_, nsid_, sector_size_, sector_count_,
                    dma_alignment_, max_transfer_bytes_, false, lba, count, pa);
}

blk::result namespace_device::write(uint64_t lba, uint64_t count, uint64_t pa)
{
    if (count == 0) {
        return blk::result();
    }
    if (owner_ == nullptr || owner_->state() != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    return slice_io(owner_, nsid_, sector_size_, sector_count_,
                    dma_alignment_, max_transfer_bytes_, true, lba, count, pa);
}

blk::result namespace_device::flush()
{
    if (owner_ == nullptr || owner_->state() != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    return owner_->flush(nsid_);
}

blk::result namespace_device::discard(uint64_t lba, uint64_t count)
{
    if (count == 0) {
        return blk::result();
    }
    if (owner_ == nullptr || owner_->state() != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (!discard_supported_) {
        return blk::result(blk::status::unsupported);
    }
    if (lba >= sector_count_ || count > sector_count_ - lba) {
        return blk::result(blk::status::out_of_range);
    }

    uint64_t remaining = count;
    uint64_t cur_lba = lba;
    while (remaining != 0) {
        const uint32_t n = static_cast<uint32_t>(
            remaining < DSM_MAX_BLOCKS ? remaining : DSM_MAX_BLOCKS);
        const blk::result r = owner_->discard(nsid_, cur_lba, n);
        if (!r.ok()) {
            return r;
        }
        remaining -= n;
        cur_lba += n;
    }
    return blk::result();
}

blk::result namespace_device::write_zeroes(uint64_t lba, uint64_t count)
{
    if (count == 0) {
        return blk::result();
    }
    if (owner_ == nullptr || owner_->state() != NVMe::CTRL_READY) {
        return blk::result(blk::status::not_ready);
    }
    if (!write_zeroes_supported_) {
        return blk::result(blk::status::unsupported);
    }
    if (lba >= sector_count_ || count > sector_count_ - lba) {
        return blk::result(blk::status::out_of_range);
    }

    uint64_t remaining = count;
    uint64_t cur_lba = lba;
    while (remaining != 0) {
        const uint32_t n = static_cast<uint32_t>(
            remaining < NLB_MAX_BLOCKS ? remaining : NLB_MAX_BLOCKS);
        const blk::result r = owner_->write_zeroes(nsid_, cur_lba, n);
        if (!r.ok()) {
            return r;
        }
        remaining -= n;
        cur_lba += n;
    }
    return blk::result();
}

} // namespace nvme
