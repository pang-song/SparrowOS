/**
 * pcie_type0_bars_test.cpp —— BAR 版面探测的宿主验收
 *
 * 假 ECAM 是一个「设备模型」：写全 1 到 BAR 槽返回预置 mask，其它写原样
 * 保存。通过 detail::probe_with_ops 注入，公开 API `probe(ecam, out)` 的
 * 直接 MMIO 包装不在宿主上执行。
 *
 * 覆盖：I/O BAR / 32 位内存 BAR / 64 位内存 BAR（含高半槽）/ 未实现槽 /
 *       未分配基址 / 非 type-0 拒绝 / Command 恢复失败 / 探测期间解码位为 0。
 */
#include "arch/x86_64/PCIe/pcie_type0_bars.h"

#include <cstdio>
#include <cstring>

namespace {

struct fake_dev {
    uint32_t reg[0x1000 / 4]{};
    uint32_t bar_mask[6]{};
    uint16_t command_during_scan{0xFFFF};
    bool     command_restore_broken{false};
    uint32_t slot_reads{0};
};

uint32_t bar_off_index(uint16_t off)
{
    if (off < 0x10 || off >= 0x28 || (off & 0x3u) != 0)
        return 0xFFFFFFFFu;
    return (uint32_t)((off - 0x10) / 4);
}

uint32_t fake_read32(void* ctx, uint16_t off)
{
    fake_dev* d = (fake_dev*)ctx;
    return d->reg[off / 4];
}

void fake_write32(void* ctx, uint16_t off, uint32_t value)
{
    fake_dev* d = (fake_dev*)ctx;

    if (off == 0x04) {
        uint32_t& r = d->reg[off / 4];
        if (d->command_restore_broken && (value & 0x0007u) != 0) {
            // 模拟「恢复失败」：硬件拒绝把解码/DMA 位重新打开
            return;
        }
        r = value;
        return;
    }

    const uint32_t idx = bar_off_index(off);
    if (idx != 0xFFFFFFFFu) {
        if (d->command_during_scan == 0xFFFFu)
            d->command_during_scan = (uint16_t)d->reg[0x04 / 4];
        if (value == 0xFFFFFFFFu) {
            d->reg[off / 4] = d->bar_mask[idx];
        } else {
            d->reg[off / 4] = value;
        }
        ++d->slot_reads;
        return;
    }

    d->reg[off / 4] = value;
}

int g_failures = 0;

void expect(bool cond, const char* what)
{
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

void expect_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got != want) {
        std::printf("FAIL: %s (got 0x%llx, want 0x%llx)\n", what,
                    (unsigned long long)got, (unsigned long long)want);
        ++g_failures;
    }
}

void set_cmd(fake_dev& d, uint16_t cmd)
{
    d.reg[0x04 / 4] = (uint32_t)cmd;
}

void set_hdr(fake_dev& d, uint8_t hdr)
{
    d.reg[0x0C / 4] = (uint32_t)hdr << 16;
}

void set_bar(fake_dev& d, uint8_t idx, uint32_t raw, uint32_t mask)
{
    d.reg[(0x10 / 4) + idx] = raw;
    d.bar_mask[idx] = mask;
}

pcie_type0::result run(fake_dev& d, loc_code_t* rc)
{
    pcie_type0::detail::ecam_ops ops{ &d, fake_read32, fake_write32 };
    pcie_type0::result r{};
    *rc = pcie_type0::detail::probe_with_ops(ops, &r);
    return r;
}

// ── 案例 1：r8169 形状（I/O BAR0 + 32 位内存 BAR2 + 64 位内存 BAR4） ──
void case_r8169_shape()
{
    fake_dev d{};
    set_hdr(d, 0x00);
    set_cmd(d, 0x0407);
    set_bar(d, 0, 0x0000C001u, 0xFFFFFF00u);   // I/O, 256 B
    set_bar(d, 1, 0x00000000u, 0x00000000u);   // 未实现
    set_bar(d, 2, 0xFEBC0000u, 0xFFFFF000u);   // mem32, 4 KiB, 无预取
    set_bar(d, 3, 0x00000000u, 0x00000000u);   // 未实现
    set_bar(d, 4, 0xFE00000Cu, 0xFFFFC000u);   // mem64 预取, 16 KiB
    set_bar(d, 5, 0x00000001u, 0xFFFFFFFFu);   // 64 位高半槽

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc == 0, "case1: probe returns 0");
    expect_u64(r.command_before, 0x0407, "case1: command_before");
    expect_u64(r.command_after, 0x0407, "case1: command_after");
    expect_u64(r.header_type, 0, "case1: header type");
    expect_u64(r.count, 6, "case1: count");
    expect_u64(r.mem_count, 2, "case1: mem_count");
    expect_u64((uint64_t)r.first_mem, 2, "case1: first_mem");

    expect(r.bars[0].kind == pcie_type0::bar_kind::io, "case1: bar0 is io");
    expect(r.bars[0].valid && r.bars[0].assigned, "case1: bar0 valid/assigned");
    expect_u64(r.bars[0].base, 0xC000, "case1: bar0 base");
    expect_u64(r.bars[0].size, 0x100, "case1: bar0 size");

    expect(r.bars[1].kind == pcie_type0::bar_kind::unused, "case1: bar1 unused");
    expect(!r.bars[1].valid, "case1: bar1 invalid");

    expect(r.bars[2].kind == pcie_type0::bar_kind::mem32, "case1: bar2 mem32");
    expect(!r.bars[2].prefetchable, "case1: bar2 not prefetchable");
    expect_u64(r.bars[2].base, 0xFEBC0000ull, "case1: bar2 base");
    expect_u64(r.bars[2].size, 0x1000, "case1: bar2 size");
    expect_u64(r.bars[2].raw_lo, 0xFEBC0000ull, "case1: bar2 evidence raw");
    expect_u64(r.bars[2].mask_lo, 0xFFFFF000ull, "case1: bar2 evidence mask");

    expect(r.bars[3].kind == pcie_type0::bar_kind::unused, "case1: bar3 unused");

    expect(r.bars[4].kind == pcie_type0::bar_kind::mem64, "case1: bar4 mem64");
    expect(r.bars[4].prefetchable, "case1: bar4 prefetchable");
    expect_u64(r.bars[4].base, 0x1FE000000ull, "case1: bar4 base (hi|lo)");
    expect_u64(r.bars[4].size, 0x4000, "case1: bar4 size");
    expect_u64(r.bars[4].raw_hi, 0x1ull, "case1: bar4 raw_hi");
    expect_u64(r.bars[4].mask_hi, 0xFFFFFFFFull, "case1: bar4 mask_hi");

    expect(r.bars[5].kind == pcie_type0::bar_kind::upper_half, "case1: bar5 upper_half");
    expect(!r.bars[5].valid, "case1: bar5 never valid");
    expect(r.bars[5].assigned, "case1: bar5 assigned follows hi!=0");
    expect_u64(r.bars[5].raw_hi, 0x1ull, "case1: bar5 raw_hi");

    // 契约：探测期间 Command 的 IO/MEM/BusMaster 必须是 0
    expect((d.command_during_scan & 0x0007u) == 0, "case1: decode bits cleared during scan");
    expect(d.reg[0x04 / 4] == 0x0407u, "case1: command restored in device model");
}

// ── 案例 2：BAR 全未实现（mask 全 0） ──
void case_all_unimplemented()
{
    fake_dev d{};
    set_hdr(d, 0x00);
    set_cmd(d, 0x0010);
    for (uint8_t i = 0; i < 6; ++i)
        set_bar(d, i, 0, 0);

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc == 0, "case2: probe returns 0");
    expect_u64(r.mem_count, 0, "case2: mem_count");
    expect_u64((uint64_t)r.first_mem, (uint64_t)-1, "case2: first_mem = -1");
    for (uint8_t i = 0; i < 6; ++i) {
        expect(r.bars[i].kind == pcie_type0::bar_kind::unused, "case2: all unused");
        expect(r.bars[i].size == 0, "case2: all size 0");
    }
}

// ── 案例 3：合法尺寸但基址未分配 → valid 但 assigned=false ──
void case_unassigned_mem32()
{
    fake_dev d{};
    set_hdr(d, 0x00);
    set_cmd(d, 0x0002);                        // MEM 已开
    set_bar(d, 0, 0x00000000u, 0xFFFF0000u);   // mem32, 64 KiB, base 0
    set_bar(d, 1, 0x00000000u, 0x00000000u);

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc == 0, "case3: probe returns 0");
    expect(r.bars[0].valid, "case3: size is legal");
    expect(!r.bars[0].assigned, "case3: base 0 => not assigned");
    expect_u64(r.bars[0].size, 0x10000, "case3: size");
    expect_u64((uint64_t)r.first_mem, (uint64_t)-1, "case3: unassigned not chosen");
    expect(d.command_during_scan == 0, "case3: decode already off");
}

// ── 案例 4：非 type-0 头 → 拒绝 ──
void case_wrong_header()
{
    fake_dev d{};
    set_hdr(d, 0x01);                          // PCI-PCI 桥
    set_cmd(d, 0x0407);
    set_bar(d, 0, 0x0000C001u, 0xFFFFFF00u);

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc != 0, "case4: rejected");
    expect_u64(r.header_type, 1, "case4: header evidence kept");
    expect_u64(r.command_before, 0, "case4: no command touched on early reject");
    // 早退不读写 BAR
    expect(d.slot_reads == 0, "case4: bars untouched");
}

// ── 案例 5：Command 恢复失败 → 返回 SRC_LOC ──
void case_command_restore_failed()
{
    fake_dev d{};
    set_hdr(d, 0x00);
    set_cmd(d, 0x0407);
    set_bar(d, 0, 0xFEBC0000u, 0xFFFFF000u);
    d.command_restore_broken = true;

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc != 0, "case5: restore failure surfaces");
    expect(r.command_after != r.command_before, "case5: evidence mismatch kept");
}

// ── 案例 6：非法 mask（稀疏可写位）→ valid=false ──
void case_sparse_mask()
{
    fake_dev d{};
    set_hdr(d, 0x00);
    set_cmd(d, 0x0002);
    set_bar(d, 0, 0xFEBC0000u, 0xF0FFF000u);   // 非法：中间有 0
    set_bar(d, 1, 0x00000000u, 0x00000000u);

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc == 0, "case6: probe returns 0");
    expect(!r.bars[0].valid, "case6: sparse mask rejected");
    expect_u64(r.bars[0].size, 0, "case6: size 0 on illegal mask");
    expect_u64(r.bars[0].mask_lo, 0xF0FFF000ull, "case6: mask evidence kept");
}

// ── 案例 7：超过 16 MiB 的合法 2 的幂 → valid=false ──
void case_oversized()
{
    fake_dev d{};
    set_hdr(d, 0x00);
    set_cmd(d, 0x0002);
    set_bar(d, 0, 0x01000000u, 0xFF000000u);   // 16 MiB 合法边界？0xFF000000 => 16 MiB
    set_bar(d, 1, 0x02000000u, 0xFE000000u);   // 32 MiB -> 拒绝
    set_bar(d, 2, 0x00000000u, 0x00000000u);

    loc_code_t rc = 0;
    const pcie_type0::result r = run(d, &rc);

    expect(rc == 0, "case7: probe returns 0");
    expect(r.bars[0].valid, "case7: 16 MiB accepted");
    expect_u64(r.bars[0].size, 16ull * 1024 * 1024, "case7: 16 MiB size");
    expect(!r.bars[1].valid, "case7: 32 MiB rejected");
}

}  // namespace

int main()
{
    case_r8169_shape();
    case_all_unimplemented();
    case_unassigned_mem32();
    case_wrong_header();
    case_command_restore_failed();
    case_sparse_mask();
    case_oversized();

    if (g_failures == 0) {
        std::printf("pcie_type0_bars_test: all cases passed\n");
        return 0;
    }
    std::printf("pcie_type0_bars_test: %d failure(s)\n", g_failures);
    return 1;
}
