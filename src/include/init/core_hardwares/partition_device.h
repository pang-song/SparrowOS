#pragma once
/**
 * partition_device.h — 把真实块设备上的一段绝对 LBA 区间包装成 blk::device
 *
 * 定位：
 *   · GPT 解析出分区后，init.elf / panic.elf 都拿这个视图去读分区 LBA0 的
 *     RavenFS superblock，之后挂载也直接吃这个视图；
 *   · 分区内 LBA 从 0 开始（partition LBA0 = 父设备的 first_lba）；
 *   · 不拥有父设备，父设备必须比本对象活得久。
 *
 * 为什么不是“随便包一层”：
 *   · 禁止分区套分区。父设备种类用 `blk::device_kind` 判断（默认 whole），
 *     bind() 对 kind()==partition 的父设备直接返回 false；
 *   · 越界先查整段：`lba + count > block_count()` 返回 out_of_range，
 *     一个块都不往父设备发（与 block_device.h 的失败语义一致）；
 *   · 不做 bounce buffer、不校验 pa、不重新分片：全部透传父设备。
 *
 * 生命周期 / 构造纪律：
 *   · 具体对象有虚函数（vptr），**不得作为全局/静态对象构造**；
 *   · GPT 扫描通常需要一组（MAX_ENTRIES）对象，用栈数组或 placement new
 *     静态存储，构造点必须在运行时（init_main / panic probe 内）。
 */
#include "abi/base_types.h"
#include "init/core_hardwares/block_device.h"

namespace blk {

inline constexpr u32 PARTITION_NAME_BYTES = 16;

class partition_device final : public device {
public:
    partition_device() = default;

    /**
     * 绑定父设备上的 [first_lba, last_lba]（父设备绝对 LBA，闭区间）。
     *
     * @param parent     真实块设备（kind() 必须是 whole）
     * @param first_lba  分区首扇区（父设备 LBA）
     * @param last_lba   分区末扇区（父设备 LBA，闭区间）
     * @param name       可读名字（如 "nvme0n1p5"），内部截断拷贝
     * @param type_guid  GPT 分区类型 GUID（16B，可为 nullptr）
     * @param part_guid  GPT 分区唯一 GUID（16B，可为 nullptr）
     * @return false = 父设备非法 / 区间越界 / 空区间；失败时对象保持未绑定态
     */
    bool bind(device& parent,
              u64 first_lba, u64 last_lba,
              const char* name,
              const u8 type_guid[16],
              const u8 part_guid[16]);

    bool bound() const { return parent_ != nullptr; }

    // ── blk::device ──────────────────────────────────────────
    const char* name() const override { return name_; }
    device_kind kind() const override { return device_kind::partition; }

    u32 logical_block_size() const override { return lbs_; }
    u64 block_count() const override { return block_count_; }
    u32 dma_alignment() const override { return dma_alignment_; }
    u64 max_transfer_bytes() const override { return max_transfer_bytes_; }
    bool flush_supported() const override { return flush_supported_; }
    bool discard_supported() const override { return discard_supported_; }

    result read(u64 lba, u64 count, u64 pa) override;
    result write(u64 lba, u64 count, u64 pa) override;
    result flush() override;
    result discard(u64 lba, u64 count) override;
    result write_zeroes(u64 lba, u64 count) override;

    // ── 分区几何 / GPT 身份 ──────────────────────────────────
    u64 first_lba() const { return first_lba_; }
    u64 last_lba() const { return last_lba_; }
    const u8* type_guid() const { return type_guid_; }
    const u8* part_guid() const { return part_guid_; }

private:
    result range_check(u64 lba, u64 count) const;

    device*  parent_ = nullptr;
    u64 first_lba_ = 0;
    u64 last_lba_ = 0;
    u64 block_count_ = 0;

    u32 lbs_ = 0;
    u32 dma_alignment_ = 0;
    u64 max_transfer_bytes_ = 0;
    bool flush_supported_ = false;
    bool discard_supported_ = false;

    char    name_[PARTITION_NAME_BYTES] = {};
    u8 type_guid_[16] = {};
    u8 part_guid_[16] = {};
};

} // namespace blk
