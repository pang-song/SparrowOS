#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * fs/bdev/bdev_nodes.h — /dev 块设备节点夹具的纯命名/分区范围 helper
 *
 * 0.2.2.5 S4（draft §5.1 / D0-3）：
 *   · 整盘 namespace 节点：/dev/<gendisk name>（如 /dev/nvme0n1）；
 *   · GPT 分区节点：/dev/<gendisk name>p<z>（如 /dev/nvme0n1p1），
 *     z = kblk::gpt::entry::index（GPT 项序号，1 基，与 `blk gpt` 输出一致）。
 * 这些 helper 不依赖内核/VFS/NVMe，便于宿主单测覆盖边界。
 * ──────────────────────────────────────────────────────────────────────── */

#include "abi/base_types.h"
#include <stddef.h>

/* 拼 "/dev/<dev_name>"；dev_name 必须非空且不含 '/'。成功 0，失败 -1。 */
int bdev_devnode_path(const char* dev_name, char* out, size_t cap);

/* 拼 "<base_name>p<part_index>"（part_index 1 基，0 视为非法）。
 * 输出为设备名（不含 /dev/）；成功 0，失败 -1。 */
int bdev_partition_name(const char* base_name, u32 part_index,
                        char* out, size_t cap);

struct bdev_part_span_t {
    u32 index;
    u64 start_lba;
    u64 nr_lbas;
};

/* 把 GPT 闭区间 [first_lba, last_lba] 校验并换算成 bdev 窗口 [start, nr)。
 * 要求 disk_capacity_lbas > 0、index != 0、first_lba <= last_lba、
 * last_lba < disk_capacity_lbas。成功 true 并写 out；否则 false。 */
bool bdev_gpt_partition_span(u64 disk_capacity_lbas,
                             u64 first_lba, u64 last_lba,
                             u32 index, bdev_part_span_t* out);
