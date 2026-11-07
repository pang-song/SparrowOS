/**
 * rfs_blkdev_kblk.cpp — `blk::device`（init 方言）到 `kblk::block_device`
 * （kernel 方言）的单窗口适配器。实现见头文件的设计说明。
 *
 * 状态映射以 Docs/ravenfs/kshell_rfs_trimmed_commands_draft.md §3 P-C 为准：
 *   ok→ok / out_of_range→out_of_range / not_ready→not_ready /
 *   io_error→io_error / rejected→unsupported / no_resource→no_resource /
 *   bad_param→bad_param / unsupported→unsupported / 其余→internal。
 * 设备原生 detail 只有块层把 bio 分片成多片时才通过 pieces() 暴露；单片内联
 * 时没有公开读出路径，按 0 处理（不猜）。
 */
#include "rfs_blkdev_kblk.h"

namespace rfs_kshell {

namespace {

blk::status map_status(kblk::status s)
{
    switch (s) {
    case kblk::status::ok:           return blk::status::ok;
    case kblk::status::bad_param:    return blk::status::bad_param;
    case kblk::status::out_of_range: return blk::status::out_of_range;
    case kblk::status::unsupported:  return blk::status::unsupported;
    case kblk::status::no_resource:  return blk::status::no_resource;
    case kblk::status::io_error:     return blk::status::io_error;
    case kblk::status::not_ready:    return blk::status::not_ready;
    case kblk::status::rejected:     return blk::status::unsupported;
    }
    return blk::status::internal;
}

blk::result make_result(kblk::status st, uint16_t detail)
{
    return blk::result(map_status(st), detail);
}

uint16_t bio_detail(const kblk::bio& b)
{
    const uint32_t n = b.piece_count();
    const kblk::piece* p = b.pieces();
    if (p == nullptr) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (p[i].st != kblk::status::ok) return p[i].detail;
    }
    return 0;
}

} // namespace

kfs_blkdev::kfs_blkdev(const kblk::block_device& win)
    : win_(win)
{
}

const char* kfs_blkdev::name() const
{
    return win_.name();
}

blk::device_kind kfs_blkdev::kind() const
{
    // 整盘窗口 start=0；GPT 分区窗口 start>0。没有 RTTI，按几何判定即可。
    return (win_.start_lba() == 0) ? blk::device_kind::whole
                                   : blk::device_kind::partition;
}

uint32_t kfs_blkdev::logical_block_size() const
{
    return win_.disk() ? win_.disk()->get_limits().logical_block_size : 0;
}

uint64_t kfs_blkdev::block_count() const
{
    return win_.nr_lbas();
}

uint32_t kfs_blkdev::dma_alignment() const
{
    return win_.disk() ? win_.disk()->get_limits().dma_alignment : 0;
}

uint64_t kfs_blkdev::max_transfer_bytes() const
{
    return win_.disk() ? win_.disk()->get_limits().max_hw_bytes : 0;
}

bool kfs_blkdev::flush_supported() const
{
    return win_.disk() && win_.disk()->get_limits().flush_supported;
}

bool kfs_blkdev::discard_supported() const
{
    return win_.disk() && win_.disk()->get_limits().discard_supported;
}

blk::result kfs_blkdev::run_data(kblk::op o, uint64_t lba, uint64_t count,
                                 uint64_t pa)
{
    const uint32_t lbs = logical_block_size();
    if (lbs == 0) return blk::result(blk::status::not_ready);
    if (count == 0) return blk::result(blk::status::ok);   // 合法空操作
    if (pa == 0) return blk::result(blk::status::bad_param);
    if (count > (~(uint64_t)0) / (uint64_t)lbs) {
        return blk::result(blk::status::bad_param);
    }

    const uint64_t bytes = count * (uint64_t)lbs;
    kblk::bio b(win_, o, lba, count, kblk::pbuf_t{pa, bytes});
    const kblk::status st = b.wait();
    return make_result(st, bio_detail(b));
}

blk::result kfs_blkdev::run_nodata(kblk::op o, uint64_t lba, uint64_t count)
{
    kblk::bio b(win_, o, lba, count);
    const kblk::status st = b.wait();
    return make_result(st, bio_detail(b));
}

blk::result kfs_blkdev::read(uint64_t lba, uint64_t count, uint64_t pa)
{
    return run_data(kblk::op::read, lba, count, pa);
}

blk::result kfs_blkdev::write(uint64_t lba, uint64_t count, uint64_t pa)
{
    return run_data(kblk::op::write, lba, count, pa);
}

blk::result kfs_blkdev::flush()
{
    if (!flush_supported()) return blk::result(blk::status::unsupported);
    return run_nodata(kblk::op::flush, 0, 0);
}

blk::result kfs_blkdev::discard(uint64_t lba, uint64_t count)
{
    if (!discard_supported()) return blk::result(blk::status::unsupported);
    return run_nodata(kblk::op::discard, lba, count);
}

blk::result kfs_blkdev::write_zeroes(uint64_t lba, uint64_t count)
{
    if (!win_.disk() || !win_.disk()->get_limits().write_zeroes_supported) {
        return blk::result(blk::status::unsupported);
    }
    return run_nodata(kblk::op::write_zeroes, lba, count);
}

} // namespace rfs_kshell
