/**
 * r8169_kernel_locate.cpp — kernel.elf 侧定位 + BAR 窗口
 *
 * 顺序（契约，见 Docs/r8169/kshell_r8169_command_draft.md §3 ①~③）：
 *   1. pcie_cfg 读身份并确认功能存在；
 *   2. pcie_cfg::lookup 拿该 function 的 4 KiB ECAM 页；
 *   3. pcie_type0::probe 探测 BAR 版面（内部先关 IO/MEM/BusMaster，返回前恢复）；
 *   4. 选第一个 valid && assigned 的内存 BAR，用平台 map_mmio 开 UC 窗口。
 *
 * 本文件不判断芯片型号，也不碰 reset/PHY/DMA：那是命令编排层的事。
 */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_locate.h"

namespace r8169 {
namespace kernel {
namespace {

constexpr uint16_t kOffVendor    = 0x00;
constexpr uint16_t kOffDevice    = 0x02;
constexpr uint16_t kOffCommand   = 0x04;
constexpr uint16_t kOffStatus    = 0x06;
constexpr uint16_t kOffRevision  = 0x08;
constexpr uint16_t kOffProgIf    = 0x09;
constexpr uint16_t kOffSubClass  = 0x0A;
constexpr uint16_t kOffBaseClass = 0x0B;
constexpr uint16_t kOffSubsysVen = 0x2C;
constexpr uint16_t kOffSubsysDev = 0x2E;
constexpr uint16_t kCmdMemorySpace = 0x0002u;

/// 把 locate 临时打开的 MEM 解码写回原值（早退/释放共用；幂等）。
void restore_command(const pcie_cfg::bdf_t& bdf, kernel_device* d)
{
    if (d == nullptr || !d->opened_mse)
        return;
    (void)pcie_cfg::write16(bdf, kOffCommand, d->command);
    d->opened_mse = false;
}

const char* bar_kind_name(pcie_type0::bar_kind kind)
{
    switch (kind) {
    case pcie_type0::bar_kind::io:         return "io";
    case pcie_type0::bar_kind::mem32:      return "mem32";
    case pcie_type0::bar_kind::mem64:      return "mem64";
    case pcie_type0::bar_kind::upper_half: return "upper";
    case pcie_type0::bar_kind::unused:
    default:                               return "unused";
    }
}

/**
 * 在 capability 链里找 PCI Express capability（ID 0x10）；找不到返回 0。
 * 遍历上限 48 跳，与 MSI-X 解码同一口径。
 */
uint8_t find_pcie_cap(const pcie_cfg::bdf_t& bdf, uint16_t status)
{
    if ((status & 0x0010u) == 0)          // Status[4] = Capabilities List
        return 0;

    uint8_t ptr = static_cast<uint8_t>(pcie_cfg::read8(bdf, 0x34) & 0xFCu);
    for (uint32_t hop = 0; ptr != 0 && hop < 48u; ++hop) {
        if (pcie_cfg::read8(bdf, ptr) == 0x10u)
            return ptr;
        ptr = static_cast<uint8_t>(
            pcie_cfg::read8(bdf, static_cast<uint16_t>(ptr + 1u)) & 0xFCu);
    }
    return 0;
}

/**
 * PCIe Device Control：读原值 → 把 MaxReadReq 设成 4096 B → 回读确认。
 *
 * 为什么必须设（2026-11-23，真机取证后的裁定）：
 *   1. `tx_start()` 把 `MaxTxPacketSize`(0xec) 写成 `EarlySize=0x27`
 *      (= 4992 B)。这是 **early transmit 阈值**：MAC 在整帧取完前就开始发，
 *      9K 帧因此永远站在欠载窗口边上（8168B 手册：`TxUndrn` "only possible
 *      on jumbo frames"）。
 *   2. 窗口有多宽由 PCIe 读请求能力决定。Linux 在 `rtl_jumbo_config()` 里
 *      **无条件** `pcie_set_readrq(4096)`（r8169_main.c:2627-2659），
 *      而本驱动此前从不碰 DevCtl —— 真机实测停在 **512 B**（DevCtl[14:12]=2）。
 *   3. 真机现象与机制吻合：9K 压测里每个窗口只发出十几帧就卡死，接收端 NIC
 *      记到大量 CRC 错（坏 FCS = 帧被中途截断），而发送侧 MAC 的
 *      `tx_err/tx_abt/tx_undrn` 全为 0 —— 数据供不上，MAC 悄悄放弃。
 *      同一台机上 Linux（READRQ=4096、0xec 同为 0x27）9K 双向正常。
 *   所以这里按 Linux 的取值把 MaxReadReq 提到 4096 B；MaxPayload 保持
 *   设备/固件协商值不动（Linux 也是 128 B，动它要和上游链路一起谈）。
 *
 * 位置：`Command.Memory` 打开之前、BAR probe 之前 —— 只碰 config space。
 * 该字段是 PCIe 层设置，跨 MAC 复位保持，设一次即可；重复调用幂等
 * （已等于 4096 时不再写）。
 *
 * 边界：init.elf 侧实验路径暂不设（本轮的压测走 kernel 侧 `online`）；
 * 若要统一，另立一笔，不在这个 commit 里顺手扩散。
 */
void setup_pcie_devctl(platform& plat, const pcie_cfg::bdf_t& bdf, uint16_t status,
                       uint8_t* cap_out)
{
    const uint8_t cap = find_pcie_cap(bdf, status);
    if (cap_out != nullptr) *cap_out = cap;
    if (cap == 0) {
        plat.log(log_level::info,
                 "locate: pcie: no PCIe capability in chain (status=0x%04x)",
                 static_cast<unsigned>(status));
        return;
    }

    const uint16_t devctl_off = static_cast<uint16_t>(cap + 0x08u);
    const uint32_t devcap = pcie_cfg::read32(bdf, static_cast<uint16_t>(cap + 0x04u));
    const uint16_t devsta = pcie_cfg::read16(bdf, static_cast<uint16_t>(cap + 0x0au));
    const uint16_t before = pcie_cfg::read16(bdf, devctl_off);

    // MaxReadReq 编码：128 B << n（n=5 → 4096 B），与 Linux
    // pcie_set_readrq(4096) 落到的是同一个值。
    constexpr uint32_t kMaxReadReq4096N = 5u;
    const uint16_t want = static_cast<uint16_t>(
        (before & ~(0x7u << 12)) | (kMaxReadReq4096N << 12));

    uint16_t after = before;
    if (want != before) {
        (void)pcie_cfg::write16(bdf, devctl_off, want);
        after = pcie_cfg::read16(bdf, devctl_off);
    }

    const uint32_t rq_before = 128u << ((before >> 12) & 0x7u);
    const uint32_t rq_after  = 128u << ((after  >> 12) & 0x7u);
    const uint32_t max_payload = 128u << ((after >> 5) & 0x7u);

    plat.log(log_level::info,
             "locate: pcie cap=0x%02x devctl 0x%04x -> 0x%04x "
             "max_read_req %u -> %u B max_payload=%u B devsta=0x%04x "
             "devcap=0x%08x ok=%u",
             static_cast<unsigned>(cap),
             static_cast<unsigned>(before), static_cast<unsigned>(after),
             static_cast<unsigned>(rq_before), static_cast<unsigned>(rq_after),
             static_cast<unsigned>(max_payload),
             static_cast<unsigned>(devsta), static_cast<unsigned>(devcap),
             ((after & (0x7u << 12)) == (kMaxReadReq4096N << 12)) ? 1u : 0u);

    // 取证基线：把上面那行里已经记录的粘滞状态清掉，之后 rmon 读到的
    // 就是"本轮活动造成的"增量。W1C：写回读到的值即清零。
    if (devsta != 0)
        (void)pcie_cfg::write16(bdf, static_cast<uint16_t>(cap + 0x0au), devsta);
}

}  // namespace

uint16_t pcie_devsta_read_clear(const pcie_cfg::bdf_t& bdf, uint8_t cap)
{
    if (cap == 0)
        return 0;
    const uint16_t devsta_off = static_cast<uint16_t>(cap + 0x0au);
    const uint16_t v = pcie_cfg::read16(bdf, devsta_off);
    if (v != 0)
        (void)pcie_cfg::write16(bdf, devsta_off, v);
    return v;
}

loc_code_t kernel_locate(platform& plat, const pcie_cfg::bdf_t& bdf,
                         kernel_device* out)
{
    if (out == nullptr)
        return SRC_LOC();

    *out = kernel_device{};
    out->bdf = bdf;

    // ① 身份
    out->vendor_id = pcie_cfg::read16(bdf, kOffVendor);
    if (out->vendor_id == 0xFFFFu) {
        plat.log(log_level::error, "locate: %04x:%02x:%02x.%x not present",
                 (unsigned)bdf.seg, (unsigned)bdf.bus,
                 (unsigned)bdf.dev, (unsigned)bdf.func);
        return SRC_LOC();
    }

    out->device_id     = pcie_cfg::read16(bdf, kOffDevice);
    out->command       = pcie_cfg::read16(bdf, kOffCommand);
    out->status        = pcie_cfg::read16(bdf, kOffStatus);
    out->revision      = pcie_cfg::read8(bdf, kOffRevision);
    out->prog_if       = pcie_cfg::read8(bdf, kOffProgIf);
    out->class_sub     = pcie_cfg::read8(bdf, kOffSubClass);
    out->class_base    = pcie_cfg::read8(bdf, kOffBaseClass);
    out->subsys_vendor = pcie_cfg::read16(bdf, kOffSubsysVen);
    out->subsys_device = pcie_cfg::read16(bdf, kOffSubsysDev);

    // ② ECAM 页
    uint64_t cfg_va = 0;
    if (!pcie_cfg::lookup(bdf, &cfg_va)) {
        plat.log(log_level::error,
                 "locate: ECAM lookup failed (global_container not ready or bus out of MCFG)");
        return SRC_LOC();
    }

    // ③ BAR 版面（probe 契约见 pcie_type0_bars.h）
    out->config = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(cfg_va));

    // ③' PCIe DevCtl：取原值 → MaxReadReq 提到 4096 B → 回读确认 → 清 DevSta。
    //     放在打开 Command.Memory 与 BAR probe 之前：只碰 config space。
    setup_pcie_devctl(plat, bdf, out->status, &out->pcie_cap);

    // ②' 打开 Command.MEM。固件/PXE 可能把解码全关（真机首次跑就是 cmd=0x0000），
    //     此时 BAR 仍在、但任何 MMIO 读都是 0xffffffff —— 后面读 TxConfig 会得到
    //     假 XID。init 的 open_window 会做这一步，kernel 侧不能省。
    if ((out->command & kCmdMemorySpace) == 0) {
        const uint16_t want = (uint16_t)(out->command | kCmdMemorySpace);
        if (!pcie_cfg::write16(bdf, kOffCommand, want) ||
            (pcie_cfg::read16(bdf, kOffCommand) & kCmdMemorySpace) == 0) {
            plat.log(log_level::error,
                     "locate: cannot enable Command.Memory (cmd=0x%04x)",
                     (unsigned)out->command);
            return SRC_LOC();
        }
        out->opened_mse = true;
        plat.log(log_level::info,
                 "locate: Command.Memory was off (cmd=0x%04x) -> enabled for BAR access",
                 (unsigned)out->command);
    }

    const loc_code_t probe_rc = pcie_type0::probe(out->config, &out->bars);
    if (probe_rc != 0) {
        plat.log(log_level::error,
                 "locate: pcie_type0::probe failed (hdr=0x%02x cmd_before=0x%04x cmd_after=0x%04x)",
                 (unsigned)out->bars.header_type,
                 (unsigned)out->bars.command_before,
                 (unsigned)out->bars.command_after);
        restore_command(bdf, out);
        return probe_rc;
    }

    plat.log(log_level::info,
             "locate: %04x:%02x:%02x.%x %04x:%04x class=%02x/%02x rev=0x%02x "
             "cmd=0x%04x mem_bars=%u first_mem=%d",
             (unsigned)bdf.seg, (unsigned)bdf.bus,
             (unsigned)bdf.dev, (unsigned)bdf.func,
             (unsigned)out->vendor_id, (unsigned)out->device_id,
             (unsigned)out->class_base, (unsigned)out->class_sub,
             (unsigned)out->revision, (unsigned)out->command,
             (unsigned)out->bars.mem_count, (int)out->bars.first_mem);

    // ④ 选窗
    const int idx = (int)out->bars.first_mem;
    if (idx < 0 || idx >= 6) {
        plat.log(log_level::error,
                 "locate: no valid && assigned memory BAR (only I/O or unassigned)");
        restore_command(bdf, out);
        return SRC_LOC();
    }

    const pcie_type0::bar_probe& b = out->bars.bars[idx];
    volatile void* mapped = plat.map_mmio(b.base, b.size);
    if (mapped == nullptr) {
        plat.log(log_level::error,
                 "locate: map_mmio failed bar=%d base=0x%lx size=0x%lx",
                 idx, (unsigned long)b.base, (unsigned long)b.size);
        restore_command(bdf, out);
        return SRC_LOC();
    }

    out->window_bar   = idx;
    out->window_pa    = b.base;
    out->window_bytes = b.size;
    out->bar          = reinterpret_cast<volatile uint8_t*>(mapped);

    plat.log(log_level::info,
             "locate: window bar=%d kind=%s base=0x%lx size=0x%lx prefetch=%u",
             idx, bar_kind_name(b.kind),
             (unsigned long)out->window_pa, (unsigned long)out->window_bytes,
             (unsigned)(b.prefetchable ? 1u : 0u));

    if (b.size < 0x100u) {
        plat.log(log_level::error,
                 "locate: window only 0x%lx bytes, registers need 0x100",
                 (unsigned long)b.size);
        kernel_release(plat, out);
        return SRC_LOC();
    }

    return 0;
}

void kernel_release(platform& plat, kernel_device* d)
{
    if (d == nullptr)
        return;

    if (d->bar != nullptr) {
        plat.unmap_mmio(d->bar, d->window_bytes);
        d->bar = nullptr;
    }
    d->window_bar = -1;
    d->window_pa = 0;
    d->window_bytes = 0;
    restore_command(d->bdf, d);
}

}  // namespace kernel
}  // namespace r8169
