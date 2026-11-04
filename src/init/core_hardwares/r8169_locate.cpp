/**
 * r8169_locate.cpp — 设备定位 + BAR 版面 + 寄存器窗口（实现）
 *
 * 代码来源：第一跳 r8169_probe.cpp 的匿名 namespace（2026-11-04 抽出，
 * 无行为变化）。抽出理由与契约见 r8169_locate.h 头注释。
 *
 * 纪律：
 *   · BAR 尺寸探测是唯一会写配置空间的地方，且返回前恢复 Command 原值；
 *   · 选窗只认 Linux 语义：`ffs(pci_select_bars(MEM)) - 1`；
 *   · 不触碰设备寄存器（开窗只做映射 + 必要时开 Command.MEM）。
 */
#include "init/core_hardwares/r8169/r8169_locate.h"

#include "init/core_hardwares/r8169/r8169_init_env.h"   /* init_platform */
#include "init/init_xsdt.h"                            /* g_init_xsdt_pbase */
#include "init/util/printk.h"                          /* init_printk */

namespace r8169 {

namespace {

// 返回内存 BAR（不含高 32 位槽）的个数；first_mem = 第一个「已分配且尺寸
// 探到」的内存 BAR 下标，-1 = 没有可用内存窗口。
uint32_t enumerate_bars(volatile uint8_t* cfg, bar_desc out[6], int* first_mem)
{
    const uint16_t cmd_saved = cfg_read16(cfg, 0x04);
    cfg_write16(cfg, 0x04, static_cast<uint16_t>(cmd_saved & ~0x7u));

    uint32_t n_mem = 0;
    *first_mem = -1;

    for (uint32_t i = 0; i < 6; ++i) {
        bar_desc& b = out[i];
        b.index      = static_cast<uint8_t>(i);
        b.upper_half = false;
        b.is_io      = false;
        b.is_64      = false;
        b.assigned   = false;
        b.pa         = 0;
        b.bytes      = 0;
        b.raw_hi     = 0;
        b.raw_mask_lo = 0;
        b.raw_mask_hi = 0;

        const uint32_t off  = 0x10u + i * 4u;
        b.raw_lo = cfg_read32(cfg, off);
        b.is_io  = (b.raw_lo & 0x1u) != 0;

        if (b.is_io) {
            // I/O BAR：低 2 位是类型位，mask 里不参与尺寸编码。
            b.pa = b.raw_lo & ~0x3u;
            cfg_write32(cfg, off, 0xFFFFFFFFu);
            const uint32_t mask = cfg_read32(cfg, off) & ~0x3u;
            cfg_write32(cfg, off, b.raw_lo);
            const uint32_t size = (~mask + 1u) & 0xFFFFu;   // I/O 空间 16 位
            b.bytes    = size;
            b.assigned = (b.pa != 0);
            continue;
        }

        b.is_64 = ((b.raw_lo >> 1) & 0x3u) == 0x2u;
        const bool has_hi = b.is_64 && (i < 5u);
        if (has_hi) b.raw_hi = cfg_read32(cfg, off + 4u);
        b.pa = static_cast<uint64_t>(b.raw_lo & ~0xFu) |
               (has_hi ? (static_cast<uint64_t>(b.raw_hi) << 32) : 0ull);

        cfg_write32(cfg, off, 0xFFFFFFFFu);
        if (has_hi) cfg_write32(cfg, off + 4u, 0xFFFFFFFFu);
        const uint32_t mask_lo = cfg_read32(cfg, off) & ~0xFu;
        const uint32_t mask_hi = has_hi ? cfg_read32(cfg, off + 4u) : 0u;
        cfg_write32(cfg, off, b.raw_lo);
        if (has_hi) cfg_write32(cfg, off + 4u, b.raw_hi);

        // 尺寸在**正确宽度**里算：32 位 BAR 的高 32 位视作全 1（未实现），
        // 若按 64 位取 ~mask 会把高半区算进来，得到一个天文数字
        // （QEMU rtl8139 mask=0xffffff00 → 误判 0xFFFFFFFF00000100）。
        uint64_t size = 0;
        if (has_hi) {
            const uint64_t mask = static_cast<uint64_t>(mask_lo) |
                                  (static_cast<uint64_t>(mask_hi) << 32);
            size = (~mask) + 1ull;
        } else if (mask_lo != 0xFFFFFFFFu) {
            size = static_cast<uint64_t>(~mask_lo) + 1ull;
        }
        // 合法尺寸 = 2 的幂；0 / 非 2 的幂 / 超过 16 MiB 一律当“没探到”，
        // 绝不用一个猜出来的长度去 map（会越界摸到隔壁设备）。
        b.bytes    = (size != 0 && (size & (size - 1ull)) == 0 &&
                      size <= (1ull << 24)) ? size : 0;
        if (b.bytes == 0) {
            // 留着 mask 原值：QEMU 的某些设备对全 1 写不回报可写位
            // （rl8139 实测 mask=0），真机上也可能遇到，日志要给证据。
            b.raw_mask_lo = mask_lo;
            b.raw_mask_hi = mask_hi;
        }
        b.assigned = (b.pa != 0);
        ++n_mem;

        if (*first_mem < 0 && b.assigned && b.bytes != 0) {
            *first_mem = static_cast<int>(i);
        }

        if (has_hi) {
            // 高 32 位槽不是独立 BAR：占位只为日志/后续遍历不串位。
            bar_desc& hi = out[i + 1];
            hi.index      = static_cast<uint8_t>(i + 1);
            hi.upper_half = true;
            hi.is_io      = false;
            hi.is_64      = false;
            hi.assigned   = false;
            hi.pa         = 0;
            hi.bytes      = 0;
            hi.raw_lo     = b.raw_hi;
            hi.raw_hi     = 0;
            hi.raw_mask_lo = 0;
            hi.raw_mask_hi = 0;
            ++i;
        }
    }

    cfg_write16(cfg, 0x04, cmd_saved);
    return n_mem;
}

} // namespace

bool locate(init_platform& host, uint64_t xsdt_pa, device* out)
{
    if (out == nullptr) return false;
    *out = device{};

    nvme::scan_result scan{};
    const nvme::pci_scan_filter filter = {
        0x02,        // base class: Network controller
        0x00,        // sub class: Ethernet
        0x10ec,      // vendor: Realtek
        0x10000,     // BAR0 探测失败兜底：仅当 BAR0 是内存 BAR 时才有意义
        "PCIe",      // 日志 tag（适配器再加 r8169: 前缀）
        // BAR0 探测失败也把设备交出来：RTL8168H 的 BAR0 是 256B I/O 窗口
        // （2026-11-04 实机实测：BAR0 报 I/O 类型位），寄存器窗口在第一个
        // 内存 BAR。扫描器不替我们选 BAR，这里自己枚举。
        true,        // keep_on_bar0_fail
    };

    if (!nvme::scan_pcie_class(host, xsdt_pa, filter, &scan)) {
        nvme::release_ecam(host, &scan);
        return false;
    }

    nvme::pci_device_info& dev = scan.devices[0];
    volatile uint8_t* cfg = dev.config;

    out->vendor        = cfg_read16(cfg, 0x00);
    out->device_id     = cfg_read16(cfg, 0x02);
    out->cmd           = cfg_read16(cfg, 0x04);
    out->status        = cfg_read16(cfg, 0x06);
    const uint32_t class_rev = cfg_read32(cfg, 0x08);
    out->revision      = static_cast<uint8_t>(class_rev & 0xFFu);
    out->class_sub     = static_cast<uint8_t>((class_rev >> 16) & 0xFFu);
    out->class_base    = static_cast<uint8_t>((class_rev >> 24) & 0xFFu);
    out->subsys_vendor = cfg_read16(cfg, 0x2C);
    out->subsys_device = cfg_read16(cfg, 0x2E);
    out->bus           = dev.location.bus;
    out->dev           = dev.location.device;
    out->fn            = dev.location.function;
    out->config        = cfg;
    out->scan          = scan;

    // BAR 整表枚举 + 选寄存器窗口
    int first_mem = -1;
    out->mem_bars = enumerate_bars(cfg, out->bars, &first_mem);
    if (first_mem >= 0) {
        const bar_desc& win = out->bars[static_cast<uint32_t>(first_mem)];
        out->window_bar   = first_mem;
        out->window_pa    = win.pa;
        out->window_bytes = win.bytes;
    }
    return true;
}

void release_ecam(init_platform& host, device* d)
{
    if (d == nullptr) return;
    nvme::release_ecam(host, &d->scan);
    d->config = nullptr;
}

bool open_window(init_platform& host, const device& d, window* w)
{
    if (w == nullptr) return false;
    *w = window{};
    if (!d.has_window() || d.config == nullptr) return false;

    // 固件可能把 Command.MEM 关了（关 PXE 的机器实测 Command=0x0000）：
    // 读窗口前必须自己打开，收尾无条件写回原值。
    const bool need_mse = (d.cmd & 0x0002u) == 0;
    if (need_mse) {
        cfg_write16(d.config, 0x04, static_cast<uint16_t>(d.cmd | 0x0002u));
    }

    uint64_t map_base = 0;
    auto* bar_va = reinterpret_cast<volatile uint8_t*>(
        uintptr_t(host.map_region(d.window_pa, d.window_bytes, &map_base)));
    if (bar_va == nullptr) {
        if (need_mse) cfg_write16(d.config, 0x04, d.cmd);
        init_printk("r8169: open_window: map BAR%d pa=0x%lx bytes=0x%lx failed",
                    static_cast<int>(d.window_bar),
                    static_cast<unsigned long>(d.window_pa),
                    static_cast<unsigned long>(d.window_bytes));
        return false;
    }

    w->bar          = bar_va;
    w->map_base     = map_base;
    w->bytes        = d.window_bytes;
    w->bar_index    = static_cast<uint8_t>(d.window_bar);
    w->opened_mse   = need_mse;
    return true;
}

void close_window(init_platform& host, const device& d, window* w)
{
    if (w == nullptr || w->bar == nullptr) return;
    host.unmap_region(w->map_base);
    if (w->opened_mse && d.config != nullptr) {
        cfg_write16(d.config, 0x04, d.cmd);
    }
    *w = window{};
}

} // namespace r8169
