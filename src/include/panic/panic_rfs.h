#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"

// ════════════════════════════════════════════════════════════════════
// panic_rfs — panic.elf 的 RavenFS 卷定位与挂载
//
// 目标：panic 全量内存转储要写进 RavenFS 卷，而卷在哪颗盘、哪个 namespace
// 是机器相关的事实。判定口径与 init.elf 完全一致（find_ravenfs_uuid，共用
// `init/ravenfs/rfs_volume.h`）：
//   · 每个**裸 NVMe namespace** 先按“整盘就是卷”探测（LBA0 起 4 KiB 的
//     RavenSuperblock，比 magic[0] / version / uuid[16]）；
//   · 不命中则解析 GPT，逐分区构造 blk::partition_device，再按同一套三连判；
//   · 第一个 uuid 命中的就挂载（ravenfs_entity_t 构造 = 挂载），挂不上则
//     继续下一个候选 —— 一个坏卷不该挡住后面的好卷。
//
// 目标 UUID 来源 = bbs->panic_dump_volume_uuid（v9；init Phase 4 从
// /boot.cfg 的 `panic.dump.target_volume_uuid` 解析而来）。全零 = 未配置。
//
// 边界（本阶段）：
//   · 只做**只读挂载 + 取证面**，不写盘；dump 写路径是下一阶段。
//   · 任何失败只降级（打日志 + 返回 false），绝不 halt：没有盘就没有落盘
//     dump，串口/屏幕仍是完整出口。
//
// 时序：必须在 panic_nvme::probe() 之后（要裸 NS 列表），也就意味着在
// MMU 重建与时间源就绪之后。卷对象走 panic 堆（16 MiB），平台对象/scratch
// 走 panic_pmem（物理连续页）。
// ════════════════════════════════════════════════════════════════════

// 前向声明：实现细节（rfs::mount / 句柄表）只活在 panic_rfs.cpp 与
// trimmed_ravenfs_driver.hpp 里，公共头不把 FS 内部类型拖给调用方。
class ravenfs_entity_t;

namespace panic_rfs {

/// 匹配/挂载的取证面（串口上一行就能定位失败在哪一段）。
struct report {
    uint8_t  uuid_configured;   ///< bbs 交接了非零 UUID
    uint8_t  matched;           ///< 找到 SB.uuid 命中的裸 NS
    uint8_t  mounted;           ///< ravenfs_entity_t 构造成功（挂载成功）
    uint8_t  reserved0;
    int32_t  mount_rc;          ///< 挂载结果（0 = RC_OK；失败 = RC_ERR_*）
    uint32_t ns_index;          ///< 命中的裸 NS 下标（panic_nvme::namespace_at）
    uint32_t sb_version;        ///< 命中卷的 superblock 版本
    uint32_t sb_block_size;     ///< 设备逻辑块大小（512e / 4Kn）
    uint32_t reserved1;
    uint64_t sb_total_blocks;   ///< FS_block 世界总块数（4K 单位）
    uint64_t sb_world_base_lba; ///< FS_block[0] 在设备 LBA 空间的起点
};

/**
 * 按 bbs 的 UUID 找卷并挂载（只读）。
 * @return true = 已挂载（entity() 可用）。
 */
bool probe(const panic_bbs_t* bbs);

/// 已挂载的卷（未挂载返回 nullptr）。生命周期到进程结束。
ravenfs_entity_t* entity();

/// 最近一次 probe 的取证面（未 probe 返回零值结构）。
const report* get();

/// 卸载（panic 世界正常不会走到；留给宿主自测/后续复用）。
void shutdown();

} // namespace panic_rfs
