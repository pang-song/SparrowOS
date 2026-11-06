/**
 * nvme_gendisk.cpp — NVMe gendisk 的构造 / limits 填充 / 命名 / 控制器侧取用
 *
 * 分工：
 *   configure()  控制器在 Identify Namespace 之后调用一次，把设备事实
 *                （LBA 大小、MPS、MDTS 折算上限、VWC/ONCS 支持位、nsze）
 *                折成块层只认识的 kblk::limits + capacity。
 *   name()       "nvme<ctrl>n<nsid>"，写进对象内固定 char[16]。
 *   get_gendisk() 控制器侧的数组视图（数组稠密：下标 ↔ gendisk，NSID 存在
 *                对象内并由 name() 体现；不要假设 nsid = index + 1）。
 *
 * 三原语本身在 nvme_gendisk_queue.cpp / nvme_gendisk_reap.cpp，不在这里。
 */
#include "nvme_gendisk.h"
#include <arch/x86_64/cpuid_intel.h>   // fast_get_processor_id()

namespace {

/// 把 v（十进制）写到 p 并返回写后的游标；不写终止符。
char* put_dec(char* p, uint32_t v)
{
    char tmp[10];
    uint32_t n = 0;
    if (v == 0) {
        *p++ = '0';
        return p;
    }
    while (v > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) *p++ = tmp[--n];
    return p;
}

} // anonymous namespace

void NVMe_gendisk::configure(NVMe_Controller* ctrl, uint32_t nsid,
                             uint32_t ctrl_index, uint32_t logical_block_size,
                             uint32_t mps_shift, uint64_t max_hw_bytes,
                             uint32_t max_inflight, bool flush_supported,
                             bool discard_supported, bool wz_supported,
                             uint64_t capacity_lbas)
{
    ctrl_       = ctrl;
    nsid_       = nsid;
    mps_shift_  = mps_shift;
    capacity_   = capacity_lbas;

    lim_.logical_block_size    = logical_block_size;
    lim_.dma_alignment         = (mps_shift < 32) ? (1u << mps_shift) : 0;
    lim_.max_hw_bytes          = max_hw_bytes;
    lim_.max_inflight          = max_inflight;
    lim_.flush_supported       = flush_supported;
    lim_.discard_supported     = discard_supported;
    lim_.write_zeroes_supported = wz_supported;

    // "nvme<ctrl>n<nsid>"：固定缓冲、固定格式，不依赖任何外部字符串。
    char* p = name_;
    p[0] = 'n'; p[1] = 'v'; p[2] = 'm'; p[3] = 'e';
    p += 4;
    p = put_dec(p, ctrl_index);
    *p++ = 'n';
    p = put_dec(p, nsid);
    *p = '\0';
}

uint16_t NVMe_gendisk::pick_qid() const
{
    if (ctrl_ == nullptr) return 0;
    // 一核一 SQ 的既有布局：qid 0 是 Admin，I/O 从 1 起。
    uint32_t qid = fast_get_processor_id() + 1;
    // 兜底：迁移到的核超出控制器实际创建的 I/O 队列数时落到 SQ 1。
    // 这不是「粘住某队列」，只是让跨核片仍然有队列可走。
    if (qid >= ctrl_->sq_count) qid = 1;
    return (uint16_t)qid;
}

kblk::gendisk* NVMe_Controller::get_gendisk(uint32_t ns_index)
{
    if (gendisks == nullptr || ns_index >= NS_count) return nullptr;
    return &gendisks[ns_index];
}
