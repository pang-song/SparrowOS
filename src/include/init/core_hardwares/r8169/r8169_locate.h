#pragma once
/**
 * r8169_locate.h — 设备定位 + BAR 版面 + 寄存器窗口（init.elf 共享面）
 *
 * 为什么单独一份（2026-11-04 第二节拍板）：
 *   第一跳的探针把「扫 PCIe → 枚举 BAR0..BAR5 → 选第一个内存 BAR → 开窗」
 *   全写在 r8169_probe.cpp 的匿名 namespace 里。第二跳起，**复位实验**和
 *   **轮询 TX** 都要走同一条路；各抄一份 = 三份 microcode 各漂一点。
 *   抽成共享模块后，选窗语义只有一处（Linux `ffs(pci_select_bars(MEM))-1`）。
 *
 * 关键契约（真机 2026-11-04 教训，勿改）：
 *   · RTL8168 家族的寄存器窗口**不是 BAR0**。BAR0 在 `Config1.MEMMAP=0`
 *     时是 256B **I/O** 窗口；寄存器在第一个**内存** BAR（真机 = BAR2，4 KiB）。
 *   · BAR 尺寸探测是破坏性的（临时关 Command.IO/MEM/BM → 每个 BAR 写全 1
 *     读 mask → 写回原值 → 恢复 Command），但与 probe_bar0 同一手法，可恢复。
 *   · 64 位 BAR 的高 32 位槽不是独立 BAR：64 位 BAR 占两个槽，第二个槽以
 *     `upper_half=true` 占位，遍历时不串位。
 *
 * 平台边界：本模块只用 `nvme::scan_platform`（ACPI MCFG → ECAM）与
 * `r8169::init_platform` 的映射面，不碰 DMA/时间/中断。
 */
#include <stdint.h>

#include "init/core_hardwares/nvme/nvme_pci_scan.h"

namespace r8169 {

class init_platform;

// ── ECAM 配置空间访问（自然宽度；16 位写走 32 位 RMW）─────────────
// 有些 ECAM 实现只保证 32 位访问，所以不直接写 16 位。
inline uint8_t cfg_read8(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint8_t*>(cfg + off);
}

inline uint16_t cfg_read16(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(cfg + off);
}

inline uint32_t cfg_read32(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(cfg + off);
}

inline void cfg_write32(volatile uint8_t* cfg, uint32_t off, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(cfg + off) = value;
}

inline void cfg_write16(volatile uint8_t* cfg, uint32_t off, uint16_t value)
{
    const uint32_t aligned = off & ~3u;
    const uint32_t shift   = (off & 2u) * 8u;
    uint32_t v = cfg_read32(cfg, aligned);
    v = (v & ~(0xFFFFu << shift)) | (static_cast<uint32_t>(value) << shift);
    *reinterpret_cast<volatile uint32_t*>(cfg + aligned) = v;
}

// ── BAR 版面 ─────────────────────────────────────────────────────
struct bar_desc {
    uint8_t  index;        // BAR 序号 0..5
    bool     upper_half;   // 64 位 BAR 的高 32 位槽（与 index-1 同属一个 BAR）
    bool     is_io;        // I/O 空间 BAR（bit0 = 1）
    bool     is_64;        // 64 位内存 BAR（bits[2:1] = 10b）
    bool     assigned;     // 基址非 0（固件给过地址）
    uint64_t pa;           // 基址（已按类型对齐）
    uint64_t bytes;        // 实测尺寸；0 = mask 非法/未探到
    uint32_t raw_lo;
    uint32_t raw_hi;
    uint32_t raw_mask_lo;  // 尺寸探测时全 1 写回读到的可写位（诊断用）
    uint32_t raw_mask_hi;
};

/**
 * 已定位的设备 + 它的 BAR 版面。
 *
 * `scan` 持有 ECAM 映射的所有权：`release_ecam()` 之前调用方不得析构
 * 映射，也不得重复释放（重复调用 release_ecam 是安全的，它会清零）。
 */
struct device {
    // 配置空间身份（locate 时读一次，之后只读缓存值）
    uint16_t vendor = 0;
    uint16_t device_id = 0;
    uint16_t subsys_vendor = 0;
    uint16_t subsys_device = 0;
    uint16_t cmd = 0;          // PCI Command（locate 未改动它）
    uint16_t status = 0;
    uint8_t  revision = 0;
    uint8_t  class_base = 0;   // 应为 0x02（Network controller）
    uint8_t  class_sub = 0;    // 应为 0x00（Ethernet）
    uint8_t  bus = 0;
    uint8_t  dev = 0;
    uint8_t  fn = 0;

    volatile uint8_t* config = nullptr;   // ECAM 窗口（scan 持有）

    // BAR 版面
    bar_desc bars[6] = {};
    uint32_t mem_bars = 0;      // 内存 BAR 个数（不含高 32 位槽）
    int      window_bar = -1;   // 第一个可用的内存 BAR；-1 = 无窗口
    uint64_t window_pa = 0;
    uint64_t window_bytes = 0;

    nvme::scan_result scan = {};

    bool has_window() const { return window_bar >= 0; }
};

/**
 * 在 PCIe 上找 Realtek Ethernet（class 02/00, vendor 0x10ec），枚举 BAR，
 * 选第一个可用的内存 BAR 作为寄存器窗口。
 *
 * 失败（没设备 / 扫描失败）返回 false 并已打日志；`out` 保持零值。
 * 返回 true **不**保证 `has_window()`：只有 I/O BAR 的板子也是合法结果
 * （探针会把它判 FAIL，实验/驱动只需看 has_window）。
 *
 * 调用方负责 `release_ecam()`。
 */
bool locate(init_platform& host, uint64_t xsdt_pa, device* out);

/// 释放 ECAM 映射并清零 `d`（幂等；`d == nullptr` 允许）。
void release_ecam(init_platform& host, device* d);

// ── 寄存器窗口 ───────────────────────────────────────────────────

/**
 * 已映射的寄存器窗口。
 *
 * `opened_mse` = 这次是我们临时打开了 PCI Command.Memory Space（固件留着
 * Command.MEM=0 时，例如关了 PXE 的机器），`close_window()` 会原样写回。
 */
struct window {
    volatile uint8_t* bar = nullptr;   // UC 映射后的窗口起点
    uint64_t map_base = 0;             // 映射起点（unmap 用）
    uint64_t bytes = 0;                // 窗口尺寸
    uint8_t  bar_index = 0;            // 实际用的 BAR 序号（日志用）
    bool     opened_mse = false;
};

/**
 * 映射寄存器窗口（UC），必要时临时置 Command.MEM。
 * 失败返回 false（原因已打日志），`w` 保持零值。
 */
bool open_window(init_platform& host, const device& d, window* w);

/// 解除映射并恢复 Command（只有我们开过才写回）。幂等。
void close_window(init_platform& host, const device& d, window* w);

} // namespace r8169
