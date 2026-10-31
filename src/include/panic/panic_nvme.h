#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"
#include "init/core_hardwares/nvme/nvme_controller.h"

// ════════════════════════════════════════════════════════════════════
// panic_nvme — panic.elf 世界的 NVMe（落盘取证的信道）
//
// 复用面：驱动本体（nvme::controller / namespace_device）与找盘前半段
// （nvme_pci_scan）都是 init.elf 已经验收过的同一份源码，panic 侧只换平台：
//   · dma_alloc → panic_pmem（页框账本）+ bbs 物理访问窗（vbase + pa）；
//   · map_mmio  → panic_mmu_map_mmio（运行期分区 UC；P4 是封印的证据模型）；
//   · now_us / delay_us → panic_time_now_us / panic_time_spin_us（只读时基）；
//   · log → panic_log::printk（vprintkv2 唯一格式化）。
//
// 与 init.elf 的差别（都是"panic 世界不得不"的差别）：
//   · 不回收：dma_free 只打日志不还页（panic 是终态，回收没有意义且多一处故障源）；
//   · 只养**一台**控制器：dump 只需要一个盘；找到第一个 CTRL_READY 且有命名
//     空间的就停手，省掉多余的重置/Identify 时间；
//   · 找盘用 bbs 交接的 xsdt_pa（init Phase 1a 已解析），不在 panic 里找 RSDP。
//
// 时序：必须在 panic_mmu_rebuild + panic_time_init 之后调用（要运行期映射 +
// 微秒时基）。任何一步失败只降级（打印后返回 false），绝不 halt。
// ════════════════════════════════════════════════════════════════════

namespace panic_nvme {

struct report {
    uint8_t  xsdt_ok;          ///< bbs->xsdt_pa 非 0
    uint8_t  dmar_off;         ///< dmar_disable 返回 true
    uint8_t  device_count;     ///< MCFG 里找到几颗 NVMe（>255 截断在日志里看）
    uint8_t  ready;            ///< 有一台控制器 READY 且至少一个命名空间

    uint8_t  ns_count;         ///< 该控制器的命名空间数
    uint8_t  reserved0[3];

    uint64_t bar0_pa;          ///< 选中控制器的 BAR0 物理基址
    uint64_t ns_bytes;         ///< 第一个命名空间容量（字节）
    uint64_t ns_blocks;        ///< 第一个命名空间逻辑块数
    uint32_t ns_block_size;    ///< 逻辑块大小（字节）
    uint32_t mps_bytes;        ///< 控制器的 DMA 颗粒度（CC.MPS 解码值）
};

/**
 * 找盘 + bring-up 一台控制器。成功返回 true（device() 可用）。
 *
 * 幂等：已 ready 时直接返回 true。失败时可再次调用（内部先清掉上一次的半成品）。
 */
bool probe(const panic_bbs_t* bbs);

/// 选中控制器的第一个命名空间（未 ready 返回 nullptr）。生命周期到进程结束。
blk::device* device();

/// 最近一次 probe 的取证面（未 probe 返回零值结构）。
const report* get();

/// 显式拆除（panic 世界正常不会走到；留给宿主单测/后续复用）。
void shutdown();

} // namespace panic_nvme
