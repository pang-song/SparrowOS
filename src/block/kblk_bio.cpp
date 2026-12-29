/**
 * kblk_bio.cpp — bio 的构造 / 析构 / 同步入口
 *
 * 契约（block_device.hpp 文件头）：
 *   · 一个 bio = 一次 IO = 一个生命周期，不复用、不可拷贝；
 *   · submit() 之后必须 wait() 才能析构；~bio() 只释放片数组，不代为排干；
 *   · 未分片时片内联在 bio 里（single_，零分配），分片才 new piece[]；
 *   · submit()/wait() 的返回值记进 result_（首错保留）。
 */
#include "abi/base_types.h"
#include "block_device.hpp"

namespace kblk {

bio::bio(block_device& dev, op o, u64 lba, u64 count, pbuf_t buf)
    : dev_(&dev), op_(o), lba_(lba), disk_lba_(lba), count_(count), buf_(buf) {}

bio::bio(block_device& dev, op o, u64 lba, u64 count)
    : dev_(&dev), op_(o), lba_(lba), disk_lba_(lba), count_(count) {}

bio::~bio() {
    // 只释放片数组；不代为排干（内核纪律：显式释放，不依赖隐式阻塞）。
    if (owns_pieces_) {
        delete[] pieces_;
        pieces_ = nullptr;
        owns_pieces_ = false;
    }
}

status bio::submit() {
    status st = dev_ ? dev_->submit(*this) : status::bad_param;
    // 首错保留：result_ 一旦非 ok 就不再改写。
    if (st != status::ok && result_ == status::ok) {
        result_ = st;
    }
    return result_ != status::ok ? result_ : st;
}

status bio::wait() {
    // dev_->wait 对 fresh bio 会先做一次 submit（「若尚未 submit()，本调用先
    // submit()」的落点在 block_device::wait，这里只转发 + 记账）。
    status st = dev_ ? dev_->wait(*this) : status::bad_param;
    if (st != status::ok && result_ == status::ok) {
        result_ = st;
    }
    return result_ != status::ok ? result_ : st;
}

} // namespace kblk
