/**
 * r8169_kshell_commands.cpp — kshell `r8169`
 *
 * 第一跳只有一个子命令 `poll_test <BDF>`：按 BDF 定位 → 全链路初始化 →
 * 轮询 RX 巨帧 / TX 4 帧 → verdict → 直接关机。设计契约见
 * `Docs/r8169/kshell_r8169_command_draft.md`（draft）。本文件只做编排，
 * 不重复写寄存器时序——时序归共享核心（controller / rx / phy / rmon）。
 *
 * 为什么整条链路都在一个函数里、用 `ok` 链推进：
 *   失败点很多，但收尾只有一套（§3.1 直接关机）。链式推进保证任何失败
 *   都落到同一个 teardown，而不是每个 return 前手写不同的清理序列。
 *   `touched` 标记保证「固件预检失败」这类早期退出真的不碰设备
 *   （不 reset、不写 PHY、不碰 ChipCmd）。
 *
 * 风险等级：顶层登记为 SAFE（与 nvme / blk 同法）；子命令确认统一走
 * `confirm_r8169()`，由编译期常量 `kR8169ConfirmSubcommands` 决定是否真的
 * 弹 yes/no（2026-11-08 设计方拍板：实体机联调期间不弹）。这些子命令会
 * 抢 DMA、改 Command、让链路 down/up 一次，恢复审核只需把常量改回 true。
 */
#include "Scheduler/kthread_abi.h"       /* kthread_sleep（sub stats 采样前让出） */
#include "ktime.h"                       /* ktime::get_microsecond_stamp */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"                        /* strcmp_in_kernel */

#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_bring_up.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_env.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_fw.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_isr.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_locate.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_dump.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_icmp.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_msix.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_sub.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rxlog.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx_stress.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rmon.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx_probe.h"
#include "abi/spdb_memdump.h"            /* 帧尺寸提议的协议区间（kMin/kMaxL2Payload） */

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

// ── 节拍（草案 §2.1 的常量表；要调参就改这里并单独提交）──────────
constexpr uint32_t kPhyLinkTimeoutMs = 8000;
constexpr uint32_t kPeerSettleMs = 1500;      // W-W3 实测 0.7 s × 2
constexpr uint32_t kRxWindowMs = 3000;
constexpr uint32_t kPollGapUs = 1000;
constexpr uint32_t kPollBudget = r8169::rx_ring::kDescCount;
constexpr uint32_t kTxTimeoutUs = 300000;
constexpr uint32_t kTxNormalLen = 60;
constexpr uint32_t kTxJumboFrames = 3;
constexpr uint32_t kJumboMtu = 9000;
constexpr uint32_t kJumboWire = kJumboMtu + r8169::rxprobe::kEthHeaderLen;   // 9014
constexpr uint32_t kJumboWithFcs = kJumboWire + r8169::rxprobe::kFcsLen;      // 9018
constexpr uint32_t kRmonBytes = 4096;

// 第一跳只接受 LpVice 上的 RTL8168h/8111h（XID 0x541 / VER_46）。
// 闸门本体已搬进共享核心 `r8169::bring_up_check()`（一处定义，两个世界共用）。

constexpr uint16_t kPciVendorRealtek = 0x10ECu;
constexpr uint16_t kPciDeviceRtl8168 = 0x8168u;
constexpr uint8_t  kClassNetwork = 0x02u;
constexpr uint8_t  kClassEthernet = 0x00u;

// ── 小工具 ────────────────────────────────────────────────────────

bool tok_is(const token_t& t, const char* s)
{
    const size_t n = (size_t)strlen_in_kernel(s);
    return t.len == n && strcmp_in_kernel(t.str, s, (uint32_t)n) == 0;
}

bool parse_hex_span(const char* p, size_t n, uint32_t* out)
{
    if (out == nullptr || n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        const char c = p[i];
        uint32_t d;
        if (c >= '0' && c <= '9')      d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

/**
 * BDF 语法与 lspci -s 一致：[seg:]bus:dev[.func]。
 * func 缺省 0（`2:1` 与 `2:1.0` 等价）；至少一个冒号，避免段数歧义。
 */
bool parse_bdf(const token_t& t, pcie_cfg::bdf_t* out)
{
    if (out == nullptr || t.len == 0)
        return false;

    const char* parts[3] = { nullptr, nullptr, nullptr };
    size_t lens[3] = { 0, 0, 0 };
    int np = 0;
    size_t start = 0;
    for (size_t i = 0; i < t.len; ++i) {
        if (t.str[i] != ':')
            continue;
        if (np >= 2)
            return false;                     // 冒号多于两个
        parts[np] = t.str + start;
        lens[np] = i - start;
        ++np;
        start = i + 1;
    }
    if (np == 0)
        return false;
    parts[np] = t.str + start;
    lens[np] = t.len - start;
    ++np;

    const char* bus_s = parts[0];
    size_t bus_n = lens[0];
    uint16_t seg = 0;
    if (np == 3) {
        uint32_t v = 0;
        if (!parse_hex_span(parts[0], lens[0], &v) || v > 0xFFFFu)
            return false;
        seg = (uint16_t)v;
        bus_s = parts[1];
        bus_n = lens[1];
    }

    // dev 段可能带 ".func"
    const char* dev_s = parts[np - 1];
    size_t dev_n = lens[np - 1];
    const char* func_s = nullptr;
    size_t func_n = 0;
    for (size_t i = 0; i < dev_n; ++i) {
        if (dev_s[i] == '.') {
            func_s = dev_s + i + 1;
            func_n = dev_n - i - 1;
            dev_n = i;
            break;
        }
    }

    uint32_t bus = 0, dev = 0, func = 0;
    if (!parse_hex_span(bus_s, bus_n, &bus) || bus > 0xFFu)
        return false;
    if (!parse_hex_span(dev_s, dev_n, &dev) || dev > 31u)
        return false;
    if (func_s != nullptr &&
        (!parse_hex_span(func_s, func_n, &func) || func > 7u))
        return false;

    out->seg = seg;
    out->bus = (uint8_t)bus;
    out->dev = (uint8_t)dev;
    out->func = (uint8_t)func;
    return true;
}

// ── MAC / IPv4 / 十进制解析（M2a 的 `tx ping` 用）─────────────────

/// "aa:bb:cc:dd:ee:ff" 或 "aa-bb-..."（6 段十六进制，1..2 位）。
bool parse_mac(const token_t& t, uint8_t out[6])
{
    if (out == nullptr)
        return false;
    size_t start = 0;
    uint32_t part = 0;
    for (size_t i = 0; i <= t.len; ++i) {
        const bool sep = (i == t.len) || t.str[i] == ':' || t.str[i] == '-';
        if (!sep)
            continue;
        if (part >= 6)
            return false;
        uint32_t v = 0;
        if (!parse_hex_span(t.str + start, i - start, &v) || v > 0xFFu)
            return false;
        out[part++] = (uint8_t)v;
        start = i + 1;
    }
    return part == 6;
}

/// 点分十进制 IPv4 → 主机字节序。
bool parse_ipv4(const token_t& t, uint32_t* out)
{
    if (out == nullptr)
        return false;
    uint32_t v = 0;
    uint32_t part = 0;
    size_t start = 0;
    for (size_t i = 0; i <= t.len; ++i) {
        const bool sep = (i == t.len) || t.str[i] == '.';
        if (!sep)
            continue;
        if (part >= 4 || i == start || (i - start) > 3)
            return false;
        uint32_t octet = 0;
        for (size_t k = start; k < i; ++k) {
            const char c = t.str[k];
            if (c < '0' || c > '9')
                return false;
            octet = octet * 10u + (uint32_t)(c - '0');
        }
        if (octet > 255u)
            return false;
        v = (v << 8) | octet;
        ++part;
        start = i + 1;
    }
    *out = v;
    return part == 4;
}

/// 十进制无符号整数（0..0x7FFFFFFF）。
bool parse_u32_dec(const token_t& t, uint32_t* out)
{
    if (out == nullptr || t.len == 0 || t.len > 9)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < t.len; ++i) {
        const char c = t.str[i];
        if (c < '0' || c > '9')
            return false;
        v = v * 10u + (uint32_t)(c - '0');
    }
    *out = v;
    return true;
}

// ── 子命令确认闸（2026-11-08 设计方拍板）──────────────────────────
// 实体机联调期间 r8169 的子命令一律按 SAFE 跑：每次动设备都多一次 yes/no
// 交互，一轮十几条命令就要多按十几次，纯属浪费上机时间。
//
// 但确认机制本身不拆——只把开关收成一个编译期常量：想恢复交互审核，
// 把这里改回 true 即可，八个调用点不用动。
// 注意顶层 `reset` 仍是 DANGEROUS（走命令表的 risk_level），不受本开关影响。
constexpr bool kR8169ConfirmSubcommands = false;

bool confirm_r8169(const char* name)
{
    if (!kR8169ConfirmSubcommands)
        return true;
    return kshell_v2::confirm_subcommand(name);
}

// ── 中断源静默：已搬到 r8169::kernel::quiet_interrupts（在线模块）────────

// ── RX 收集器（只累加，不打印；口径见草案 §7.1）─────────────────

using r8169::rxprobe::class_index;
using r8169::rxprobe::kClassCount;
using r8169::rxprobe::kEthHeaderLen;
using r8169::rxprobe::kFcsLen;
using r8169::rxprobe::kProbeVer;
using r8169::rxprobe::rx_probe;

class discard_sink : public r8169::rx_consumer {
public:
    void on_frame(const r8169::rx_frame_info&) override { ++n_; }
    uint32_t n() const { return n_; }
private:
    uint32_t n_ = 0;
};

struct cls_count {
    uint32_t got = 0;
    uint32_t len_min = 0xFFFFu;
    uint32_t len_max = 0;
    uint32_t len_bad = 0;
    uint32_t err_mask = 0;
    uint32_t gaps = 0;
    uint32_t dups = 0;
    uint32_t expect = 0;
};

class blj_collector : public r8169::rx_consumer {
public:
    void on_frame(const r8169::rx_frame_info& f) override
    {
        ++descs_;
        const uint32_t err = f.status & (D::RxRES | D::RxRUNT | D::RxCRC | D::RxRWT);
        if (f.len_with_fcs < kEthHeaderLen + sizeof(rx_probe) + kFcsLen) {
            ++foreign_;
            return;
        }
        const auto* pr = reinterpret_cast<const rx_probe*>(f.data + kEthHeaderLen);
        if (pr->magic[0] != 'R' || pr->magic[1] != 'X' ||
            pr->magic[2] != 'W' || pr->magic[3] != '2' ||
            pr->ver != kProbeVer) {
            ++foreign_;
            return;
        }
        const int ci = class_index(pr->cls);
        if (ci < 0) { ++foreign_; return; }

        cls_count& c = cls_[(uint32_t)ci];
        if (c.got == 0) c.expect = pr->seq + 1;
        else if (pr->seq == c.expect) ++c.expect;
        else if (pr->seq > c.expect) { c.gaps += pr->seq - c.expect; c.expect = pr->seq + 1; }
        else ++c.dups;

        ++c.got;
        if (f.len_with_fcs < c.len_min) c.len_min = f.len_with_fcs;
        if (f.len_with_fcs > c.len_max) c.len_max = f.len_with_fcs;
        if (f.len_with_fcs != want_len(pr->cls)) ++c.len_bad;
        c.err_mask |= err;
    }

    const cls_count& cls(uint8_t ch) const
    {
        return cls_[(uint32_t)class_index(ch)];
    }
    uint32_t descs() const { return descs_; }
    uint32_t foreign() const { return foreign_; }

private:
    static uint32_t want_len(uint8_t cls)
    {
        if (cls == 'J') return kJumboWithFcs;
        if (cls == 'L') return 1514u + kFcsLen;
        return 60u + kFcsLen;
    }

    cls_count cls_[kClassCount]{};
    uint32_t descs_ = 0;
    uint32_t foreign_ = 0;
};

// ── 帧构造 ───────────────────────────────────────────────────────

void mac_from_regs(uint32_t mac0, uint32_t mac4, uint8_t mac[6])
{
    mac[0] = (uint8_t)(mac0);
    mac[1] = (uint8_t)(mac0 >> 8);
    mac[2] = (uint8_t)(mac0 >> 16);
    mac[3] = (uint8_t)(mac0 >> 24);
    mac[4] = (uint8_t)(mac4);
    mac[5] = (uint8_t)(mac4 >> 8);
}

void build_frame(uint8_t* frame, uint32_t len, const uint8_t mac[6],
                 const char* tag, uint32_t seq)
{
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = 0x88;
    frame[13] = 0xB5;
    uint32_t n = 0;
    while (tag[n] != '\0') { frame[kEthHeaderLen + n] = (uint8_t)tag[n]; ++n; }
    frame[kEthHeaderLen + n] = (uint8_t)('0' + (seq % 10));
    for (uint32_t i = kEthHeaderLen + n + 1; i < len; ++i) frame[i] = 0;
}

// ── 全链路 ───────────────────────────────────────────────────────

bool poll_test(r8169::kernel::kernel_platform& plat, const pcie_cfg::bdf_t& bdf)
{
    // ① BDF 预检（身份 + 原始 Command；BAR 里的 XID 留到映射后再读）
    const uint16_t vendor = pcie_cfg::read16(bdf, 0x00);
    const uint16_t device = pcie_cfg::read16(bdf, 0x02);
    const uint8_t class_base = pcie_cfg::read8(bdf, 0x0B);
    const uint8_t class_sub = pcie_cfg::read8(bdf, 0x0A);
    const uint16_t pci_cmd_orig = pcie_cfg::read16(bdf, 0x04);

    plat.log(r8169::log_level::info,
             "poll_test: bdf=%04x:%02x:%02x.%x vendor=%04x device=%04x "
             "class=%02x/%02x cmd=0x%04x",
             (unsigned)bdf.seg, (unsigned)bdf.bus, (unsigned)bdf.dev,
             (unsigned)bdf.func, (unsigned)vendor, (unsigned)device,
             (unsigned)class_base, (unsigned)class_sub,
             (unsigned)pci_cmd_orig);

    if (vendor != kPciVendorRealtek || device != kPciDeviceRtl8168 ||
        class_base != kClassNetwork || class_sub != kClassEthernet) {
        plat.log(r8169::log_level::error,
                 "poll_test: not a supported RTL8168 ethernet function "
                 "(want 10ec:8168 class 02/00)");
        return false;
    }

    // ② 关中断源（在任何 DMA 使能之前）
    r8169::kernel::quiet_interrupts(plat, bdf, pci_cmd_orig);

    // ③ BAR 探测 + 映射
    r8169::kernel::kernel_device dev{};
    if (r8169::kernel::kernel_locate(plat, bdf, &dev) != 0) {
        plat.log(r8169::log_level::error, "poll_test: locate failed");
        (void)pcie_cfg::write16(bdf, 0x04, pci_cmd_orig);
        return false;
    }

    r8169::controller ctl(plat, dev.bar, dev.window_bytes, dev.config, pci_cmd_orig);
    r8169::rx_ring rx(plat, ctl);
    r8169::phy p(plat, ctl);

    bool ok = true;
    bool touched = false;          // 只有真的 reset/碰过 PHY 才走完整关机

    // ③' 芯片校验：映射后、reset 前（共享核心，无副作用）
    if (!r8169::bring_up_check(plat, ctl, dev.device_id, "poll_test"))
        ok = false;

    // ③'' 固件预检（fail-fast：分配 DMA / reset / 碰 PHY 之前）
    r8169::kernel::phy_fw_blob fw{};
    if (ok) {
        const loc_code_t fw_rc = r8169::kernel::kernel_load_phy_firmware(
            plat, "/firmware/rtl8168h-2.fw", &fw);
        if (fw_rc != 0 || !fw.valid()) {
            plat.log(r8169::log_level::error,
                     "poll_test: PHY firmware missing — refusing to test");
            ok = false;
        } else {
            plat.log(r8169::log_level::info,
                     "poll_test: PHY firmware ready (%u bytes)", fw.bytes);
        }
    }

    // ④ 测试专用 DMA（RMON 计数页 + 巨帧 scratch）
    //    放在 bring_up() 之前：分配失败时设备还没被碰过，回滚最便宜。
    r8169::dma_buffer rmon{};
    r8169::dma_buffer scratch{};
    bool link = false;
    bool fw_ok = false;
    if (ok) {
        rmon = plat.dma_alloc(kRmonBytes, 4096);
        scratch = plat.dma_alloc(kJumboWire, 8);
        if (!rmon.valid() || !scratch.valid()) {
            plat.log(r8169::log_level::error, "poll_test: RMON/scratch DMA failed");
            ok = false;
        }
    }

    // ⑤..⑩ bring-up 顺序整体在共享核心：
    //    bus_master → tx_setup → rx.setup → hw_reset#1 → PHY 固件/自协商
    //    → hw_reset#2 → rx.start → 固定 CPlusCmd → tx_start。
    //    kernel 的 online() 调**同一个**函数，不允许出现第二份顺序
    //    （Docs/r8169/interrupt_test_draft.md §12.5）。
    if (ok) {
        r8169::bring_up_params bp{};
        bp.fw_data = fw.data;
        bp.fw_bytes = fw.bytes;
        bp.rx_cfg = r8169::rx_config_by_name("base", 4);
        bp.rx_name = "base";
        bp.link_timeout_ms = kPhyLinkTimeoutMs;
        bp.tag = "poll_test";

        const r8169::bring_up_result br = r8169::bring_up(plat, ctl, rx, p, bp);
        link = br.link;
        fw_ok = br.fw_ok;
        touched = br.touched;
        ok = br.ok;
    }

    // ⑪ 排空窗口前的积压（不计数）
    discard_sink discard;
    if (ok) {
        for (;;) {
            if (rx.poll(kPollBudget, discard) == 0) break;
        }
        plat.log(r8169::log_level::info,
                 "rx: drained %u settled frame(s) before baseline (not counted)",
                 discard.n());
    }

    const uint8_t* rmon_base = rmon.valid()
        ? static_cast<const uint8_t*>(rmon.va) : nullptr;

    // ⑫ RMON 基线
    r8169::rmon_snapshot rx_before{};
    if (ok) {
        (void)r8169::rmon_dump(plat, ctl, rmon, "poll_test", "rx-before");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        rx_before = r8169::rmon_read(rmon_base);
    }

    // ⑬ RX 窗口
    blj_collector col;
    if (ok) {
        plat.log(r8169::log_level::info,
                 "rx: window %u ms (peer must send B/L/J, MTU 9000 for J)",
                 kRxWindowMs);
        const uint64_t t_end = plat.now_us() + (uint64_t)kRxWindowMs * 1000ull;
        while (plat.now_us() < t_end) {
            (void)rx.poll(kPollBudget, col);
            plat.delay_us(kPollGapUs);
        }
    }

    // ⑭ RMON 增量
    if (ok) {
        (void)r8169::rmon_dump(plat, ctl, rmon, "poll_test", "rx-after");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const r8169::rmon_snapshot after = r8169::rmon_read(rmon_base);
        plat.log(r8169::log_level::info,
                 "rx: rmon delta rx_packets=%lu rx_errors=%lu (descriptors=%u)",
                 (unsigned long)(after.rx_packets - rx_before.rx_packets),
                 (unsigned long)(after.rx_errors - rx_before.rx_errors),
                 col.descs());
    }

    const cls_count& b = col.cls('B');
    const cls_count& l = col.cls('L');
    const cls_count& j = col.cls('J');
    if (ok) {
        plat.log(r8169::log_level::info,
                 "rx: B got=%u len=%u/%u bad=%u gaps=%u dups=%u err=0x%03x",
                 b.got, b.len_min, b.len_max, b.len_bad, b.gaps, b.dups,
                 b.err_mask);
        plat.log(r8169::log_level::info,
                 "rx: L got=%u len=%u/%u bad=%u gaps=%u dups=%u err=0x%03x",
                 l.got, l.len_min, l.len_max, l.len_bad, l.gaps, l.dups,
                 l.err_mask);
        plat.log(r8169::log_level::info,
                 "rx: J got=%u len=%u/%u bad=%u gaps=%u dups=%u err=0x%03x "
                 "| foreign=%u",
                 j.got, j.len_min, j.len_max, j.len_bad, j.gaps, j.dups,
                 j.err_mask, col.foreign());
    }

    const bool rx_ok = ok &&
        (b.got > 0) && (l.got > 0) && (j.got > 0) &&
        (j.len_min == kJumboWithFcs) && (j.len_max == kJumboWithFcs) &&
        (b.len_bad == 0) && (l.len_bad == 0) && (j.len_bad == 0) &&
        (b.err_mask == 0) && (l.err_mask == 0) && (j.err_mask == 0) &&
        (b.gaps == 0) && (l.gaps == 0) && (j.gaps == 0) &&
        (b.dups == 0) && (l.dups == 0) && (j.dups == 0);

    // ⑮ TX：1×60 B + 3×9014 B
    uint32_t tx_sent = 0;
    r8169::rmon_snapshot tx_before{};
    if (ok) {
        uint8_t mac[6];
        mac_from_regs(ctl.r32(R::MAC0), ctl.r32(R::MAC4), mac);
        auto* frame = static_cast<uint8_t*>(scratch.va);

        if (rmon_base != nullptr) {
            (void)r8169::rmon_dump(plat, ctl, rmon, "poll_test", "tx-before");
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            tx_before = r8169::rmon_read(rmon_base);
        }

        build_frame(frame, kTxNormalLen, mac, "TN60", 0);
        if (ctl.send_frame(frame, kTxNormalLen, kTxTimeoutUs) == 0)
            ++tx_sent;
        plat.delay_us(200000);

        for (uint32_t f = 0; f < kTxJumboFrames; ++f) {
            build_frame(frame, kJumboWire, mac, "TJ9K", f);
            if (ctl.send_frame(frame, kJumboWire, kTxTimeoutUs) == 0)
                ++tx_sent;
            if (f + 1u < kTxJumboFrames)
                plat.delay_us(200000);
        }
        plat.log(r8169::log_level::info,
                 "tx: sent %u/%u (1x%uB + %ux%uB)",
                 tx_sent, kTxJumboFrames + 1u, kTxNormalLen,
                 kTxJumboFrames, kJumboWire);

        // RMON 的 tx_packets 在 TxOK 之后还要一小段才落账。真机首跑就是在
        // 最后一帧发完立刻 dump，少记了 1 帧（delta=3/4）。给一个 settle。
        plat.delay_us(200000);
    }

    // ⑯ RMON 增量
    long tx_delta = -1;
    long txerr_delta = -1;
    if (ok) {
        (void)r8169::rmon_dump(plat, ctl, rmon, "poll_test", "tx-after");
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const r8169::rmon_snapshot after = r8169::rmon_read(rmon_base);
        tx_delta = (long)(after.tx_packets - tx_before.tx_packets);
        txerr_delta = (long)(after.tx_errors - tx_before.tx_errors);
        plat.log(r8169::log_level::info,
                 "tx: rmon delta tx_packets=%ld tx_errors=%ld",
                 tx_delta, txerr_delta);
    }

    const bool tx_ok = ok &&
        (tx_sent == kTxJumboFrames + 1u) &&
        (tx_delta == (long)(kTxJumboFrames + 1u)) &&
        (txerr_delta == 0);

    // ⑱ 收尾：直接关机（§3.1）。先停 MAC，再还 DMA —— 顺序即正确性。
    uint8_t off_chipcmd = 0, off_phystatus = 0;
    uint16_t off_cpluscmd = 0, off_intrmask = 0, off_intrstatus = 0;

    if (touched) {
        (void)p.power_down();
        ctl.w8(R::ChipCmd, 0);
        (void)ctl.hw_reset();
        ctl.w16(R::IntrMask, 0x0000);
        ctl.w16(R::IntrStatus, 0xFFFF);

        // 读回必须在任何 release 之前：tx_release 会把 Command 写回固件原值
        // （真机基线常是 0x0000），MEM 解码一关，后面读到的全是 0xff。
        off_chipcmd = ctl.r8(R::ChipCmd);
        off_phystatus = ctl.r8(R::PHYstatus);
        off_cpluscmd = ctl.r16(R::CPlusCmd);
        off_intrmask = ctl.r16(R::IntrMask);
        off_intrstatus = ctl.r16(R::IntrStatus);
    }

    rx.release();                    // 停 MAC 后归还 RX 环/缓冲
    ctl.tx_release();                // 归还 TX 环/帧缓冲（并把 ctor 的 Command 写回）

    if (scratch.valid()) plat.dma_free(scratch);
    if (rmon.valid()) plat.dma_free(rmon);

    // 解映射在前：kernel_release 会写回 locate 进入时的 Command（含它临时打开的
    // MEM 位），随后我们再写 pci_cmd_orig —— 保证"最后写的是固件原值"。
    r8169::kernel::kernel_release(plat, &dev);
    (void)pcie_cfg::write16(bdf, 0x04, pci_cmd_orig);

    const bool clean = plat.clean();
    const r8169::kernel::kernel_platform::resource_stats& rs = plat.resources();

    if (touched) {
        plat.log(r8169::log_level::info,
                 "offline: chipcmd=0x%02x phystatus=0x%02x cpluscmd=0x%04x "
                 "intrmask=0x%04x intrstatus=0x%04x",
                 (unsigned)off_chipcmd, (unsigned)off_phystatus,
                 (unsigned)off_cpluscmd, (unsigned)off_intrmask,
                 (unsigned)off_intrstatus);
    }
    plat.log(r8169::log_level::info,
             "clean: dma_allocs=%lu frees=%lu mmio_maps=%lu unmaps=%lu",
             (unsigned long)rs.dma_allocs, (unsigned long)rs.dma_frees,
             (unsigned long)rs.mmio_maps, (unsigned long)rs.mmio_unmaps);

    const bool verdict = link && fw_ok && rx_ok && tx_ok && clean;
    plat.log(verdict ? r8169::log_level::info : r8169::log_level::error,
             "poll_test: verdict %s (bdf=%04x:%02x:%02x.%x rx=%u tx=%u "
             "link=%u fw=%u clean=%u)",
             verdict ? "PASS" : "FAIL",
             (unsigned)bdf.seg, (unsigned)bdf.bus, (unsigned)bdf.dev,
             (unsigned)bdf.func,
             rx_ok ? 1u : 0u, tx_ok ? 1u : 0u, link ? 1u : 0u,
             fw_ok ? 1u : 0u, clean ? 1u : 0u);
    return verdict;
}

// ── handler ──────────────────────────────────────────────────────

// 把日志接到本条命令的切片，出口自动解绑：切片是 handler 的栈对象，
// 在线单例活得更久，不解绑就是跨命令的悬垂指针。
struct sink_scope {
    explicit sink_scope(r8169::kernel::kernel_platform& plat, exec_log_slice& out)
        : plat_(plat) { plat_.rebind_sink(&out); }
    ~sink_scope() { plat_.rebind_sink(nullptr); }
    sink_scope(const sink_scope&) = delete;
    sink_scope& operator=(const sink_scope&) = delete;
private:
    r8169::kernel::kernel_platform& plat_;
};

void print_usage(exec_log_slice& out)
{
    out.print(klog::level::ERROR,
              "[ERROR] Usage:\n"
              "          r8169 poll_test <BDF>     first-hop poll test (bye on exit)\n"
              "          r8169 online <BDF> [bare]  full bring-up: online+board+worker\n"
              "                                    +4 sub+msix on+arm (bare=仅 online)\n"
              "          r8169 offline            bring it down + free resources\n"
              "          r8169 rmon               one tally dump (read-only); 2nd call prints Δ\n"
              "          r8169 mxpkt [0xNN]       early-tx threshold (0xec); needs offline\n"
              "          r8169 msix on|arm|off    MSI-X pipeline; arm = RX|TX 事件源（M2a）\n"
              "          r8169 board on|off|dump  shared board (heap object, M0.4)\n"
              "          r8169 worker start|stop rx_worker（ISR 敲铃，无手工 kick）\n"
              "          r8169 sub start|stats|stop   4 RX subscribers (M1a)\n"
              "          r8169 tx ping <dmac> <sip> <dip> [count] [gap_ms] [payload]\n"
              "          r8169 tx burst <len> <n> [--no-merge] [--dst <mac>]\n"
              "                                    TX 单压作业（H1；默认整块一次门铃）\n"
              "          r8169 tx job             burst 作业快照（id/state/done/rc）\n"
              "          r8169 tx stats           TX 通道计数（零拷贝 + per-entry waitq）\n"
              "          r8169 dump mem <dmac> [burst] [limit_mb] <l2_payload> [--merge]\n"
              "                                    全量内存转储（M2c；--merge=整批一个门铃）\n"
              "          r8169 dump stats|stop   转储进度 / 叫停（不判失败）\n"
              "        BDF = [seg:]bus:dev[.func], e.g. 3:00.0\n");
}

KURD_t do_poll_test(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        print_usage(out);
        return KURD_t{};
    }

    pcie_cfg::bdf_t bdf{};
    if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 poll_test: bad BDF (want [seg:]bus:dev[.func])\n");
        return KURD_t{};
    }

    if (!confirm_r8169("r8169 poll_test"))
        return KURD_t{};

    // poll_test 自带一整套 bring-up/teardown；设备已经由 online 拉着时再跑
    // 会把它脚下的环和 DMA 复位掉，随后 `r8169 offline` 面对的就是过期对象。
    if (r8169::kernel::state() != r8169::kernel::driver_state::offline) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 poll_test: device is online — "
                  "run `r8169 offline` first\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform plat(&out);
    (void)poll_test(plat, bdf);
    return KURD_t{};
}

KURD_t do_online(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        print_usage(out);
        return KURD_t{};
    }

    pcie_cfg::bdf_t bdf{};
    if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 online: bad BDF (want [seg:]bus:dev[.func])\n");
        return KURD_t{};
    }

    // 默认「完全体」：online + board + worker + 4 sub + msix on + arm。
    // `bare` 退回 M1 的单步世界（只把设备拉起来），调试顺序问题时才用。
    bool bare = false;
    for (uint32_t i = 3; i < line->token_count; ++i) {
        if (tok_is(line->tokens[i], "bare")) {
            bare = true;
        } else {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 online: unknown option (only `bare`)\n");
            return KURD_t{};
        }
    }

    if (!confirm_r8169(bare ? "r8169 online (bare)" : "r8169 online (full)"))
        return KURD_t{};

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    const loc_code_t rc = bare ? r8169::kernel::online(bdf, r8169::kernel::online_opts{})
                               : r8169::kernel::full_up(bdf);
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "r8169 online%s: %s (rc=0x%lx)\n",
              bare ? " (bare)" : " (full)",
              rc == 0 ? "OK" : "FAILED", (unsigned long)rc);
    return KURD_t{};
}

KURD_t do_offline(const line_t* line, exec_log_slice& out)
{
    if (line->token_count > 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 offline: takes no arguments\n");
        return KURD_t{};
    }

    if (r8169::kernel::state() == r8169::kernel::driver_state::offline) {
        out.print(klog::level::INFO,
                  "r8169 offline: already offline (nothing to do)\n");
        return KURD_t{};
    }

    // 压测作业还在跑时拆设备 = 把环从线程脚下抽走。命令层直接拒绝，
    // 顺序脚本引擎超时后继续执行到 `offline` 也不会造成 UAF。
    if (r8169::kernel::tx_burst_pending()) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 offline: tx burst still pending — "
                  "wait for `r8169 tx job` to leave pending\n");
        return KURD_t{};
    }
    // 已结束但 kthread 未收尸：先收尸再拆，收不掉就拒绝。
    if (r8169::kernel::tx_burst_thread_alive()) {
        r8169::kernel::kernel_platform& plat0 = r8169::kernel::active_platform();
        sink_scope scope0(plat0, out);
        if (r8169::kernel::tx_burst_reap(plat0) != 0) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 offline: tx burst kthread did not exit — "
                      "keeping device online\n");
            return KURD_t{};
        }
    }

    // 设备在线时下线会抢总线、停链路 —— 和 online 一样要确认。
    if (!confirm_r8169("r8169 offline"))
        return KURD_t{};

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    const loc_code_t rc = r8169::kernel::offline();
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "r8169 offline: %s (rc=0x%lx)\n",
              rc == 0 ? "OK" : "FAILED", (unsigned long)rc);
    return KURD_t{};
}

/// `rx_l2_capture::seq` 的文字化：未抓到是 ~0ull，打成 "-"。
/// 不能直接打数字——seq 0 是合法值（第一条发布的事件就是该类首帧），
/// 打 `ipv6=0` 会被读成「没抓到」，正是本轮实机日志里的歧义。
void capture_text(uint64_t seq, char* out, uint32_t cap)
{
    if (out == nullptr || cap == 0) return;
    if (seq == ~0ull) {
        out[0] = '-';
        out[1] = '\0';
        return;
    }
    char tmp[24];
    uint32_t n = 0;
    if (seq == 0) {
        tmp[n++] = '0';
    } else {
        while (seq != 0 && n < (uint32_t)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (uint32_t)(seq % 10ull));
            seq /= 10ull;
        }
    }
    uint32_t i = 0;
    while (n != 0 && i + 1 < cap)
        out[i++] = tmp[--n];
    out[i] = '\0';
}

// `r8169 rmon` 的上一次快照（零初始化 POD；无全局构造函数）。
r8169::rmon_snapshot g_rmon_last{};
bool g_rmon_have_last = false;

/**
 * `r8169 rmon` —— 只读一次硬件 tally 计数器，并与上一次调用做差。
 *
 * 为什么需要（2026-11-23）：TX 压测的丢帧/坏帧要在**不改变设备行为**的
 * 前提下，拿硬件自己记的账。判据三项：
 *   · `tx_underrun` —— 8168B 手册原文 "only possible on jumbo frames"，
 *     正是 9K 载荷 + `EarlySize=0x27`(4992 B) 这个组合的失败指纹；
 *   · `tx_errors`   —— 含 Tx abort / carrier lost / underrun / collision；
 *   · `tx_aborted`  —— 重传超限。
 * 若压测前后这三项增长，问题在发送侧（DMA/PCIe/阈值），不在对端。
 *
 * 用法：夹着压测跑两次，第二次会多打一行 Δ
 *     r8169 rmon
 *     r8169 dump mem <dmac> <burst> <limit> <l2>
 *     （等 `dump stats` 显示完成）
 *     r8169 rmon
 *
 * 边界：要求设备在线（dump 需要 BusMaster 与已映射的窗口）；只触发一次标准
 * tally dump（与 poll_test / tx_timeline 走同一份 `rmon_dump`），不改配置。
 * 静态快照只存数值、不持有任何指针，且是零初始化的 POD（无全局构造函数）。
 */
KURD_t do_rmon(const line_t* line, exec_log_slice& out)
{
    if (line->token_count > 2) {
        out.print(klog::level::ERROR, "[ERROR] r8169 rmon: takes no arguments\n");
        return KURD_t{};
    }

    r8169::controller* ctl = r8169::kernel::online_controller();
    if (ctl == nullptr) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 rmon: device offline — run `r8169 online <BDF>` first\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    // ① 先取 PCIe DevSta（RW1C）：UR / CED 等粘滞位自上次清零以来的增量。
    //    这是"帧被中止"的直接证据通道，先于任何其他动作读取。
    if (const r8169::kernel::kernel_device* dev = r8169::kernel::online_device()) {
        if (dev->pcie_cap != 0) {
            const uint16_t ds = r8169::kernel::pcie_devsta_read_clear(
                dev->bdf, dev->pcie_cap);
            plat.log(r8169::log_level::info,
                     "rmon: devsta=0x%04x ced=%u nfe=%u fe=%u ur=%u aux=%u trn=%u "
                     "(已清零，下一行是本次之前的累计)",
                     static_cast<unsigned>(ds),
                     static_cast<unsigned>(ds & 0x1u),
                     static_cast<unsigned>((ds >> 1) & 0x1u),
                     static_cast<unsigned>((ds >> 2) & 0x1u),
                     static_cast<unsigned>((ds >> 3) & 0x1u),
                     static_cast<unsigned>((ds >> 4) & 0x1u),
                     static_cast<unsigned>((ds >> 5) & 0x1u));
        }
    }

    r8169::dma_buffer blk = plat.dma_alloc(kRmonBytes, 4096);
    if (!blk.valid()) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 rmon: dma_alloc(%u) failed\n",
                  static_cast<unsigned>(kRmonBytes));
        return KURD_t{};
    }

    if (!r8169::rmon_dump(plat, *ctl, blk, "rmon", "now")) {
        out.print(klog::level::WARNING,
                  "[WARN] r8169 rmon: tally dump timed out — counters unreliable\n");
        plat.dma_free(blk);
        return KURD_t{};
    }

    const r8169::rmon_snapshot s =
        r8169::rmon_read(static_cast<const uint8_t*>(blk.va));
    r8169::rmon_log(plat, "rmon", "now", s);

    if (g_rmon_have_last) {
        // 差值用有符号打印：计数器回绕/清零（复位）时能直接看出负数，
        // 比无符号的巨大正数更容易识破。
        plat.log(r8169::log_level::info,
                 "rmon: delta tx_pkt=%lld rx_pkt=%lld tx_err=%lld rx_err=%lld "
                 "tx_abt=%lld tx_undrn=%lld",
                 static_cast<long long>(s.tx_packets - g_rmon_last.tx_packets),
                 static_cast<long long>(s.rx_packets - g_rmon_last.rx_packets),
                 static_cast<long long>(s.tx_errors - g_rmon_last.tx_errors),
                 static_cast<long long>(static_cast<int64_t>(s.rx_errors) -
                                        static_cast<int64_t>(g_rmon_last.rx_errors)),
                 static_cast<long long>(static_cast<int32_t>(s.tx_aborted) -
                                        static_cast<int32_t>(g_rmon_last.tx_aborted)),
                 static_cast<long long>(static_cast<int32_t>(s.tx_underrun) -
                                        static_cast<int32_t>(g_rmon_last.tx_underrun)));
    }
    g_rmon_last = s;
    g_rmon_have_last = true;

    plat.dma_free(blk);
    return KURD_t{};
}

/**
 * `r8169 mxpkt [0xNN]` —— early-transmit 阈值（0xec）实验旋钮。
 *
 * 无参数：打印当前覆盖值与默认值。
 * 带参数：要求设备 offline（值在 `tx_start()` 里写进 0xec），设置后重新
 *         `r8169 online <BDF>` 才生效。
 *
 * 为什么做成运行时旋钮：0xec 的有效区间取决于 TX FIFO 容量，而容量没有公开
 * 文档。0x27 实测坏帧、0x3f 实测死锁，中间哪一档最好只能在一次启动里扫完，
 * 每档重启一次机器不现实。
 */
KURD_t do_mxpkt(const line_t* line, exec_log_slice& out)
{
    const uint8_t cur = r8169::kernel::maxpkt_override();

    if (line->token_count <= 2) {
        out.print(klog::level::INFO,
                  "r8169 mxpkt: override=0x%02x default=0x%02x "
                  "(0x%02x = driver default; 单位 128 B)\n",
                  static_cast<unsigned>(cur),
                  static_cast<unsigned>(D::EarlyTxThreshold),
                  static_cast<unsigned>(cur == 0 ? D::EarlyTxThreshold : cur));
        return KURD_t{};
    }

    uint32_t v = 0;
    const token_t& t = line->tokens[2];
    bool ok = false;
    if (t.len > 2 && t.str[0] == '0' && (t.str[1] == 'x' || t.str[1] == 'X')) {
        for (uint32_t i = 2; i < t.len; ++i) {
            const char c = t.str[i];
            if (c >= '0' && c <= '9')      v = (v << 4) | (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v = (v << 4) | (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v = (v << 4) | (uint32_t)(c - 'A' + 10);
            else { ok = false; break; }
            ok = true;
        }
    } else {
        for (uint32_t i = 0; i < t.len; ++i) {
            const char c = t.str[i];
            if (c < '0' || c > '9') { ok = false; break; }
            v = v * 10u + (uint32_t)(c - '0');
            ok = true;
        }
    }
    if (!ok || v > 0x3fu) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 mxpkt: 需要 0..0x3f 的值（十进制或 0xNN）\n");
        return KURD_t{};
    }

    if (r8169::kernel::state() != r8169::kernel::driver_state::offline) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 mxpkt: 设备在线 —— 先 `r8169 offline`，"
                  "设置后再 `r8169 online <BDF>`\n");
        return KURD_t{};
    }

    r8169::kernel::set_maxpkt_override(static_cast<uint8_t>(v));
    out.print(klog::level::INFO,
              "r8169 mxpkt: override=0x%02x (%u B @128 B 单位) — "
              "下次 `r8169 online` 生效\n",
              static_cast<unsigned>(v), static_cast<unsigned>(v * 128u));
    return KURD_t{};
}

KURD_t do_msix(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 msix on|arm|off   (device must be online)\n"
                  "        on  = 建管线，FunctionMask=1，不放开事件源\n"
                  "        arm = 放开 RX 位 + FunctionMask=0（要求先 on）\n"
                  "        off = 收回事件源并拆管线\n");
        return KURD_t{};
    }

    const bool on = tok_is(line->tokens[2], "on");
    const bool off = tok_is(line->tokens[2], "off");
    const bool arm = tok_is(line->tokens[2], "arm");
    if (!on && !off && !arm) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 msix: unknown action (on / arm / off)\n");
        return KURD_t{};
    }

    if (r8169::kernel::state() == r8169::kernel::driver_state::offline) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 msix: device is offline — run `r8169 online` first\n");
        return KURD_t{};
    }

    if (!confirm_r8169(on ? "r8169 msix on"
                          : (arm ? "r8169 msix arm" : "r8169 msix off")))
        return KURD_t{};

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    loc_code_t rc = 0;
    if (on) {
        rc = r8169::kernel::msix_up(plat, *r8169::kernel::online_device());
    } else if (off) {
        rc = r8169::kernel::msix_down(plat);
    } else {
        r8169::controller* ctl = r8169::kernel::online_controller();
        if (ctl == nullptr) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 msix arm: no controller (offline?)\n");
            return KURD_t{};
        }
        if (!r8169::kernel::msix_active()) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 msix arm: pipeline not up — run `r8169 msix on`\n");
            return KURD_t{};
        }
        // 新一轮测试：ISR 计数从 0 起，判据里"中断确实来过"才有意义。
        r8169::kernel::isr_reset();
        rc = r8169::kernel::msix_arm(plat, *ctl, r8169::kernel::kRxIntrMask);
    }

    const auto& rs = plat.resources();
    const r8169::kernel::isr_stats& isr = r8169::kernel::isr_current();
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "r8169 msix %s: %s (rc=0x%lx) | dma_live=%lu mmio_live=%lu | "
              "isr irqs=%lu tx=%lu rx=%lu stray=%lu other=%lu no_ctl=%lu last=0x%04x\n",
              on ? "on" : (arm ? "arm" : "off"),
              rc == 0 ? "OK" : "FAILED", (unsigned long)rc,
              (unsigned long)rs.dma_live(), (unsigned long)rs.mmio_live(),
              (unsigned long)isr.irqs, (unsigned long)isr.tx,
              (unsigned long)isr.rx, (unsigned long)isr.stray,
              (unsigned long)isr.other, (unsigned long)isr.no_ctl,
              (unsigned)isr.last_status);
    return KURD_t{};
}

KURD_t do_tx(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage:\n"
                  "          r8169 tx stats\n"
                  "          r8169 tx job\n"
                  "          r8169 tx burst <len> <n> [--no-merge] [--dst <mac>]\n"
                  "          r8169 tx ping <dst-mac> <src-ip> <dst-ip> "
                  "[count] [interval_ms] [payload_bytes]\n");
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "stats")) {
        const r8169::kernel::tx_stats s = r8169::kernel::tx_current();
        const r8169::kernel::isr_stats& isr = r8169::kernel::isr_current();
        out.print(klog::level::INFO,
                  "tx: ready=%u cur=%lu dirty=%lu in_flight=%u\n"
                  "tx: submitted=%lu completed=%lu full_waits=%lu "
                  "not_contig=%lu bad_len=%lu doorbells=%lu rekicks=%lu\n"
                  "tx: irq isr=%lu tx=%lu tx_err=%lu rx=%lu stray=%lu\n",
                  s.ready ? 1u : 0u,
                  (unsigned long)s.cur_seq, (unsigned long)s.dirty_seq,
                  s.in_flight,
                  (unsigned long)s.submitted, (unsigned long)s.completed,
                  (unsigned long)s.full_waits, (unsigned long)s.not_contig,
                  (unsigned long)s.bad_len, (unsigned long)s.doorbells,
                  (unsigned long)s.rekicks,
                  (unsigned long)isr.irqs, (unsigned long)isr.tx,
                  (unsigned long)isr.tx_err, (unsigned long)isr.rx,
                  (unsigned long)isr.stray);
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "job")) {
        const r8169::kernel::tx_burst_snapshot s =
            r8169::kernel::tx_burst_current();
        const char* name = "idle";
        switch (s.state) {
        case r8169::kernel::tx_burst_state::pending: name = "pending"; break;
        case r8169::kernel::tx_burst_state::done:    name = "done";    break;
        case r8169::kernel::tx_burst_state::failed:  name = "failed";  break;
        default:                                     name = "idle";    break;
        }
        out.print(s.state == r8169::kernel::tx_burst_state::failed
                      ? klog::level::ERROR : klog::level::INFO,
                  "tx job: state=%s id=%lu len=%lu n=%lu done=%lu blocks=%lu "
                  "merge=%u dst=%02x:%02x:%02x:%02x:%02x:%02x\n"
                  "tx job: rc=0x%lx elapsed_ms=%lu launched_us=%lu "
                  "pending=%u alive=%u\n",
                  name,
                  (unsigned long)s.id, (unsigned long)s.len,
                  (unsigned long)s.n, (unsigned long)s.done,
                  (unsigned long)s.blocks, (unsigned)s.merge,
                  s.dst_mac[0], s.dst_mac[1], s.dst_mac[2],
                  s.dst_mac[3], s.dst_mac[4], s.dst_mac[5],
                  (unsigned long)s.rc,
                  (unsigned long)(s.elapsed_us / 1000ull),
                  (unsigned long)s.launched_us,
                  r8169::kernel::tx_burst_pending() ? 1u : 0u,
                  r8169::kernel::tx_burst_thread_alive() ? 1u : 0u);
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "burst")) {
        if (line->token_count < 5) {
            out.print(klog::level::ERROR,
                      "[ERROR] Usage: r8169 tx burst <len> <n> "
                      "[--no-merge] [--dst <mac>]\n");
            return KURD_t{};
        }

        uint32_t len = 0;
        uint32_t n = 0;
        if (!parse_u32_dec(line->tokens[3], &len) ||
            !parse_u32_dec(line->tokens[4], &n)) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 tx burst: bad len/n (decimal)\n");
            return KURD_t{};
        }

        r8169::kernel::tx_burst_params p{};
        p.len = len;
        p.n = n;
        p.merge = true;
        for (uint32_t i = 0; i < 6; ++i)
            p.dst_mac[i] = 0xFF;

        for (uint32_t i = 5; i < line->token_count; ++i) {
            if (tok_is(line->tokens[i], "--no-merge")) {
                p.merge = false;
            } else if (tok_is(line->tokens[i], "--dst")) {
                if (i + 1u >= line->token_count ||
                    !parse_mac(line->tokens[i + 1u], p.dst_mac)) {
                    out.print(klog::level::ERROR,
                              "[ERROR] r8169 tx burst: --dst needs a MAC "
                              "(aa:bb:cc:dd:ee:ff)\n");
                    return KURD_t{};
                }
                ++i;
            } else {
                out.print(klog::level::ERROR,
                          "[ERROR] r8169 tx burst: unknown option\n");
                return KURD_t{};
            }
        }

        if (len < r8169::kernel::kTxBurstMinLen ||
            len > r8169::kernel::kTxBurstMaxLen) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 tx burst: len %u..%u\n",
                      (unsigned)r8169::kernel::kTxBurstMinLen,
                      (unsigned)r8169::kernel::kTxBurstMaxLen);
            return KURD_t{};
        }
        if (n == 0 || n > r8169::kernel::kTxBurstMaxN) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 tx burst: n 1..%u\n",
                      (unsigned)r8169::kernel::kTxBurstMaxN);
            return KURD_t{};
        }
        if (r8169::kernel::state() != r8169::kernel::driver_state::online_poll) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 tx burst: device offline — "
                      "run `r8169 online` first\n");
            return KURD_t{};
        }

        r8169::kernel::kernel_platform& plat =
            r8169::kernel::active_platform();
        sink_scope scope(plat, out);

        const loc_code_t rc = r8169::kernel::tx_burst_launch(plat, p);
        out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
                  "r8169 tx burst: %s (rc=0x%lx) len=%lu n=%lu merge=%u\n",
                  rc == 0 ? "started" : "FAILED", (unsigned long)rc,
                  (unsigned long)len, (unsigned long)n,
                  p.merge ? 1u : 0u);
        return KURD_t{};
    }

    if (!tok_is(line->tokens[2], "ping")) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 tx: unknown action (stats / job / burst / ping)\n");
        return KURD_t{};
    }

    if (line->token_count < 6) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 tx ping <dst-mac> <src-ip> <dst-ip> "
                  "[count] [interval_ms] [payload_bytes]\n");
        return KURD_t{};
    }

    r8169::kernel::icmp_echo_params p{};
    if (!parse_mac(line->tokens[3], p.dst_mac)) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 tx ping: bad dst-mac (aa:bb:cc:dd:ee:ff)\n");
        return KURD_t{};
    }
    if (!parse_ipv4(line->tokens[4], &p.src_ip) ||
        !parse_ipv4(line->tokens[5], &p.dst_ip)) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 tx ping: bad src/dst IPv4 (a.b.c.d)\n");
        return KURD_t{};
    }

    uint32_t count = 1;
    uint32_t interval_ms = 0;
    uint32_t payload = 32;
    if (line->token_count >= 7 && !parse_u32_dec(line->tokens[6], &count)) {
        out.print(klog::level::ERROR, "[ERROR] r8169 tx ping: bad count\n");
        return KURD_t{};
    }
    if (line->token_count >= 8 && !parse_u32_dec(line->tokens[7], &interval_ms)) {
        out.print(klog::level::ERROR, "[ERROR] r8169 tx ping: bad interval_ms\n");
        return KURD_t{};
    }
    if (line->token_count >= 9 && !parse_u32_dec(line->tokens[8], &payload)) {
        out.print(klog::level::ERROR, "[ERROR] r8169 tx ping: bad payload\n");
        return KURD_t{};
    }
    if (count == 0 || count > 1000) {
        out.print(klog::level::ERROR, "[ERROR] r8169 tx ping: count 1..1000\n");
        return KURD_t{};
    }
    if (interval_ms > 60000) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 tx ping: interval_ms 0..60000\n");
        return KURD_t{};
    }
    if (payload > 1400) {
        out.print(klog::level::ERROR, "[ERROR] r8169 tx ping: payload 0..1400\n");
        return KURD_t{};
    }

    if (r8169::kernel::state() != r8169::kernel::driver_state::online_poll) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 tx ping: device offline — run `r8169 online` first\n");
        return KURD_t{};
    }
    // 没有 arm 就没有 TX 完成中断，`tx_wait` 会永久阻塞（本原语无超时）。
    // 与其让 kshell 挂死，不如在入口说清楚。
    if (!r8169::kernel::msix_armed()) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 tx ping: MSI-X 未 arm（无完成中断）— "
                  "先 `r8169 online <BDF>` 或 `r8169 msix on` + `r8169 msix arm`\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    r8169::controller* ctl = r8169::kernel::online_controller();
    if (ctl == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] r8169 tx ping: no controller\n");
        return KURD_t{};
    }
    uint8_t src_mac[6];
    mac_from_regs(ctl->r32(R::MAC0), ctl->r32(R::MAC4), src_mac);
    for (uint32_t i = 0; i < 6; ++i)
        p.src_mac[i] = src_mac[i];

    p.id = 0x5350;              // 'SP'：对端回包会原样带回
    p.payload_bytes = payload;

    uint8_t* frame = r8169::kernel::icmp_static_frame();
    uint32_t sent = 0;
    uint32_t failed = 0;

    out.print(klog::level::INFO,
              "tx ping: dst=%02x:%02x:%02x:%02x:%02x:%02x src=%02x:%02x:%02x:%02x:%02x:%02x "
              "count=%lu interval=%lu ms payload=%lu\n",
              p.dst_mac[0], p.dst_mac[1], p.dst_mac[2],
              p.dst_mac[3], p.dst_mac[4], p.dst_mac[5],
              p.src_mac[0], p.src_mac[1], p.src_mac[2],
              p.src_mac[3], p.src_mac[4], p.src_mac[5],
              (unsigned long)count, (unsigned long)interval_ms,
              (unsigned long)payload);

    for (uint32_t i = 0; i < count; ++i) {
        p.seq = (uint16_t)(i + 1u);
        const uint32_t len =
            r8169::kernel::icmp_build_echo(frame,
                                           r8169::kernel::icmp_static_capacity(), p);
        if (len == 0) {
            out.print(klog::level::ERROR, "[ERROR] tx ping: build failed\n");
            break;
        }

        r8169::kernel::tx_cookie cookie{};
        const uint64_t t0 = ktime::get_microsecond_stamp();
        loc_code_t rc = r8169::kernel::tx_submit(plat, frame, len, &cookie);
        const uint64_t t1 = ktime::get_microsecond_stamp();
        if (rc != 0) {
            ++failed;
            out.print(klog::level::ERROR,
                      "tx ping[%lu]: submit FAILED (rc=0x%lx) seq=%u len=%u\n",
                      (unsigned long)(i + 1u), (unsigned long)rc,
                      (unsigned)p.seq, (unsigned)len);
            break;
        }

        rc = r8169::kernel::tx_wait(plat, &cookie);
        const uint64_t t2 = ktime::get_microsecond_stamp();
        if (rc != 0) {
            ++failed;
            out.print(klog::level::ERROR,
                      "tx ping[%lu]: wait FAILED (rc=0x%lx) entry=%u\n",
                      (unsigned long)(i + 1u), (unsigned long)rc,
                      (unsigned)cookie.entry);
            break;
        }
        ++sent;

        // 每帧一行：submit 与 wait 的时间分开，门铃是否被立刻受理一眼可见。
        out.print(klog::level::INFO,
                  "tx ping[%lu]: seq=%u len=%u entry=%u submit_us=%lu wait_us=%lu\n",
                  (unsigned long)(i + 1u), (unsigned)p.seq, (unsigned)len,
                  (unsigned)cookie.entry,
                  (unsigned long)(t1 - t0), (unsigned long)(t2 - t1));

        if ((i + 1u) < count && interval_ms != 0)
            kthread_sleep((uint64_t)interval_ms * 1000ull);
    }

    const r8169::kernel::tx_stats s = r8169::kernel::tx_current();
    out.print(sent == count ? klog::level::INFO : klog::level::ERROR,
              "r8169 tx ping: %s sent=%lu/%lu failed=%lu | cur=%lu dirty=%lu "
              "submitted=%lu completed=%lu full_waits=%lu not_contig=%lu\n"
              "     回包应进 ipv4 订阅者；随后跑 `r8169 sub stats` 对账\n",
              (sent == count) ? "OK" : "FAILED",
              (unsigned long)sent, (unsigned long)count, (unsigned long)failed,
              (unsigned long)s.cur_seq, (unsigned long)s.dirty_seq,
              (unsigned long)s.submitted, (unsigned long)s.completed,
              (unsigned long)s.full_waits, (unsigned long)s.not_contig);
    return KURD_t{};
}

KURD_t do_dump(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage:\n"
                  "          r8169 dump mem <dst-mac> [burst] [limit_mb] <l2_payload>\n"
                  "          r8169 dump stats\n"
                  "          r8169 dump stop\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();

    if (tok_is(line->tokens[2], "stats")) {
        const r8169::kernel::r8169_board* b = r8169::kernel::board();
        if (b == nullptr) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 dump stats: no board\n");
            return KURD_t{};
        }
        const uint64_t now = ktime::get_microsecond_stamp();
        const uint64_t last = __atomic_load_n(&b->dump.last_update_us,
                                              __ATOMIC_RELAXED);
        const uint64_t age_ms = (last == 0 || now < last) ? 0 : (now - last) / 1000;
        // 重传率是策略健康的唯一廉价指标：正常链路应该是个位数，
        // 一旦上百就说明在洪泛（M2c 现场 96%）。判据见 spdb_memdump_draft §13.3。
        const uint64_t wire_frames =
            __atomic_load_n(&b->dump.frames, __ATOMIC_RELAXED);
        const uint64_t retx = __atomic_load_n(&b->dump.retrans, __ATOMIC_RELAXED);
        const uint64_t retx_pct = (wire_frames != 0) ? (retx * 100ull / wire_frames) : 0;
        out.print(klog::level::INFO,
                  "dump: tid=%lu phase=%lu session=0x%08lx\n"
                  "dump: seq=%lu acked=%lu frames=%lu bytes=%lu KiB retrans=%lu (%lu%%)\n"
                  "dump: l2=%lu data=%lu (协商值；0 = 还没过 probe)\n"
                  "dump: last_err=%lu age_ms=%lu%s\n",
                  (unsigned long)r8169::kernel::dump_tid(),
                  (unsigned long)__atomic_load_n(&b->dump.phase, __ATOMIC_RELAXED),
                  (unsigned long)__atomic_load_n(&b->dump.session, __ATOMIC_RELAXED),
                  (unsigned long)__atomic_load_n(&b->dump.seq, __ATOMIC_RELAXED),
                  (unsigned long)__atomic_load_n(&b->dump.acked, __ATOMIC_RELAXED),
                  (unsigned long)wire_frames,
                  (unsigned long)(__atomic_load_n(&b->dump.bytes, __ATOMIC_RELAXED) >> 10),
                  (unsigned long)retx,
                  (unsigned long)retx_pct,
                  (unsigned long)__atomic_load_n(&b->dump.l2_payload, __ATOMIC_RELAXED),
                  (unsigned long)__atomic_load_n(&b->dump.data_payload, __ATOMIC_RELAXED),
                  (unsigned long)__atomic_load_n(&b->dump.last_err, __ATOMIC_RELAXED),
                  (unsigned long)age_ms,
                  (age_ms > 5000 && r8169::kernel::dump_active())
                      ? "  [注意：>5s 没有进度更新]" : "");

        // 卡住时把 TX/ISR 现场一起打出来。判据：
        //   · submitted == completed、in_flight 很小 → 帧都「发完」了，
        //     丢包发生在对面或线上；
        //   · in_flight 卡在某个值 / completed 落后 → 描述符没被收割，
        //     是我们自己的 TX 路径（tx_wait 等的就是它）；
        //   · tx_err / last_status 里的 TxDescUnavail → 芯片报了发送侧错误。
        // 这三种形状对应完全不同的修法，别靠猜。
        if (age_ms > 5000 && r8169::kernel::dump_active()) {
            const r8169::kernel::tx_stats ts = r8169::kernel::tx_current();
            const r8169::kernel::isr_stats& is = r8169::kernel::isr_current();
            out.print(klog::level::WARNING,
                      "dump: tx submitted=%lu completed=%lu cur=%lu dirty=%lu "
                      "in_flight=%u full_waits=%lu doorbells=%lu rekicks=%lu\n"
                      "dump: isr irqs=%lu tx=%lu tx_err=%lu other=%lu stray=%lu "
                      "last_status=0x%04x\n",
                      (unsigned long)ts.submitted,
                      (unsigned long)ts.completed,
                      (unsigned long)ts.cur_seq,
                      (unsigned long)ts.dirty_seq,
                      (unsigned)ts.in_flight,
                      (unsigned long)ts.full_waits,
                      (unsigned long)ts.doorbells,
                      (unsigned long)ts.rekicks,
                      (unsigned long)is.irqs,
                      (unsigned long)is.tx,
                      (unsigned long)is.tx_err,
                      (unsigned long)is.other,
                      (unsigned long)is.stray,
                      (unsigned)is.last_status);
        }

        // tally 计数器：**无条件**在命令上下文里现采一次（不等 1 秒闸门）。
        // 引擎卡死/失败之后逐秒采样会随 tx_post 一起停，而"这一轮欠载了多少"
        // 正是跑完之后最需要的那个数。`TxOk` 是自证量：它必须跟着 submitted
        // 涨，否则这条 DMA 通路根本读不出东西，undrn 的任何值都不可用。
        {
            char tally_buf[192];
            if (r8169::kernel::dump_tally_report(tally_buf, sizeof(tally_buf)) != 0)
                out.print(klog::level::INFO, "dump: %s\n", tally_buf);
        }
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "stop")) {
        sink_scope scope(plat, out);
        const loc_code_t rc = r8169::kernel::dump_stop(plat);
        out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
                  "r8169 dump stop: %s (rc=0x%lx)\n",
                  rc == 0 ? "OK" : "FAILED", (unsigned long)rc);
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "log")) {
        // dump 线程的日志到不了日志卷（sink 只在命令期间绑定），
        // 必须在命令上下文把环再吐一遍，行才落盘。
        struct emit_ctx {
            exec_log_slice* out;
        } e{&out};
        uint32_t skipped = 0;
        const uint32_t n = r8169::kernel::dump_log_drain(
            [](void* p, const char* text) {
                static_cast<emit_ctx*>(p)->out->print(klog::level::INFO,
                                                     "dump| %s\n", text);
            },
            &e, &skipped);
        if (skipped != 0)
            out.print(klog::level::WARNING,
                      "r8169 dump log: 环被覆盖，丢了 %u 行（读游标落后于 1024 行窗口）\n",
                      skipped);
        if (n == 0) {
            out.print(klog::level::INFO,
                      "r8169 dump log: 没有新行（上一轮已吐过；`dump mem` 会重置环）\n");
        } else {
            out.print(klog::level::INFO,
                      "r8169 dump log: %u 行（旧的在上）\n", n);
        }
        return KURD_t{};
    }

    if (!tok_is(line->tokens[2], "mem")) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 dump: unknown action (mem / stats / log / stop)\n");
        return KURD_t{};
    }

    if (line->token_count < 4) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 dump mem <dst-mac> [burst] [limit_mb] <l2_payload> [--merge]\n"
                  "        l2_payload 必填：提议的数据帧 L2 载荷（128..9000，不含 14B 以太头）\n"
                  "        --merge    整批只敲一次门铃（默认逐帧一个门铃；两条路径同镜像并存）\n");
        return KURD_t{};
    }

    // `--merge` 是**位置无关**的开关：先滤掉，剩下的按位置解析。
    const token_t* arg[4];          // dst-mac / burst / limit_mb / l2_payload
    uint32_t narg = 0;
    bool merge = false;
    for (size_t i = 3; i < line->token_count; ++i) {
        if (tok_is(line->tokens[i], "--merge")) {
            merge = true;
            continue;
        }
        if (narg < sizeof(arg) / sizeof(arg[0]))
            arg[narg] = &line->tokens[i];
        ++narg;
    }
    if (narg == 0) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 dump mem <dst-mac> [burst] [limit_mb] <l2_payload> [--merge]\n");
        return KURD_t{};
    }

    uint8_t dst_mac[6];
    if (!parse_mac(*arg[0], dst_mac)) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 dump mem: bad dst-mac (aa:bb:cc:dd:ee:ff)\n");
        return KURD_t{};
    }

    uint32_t burst = 16;
    uint32_t limit_mb = 0;
    uint32_t l2_propose = 0;
    if (narg >= 2 && !parse_u32_dec(*arg[1], &burst)) {
        out.print(klog::level::ERROR, "[ERROR] r8169 dump mem: bad burst\n");
        return KURD_t{};
    }
    if (narg >= 3 && !parse_u32_dec(*arg[2], &limit_mb)) {
        out.print(klog::level::ERROR, "[ERROR] r8169 dump mem: bad limit_mb\n");
        return KURD_t{};
    }
    // 帧尺寸没有默认值：默认值就是下一处硬编码，而 9K 在 r8169 上坏帧率高。
    // 显式给，且这个数只是**提议**——对端 probe_ack 里点头的那个才算数。
    if (narg < 4 || !parse_u32_dec(*arg[3], &l2_propose)) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 dump mem: 缺 l2_payload"
                  "（提议的数据帧 L2 载荷，例如 4000 / 9000）\n");
        return KURD_t{};
    }
    if (burst == 0 || burst > r8169::kernel::dump_max_burst()) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 dump mem: burst 1..%u\n",
                  (unsigned)r8169::kernel::dump_max_burst());
        return KURD_t{};
    }
    if (l2_propose < spdb::md::kMinL2Payload ||
        l2_propose > spdb::md::kMaxL2Payload) {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 dump mem: l2_payload %u..%u\n",
                  (unsigned)spdb::md::kMinL2Payload,
                  (unsigned)spdb::md::kMaxL2Payload);
        return KURD_t{};
    }

    sink_scope scope(plat, out);
    const loc_code_t rc =
        r8169::kernel::dump_start(plat, dst_mac, burst,
                                  (uint64_t)limit_mb << 20, l2_propose, merge);
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "r8169 dump mem: %s (rc=0x%lx) merge=%s — 进度看 `r8169 dump stats`\n",
              rc == 0 ? "started" : "FAILED", (unsigned long)rc,
              merge ? "on" : "off");
    return KURD_t{};
}

KURD_t do_board(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 board on|off|dump\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    const r8169::kernel::board_heap_usage before = r8169::kernel::heap_usage();

    if (tok_is(line->tokens[2], "on")) {
        if (!confirm_r8169("r8169 board on"))
            return KURD_t{};
        const bool ok = r8169::kernel::board_create();
        out.print(ok ? klog::level::INFO : klog::level::ERROR,
                  "r8169 board on: %s | heap used %lu -> %lu (alloc=%lu free=%lu)\n",
                  ok ? "OK" : "FAILED (already exists or no heap)",
                  (unsigned long)before.used_bytes,
                  (unsigned long)r8169::kernel::heap_usage().used_bytes,
                  (unsigned long)before.stat_alloc,
                  (unsigned long)before.stat_free);
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "off")) {
        // 画板是 worker/订阅者的等待队列、L2 环、文本环所在处：
        // 任一线程还活着时释放画板 = 让线程等在已释放的内存上。
        if (r8169::kernel::dump_active()) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 board off: dump thread still running — "
                      "run `r8169 dump stop` first\n");
            return KURD_t{};
        }
        if (r8169::kernel::rx_sub_active()) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 board off: subscribers still running — "
                      "run `r8169 sub stop` first\n");
            return KURD_t{};
        }
        if (r8169::kernel::rx_worker_active()) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 board off: worker still running — "
                      "run `r8169 worker stop` first\n");
            return KURD_t{};
        }
        if (!confirm_r8169("r8169 board off"))
            return KURD_t{};
        r8169::kernel::board_destroy();
        const auto after = r8169::kernel::heap_usage();
        out.print(klog::level::INFO,
                  "r8169 board off: done | heap used %lu -> %lu (alloc=%lu free=%lu)\n",
                  (unsigned long)before.used_bytes, (unsigned long)after.used_bytes,
                  (unsigned long)after.stat_alloc, (unsigned long)after.stat_free);
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "dump")) {
        const r8169::kernel::r8169_board* b = r8169::kernel::board();
        if (b == nullptr) {
            out.print(klog::level::ERROR, "r8169 board dump: no board\n");
            return KURD_t{};
        }
        char cap0[24], cap1[24], cap2[24], cap3[24];
        capture_text(b->l2.capture[0].seq, cap0, (uint32_t)sizeof(cap0));
        capture_text(b->l2.capture[1].seq, cap1, (uint32_t)sizeof(cap1));
        capture_text(b->l2.capture[2].seq, cap2, (uint32_t)sizeof(cap2));
        capture_text(b->l2.capture[3].seq, cap3, (uint32_t)sizeof(cap3));
        out.print(klog::level::INFO,
                  "board: phase=%lu stop=%lu fatal=%lu wake=%lu\n"
                  "board: worker tid=%lu cpu=%lu rounds=%lu frames=%lu hb=%lu\n"
                  "board: log head=%lu tail=%lu dropped=%lu\n"
                  "board: l2 pub=%lu other=%lu drop=%lu (short=%lu len=%lu status=%lu frag=%lu)\n"
                  "board: l2 capture ipv4=%s ipv6=%s arp=%s spdb=%s (- = 未抓到)\n",
                  (unsigned long)b->phase, (unsigned long)b->stop,
                  (unsigned long)b->fatal,
                  (unsigned long)r8169::kernel::rx_doorbell_seq(),
                  (unsigned long)b->worker_tid, (unsigned long)b->worker_cpu,
                  (unsigned long)b->worker_rounds, (unsigned long)b->worker_frames,
                  (unsigned long)b->worker_hb_us,
                  (unsigned long)b->log_head, (unsigned long)b->log_tail,
                  (unsigned long)b->log_dropped,
                  (unsigned long)b->l2.published,
                  (unsigned long)b->l2.other,
                  (unsigned long)b->l2.strict_drop,
                  (unsigned long)b->l2.drop_short,
                  (unsigned long)b->l2.drop_len,
                  (unsigned long)b->l2.drop_status,
                  (unsigned long)b->l2.drop_frag,
                  cap0, cap1, cap2, cap3);
        return KURD_t{};
    }

    out.print(klog::level::ERROR, "[ERROR] r8169 board: unknown action (on/off/dump)\n");
    return KURD_t{};
}

KURD_t do_worker(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 worker start|stop\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    loc_code_t rc = 0;
    if (tok_is(line->tokens[2], "start")) {
        if (!confirm_r8169("r8169 worker start"))
            return KURD_t{};
        rc = r8169::kernel::rx_worker_start(plat);
    } else if (tok_is(line->tokens[2], "stop")) {
        // 订阅者还活着时不能停生产者：它们会永远等在 L2 上。
        if (r8169::kernel::rx_sub_active()) {
            out.print(klog::level::ERROR,
                      "[ERROR] r8169 worker stop: subscribers still running — "
                      "run `r8169 sub stop` first\n");
            return KURD_t{};
        }
        if (!confirm_r8169("r8169 worker stop"))
            return KURD_t{};
        rc = r8169::kernel::rx_worker_stop(plat);
    } else {
        out.print(klog::level::ERROR,
                  "[ERROR] r8169 worker: unknown action (start/stop)\n");
        return KURD_t{};
    }

    r8169::kernel::r8169_board* b = r8169::kernel::board();
    const unsigned long pub = (b != nullptr)
                                  ? (unsigned long)b->l2.published : 0ul;
    const unsigned long subs = (unsigned long)r8169::kernel::rx_sub_active_count();
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "r8169 worker: %s (rc=0x%lx) active=%u tid=%lu faults=0x%x "
              "l2_published=%lu sub_active=%lu\n",
              rc == 0 ? "OK" : "FAILED", (unsigned long)rc,
              r8169::kernel::rx_worker_active() ? 1u : 0u,
              (unsigned long)r8169::kernel::rx_worker_tid(),
              r8169::kernel::rx_worker_faults(), pub, subs);
    return KURD_t{};
}

KURD_t do_sub(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: r8169 sub start|stats|stop\n");
        return KURD_t{};
    }

    r8169::kernel::kernel_platform& plat = r8169::kernel::active_platform();
    sink_scope scope(plat, out);

    if (tok_is(line->tokens[2], "start")) {
        if (!confirm_r8169("r8169 sub start"))
            return KURD_t{};
        const loc_code_t rc = r8169::kernel::rx_sub_start(plat);
        out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
                  "r8169 sub start: %s (rc=0x%lx) active=%u faults=0x%x "
                  "log=%s run=%u\n",
                  rc == 0 ? "OK" : "FAILED", (unsigned long)rc,
                  (unsigned)r8169::kernel::rx_sub_active_count(),
                  r8169::kernel::rx_sub_faults(),
                  r8169::kernel::rxlog_active() ? "ready" : "disabled",
                  (unsigned)r8169::kernel::rxlog_run());
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "stop")) {
        if (!confirm_r8169("r8169 sub stop"))
            return KURD_t{};
        const loc_code_t rc = r8169::kernel::rx_sub_stop(plat);
        out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
                  "r8169 sub stop: %s (rc=0x%lx) active=%u faults=0x%x\n",
                  rc == 0 ? "OK" : "FAILED", (unsigned long)rc,
                  (unsigned)r8169::kernel::rx_sub_active_count(),
                  r8169::kernel::rx_sub_faults());
        return KURD_t{};
    }

    if (tok_is(line->tokens[2], "stats")) {
        r8169::kernel::r8169_board* b = r8169::kernel::board();
        if (b == nullptr) {
            out.print(klog::level::ERROR, "r8169 sub stats: no board\n");
            return KURD_t{};
        }

        // 给四个订阅者一个调度窗口，把上一批门铃的事件处理完。
        kthread_sleep(2000);

        // 有落盘通道时先把环搬进文件（并回显每类前 4 行）；没有则下面
        // 的 sample pop 直接从内存环取，环里其余行保持不动。
        if (r8169::kernel::rxlog_active())
            r8169::kernel::rxlog_drain(plat, true);

        uint64_t matched_total = 0;
        uint64_t logged_total  = 0;
        uint64_t lost_total    = 0;
        uint64_t torn_total    = 0;

        for (uint32_t i = 0; i < r8169::kernel::kRxSubCount; ++i) {
            const r8169::kernel::rx_sub_state& st = b->subs[i];
            const r8169::kernel::rx_text_ring& ring = b->rx_text[i];
            const char* name = r8169::kernel::rx_sub_name(i);

            out.print(klog::level::INFO,
                      "sub[%u] %s: tid=%lu ready=%u alive=%u matched=%lu "
                      "logged=%lu drop=%lu lost=%lu torn=%lu bad=%lu trunc=%lu "
                      "start=%lu cursor=%lu last_seq=%lu last_n=%lu "
                      "max_block_us=%lu\n",
                      (unsigned)i, name,
                      (unsigned long)st.tid, (unsigned)st.ready,
                      (unsigned)st.alive, (unsigned long)st.matched,
                      (unsigned long)st.logged, (unsigned long)ring.dropped,
                      (unsigned long)st.lost, (unsigned long)st.torn,
                      (unsigned long)st.bad, (unsigned long)st.truncated,
                      (unsigned long)st.start_seq, (unsigned long)st.cursor,
                      (unsigned long)st.last_seq, (unsigned long)st.last_n,
                      (unsigned long)st.max_block_us);

            matched_total += st.matched;
            logged_total  += st.logged;
            lost_total    += st.lost;
            torn_total    += st.torn;

            char linebuf[r8169::kernel::kRxLineBytes];
            uint32_t n = 0;
            uint32_t shown = 0;
            while (shown < 4 &&
                   r8169::kernel::rx_text_pop(b->rx_text[i], linebuf,
                                              (uint32_t)sizeof(linebuf), &n)) {
                out.print(klog::level::INFO, "  [%s] %s\n", name, linebuf);
                ++shown;
            }

            const uint64_t pending =
                __atomic_load_n(&ring.head, __ATOMIC_ACQUIRE) -
                __atomic_load_n(&ring.tail, __ATOMIC_ACQUIRE);
            if (pending > 0) {
                out.print(klog::level::INFO, "  [%s] ... pending=%lu\n",
                          name, (unsigned long)pending);
            }
        }

        out.print(klog::level::INFO,
                  "l2: published=%lu wake=%lu other=%lu strict_drop=%lu "
                  "(short=%lu len=%lu status=%lu frag=%lu)\n",
                  (unsigned long)b->l2.published,
                  (unsigned long)b->l2.wake_seq,
                  (unsigned long)b->l2.other,
                  (unsigned long)b->l2.strict_drop,
                  (unsigned long)b->l2.drop_short,
                  (unsigned long)b->l2.drop_len,
                  (unsigned long)b->l2.drop_status,
                  (unsigned long)b->l2.drop_frag);

        const r8169::kernel::isr_stats& isr = r8169::kernel::isr_current();
        out.print(klog::level::INFO,
                  "irq: isr=%lu rx=%lu stray=%lu other=%lu no_ctl=%lu "
                  "last=0x%04x armed=%u\n",
                  (unsigned long)isr.irqs, (unsigned long)isr.rx,
                  (unsigned long)isr.stray, (unsigned long)isr.other,
                  (unsigned long)isr.no_ctl, (unsigned)isr.last_status,
                  r8169::kernel::msix_armed() ? 1u : 0u);

        out.print(klog::level::INFO,
                  "worker: rounds=%lu frames=%lu | sub active=%u faults=0x%x\n",
                  (unsigned long)b->worker_rounds,
                  (unsigned long)b->worker_frames,
                  (unsigned)r8169::kernel::rx_sub_active_count(),
                  r8169::kernel::rx_sub_faults());

        const uint64_t consumed = matched_total + b->l2.other;
        const long long delta =
            (long long)b->l2.published - (long long)consumed;
        out.print(klog::level::INFO,
                  "balance: sum(matched)=%lu + other=%lu = %lu vs published=%lu "
                  "(delta=%lld) logged=%lu lost=%lu torn=%lu\n",
                  (unsigned long)matched_total,
                  (unsigned long)b->l2.other,
                  (unsigned long)consumed,
                  (unsigned long)b->l2.published,
                  (long long)delta,
                  (unsigned long)logged_total,
                  (unsigned long)lost_total,
                  (unsigned long)torn_total);

        // delta != 0 有两种成因，日志要能直接区分，不让人去猜：
        //   · 订阅者还没跑完最后一批 → 再等一下、再跑一次 stats；
        //   · 事件是在订阅者 start 之前发布的（cursor 一开始就等于 published）
        //     → 跳过的历史不会补发，需要重新发包（ISR 门铃）。
        if (delta != 0) {
            const uint64_t start0 =
                __atomic_load_n(&b->subs[0].start_seq, __ATOMIC_RELAXED);
            if (start0 != 0 && matched_total == 0) {
                out.print(klog::level::WARNING,
                          "balance: 未消费的事件都在 sub start 之前发布"
                          "（start=%lu）——订阅者不追溯历史；"
                          "确认 `r8169 msix arm` 已打开后重新发包\n",
                          (unsigned long)start0);
            } else {
                out.print(klog::level::WARNING,
                          "balance: delta 非 0 可能是订阅者还没处理完——"
                          "稍等再跑一次 `r8169 sub stats`\n");
            }
        }
        return KURD_t{};
    }

    out.print(klog::level::ERROR,
              "[ERROR] r8169 sub: unknown action (start/stats/stop)\n");
    return KURD_t{};
}

KURD_t cmd_r8169(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        print_usage(out);
        return KURD_t{};
    }

    if (tok_is(line->tokens[1], "poll_test"))
        return do_poll_test(line, out);
    if (tok_is(line->tokens[1], "online"))
        return do_online(line, out);
    if (tok_is(line->tokens[1], "offline"))
        return do_offline(line, out);
    if (tok_is(line->tokens[1], "rmon"))
        return do_rmon(line, out);
    if (tok_is(line->tokens[1], "mxpkt"))
        return do_mxpkt(line, out);
    if (tok_is(line->tokens[1], "msix"))
        return do_msix(line, out);
    if (tok_is(line->tokens[1], "board"))
        return do_board(line, out);
    if (tok_is(line->tokens[1], "worker"))
        return do_worker(line, out);
    if (tok_is(line->tokens[1], "sub"))
        return do_sub(line, out);
    if (tok_is(line->tokens[1], "tx"))
        return do_tx(line, out);
    if (tok_is(line->tokens[1], "dump"))
        return do_dump(line, out);

    out.print(klog::level::ERROR,
              "[ERROR] r8169: unknown subcommand "
              "(poll_test / online / offline / rmon / mxpkt / msix / board / worker / sub / tx / dump)\n");
    return KURD_t{};
}

const kshell_v2_cmd_t g_r8169_v2_command_table[] = {
    {"r8169",
     "RTL8168 <poll_test <BDF> | online <BDF> [bare] | offline | rmon | "
     "tx ping|burst|job|stats>",
     cmd_r8169, command_risk_level_t::SAFE, false},
};

}  // namespace

void register_r8169_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_r8169_v2_command_table,
        sizeof(g_r8169_v2_command_table) / sizeof(g_r8169_v2_command_table[0]));

    // TX burst 是后台作业：顺序脚本前端据此在每行前有界等待。
    r8169::kernel::tx_burst_register_job();
}
