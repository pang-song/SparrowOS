/**
 * pcie_config.cpp —— ECAM 配置空间只读访问器实现
 *
 * 布局公式与 NVMe_init_thread.cpp 的第二遍扫描保持一致：
 *   cfg_va = node.vbase()
 *          + (bus - node.start_bus) * 32 * 8 * 0x1000
 *          + dev * 8 * 0x1000
 *          + func * 0x1000
 *
 * 纪律：
 *   · 读为主；写入口按用途分家，禁止互相借用：
 *       `write32`     —— 只给 BAR 大小探测（`lspci -B` 显式确认分支）；
 *       `write16`     —— 只给 Command 与 MSI/MSI-X Message Control 的
 *                        Enable/FunctionMask 开关，以及 PCIe Device Control
 *                        的 MaxReadReq[14:12]（2026-12-02 设计方拍板：
 *                        `pcie_set_readrq(4096)` 的性能对齐）；
 *       `write_msi32/16` —— 只给已解析出的 MSI 能力结构体里的
 *                        Message Address / Data（及 per-vector Mask），
 *                        调用前必须已静默投递；
 *   · 32 位 MMIO 唯一原语：read16/read8 也从 read32 提取；
 *   · 不做缓存：MCFG 节点只在启动期构建，运行期只读。
 */
#include "abi/base_types.h"
#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/PCIe/parsed.h"

namespace pcie_cfg {
namespace {

constexpr u32 kFuncStride = 0x1000;                 // 每个 function 4KB
constexpr u32 kDevStride  = 8 * kFuncStride;        // 每个 device 8 个 function
constexpr u32 kBusStride  = 32 * kDevStride;        // 每个 bus 32 个 device

inline u64 node_offset(u8 bus, u8 dev, u8 func,
                            u8 start_bus)
{
    return (u64)(bus - start_bus) * kBusStride
         + (u64)dev * kDevStride
         + (u64)func * kFuncStride;
}

inline u32 mmio_read32(vaddr_t va)
{
    // ECAM 只保证 32 位访问；不要改成 16/8 位解引用。
    return *(volatile u32*)va;
}

}  // namespace

bool lookup(const bdf_t& bdf, u64* out_cfg_va)
{
    if (out_cfg_va == nullptr || global_container == nullptr)
        return false;

    for (auto it = global_container->begin(); it != global_container->end(); ++it) {
        const ecam_node_t& node = *it;
        if (node.seg_group_number != bdf.seg)
            continue;
        if (bdf.bus < node.start_bus_num ||
            (u16)bdf.bus >= (u16)node.start_bus_num + node.bus_count)
            continue;
        if (bdf.dev > 31 || bdf.func > 7)
            return false;

        *out_cfg_va = node.vminterval.vbase()
                    + node_offset(bdf.bus, bdf.dev, bdf.func, node.start_bus_num);
        return true;
    }
    return false;
}

u32 read32(const bdf_t& bdf, u16 off)
{
    if (off > 0xFFC)
        return 0xFFFFFFFFu;

    vaddr_t va = 0;
    if (!lookup(bdf, &va))
        return 0xFFFFFFFFu;

    // 配置空间访问要求 4 字节对齐：向下对齐后读取，再按字节偏移截取。
    const u16 aligned = (u16)(off & ~0x3u);
    const u32 raw = mmio_read32(va + aligned);
    const u32 shift = (u32)(off & 0x3u) * 8u;
    if (shift == 0)
        return raw;
    // 未对齐的 16/32 位读取：把 32 位窗口右移；调用方若需要跨 dword 的
    // 宽值，应自己用 aligned 读取拼接（诊断命令只做 8/16 位提取）。
    return raw >> shift;
}

u16 read16(const bdf_t& bdf, u16 off)
{
    // 16 位值可能跨 32 位边界：分别从两个 dword 拼接，保证语义正确。
    const u16 lo = (u16)read32(bdf, off);
    const u16 hi = (u16)read32(bdf, (u16)(off + 1));
    return (u16)(lo | (hi << 8));
}

u8 read8(const bdf_t& bdf, u16 off)
{
    return (u8)read32(bdf, off);
}

bool present(const bdf_t& bdf)
{
    return read16(bdf, 0x00) != 0xFFFFu;
}

bool write32(const bdf_t& bdf, u16 off, u32 value)
{
    if ((off & 0x3u) != 0 || off > 0xFFC)
        return false;

    vaddr_t va = 0;
    if (!lookup(bdf, &va))
        return false;

    *(volatile u32*)(va + off) = value;
    return true;
}

bool write16(const bdf_t& bdf, u16 off, u16 value)
{
    if ((off & 0x1u) != 0 || off > 0xFFE)
        return false;

    vaddr_t va = 0;
    if (!lookup(bdf, &va))
        return false;

    const u16 aligned = (u16)(off & ~0x3u);
    volatile u32* p = (volatile u32*)(va + aligned);
    u32 raw = *p;
    const u32 shift = (u32)(off & 0x3u) * 8u;
    raw &= ~(0xFFFFu << shift);
    raw |= ((u32)value) << shift;
    *p = raw;
    return true;
}

bool write_msi32(const bdf_t& bdf, u16 off, u32 value)
{
    // 与 write32 同形状，但不共享实现：两处失败都被当成普通 false 返回，
    // 混用会让「这次写是探测 BAR 还是编程 MSI」在调用点读不出来。
    if ((off & 0x3u) != 0 || off > 0xFFC)
        return false;

    vaddr_t va = 0;
    if (!lookup(bdf, &va))
        return false;

    *(volatile u32*)(va + off) = value;
    return true;
}

bool write_msi16(const bdf_t& bdf, u16 off, u16 value)
{
    // Message Data 在 64 位地址布局里是 +12（4 对齐），32 位布局里是 +8；
    // 规范只保证 2 对齐，故沿用 write16 的 RMW 形状，不假设 4 对齐。
    if ((off & 0x1u) != 0 || off > 0xFFE)
        return false;

    vaddr_t va = 0;
    if (!lookup(bdf, &va))
        return false;

    const u16 aligned = (u16)(off & ~0x3u);
    volatile u32* p = (volatile u32*)(va + aligned);
    u32 raw = *p;
    const u32 shift = (u32)(off & 0x3u) * 8u;
    raw &= ~(0xFFFFu << shift);
    raw |= ((u32)value) << shift;
    *p = raw;
    return true;
}

bool snapshot(const bdf_t& bdf, u8* out, u32 len)
{
    if (out == nullptr || len == 0 || len > 0x1000 || (len & 0x3u) != 0)
        return false;

    vaddr_t va = 0;
    if (!lookup(bdf, &va))
        return false;

    for (u32 off = 0; off < len; off += 4) {
        const u32 dword = mmio_read32(va + off);
        out[off + 0] = (u8)(dword & 0xFF);
        out[off + 1] = (u8)((dword >> 8) & 0xFF);
        out[off + 2] = (u8)((dword >> 16) & 0xFF);
        out[off + 3] = (u8)((dword >> 24) & 0xFF);
    }
    return true;
}

void enumerate(visit_fn fn, void* ud)
{
    if (fn == nullptr || global_container == nullptr)
        return;

    for (auto it = global_container->begin(); it != global_container->end(); ++it) {
        const ecam_node_t& node = *it;
        const vaddr_t vbase = node.vminterval.vbase();
        if (vbase == 0)
            continue;

        for (u16 b = node.start_bus_num;
             b < (u16)(node.start_bus_num + node.bus_count); ++b)
        {
            const u8 bus = (u8)b;
            for (u8 dev = 0; dev < 32; ++dev) {
                for (u8 func = 0; func < 8; ++func) {
                    const vaddr_t cfg = vbase
                        + node_offset(bus, dev, func, node.start_bus_num);
                    const u16 vendor = (u16)mmio_read32(cfg);

                    if (vendor == 0xFFFFu) {
                        if (func == 0)
                            break;          // 整设备不存在
                        continue;           // 多功能设备的空洞
                    }

                    bdf_t bdf{ node.seg_group_number, bus, dev, func };
                    fn(bdf, ud);

                    const u8 hdr = (u8)(mmio_read32(cfg + 0x0C) >> 16);
                    if ((hdr & PCI_HEADER_TYPE_MULTIFUNC) == 0 && func == 0)
                        break;              // 单功能设备
                }
            }
        }
    }
}

}  // namespace pcie_cfg
