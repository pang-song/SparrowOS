/**
 * partition_device.cpp — 分区块设备视图（纯转发 + 边界）
 *
 * 所有 I/O 都加 first_lba_ 偏移后透传父设备；不做缓冲、不重新分片、
 * 不校验 pa。唯一增加的语义是“分区内相对 LBA”和“整段越界先拒绝”。
 */
#include "abi/base_types.h"
#include "init/core_hardwares/partition_device.h"

namespace blk {

namespace {

void copy_bytes(u8* dst, const u8* src, u32 n)
{
    for (u32 i = 0; i < n; ++i) dst[i] = src[i];
}

} // namespace

bool partition_device::bind(device& parent,
                            u64 first_lba, u64 last_lba,
                            const char* name,
                            const u8 type_guid[16],
                            const u8 part_guid[16])
{
    parent_ = nullptr;

    // 禁止分区套分区：父设备必须是真实设备。
    if (parent.kind() != device_kind::whole) return false;

    const u64 parent_blocks = parent.block_count();
    if (parent_blocks == 0) return false;
    if (first_lba > last_lba) return false;
    if (last_lba >= parent_blocks) return false;

    const u32 lbs = parent.logical_block_size();
    // 没有逻辑块大小的设备不可能是可用块设备；宁可不绑定也不做 0 除法。
    if (lbs == 0) return false;

    parent_ = &parent;
    first_lba_ = first_lba;
    last_lba_ = last_lba;
    block_count_ = last_lba - first_lba + 1;

    lbs_ = lbs;
    dma_alignment_ = parent.dma_alignment();
    max_transfer_bytes_ = parent.max_transfer_bytes();
    flush_supported_ = parent.flush_supported();
    discard_supported_ = parent.discard_supported();

    u32 i = 0;
    if (name != nullptr) {
        for (; name[i] != '\0' && (i + 1u) < PARTITION_NAME_BYTES; ++i) {
            name_[i] = name[i];
        }
    }
    name_[i] = '\0';

    if (type_guid != nullptr) copy_bytes(type_guid_, type_guid, 16);
    else for (u32 k = 0; k < 16; ++k) type_guid_[k] = 0;

    if (part_guid != nullptr) copy_bytes(part_guid_, part_guid, 16);
    else for (u32 k = 0; k < 16; ++k) part_guid_[k] = 0;

    return true;
}

result partition_device::range_check(u64 lba, u64 count) const
{
    if (parent_ == nullptr) return result(status::not_ready);
    if (count == 0) return result{};

    // 先查整段，越界时一个块都不动。
    if (lba >= block_count_) return result(status::out_of_range);
    if (count > block_count_ - lba) return result(status::out_of_range);

    // bind() 已保证 first_lba_ + block_count_ <= parent.block_count()，
    // 所以 first_lba_ + lba 不会溢出；这里仍然显式写清楚。
    if (lba > UINT64_MAX - first_lba_) return result(status::out_of_range);
    return result{};
}

result partition_device::read(u64 lba, u64 count, u64 pa)
{
    const result chk = range_check(lba, count);
    if (!chk.ok()) return chk;
    if (count == 0) return result{};
    return parent_->read(first_lba_ + lba, count, pa);
}

result partition_device::write(u64 lba, u64 count, u64 pa)
{
    const result chk = range_check(lba, count);
    if (!chk.ok()) return chk;
    if (count == 0) return result{};
    return parent_->write(first_lba_ + lba, count, pa);
}

result partition_device::flush()
{
    if (parent_ == nullptr) return result(status::not_ready);
    return parent_->flush();
}

result partition_device::discard(u64 lba, u64 count)
{
    const result chk = range_check(lba, count);
    if (!chk.ok()) return chk;
    if (count == 0) return result{};
    return parent_->discard(first_lba_ + lba, count);
}

result partition_device::write_zeroes(u64 lba, u64 count)
{
    const result chk = range_check(lba, count);
    if (!chk.ok()) return chk;
    if (count == 0) return result{};
    return parent_->write_zeroes(first_lba_ + lba, count);
}

} // namespace blk
