/**
 * kblk_block_device.cpp — 窗口层：校验 + 坐标平移 + 同步语法糖
 *
 * block_device::submit 是 bio 的完整入口（block_device.hpp 契约）：
 *   范围校验 + 缓冲校验 + 坐标平移（lba + start_lba），再交给 gendisk。
 *   这里不投递、不加锁。
 * 校验顺序有意把 not_ready（limits 未填）放在 range/buffer 之前：
 *   logical_block_size == 0 时连「块数 → 字节」都算不了，先报未就绪。
 */
#include "block_device.hpp"

namespace kblk {

status block_device::submit(bio& b) {
    if (b.dev_ != this) return status::bad_param;   // bio 不属于本窗口
    if (b.state_ != bio_state::fresh) return status::bad_param; // 重复 submit
    if (!disk_) return status::bad_param;           // 窗口未绑定

    const limits& L = disk_->get_limits();
    if (L.logical_block_size == 0) return status::not_ready;   // limits 未填
    if (disk_->capacity_lbas() == 0) return status::not_ready; // 容量为 0

    // 范围：窗口内 [lba, lba+count) ⊆ [0, nr_)（减法形式防溢出）
    if (b.lba_ > nr_ || b.count_ > nr_ - b.lba_) return status::out_of_range;

    // 缓冲校验（只对带数据的操作；count==0 是合法空操作，不看缓冲）
    if ((b.op_ == op::read || b.op_ == op::write) && b.count_ > 0) {
        if (b.buf_.pbase == 0) return status::bad_param;
        if (b.buf_.size < b.count_ * L.logical_block_size) return status::bad_param;
        if (L.dma_alignment != 0 && (b.buf_.pbase % L.dma_alignment) != 0)
            return status::bad_param;
    }

    // 坐标平移：窗口 LBA → gendisk LBA（disk_lba() 自此有效）
    b.disk_lba_ = b.lba_ + start_;
    return disk_->submit(b);
}

status block_device::wait(bio& b) {
    if (b.dev_ != this) return status::bad_param;
    if (!disk_) return status::bad_param;
    if (b.state_ == bio_state::fresh) {
        // 尚未 submit()：本调用先 submit()（bio::wait 的「先 submit」落点）。
        status st = submit(b);
        if (b.state_ == bio_state::fresh) return st; // 分片前就失败，无片可排
    }
    return disk_->wait(b);
}

block_device block_device::whole() const {
    if (!disk_) return block_device(); // 未绑定时返回未绑定窗口
    // 整盘窗口：{该盘, 0, 容量}（Linux part0 的等价物）
    return block_device(*disk_, 0, disk_->capacity_lbas(), name_);
}

// ── 同步语法糖：栈上构造 bio → submit → wait → 返回 status ─────────────────
// 存在理由：kshell 的读写测试只想要一次调用。真接口是 bio，这里只是糖。
// submit 失败但已投出片时（state == issued），照常 wait 排干后再返回首错。

status block_device::read(uint64_t lba, uint64_t count, pbuf_t buf) {
    bio b(*this, op::read, lba, count, buf);
    b.submit();
    return b.wait();
}

status block_device::write(uint64_t lba, uint64_t count, pbuf_t buf) {
    bio b(*this, op::write, lba, count, buf);
    b.submit();
    return b.wait();
}

status block_device::flush() {
    bio b(*this, op::flush, 0, 0);
    b.submit();
    return b.wait();
}

status block_device::discard(uint64_t lba, uint64_t count) {
    bio b(*this, op::discard, lba, count);
    b.submit();
    return b.wait();
}

status block_device::write_zeroes(uint64_t lba, uint64_t count) {
    bio b(*this, op::write_zeroes, lba, count);
    b.submit();
    return b.wait();
}

} // namespace kblk
