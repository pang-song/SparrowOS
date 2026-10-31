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
//   · 拉起**所有**能起来的控制器（上限 kMaxCtrl）：panic 要按 UUID 找 RavenFS 卷，
//     只认识"第一台盘的第一个 namespace"就会在 TCG 这种多盘机器上找错卷 ——
//     找卷这件事只能由上层（panic_rfs）拿裸 NS 列表自己比，NVMe 层不猜；
//   · 找盘用 bbs 交接的 xsdt_pa（init Phase 1a 已解析），不在 panic 里找 RSDP。
//
// 时序：必须在 panic_mmu_rebuild + panic_time_init 之后调用（要运行期映射 +
// 微秒时基）。任何一步失败只降级（打印后返回 false），绝不 halt。
// ════════════════════════════════════════════════════════════════════

namespace panic_nvme {

/// 收集上限（静态数组，不依赖堆增长）：panic 世界不赌"还能再 new 一次"。
inline constexpr uint32_t max_controllers = 8;
inline constexpr uint32_t max_namespaces  = 16;

struct report {
    uint8_t  xsdt_ok;          ///< bbs->xsdt_pa 非 0
    uint8_t  dmar_off;         ///< dmar_disable 返回 true
    uint8_t  device_count;     ///< MCFG 里找到几颗 NVMe（>255 截断在日志里看）
    uint8_t  ctrl_ready;       ///< 成功 bring-up 的控制器数（≤ max_controllers）
    uint8_t  ns_total;         ///< 收集到的裸命名空间数（≤ max_namespaces）
    uint8_t  ready;            ///< 至少一个命名空间可用
    uint8_t  reserved0[2];

    uint32_t ns_block_size;    ///< 第一台命名空间的逻辑块大小（字节）
    uint32_t mps_bytes;        ///< 第一台控制器的 DMA 颗粒度（CC.MPS 解码值）
    uint64_t bar0_pa;          ///< 第一台控制器的 BAR0 物理基址
    uint64_t ns_bytes;         ///< 第一台命名空间容量（字节）
    uint64_t ns_blocks;        ///< 第一台命名空间逻辑块数
};

/**
 * 找盘 + 把所有能起来的控制器 bring-up（每台收集它的全部命名空间）。
 *
 * 幂等：已 ready 时直接返回 true。失败时可再次调用（内部先清掉上一次的半成品）。
 * 只打日志、只降级：某一台失败不影响其它台；一台都没起来才返回 false。
 */
bool probe(const panic_bbs_t* bbs);

/// 第一台命名空间（兼容旧调用；未 ready 返回 nullptr）。
blk::device* device();

/// 裸命名空间列表（跨控制器、按枚举顺序）：找卷的一方自己比对身份。
uint32_t namespace_count();
blk::device* namespace_at(uint32_t index);

/// 最近一次 probe 的取证面（未 probe 返回零值结构）。
const report* get();

/// 显式拆除（panic 世界正常不会走到；留给宿主单测/后续复用）。
void shutdown();

} // namespace panic_nvme
