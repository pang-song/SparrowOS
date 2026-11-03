#pragma once
/**
 * rfs_volume.h — 在**一个裸块设备**上找 RavenFS 卷（init.elf / panic.elf 共用）
 *
 * 认卷顺序（设计方定的降级链）：
 *   ① 整盘就是卷：读设备 LBA0 起 4 KiB，按 RavenSuperblock 的
 *      magic/version/uuid 三连判；
 *   ② 否则按 GPT 解析：逐分区构造 blk::partition_device，读分区 LBA0 起 4 KiB，
 *      同一套三连判。
 *
 * 为什么放在共用层：
 *   · init.elf 与 panic.elf 的“找卷”口径必须一模一样，否则同一个盘在两个世界
 *     里可能命中不同的卷；
 *   · 日志形状也统一（整盘探测行 + 分区表 + 每个分区探测行），真机串口能直接对账。
 *
 * 缓冲与生命周期：
 *   · scratch 由调用方提供（init/panic 复用已有的 64KiB DMA 缓冲）；
 *   · parts 由调用方提供固定数组，命中后其中的 partition_device 必须活到挂载
 *     结束；本模块不分配、不拥有任何对象。
 *
 * 匹配判据：只比 volume UUID（magic/version 是前置条件）。GPT type GUID 只打
 * 日志，不参与命中 —— 与既有 find_ravenfs_uuid 的口径一致。
 */
#include <stdint.h>
#include "init/core_hardwares/block_device.h"
#include "init/core_hardwares/gpt.h"
#include "init/core_hardwares/partition_device.h"

namespace rfs_volume {

/// 调用方提供的 DMA scratch（物理连续，容量至少 64 KiB；实际只需 >= 一个 LBA）。
struct scratch {
    void*    va = nullptr;
    uint64_t pa = 0;
    uint64_t bytes = 0;
};

struct match {
    blk::device* device = nullptr;   ///< 命中视图（裸设备或分区）
    blk::device* raw = nullptr;      ///< 父裸设备（诊断用）
    uint32_t part_index = 0;         ///< 0 = 整盘；否则 = GPT 项序号（1 基）
    bool     via_gpt = false;
    uint32_t sb_version = 0;
    uint32_t sb_block_size = 0;      ///< 设备逻辑块大小（512e / 4Kn）
    uint64_t sb_total_blocks = 0;
    uint64_t sb_world_base_lba = 0;
};

/**
 * 在一个裸设备上按「整盘 → GPT 分区」顺序找目标 UUID 的卷。
 *
 * @param raw          裸 NVMe namespace（真实设备，kind()==whole）
 * @param want         目标 volume UUID（16B 二进制）
 * @param buf          DMA scratch；读 SB 与 GPT 都复用这一块
 * @param parts        调用方提供的分区设备数组（至少 gpt::MAX_ENTRIES 个已构造对象）
 * @param part_count   parts 的容量
 * @param out          命中详情；未命中时清零
 * @return 命中返回 out->device，未命中返回 nullptr（失败只降级，不 halt）
 */
blk::device* find_in_device(blk::device& raw, const uint8_t want[16],
                            const scratch& buf,
                            blk::partition_device* parts, uint32_t part_count,
                            match* out);

} // namespace rfs_volume
