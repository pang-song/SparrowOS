/**
 * r8169_kshell_commands.cpp — kshell `r8169` 命令面（v1）
 *
 * 命令：
 *   r8169 online <BDF> [initramfs_pa]
 *        定位 → 身份门禁 → 静默 → PHY 固件 → 自协商 → TX 环 → MSI-X
 *   r8169 offline
 *   r8169 status
 *   r8169 tx [count]        发 count 轮广播帧（60 B + 9014 B 交替）并等完成
 *
 * 固件两层分工（设计方 2026-12-01）：
 *   · 命令可以显式给 initramfs.img 的物理地址；
 *   · 省略时退回内核资产表里的 `initramfs movable`（与 kshell 脚本前端
 *     同一来源），这样无人值守脚本不需要知道本 boot 的装载地址；
 *   · 设备层只接收 `r8169_blob_desc{data,bytes}`，不认识 initramfs。
 *
 * 对象存放：`r8169_device_v1_t` 含自指针位图，禁止拷贝/移动，也不能靠
 * 全局 C++ 构造函数。这里静态存储 + placement new，只在首次 online 时
 * 构造一次；offline / online 复用同一对象（BAR 映射与 generation 保留）。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"
#include "r8169_kshell_internal.hpp"                   // 后台 TX 作业（burst / job）

#include "abi/asset_names.h"                          // asset_names::initramfs
#include "abi/boot.h"                                 // movable_file_entry_t
#include "abi/os_error_definitions.h"                 // set_result_fail_and_error_level
#include "boot/asset_table.h"                         // g_asset_table
#include "init/initramfs_lookup.h"                    // initramfs_lookup
#include "ktime.h"                                    // 时间戳
#include "log/exec_log_slice.h"                       // exec_log_slice
#include "log/printk.h"                               // klog::level
#include "memory/AddresSpace.h"                       // kernel_va_to_phys_contiguous
#include "memory/FreePagesAllocator.h"                // TX 冒烟缓冲
#include "memory/kpoolmemmgr.h"                       // placement new
#include "memory/main_phyaddr_access_window.h"        // PHYACC_VA
#include "net/netdev_bringup.h"                        // netdev::claimed / release
#include "shell/kshell_commands.h"                    // line_t / token_t
#include "shell/kshell_v2.h"                          // kshell_v2_cmd_t

namespace {

using r8169_v1 = r8169_device_v1_t;

/// kshell handler 的失败返回：result 字段非 0，脚本前端据此计入 failed。
KURD_t fail_now() { return set_result_fail_and_error_level(KURD_t{}); }

/// 后台 TX 作业还活着时，会并行动硬件的命令一律拒绝（单设备单作业）。
bool refuse_if_job_busy(exec_log_slice& out, const char* what)
{
    if (!r8169_shell::job_busy())
        return false;
    out.print(klog::level::WARNING,
              "[r8169] %s: BUSY — tx burst job still pending "
              "(wait for `r8169 tx job` to report done/failed)\n", what);
    return true;
}

alignas(64) uint8_t g_dev_storage[sizeof(r8169_v1)];
r8169_v1* g_dev = nullptr;
pcie_cfg::bdf_t g_bdf{};

constexpr const char* kFwPath = "/firmware/rtl8168h-2.fw";

bool tok_is(const token_t& t, const char* s)
{
    if (t.str == nullptr || s == nullptr)
        return false;
    size_t n = 0;
    while (s[n] != '\0')
        ++n;
    if (t.len != n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (t.str[i] != s[i])
            return false;
    }
    return true;
}

bool parse_hex_span(const char* s, size_t n, uint32_t* out)
{
    if (s == nullptr || out == nullptr || n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        uint32_t d = 0;
        if (c >= '0' && c <= '9')       d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')  d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')  d = (uint32_t)(c - 'A' + 10);
        else                            return false;
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

bool parse_bdf(const token_t& t, pcie_cfg::bdf_t* out)
{
    if (out == nullptr || t.len == 0)
        return false;

    const char* parts[3] = {nullptr, nullptr, nullptr};
    size_t lens[3] = {0, 0, 0};
    int np = 0;
    size_t start = 0;
    for (size_t i = 0; i < t.len; ++i) {
        if (t.str[i] != ':')
            continue;
        if (np >= 2)
            return false;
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

bool bdf_equal(const pcie_cfg::bdf_t& a, const pcie_cfg::bdf_t& b)
{
    return a.seg == b.seg && a.bus == b.bus && a.dev == b.dev && a.func == b.func;
}

/**
 * 固件定位（kshell 层）。
 *   addr_token 非空 → 调用方给出 initramfs.img 的物理地址；
 *   否则 → 资产表里的 initramfs 描述符（与脚本前端同一来源）。
 */
bool load_fw(const token_t* addr_token, r8169_blob_desc* out,
             exec_log_slice& log)
{
    if (out == nullptr)
        return false;
    out->data = nullptr;
    out->bytes = 0;

    uint64_t hdr_pa = 0;
    if (addr_token != nullptr) {
        uint64_t pa = 0;
        if (!token_to_uint64(*addr_token, &pa) || pa == 0) {
            log.print(klog::level::ERROR,
                      "[r8169] fw: initramfs_pa argument is not a number\n");
            return false;
        }
        hdr_pa = pa;
        log.print(klog::level::INFO,
                  "[r8169] fw: using caller initramfs pa=0x%lx\n",
                  static_cast<unsigned long>(hdr_pa));
    } else {
        if (g_asset_table == nullptr) {
            log.print(klog::level::ERROR,
                      "[r8169] fw: asset table unavailable; pass initramfs_pa\n");
            return false;
        }
        const asset_table_entry* e =
            g_asset_table->read(asset_names::initramfs);
        if (e == nullptr || e->data == nullptr ||
            e->desc_size != sizeof(movable_file_entry_t)) {
            log.print(klog::level::ERROR,
                      "[r8169] fw: initramfs asset missing/invalid\n");
            return false;
        }
        const auto file =
            *static_cast<const movable_file_entry_t*>(e->data);
        if (file.base_ppn == 0 || file.size == 0) {
            log.print(klog::level::ERROR,
                      "[r8169] fw: initramfs descriptor empty\n");
            return false;
        }
        hdr_pa = static_cast<uint64_t>(file.base_ppn) << 12;
        log.print(klog::level::INFO,
                  "[r8169] fw: using asset-table initramfs pa=0x%lx\n",
                  static_cast<unsigned long>(hdr_pa));
    }

    // 返回值与 hdr 同一地址空间：传 PHYACC_VA 就拿 PHYACC_VA，不再套第二层。
    const auto* hdr = reinterpret_cast<const initramfs_header*>(
        static_cast<uintptr_t>(PHYACC_VA(hdr_pa)));
    uint64_t size = 0;
    const uint64_t va = initramfs_lookup(hdr, kFwPath, &size);
    if (va == 0 || size == 0 || size > 0xFFFFFFFFull) {
        log.print(klog::level::ERROR,
                  "[r8169] fw: %s not found in initramfs\n", kFwPath);
        return false;
    }

    out->data = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(va));
    out->bytes = static_cast<uint32_t>(size);
    log.print(klog::level::INFO,
              "[r8169] fw: %s bytes=%u\n", kFwPath,
              static_cast<unsigned>(out->bytes));
    return true;
}

void print_status(r8169_v1& dev, exec_log_slice& out)
{
    out.print(klog::level::NOTICE,
              "[r8169] phase=%u vendor=%04x device=%04x rev=%02x "
              "xid=0x%03x mac_ver=%u chip=%s\n",
              static_cast<unsigned>(dev.phase()),
              static_cast<unsigned>(dev.vendor_id()),
              static_cast<unsigned>(dev.device_id()),
              static_cast<unsigned>(dev.revision()),
              static_cast<unsigned>(dev.xid()),
              static_cast<unsigned>(dev.mac_version()),
              dev.chip_name());
    out.print(klog::level::NOTICE,
              "[r8169] bar=%u pa=0x%lx bytes=0x%lx fw=%s link_state=%u "
              "speed=%u fd=%u\n",
              static_cast<unsigned>(dev.bar_index()),
              static_cast<unsigned long>(dev.bar_pa()),
              static_cast<unsigned long>(dev.bar_bytes()),
              dev.fw_name() != nullptr ? dev.fw_name() : "(none)",
              static_cast<unsigned>(dev.link_state()),
              static_cast<unsigned>(dev.stats().link_speed_mbps),
              dev.stats().link_full_duplex ? 1u : 0u);
    out.print(klog::level::NOTICE,
              "[r8169] reset1=%lu reset2=%lu zero_ok=%u fw_ok=%u link_up=%u "
              "link_ms=%u settle_ms=%u link_evt=%lu/%lu\n",
              static_cast<unsigned long>(dev.stats().reset_polls_used),
              static_cast<unsigned long>(dev.stats().reset2_polls_used),
              dev.stats().quiesce_zero_verified ? 1u : 0u,
              dev.stats().phy_fw_ok ? 1u : 0u,
              dev.stats().link_up ? 1u : 0u,
              static_cast<unsigned>(dev.stats().link_waited_ms),
              static_cast<unsigned>(dev.stats().link_settle_ms),
              static_cast<unsigned long>(dev.stats().link_up_events),
              static_cast<unsigned long>(dev.stats().link_down_events));
    out.print(klog::level::NOTICE,
              "[r8169] tx batches=%lu/%lu frames=%lu/%lu doorbells=%lu "
              "reclaimed=%lu stuck=%lu free=%u\n",
              static_cast<unsigned long>(dev.stats().batches_completed),
              static_cast<unsigned long>(dev.stats().batches_submitted),
              static_cast<unsigned long>(dev.stats().frames_completed),
              static_cast<unsigned long>(dev.stats().frames_submitted),
              static_cast<unsigned long>(dev.stats().doorbells),
              static_cast<unsigned long>(dev.stats().reclaimed_slots),
              static_cast<unsigned long>(dev.stats().tx_stuck_polls),
              static_cast<unsigned>(dev.tx_free_slots()));
    out.print(klog::level::NOTICE,
              "[r8169] msix active=%u vec=0x%02x cap=0x%02x vectors=%u "
              "ctrl0=0x%04x armed=0x%04x irqs=%lu entries=%lu spurious=%lu "
              "ackwin=%lu rekick=%lu\n",
              dev.msix_active() ? 1u : 0u,
              static_cast<unsigned>(dev.msix_vector()),
              static_cast<unsigned>(dev.msix_cap_offset()),
              static_cast<unsigned>(dev.msix_vectors()),
              static_cast<unsigned>(dev.msix_ctrl_at_probe()),
              static_cast<unsigned>(dev.intr_mask_armed()),
              static_cast<unsigned long>(dev.stats().tx_irqs),
              static_cast<unsigned long>(dev.stats().isr_entries),
              static_cast<unsigned long>(dev.stats().isr_spurious),
              static_cast<unsigned long>(dev.stats().ack_window_events),
              static_cast<unsigned long>(dev.stats().doorbell_rekicks));

    const auto& rs = dev.rx_stats();
    out.print(klog::level::NOTICE,
              "[r8169] rx ready=%u frames=%lu bytes=%lu sink=%lu woke=%lu "
              "unhandled=%lu/%lu/%lu/%lu/%lu bad=%lu runt=%lu oversize=%lu "
              "frag=%lu irqs=%lu ovf=%lu rxerr=%lu\n",
              dev.rx_ready() ? 1u : 0u,
              static_cast<unsigned long>(rs.frames),
              static_cast<unsigned long>(rs.bytes),
              static_cast<unsigned long>(rs.sink_delivered),
              static_cast<unsigned long>(rs.sink_woke),
              static_cast<unsigned long>(rs.unhandled[0]),
              static_cast<unsigned long>(rs.unhandled[1]),
              static_cast<unsigned long>(rs.unhandled[2]),
              static_cast<unsigned long>(rs.unhandled[3]),
              static_cast<unsigned long>(rs.unhandled[4]),
              static_cast<unsigned long>(rs.bad_frame),
              static_cast<unsigned long>(rs.runt),
              static_cast<unsigned long>(rs.oversize),
              static_cast<unsigned long>(rs.fragmented),
              static_cast<unsigned long>(dev.stats().rx_irqs),
              static_cast<unsigned long>(dev.stats().rx_overflow_irqs),
              static_cast<unsigned long>(dev.stats().rx_err_irqs));
}

KURD_t do_online(const line_t& line, exec_log_slice& out)
{
    // SPDB 前端已经占用本驱动实例：不允许 kshell 命令重新 online 同一张卡。
    if (netdev::claimed("r8169")) {
        out.print(klog::level::ERROR,
                  "[r8169] online: device is claimed by the kshell net frontend\n");
        return fail_now();
    }
    if (line.token_count < 3) {
        out.print(klog::level::ERROR,
                  "[r8169] usage: r8169 online <BDF> [initramfs_pa]\n");
        return KURD_t{};
    }

    pcie_cfg::bdf_t bdf{};
    if (!parse_bdf(line.tokens[2], &bdf)) {
        out.print(klog::level::ERROR,
                  "[r8169] online: bad BDF (want [seg:]bus:dev.func)\n");
        return fail_now();
    }

    if (refuse_if_job_busy(out, "online"))
        return fail_now();

    if (g_dev == nullptr) {
        g_dev = new (g_dev_storage) r8169_v1(bdf);
        g_bdf = bdf;
    } else if (!bdf_equal(g_bdf, bdf)) {
        out.print(klog::level::ERROR,
                  "[r8169] online: object already bound to another BDF; "
                  "reboot to switch devices\n");
        return KURD_t{};
    }

    const token_t* addr = (line.token_count >= 4) ? &line.tokens[3] : nullptr;
    r8169_blob_desc fw{};
    if (!load_fw(addr, &fw, out)) {
        out.print(klog::level::ERROR, "[r8169] online: firmware lookup failed\n");
        return KURD_t{};
    }

    const loc_code_t rc = g_dev->online(&fw);
    out.print(rc == 0 ? klog::level::NOTICE : klog::level::ERROR,
              "[r8169] online: %s (phase=%u)\n",
              rc == 0 ? "OK" : "FAILED",
              static_cast<unsigned>(g_dev->phase()));
    print_status(*g_dev, out);
    return KURD_t{};
}

KURD_t do_offline(exec_log_slice& out)
{
    if (netdev::claimed("r8169")) {
        out.print(klog::level::ERROR,
                  "[r8169] offline: device is claimed by the kshell net frontend\n");
        return fail_now();
    }
    if (refuse_if_job_busy(out, "offline"))
        return fail_now();
    if (g_dev == nullptr) {
        out.print(klog::level::INFO, "[r8169] offline: no device\n");
        return KURD_t{};
    }
    const loc_code_t rc = g_dev->offline();
    out.print(rc == 0 ? klog::level::NOTICE : klog::level::ERROR,
              "[r8169] offline: %s (phase=%u)\n",
              rc == 0 ? "OK" : "FAILED",
              static_cast<unsigned>(g_dev->phase()));
    return KURD_t{};
}

KURD_t do_status(exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::INFO, "[r8169] status: no device object\n");
        return KURD_t{};
    }
    print_status(*g_dev, out);
    return KURD_t{};
}

void print_msix_line(r8169_v1& dev, const char* tag, exec_log_slice& out);

/// TX 冒烟：只用广播帧，不要求对端；完成判据是描述符 DescOwn 被清。
KURD_t do_tx(const line_t& line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "tx"))
        return fail_now();
    if (g_dev == nullptr || g_dev->phase() != r8169_v1::phase_t::tx_ready) {
        out.print(klog::level::ERROR,
                  "[r8169] tx: device not tx_ready (run online first)\n");
        return KURD_t{};
    }

    uint64_t cycles = 3;
    if (line.token_count >= 3) {
        uint64_t v = 0;
        if (!token_to_uint64(line.tokens[2], &v) || v == 0 || v > 32) {
            out.print(klog::level::ERROR,
                      "[r8169] tx: count must be 1..32\n");
            return KURD_t{};
        }
        cycles = v;
    }

    uint8_t mac[6] = {0};
    if (!g_dev->station_mac(mac)) {
        out.print(klog::level::ERROR, "[r8169] tx: station MAC unknown\n");
        return KURD_t{};
    }

    constexpr uint64_t kFrameBytes = 16384;   // 4 页，容得下 9014 B
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kFrameBytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        out.print(klog::level::ERROR, "[r8169] tx: frame buffer alloc failed\n");
        return KURD_t{};
    }

    auto* buf = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));

    uint64_t ok = 0;
    uint64_t fail = 0;
    for (uint64_t c = 0; c < cycles; ++c) {
        const uint16_t len = (c & 1u) ? 9014u : 60u;
        __builtin_memset(buf, 0, kFrameBytes);

        buf[0] = 0xFF; buf[1] = 0xFF; buf[2] = 0xFF;
        buf[3] = 0xFF; buf[4] = 0xFF; buf[5] = 0xFF;
        for (uint32_t i = 0; i < 6; ++i)
            buf[6 + i] = mac[i];
        buf[12] = 0x88; buf[13] = 0xB5;      // 实验 EtherType
        for (uint16_t i = 14; i < len; ++i)
            buf[i] = static_cast<uint8_t>(i + c);

        r8169_frame_descriptor_t fd{};
        fd.frame_base = pa;
        fd.len = len;

        uint64_t token = 0;
        const loc_code_t src = g_dev->send_frame_async(&fd, 1, &token);
        if (src != 0) {
            ++fail;
            out.print(klog::level::ERROR,
                      "[r8169] tx: cycle %lu submit failed\n",
                      static_cast<unsigned long>(c));
            continue;
        }
        // 走真实数据面语义：tx_wait_on 真睡、等中断唤醒、没有超时出口。
        // 卡死就是 bug（Linux 不卡），不许用轮询把它盖过去。
        const loc_code_t wrc = g_dev->tx_wait_on(token);
        if (wrc == 0) {
            ++ok;
        } else {
            ++fail;
            out.print(klog::level::ERROR,
                      "[r8169] tx: cycle %lu wait failed (phase=%u)\n",
                      static_cast<unsigned long>(c),
                      static_cast<unsigned>(g_dev->phase()));
        }
    }

    (void)FreePagesAllocator::free(pa, kFrameBytes);
    out.print(fail == 0 ? klog::level::NOTICE : klog::level::ERROR,
              "[r8169] tx: verdict %s ok=%lu fail=%lu cycles=%lu\n",
              fail == 0 ? "PASS" : "FAIL",
              static_cast<unsigned long>(ok),
              static_cast<unsigned long>(fail),
              static_cast<unsigned long>(cycles));
    print_status(*g_dev, out);
    return KURD_t{};
}


/// 一行打印 MSI-X + 中断现场（诊断）：IntrStatus/IntrMask/表项 0/能力寄存器。
void print_msix_line(r8169_v1& dev, const char* tag, exec_log_slice& out)
{
    r8169_v1::msix_snapshot_t snap{};
    (void)dev.msix_snapshot(&snap);
    out.print(klog::level::NOTICE,
              "[r8169] %s msix active=%u vec=0x%02x cpu=%u apic=%u "
              "cap_ctrl=0x%04x table=%s entry[addr=0x%08x upper=0x%08x "
              "data=0x%02x ctrl=0x%08x] intr_status=0x%04x intr_mask=0x%04x\n",
              tag,
              dev.msix_active() ? 1u : 0u,
              static_cast<unsigned>(snap.vector),
              static_cast<unsigned>(snap.cpu_id),
              static_cast<unsigned>(snap.apic_id),
              static_cast<unsigned>(snap.cap_ctrl),
              snap.table_mapped ? "mapped" : "unmapped",
              static_cast<unsigned>(snap.entry_addr),
              static_cast<unsigned>(snap.entry_upper),
              static_cast<unsigned>(snap.entry_data),
              static_cast<unsigned>(snap.entry_control),
              static_cast<unsigned>(dev.hw_intr_status()),
              static_cast<unsigned>(dev.hw_intr_mask()));
}

KURD_t do_msix(exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::INFO, "[r8169] msix: no device object\n");
        return KURD_t{};
    }
    print_msix_line(*g_dev, "msix:", out);
    return KURD_t{};
}

/// 轮询版 TX 冒烟：提交 1 帧后**不睡**，轮询回收直到完成或超时，
/// 并把硬件现场（批尾 DescOwn / IntrStatus / MSI-X 表项）打出来。
/// 用途：区分“帧没发完”与“发完了但中断没送到”。
KURD_t do_txpoll(const line_t& line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "txpoll"))
        return fail_now();
    if (g_dev == nullptr || g_dev->phase() != r8169_v1::phase_t::tx_ready) {
        out.print(klog::level::ERROR,
                  "[r8169] txpoll: device not tx_ready (run online first)\n");
        return KURD_t{};
    }

    uint64_t timeout_ms = 2000;
    if (line.token_count >= 3) {
        uint64_t v = 0;
        if (!token_to_uint64(line.tokens[2], &v) || v == 0 || v > 30000) {
            out.print(klog::level::ERROR,
                      "[r8169] txpoll: timeout_ms must be 1..30000\n");
            return KURD_t{};
        }
        timeout_ms = v;
    }

    uint8_t mac[6] = {0};
    if (!g_dev->station_mac(mac)) {
        out.print(klog::level::ERROR, "[r8169] txpoll: station MAC unknown\n");
        return KURD_t{};
    }

    constexpr uint64_t kFrameBytes = 4096;
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kFrameBytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        out.print(klog::level::ERROR, "[r8169] txpoll: frame buffer alloc failed\n");
        return KURD_t{};
    }

    auto* buf = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    __builtin_memset(buf, 0, kFrameBytes);
    buf[0] = 0xFF; buf[1] = 0xFF; buf[2] = 0xFF;
    buf[3] = 0xFF; buf[4] = 0xFF; buf[5] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i)
        buf[6 + i] = mac[i];
    buf[12] = 0x88; buf[13] = 0xB5;
    for (uint16_t i = 14; i < 60; ++i)
        buf[i] = static_cast<uint8_t>(i);

    print_msix_line(*g_dev, "txpoll-pre:", out);

    r8169_frame_descriptor_t fd{};
    fd.frame_base = pa;
    fd.len = 60;
    uint64_t token = 0;
    const loc_code_t src = g_dev->send_frame_async(&fd, 1, &token);
    if (src != 0) {
        (void)FreePagesAllocator::free(pa, kFrameBytes);
        out.print(klog::level::ERROR,
                  "[r8169] txpoll: submit failed (src=0x%lx)\n",
                  static_cast<unsigned long>(src));
        return KURD_t{};
    }

    uint32_t waited_ms = 0;
    const loc_code_t rc = g_dev->tx_wait_on_poll(token, static_cast<uint32_t>(timeout_ms),
                                                 &waited_ms);
    (void)FreePagesAllocator::free(pa, kFrameBytes);

    const uint32_t head = g_dev->tx_head_opts1();
    out.print(rc == 0 ? klog::level::NOTICE : klog::level::ERROR,
              "[r8169] txpoll: %s waited=%u ms head_opts1=0x%08x own=%u "
              "batches=%lu/%lu irqs=%lu entries=%lu\n",
              rc == 0 ? "PASS" : "TIMEOUT",
              static_cast<unsigned>(waited_ms),
              static_cast<unsigned>(head),
              ((head & 0x80000000u) != 0) ? 1u : 0u,
              static_cast<unsigned long>(g_dev->stats().batches_completed),
              static_cast<unsigned long>(g_dev->stats().batches_submitted),
              static_cast<unsigned long>(g_dev->stats().tx_irqs),
              static_cast<unsigned long>(g_dev->stats().isr_entries));
    print_msix_line(*g_dev, "txpoll-post:", out);
    return KURD_t{};
}


/// 阻塞版 TX 冒烟（诊断专用）：走 `tx_wait_on`（真睡、无超时出口）。
/// 只在“要复现 kshell 卡死”时用；正常情况下请用 `tx`（有界轮询）。
KURD_t do_txb(const line_t& line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "txb"))
        return fail_now();
    if (g_dev == nullptr || g_dev->phase() != r8169_v1::phase_t::tx_ready) {
        out.print(klog::level::ERROR,
                  "[r8169] txb: device not tx_ready (run online first)\n");
        return KURD_t{};
    }

    uint64_t cycles = 1;
    if (line.token_count >= 3) {
        uint64_t v = 0;
        if (!token_to_uint64(line.tokens[2], &v) || v == 0 || v > 8) {
            out.print(klog::level::ERROR, "[r8169] txb: count must be 1..8\n");
            return KURD_t{};
        }
        cycles = v;
    }

    uint8_t mac[6] = {0};
    if (!g_dev->station_mac(mac)) {
        out.print(klog::level::ERROR, "[r8169] txb: station MAC unknown\n");
        return KURD_t{};
    }

    constexpr uint64_t kFrameBytes = 4096;
    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kFrameBytes, params, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        out.print(klog::level::ERROR, "[r8169] txb: frame buffer alloc failed\n");
        return KURD_t{};
    }

    auto* buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    __builtin_memset(buf, 0, kFrameBytes);
    buf[0] = 0xFF; buf[1] = 0xFF; buf[2] = 0xFF;
    buf[3] = 0xFF; buf[4] = 0xFF; buf[5] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i)
        buf[6 + i] = mac[i];
    buf[12] = 0x88; buf[13] = 0xB5;

    uint64_t ok = 0;
    uint64_t fail = 0;
    for (uint64_t c = 0; c < cycles; ++c) {
        r8169_frame_descriptor_t fd{};
        fd.frame_base = pa;
        fd.len = 60;
        uint64_t token = 0;
        const loc_code_t src = g_dev->send_frame_async(&fd, 1, &token);
        if (src != 0) {
            ++fail;
            continue;
        }
        const loc_code_t wrc = g_dev->tx_wait_on(token);
        if (wrc == 0)
            ++ok;
        else
            ++fail;
    }
    (void)FreePagesAllocator::free(pa, kFrameBytes);

    out.print(fail == 0 ? klog::level::NOTICE : klog::level::ERROR,
              "[r8169] txb: verdict %s ok=%lu fail=%lu cycles=%lu\n",
              fail == 0 ? "PASS" : "FAIL",
              static_cast<unsigned long>(ok),
              static_cast<unsigned long>(fail),
              static_cast<unsigned long>(cycles));
    print_status(*g_dev, out);
    return KURD_t{};
}

KURD_t cmd_r8169(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[r8169] usage: r8169 online <BDF> [initramfs_pa] | "
                  "offline | status | tx [count]\n");
        return KURD_t{};
    }

    if (tok_is(line->tokens[1], "online"))
        return do_online(*line, out);
    if (tok_is(line->tokens[1], "offline"))
        return do_offline(out);
    if (tok_is(line->tokens[1], "status"))
        return do_status(out);
    if (tok_is(line->tokens[1], "tx")) {
        if (line->token_count >= 3 && tok_is(line->tokens[2], "burst"))
            return r8169_shell::do_tx_burst(*line, out);
        if (line->token_count >= 3 && tok_is(line->tokens[2], "batch"))
            return r8169_shell::do_tx_batch(*line, out);
        if (line->token_count >= 3 && tok_is(line->tokens[2], "job"))
            return r8169_shell::do_tx_job(out);
        return do_tx(*line, out);
    }
    if (tok_is(line->tokens[1], "txb"))
        return do_txb(*line, out);
    if (tok_is(line->tokens[1], "rx_d1"))
        return r8169_shell::do_rx_d1(*line, out);
    if (tok_is(line->tokens[1], "rx_d2"))
        return r8169_shell::do_rx_d2(*line, out);
    if (tok_is(line->tokens[1], "rx_slot"))
        return r8169_shell::do_rx_slot(out);
    if (tok_is(line->tokens[1], "txpoll"))
        return do_txpoll(*line, out);
    if (tok_is(line->tokens[1], "msix"))
        return do_msix(out);

    out.print(klog::level::ERROR,
              "[r8169] unknown subcommand (online / offline / status / "
              "tx [count] | tx burst <len> <n> [wait_ms] | "
              "tx batch <len> <wire_s> [wait_ms] | tx job | "
              "rx_d1|rx_d2 <limit|auto> <len> <mac> [ms] | rx_slot | "
              "txb | txpoll | msix)\n");
    return fail_now();
}

const kshell_v2_cmd_t g_r8169_command_table[] = {
    {"r8169",
     "Realtek RTL8168H: online <BDF> [initramfs_pa] | offline | status | "
     "tx [count] | tx burst <len> <n> [wait_ms] | "
     "tx batch <len> <wire_s> [wait_ms] | tx job | "
     "rx_d1|rx_d2 <limit|auto> <len> <mac> [ms] | rx_slot | txb | txpoll | msix",
     cmd_r8169, command_risk_level_t::DANGEROUS, false},
};

}  // namespace

namespace r8169_shell {

/// 命令面持有的设备对象。作业体只读这个指针；offline/online 在作业 pending
/// 时会被 `refuse_if_job_busy` 挡下，因此作业期间指针不会失效。
r8169_v1* device()
{
    return g_dev;
}

}  // namespace r8169_shell

void register_r8169_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_r8169_command_table,
        sizeof(g_r8169_command_table) / sizeof(g_r8169_command_table[0]));

    // 把「还有 TX 作业在跑吗」登记到脚本前端：每行命令前由前端做一次
    // 有界等待（等待前先 log flush），于是作业即使永久丢失唤醒，日志也
    // 已经在盘上，shell 也不会被它拖死。
    r8169_shell::register_job_frontend();
}
