/**
 * pcie_type0_bars.cpp —— type-0 BAR 版面探测实现
 *
 * 访问原语一律 32 位 MMIO：ECAM 不保证 8/16 位访问（与 pcie_config.cpp 同一
 * 纪律），16 位的 Command 通过 RMW dword 完成。
 *
 * Command 的高 16 位是 Status，其中部分位是 W1C。RMW 时**不把读到的 Status
 * 原样写回**，而是把高 16 位写 0：写 0 不会触发 W1C，也不会改变 RO 位，
 * 比「原样回写」更安全。代价是探测期间可能保留少量状态位——探测不依赖它们。
 *
 * 内核路径与宿主测试共用 `detail::probe_with_ops`：内核传直接 MMIO 的
 * ops，测试传假设备模型。公开 API 仍是 `probe(ecam, out)`。
 */
#include "abi/base_types.h"
#include "arch/x86_64/PCIe/pcie_type0_bars.h"

namespace pcie_type0 {
namespace {

constexpr u16 kCmdRegOff      = 0x04;
constexpr u16 kHdrTypeOff     = 0x0C;
constexpr u16 kBar0Off        = 0x10;
constexpr u16 kCmdDecodeMask  = 0x0007u;   // IO | MEM | BusMaster
constexpr u64 kMaxBarSize     = 16ull * 1024 * 1024;   // 16 MiB

struct cursor {
    const detail::ecam_ops* ops;

    u32 read(u16 off) const { return ops->read32(ops->ctx, off); }
    void write(u16 off, u32 v) const { ops->write32(ops->ctx, off, v); }

    u16 command() const { return (u16)read(kCmdRegOff); }
    void command(u16 v) const
    {
        // 高 16 位（Status）写 0：见文件头注释，避免 W1C 位被误触发。
        write(kCmdRegOff, (u32)v);
    }
};

/// 从 mask 求尺寸：只有「低位连续 0、其余全 1」的 mask 才是合法 BAR。
/// writable 是去掉类型/对齐位后的可写位图；width 是该 BAR 的地址宽度
/// （32 或 64），补码必须在对应宽度内取，否则 32 位 mask 会算出天文数字。
bool size_from_writable(u64 writable, unsigned width, u64* out_size)
{
    if (writable == 0) {
        *out_size = 0;
        return false;
    }
    const u64 width_mask = (width >= 64) ? ~0ull : ((1ull << width) - 1);
    const u64 size = ((~writable) & width_mask) + 1;
    *out_size = size;
    return size != 0 && (size & (size - 1)) == 0;
}

/// 写全 1 读 mask，再把原值写回。raw 由调用方先读好传入。
u32 probe_slot(const cursor& c, u8 index, u32 raw)
{
    const u16 off = (u16)(kBar0Off + 4u * index);
    c.write(off, 0xFFFFFFFFu);
    const u32 mask = c.read(off);
    c.write(off, raw);
    return mask;
}

void finish_mem32(bar_probe& b)
{
    const u32 writable = b.mask_lo & ~0x0000000Fu;
    b.kind = bar_kind::mem32;
    b.prefetchable = (b.raw_lo & 0x8u) != 0;
    b.base = (u64)(b.raw_lo & ~0x0000000Fu);
    b.assigned = b.base != 0;

    u64 size = 0;
    const bool power_of_two = size_from_writable(writable, 32, &size);
    b.size = power_of_two ? size : 0;
    b.valid = power_of_two && size <= kMaxBarSize;
}

void finish_mem64(bar_probe& b)
{
    const u64 writable = ((u64)b.mask_hi << 32)
                            | (u64)(b.mask_lo & ~0x0000000Fu);
    b.kind = bar_kind::mem64;
    b.prefetchable = (b.raw_lo & 0x8u) != 0;
    b.base = ((u64)b.raw_hi << 32) | (u64)(b.raw_lo & ~0x0000000Fu);
    b.assigned = b.base != 0;

    u64 size = 0;
    const bool power_of_two = size_from_writable(writable, 64, &size);
    b.size = power_of_two ? size : 0;
    b.valid = power_of_two && size <= kMaxBarSize;
}

void finish_io(bar_probe& b)
{
    const u32 writable = b.mask_lo & ~0x00000003u;
    b.kind = bar_kind::io;
    b.prefetchable = false;
    b.base = (u64)(b.raw_lo & ~0x00000003u);
    b.assigned = b.base != 0;

    u64 size = 0;
    const bool power_of_two = size_from_writable(writable, 32, &size);
    b.size = power_of_two ? size : 0;
    b.valid = power_of_two && size <= kMaxBarSize;
}

}  // namespace

namespace detail {

loc_code_t probe_with_ops(const ecam_ops& ops, result* out)
{
    if (ops.read32 == nullptr || ops.write32 == nullptr || out == nullptr)
        return SRC_LOC();

    const cursor c{ &ops };

    *out = result{};
    out->count = 6;
    out->first_mem = -1;

    // 1. Header Type：低 7 位必须为 0（type-0 endpoint）。
    const u8 header = (u8)(c.read(kHdrTypeOff) >> 16);
    out->header_type = header;
    if ((header & 0x7Fu) != 0)
        return SRC_LOC();

    // 2. 先关解码与 DMA，再动 BAR。
    out->command_before = c.command();
    const u16 quiet = (u16)(out->command_before & ~kCmdDecodeMask);
    if (quiet != out->command_before)
        c.command(quiet);

    // 3. 逐槽探测。64 位 BAR 会吃掉相邻的高半槽。
    for (u8 i = 0; i < 6; ) {
        bar_probe& b = out->bars[i];
        b.index = i;
        b.raw_lo = c.read((u16)(kBar0Off + 4u * i));

        if ((b.raw_lo & 0x1u) != 0) {
            // I/O 空间 BAR
            b.mask_lo = probe_slot(c, i, b.raw_lo);
            if (b.mask_lo == 0)
                b.kind = bar_kind::unused;
            else
                finish_io(b);                     // I/O 不参与 first_mem
            ++i;
            continue;
        }

        const u32 mem_type = (b.raw_lo >> 1) & 0x3u;
        b.mask_lo = probe_slot(c, i, b.raw_lo);

        if (b.mask_lo == 0) {
            // 未实现：写全 1 没有可写位；不必再看类型。
            b.kind = bar_kind::unused;
            ++i;
            continue;
        }

        if (mem_type == 0x2u) {
            // 64 位内存 BAR：高槽只作占位，独立探测它的 mask 以拼出完整尺寸。
            b.raw_hi = 0;
            b.mask_hi = 0;
            if (i + 1 < 6) {
                bar_probe& h = out->bars[i + 1];
                h.index   = (u8)(i + 1);
                h.raw_hi  = c.read((u16)(kBar0Off + 4u * (i + 1)));
                h.mask_hi = probe_slot(c, (u8)(i + 1), h.raw_hi);
                h.kind     = bar_kind::upper_half;
                h.valid    = false;               // 高半槽不是独立 BAR
                h.assigned = h.raw_hi != 0;
                h.raw_lo   = 0;
                h.mask_lo  = 0;

                b.raw_hi  = h.raw_hi;
                b.mask_hi = h.mask_hi;
            }
            finish_mem64(b);
            ++out->mem_count;
            if (b.valid && b.assigned && out->first_mem < 0)
                out->first_mem = (i8)i;
            i = (u8)(i + 2);
            continue;
        }

        // 32 位内存 BAR（type 1/3 是保留编码，按 32 位处理，valid 自然为假）
        finish_mem32(b);
        ++out->mem_count;
        if (b.valid && b.assigned && out->first_mem < 0)
            out->first_mem = (i8)i;
        ++i;
    }

    // 4. 恢复 Command 并回读确认。
    c.command(out->command_before);
    out->command_after = c.command();
    if (out->command_after != out->command_before)
        return SRC_LOC();

    return 0;
}

}  // namespace detail

namespace {

u32 direct_read32(void* ctx, u16 off)
{
    return *(volatile u32*)((volatile u8*)ctx + off);
}

void direct_write32(void* ctx, u16 off, u32 value)
{
    *(volatile u32*)((volatile u8*)ctx + off) = value;
}

}  // namespace

loc_code_t probe(volatile u8* ecam, result* out)
{
    if (ecam == nullptr)
        return SRC_LOC();

    const detail::ecam_ops ops{ (void*)ecam, direct_read32, direct_write32 };
    return detail::probe_with_ops(ops, out);
}

}  // namespace pcie_type0
