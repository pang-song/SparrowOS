#pragma once
/**
 * rfs_blkdev_kblk.h — 把「一个 kblk::block_device 窗口」包成 init 方言的
 * `blk::device`（RavenFS 核心只认后者）。
 *
 * 一个 kfs_blkdev = 一个窗口（整盘或 GPT 分区），值拷贝窗口 {disk,start,nr,name}。
 * 不注册进块层、不改块层：只转调窗口的 read/write/flush/discard 语法糖。
 *
 * LBA 单位 = 窗口的 logical_block_size；窗口内 LBA 由块层自己加 start_lba，
 * 所以本适配器不做坐标平移。
 *
 * 生命周期：由 rfs_trimmed 的卷槽持有（placement new 到静态存储），umount 时
 * 显式析构；dev 指针借入，适配器不拥有窗口底层 gendisk。
 */
#include <stdint.h>

#include "block_device.hpp"                        // kblk
#include "init/core_hardwares/block_device.h"      // blk::device / status / result

namespace rfs_kshell {

class kfs_blkdev final : public blk::device {
public:
    explicit kfs_blkdev(const kblk::block_device& win);

    const char* name() const override;
    blk::device_kind kind() const override;

    uint32_t logical_block_size() const override;
    uint64_t block_count() const override;
    uint32_t dma_alignment() const override;
    uint64_t max_transfer_bytes() const override;
    bool flush_supported() const override;
    bool discard_supported() const override;

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override;
    blk::result write(uint64_t lba, uint64_t count, uint64_t pa) override;
    blk::result flush() override;
    blk::result discard(uint64_t lba, uint64_t count) override;
    blk::result write_zeroes(uint64_t lba, uint64_t count) override;

private:
    /// 数据类 IO（read/write）：lba 相对窗口，pa 是物理连续 DMA 缓冲。
    blk::result run_data(kblk::op o, uint64_t lba, uint64_t count, uint64_t pa);
    /// 无数据命令（flush/discard/write_zeroes）。
    blk::result run_nodata(kblk::op o, uint64_t lba, uint64_t count);

    kblk::block_device win_;
};

} // namespace rfs_kshell
