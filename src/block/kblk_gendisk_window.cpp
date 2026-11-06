/**
 * kblk_gendisk_window.cpp — gendisk 的窗口管理 + bio 入口转发
 *
 * · open_window / whole：窗口是外部代理，不注册进 gendisk（F7 决策）；
 * · submit：分片（唯一分片点）+ 启动泵循环；分片失败时一片都没投；
 * · wait：泵循环的排干模式。
 * 本文件不加锁：锁只在驱动三原语（try_queue_one / try_reap / wait_one）里。
 */
#include "block_device.hpp"

namespace kblk {

status gendisk::open_window(block_device& out, uint64_t start_lba,
                            uint64_t nr_lbas, const char* name) const {
    if (nr_lbas == 0) return status::bad_param;
    uint64_t cap = capacity_lbas();
    if (start_lba > cap || nr_lbas > cap - start_lba)
        return status::out_of_range; // 窗口越出 gendisk 容量
    // open_window 是 const 成员但窗口要记住 gendisk*：这里只取地址、不改盘，
    // const_cast 是唯一通路（block_device 私有构造签名吃的是非 const gendisk&）。
    out = block_device(const_cast<gendisk&>(*this), start_lba, nr_lbas, name);
    return status::ok;
}

block_device gendisk::whole() const {
    block_device d;
    // capacity == 0 时 open_window 因 nr_lbas == 0 失败，d 保持未绑定窗口
    (void)open_window(d, 0, capacity_lbas(), name());
    return d;
}

status gendisk::submit(bio& b) {
    if (b.state_ != bio_state::fresh) return status::bad_param; // 防御
    status st = split(b);
    if (st != status::ok) return st; // 失败时 split 保证 0 片、无分配残留
    b.state_ = bio_state::issued;    // 已开始投递：必须 wait() 才能析构
    return pump(b, false);
}

status gendisk::wait(bio& b) {
    if (b.state_ == bio_state::fresh) return status::bad_param; // 防御：未分片
    return pump(b, true);
}

} // namespace kblk
