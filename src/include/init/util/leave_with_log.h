#pragma once
/**
 * leave_with_log.h — Phase 4 之后把 init 的 ring_log 复制一份出去
 *
 * 触发：/boot.cfg 的 init.leave_with_log=1（init 侧解析见 init_boot_cfg.h）。
 * 目标：init.leave_with_log.target_partition_uuid 指定的 RavenFS volume UUID。
 *
 * 落盘载荷（定义见下方 header）：
 *   [leave_with_log_header][ring_log 有效前缀 × min(mileage, buffSize)]
 * 保留原始结构化记录（含 ts/seq/level/magic），宿主侧工具可自行解析；
 * header 里的 mileage / buffSize 用于还原环形顺序（mileage % buffSize =
 * 下一个可写位置，之前 min(mileage,buffSize) 字节为有效历史）。
 *
 * 为什么不再写满整个缓冲（2026-11-02）：环没回绕时 buffSize 之后全是零，
 * 2MiB 文件里真实内容只有 21–44KiB；sink 现在只落有效前缀，payload_bytes
 * 与 total_bytes 跟着改成实际字节数，buff_size 仍保持环的几何真值。
 *
 * 为什么需要外部 sink：
 *   init.elf 目前没有 RavenFS 写路径（kernel 侧也尚未集成）。本模块负责
 *   「判定 + 组包 + 记录一条可检索的日志」，真正的文件写入由接线方实现
 *   init_leave_with_log_sink()。sink 未链接时只打一行 "未接线"，绝不阻塞
 *   Phase 4.5 交接、绝不 halt。
 *
 * 调用点：init_init.cpp 的 Phase 4 "info_pkt" printk 之后、
 *         phase_45_finalize()（自裁/E2）之前。
 */
#include <stdint.h>
#include "boot/boot_cfg.h"

class mmu_partition;
namespace blk { class device; }

// 'L''W''L''1'（LE）
constexpr uint32_t LEAVE_WITH_LOG_MAGIC = 0x314C574Cu;
constexpr uint16_t LEAVE_WITH_LOG_VERSION = 1;

struct leave_with_log_header {
    uint32_t magic;          // LEAVE_WITH_LOG_MAGIC
    uint16_t version;        // LEAVE_WITH_LOG_VERSION
    uint16_t header_bytes;   // sizeof(leave_with_log_header)
    uint64_t payload_bytes;  // 实际落盘的环字节数
                             //   调用方填 buffSize；sink 只写有效前缀时改写为
                             //   min(mileage, buffSize)。环的几何真值看 buff_size
    uint64_t total_bytes;    // header_bytes + payload_bytes（同上，跟着改写）
    uint64_t record_count;   // soul.accumulate_record_count 快照
    uint64_t mileage;        // soul.accumulate_mileage 快照
    uint64_t buff_size;      // soul.buffSize 快照
    char     target_uuid[BOOT_CFG_UUID_STR_MAX + 1];  // RavenFS volume UUID
    uint8_t  reserved[3];    // 对齐到 8B
};
static_assert(sizeof(leave_with_log_header) == 88,
              "leave_with_log_header 必须是 88 字节");

/**
 * 外部接线点（RavenFS 写路径）。
 *
 * 契约：
 *   · hdr->target_uuid 选择目标 volume；payload 是 ring_log 原始字节；
 *   · target 是 init 侧 NVMe 驱动找到的、UUID 已匹配的 namespace_device
 *     （生命周期到本函数返回为止；sink 必须在返回前完成读写）；
 *   · 返回 0 = 已持久化；非 0 = 失败（调用方只记日志，不影响启动）。
 *   · 由接线方提供强符号；未提供时本模块检测到空弱符号并跳过。
 */
extern "C" int init_leave_with_log_sink(const leave_with_log_header* hdr,
                                        const void* payload,
                                        uint64_t payload_bytes,
                                        const char* target_uuid,
                                        blk::device* target)
    __attribute__((weak));

/**
 * Phase 4 之后调用一次（必须在 init_main 的 P1 存活期内）。
 *
 * 流程：/boot.cfg 门控 → 组 header → 关 DMAR → 遍历 PCIe/初始化全部 NVMe
 *       → 各 NS 首块匹配 RavenFS v2.0 superblock + UUID → 交给 sink → 关全部 NVMe。
 *
 * @param mmio_partition             init 的 P1 临时 MMIO 台账（NVMe 打开/关闭用）
 * @param logical_processor_count    CPU 拓扑（来自 loader 的 BootInfoHeader），
 *                                   写进 dump note 的 SparrowOS_note_struct_t
 * @return true = sink 返回成功；false = 未启用 / 未找到 / 未接线 / sink 失败。
 */
bool init_leave_with_log(mmu_partition& mmio_partition,
                         uint32_t logical_processor_count);
