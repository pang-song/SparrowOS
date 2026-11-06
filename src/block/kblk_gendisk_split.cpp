/**
 * kblk_gendisk_split.cpp — 唯一分片点（gendisk::split）
 *
 * 片数 = ceil(count / max_blocks)，其中
 *   max_blocks = max_hw_bytes / logical_block_size   （字节上限折成块数，向下取整）
 *   当 dma_alignment > lbs 时，max_blocks 再向下取整到
 *   (dma_alignment / lbs) 的整数倍 —— 保证第 i 片的缓冲偏移
 *   （片间 lba 差 × lbs）仍是 dma_alignment 的整数倍。
 *
 * 例外与失败语义（block_device.hpp 契约）：
 *   · op::flush：恰好 1 片、count=0（无数据，但必须执行）；
 *   · 其它操作 count==0：0 片（合法空操作）；
 *   · logical_block_size == 0 → not_ready；
 *   · 片数组分配失败 → no_resource，且 piece_count_ == 0、pieces_ == nullptr
 *     （一片都没投，调用方按自己的窗口分次发）。
 */
#include "block_device.hpp"

namespace kblk {

status gendisk::split(bio& b) {
    const limits& L = get_limits();
    if (L.logical_block_size == 0) return status::not_ready;

    // 复位分片状态（bio 不复用，这里只求确定性）
    b.pieces_ = nullptr;
    b.owns_pieces_ = false;
    b.piece_count_ = 0;

    if (b.op_ == op::flush) {
        b.single_ = piece{};
        b.single_.lba = b.disk_lba_;
        b.single_.count = 0; // 无数据命令
        b.piece_count_ = 1;
        return status::ok;
    }
    if (b.count_ == 0) return status::ok; // 空操作：0 片、0 条命令

    const uint64_t lbs = L.logical_block_size;
    // max_hw_bytes == 0 表示该设备不能做数据 IO（单命令上限不足 1 块同理）
    if (L.max_hw_bytes < lbs) return status::unsupported;
    uint64_t max_blocks = L.max_hw_bytes / lbs;

    if (L.dma_alignment > lbs) {
        uint64_t align_blocks = L.dma_alignment / lbs;
        if (align_blocks > 1) {
            uint64_t rounded = (max_blocks / align_blocks) * align_blocks;
            // 退化配置（max_hw_bytes < dma_alignment）取不到整倍数：
            // 硬件上限优先，放弃对齐取整。
            if (rounded > 0) max_blocks = rounded;
        }
    }

    uint64_t n64 = (b.count_ + max_blocks - 1) / max_blocks; // ceil
    if (n64 > 0xFFFFFFFFull) return status::no_resource;     // 片数放不进 uint32
    uint32_t n = (uint32_t)n64;

    if (n == 1) { // 单片内联，零分配
        b.single_ = piece{};
        b.single_.lba = b.disk_lba_;
        b.single_.count = (uint32_t)b.count_;
        b.piece_count_ = 1;
        return status::ok;
    }

    piece* arr = new piece[n]; // new T[n] 走默认构造，字段回到默认值
    if (!arr) {               // 分配失败：一片都没投
        b.piece_count_ = 0;
        b.pieces_ = nullptr;
        return status::no_resource;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint64_t off = (uint64_t)i * max_blocks;
        uint64_t remain = b.count_ - off;
        arr[i].lba = b.disk_lba_ + off;
        arr[i].count = (uint32_t)(remain > max_blocks ? max_blocks : remain);
    }
    b.pieces_ = arr;
    b.owns_pieces_ = true;
    b.piece_count_ = n;
    return status::ok;
}

} // namespace kblk
