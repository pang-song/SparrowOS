/**
 * r8169_kshell_commands.cpp — kshell `r8169` 命令面（v1）
 *
 * 命令：
 *   r8169 online <BDF>
 *        定位 → 身份门禁 → 静默 → PHY 固件 → 自协商 → TX 环 → MSI-X
 *   r8169 offline
 *   r8169 status
 *   r8169 tx [count]        发 count 轮广播帧（60 B + 9014 B 交替）并等完成
 *
 * 固件来源（B5.3）：
 *   · 命令经 VFS 根读取 `/firmware/rtl8168h-2.fw`（与 netdev 装配层同一
 *     路径语义），读入内核临时缓冲，`online()` 返回后立即释放；
 *   · profile 未打包固件时 `vfs_open` 返回 -ENOENT，命令失败并记录错误，
 *     不 panic、不找 initramfs 兜底；
 *   · 设备层只接收 `r8169_blob_desc{data,bytes}`，不认识文件系统；
 *   · 旧调用方多传的 initramfs_pa token 忽略并警告，不再使用。
 *
 * 对象存放：`r8169_device_v1_t` 含自指针位图，禁止拷贝/移动，也不能靠
 * 全局 C++ 构造函数。这里静态存储 + placement new，只在首次 online 时
 * 构造一次；offline / online 复用同一对象（BAR 映射与 generation 保留）。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"
#include "r8169_kshell_internal.hpp"                   // 后台 TX 作业（burst / job）

#include "abi/os_error_definitions.h"                 // set_result_fail_and_error_level
#include "abi/usercall_abi.h"                         // O_RDONLY / sparrow_stat
#include "ktime.h"                                    // 时间戳
#include "log/exec_log_slice.h"                       // exec_log_slice
#include "log/printk.h"                               // klog::level
#include "memory/AddresSpace.h"                       // kernel_va_to_phys_contiguous
#include "memory/FreePagesAllocator.h"                // TX 冒烟缓冲
#include "memory/kpoolmemmgr.h"                       // placement new
#include "memory/main_phyaddr_access_window.h"        // PHYACC_VA
#include "memory/memory_base.h"                       // BUDDY_ALLOC_EXACT
#include "net/netdev_bringup.h"                        // netdev::claimed / release
#include "shell/kshell_commands.h"                    // line_t / token_t
#include "shell/kshell_v2.h"                          // kshell_v2_cmd_t
#include "vfs/file.h"                                 // file_t / vfs_file_put
#include "vfs/kshell_view.h"                          // vfs_kshell_view_acquire
#include "vfs/open.h"                                 // vfs_open / vfs_read / vfs_fstat
#include "vfs/view.h"                                 // vfs_view_t / vfs_view_put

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
 * 固件读取（kshell 层，B5.3）：经 VFS 根打开 `/firmware/rtl8168h-2.fw`，
 * 校验普通文件并按 4 KiB 对齐从 FPA exact(kernel_pinned) 分配临时缓冲读取。
 * 设备层只在 `online()` 调用期间同步使用 blob，故返回的缓冲由调用方在
 * online 返回后释放（`FreePagesAllocator::free(pa, alloc, true)`）。
 * 失败路径（含 profile 未打包固件时的 -ENOENT）释放全部引用并返回 false。
 */
bool load_fw(r8169_blob_desc* out, phyaddr_t* out_pa,
             uint64_t* out_alloc_bytes, exec_log_slice& log)
{
    if (out == nullptr || out_pa == nullptr || out_alloc_bytes == nullptr)
        return false;
    out->data = nullptr;
    out->bytes = 0;
    *out_pa = 0;
    *out_alloc_bytes = 0;

    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        log.print(klog::level::ERROR,
                  "[r8169] fw: kshell view unavailable\n");
        return false;
    }

    file_t* f = nullptr;
    const int oret = vfs_open(view, nullptr, kFwPath, O_RDONLY, 0, &f);
    if (oret != 0 || f == nullptr) {
        if (f != nullptr)
            vfs_file_put(f);
        vfs_view_put(view);
        log.print(klog::level::ERROR,
                  "[r8169] fw: %s open failed rc=%d\n", kFwPath, oret);
        return false;
    }

    sparrow_stat st{};
    if (vfs_fstat(f, &st) != 0 || !SPARROW_S_ISREG(st.st_mode) ||
        st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > 0xFFFFFFFFull) {
        log.print(klog::level::ERROR,
                  "[r8169] fw: %s not a regular file or bad size\n", kFwPath);
        vfs_file_put(f);
        vfs_view_put(view);
        return false;
    }
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    const uint64_t alloc_bytes = (size + 4095ull) & ~4095ull;

    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        alloc_bytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        log.print(klog::level::ERROR,
                  "[r8169] fw: buffer alloc failed\n");
        vfs_file_put(f);
        vfs_view_put(view);
        return false;
    }

    auto* buf = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    uint64_t got = 0;
    while (got < size) {
        const int64_t n = vfs_read(f, buf + got, size - got);
        if (n <= 0) {
            log.print(klog::level::ERROR,
                      "[r8169] fw: read failed at %lu/%lu rc=%ld\n",
                      static_cast<unsigned long>(got),
                      static_cast<unsigned long>(size),
                      static_cast<long>(n));
            (void)FreePagesAllocator::free(pa, alloc_bytes, true);
            vfs_file_put(f);
            vfs_view_put(view);
            return false;
        }
        got += static_cast<uint64_t>(n);
    }
    vfs_file_put(f);
    vfs_view_put(view);

    out->data = buf;
    out->bytes = static_cast<uint32_t>(size);
    *out_pa = pa;
    *out_alloc_bytes = alloc_bytes;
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
                  "[r8169] usage: r8169 online <BDF>\n");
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

    if (line.token_count >= 4) {
        out.print(klog::level::WARNING,
                  "[r8169] online: ignoring extra argument (firmware now read "
                  "via VFS)\n");
    }
    r8169_blob_desc fw{};
    phyaddr_t fw_pa = 0;
    uint64_t fw_alloc_bytes = 0;
    if (!load_fw(&fw, &fw_pa, &fw_alloc_bytes, out)) {
        out.print(klog::level::ERROR, "[r8169] online: firmware lookup failed\n");
        return KURD_t{};
    }

    const loc_code_t rc = g_dev->online(&fw);
    (void)FreePagesAllocator::free(fw_pa, fw_alloc_bytes, true);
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
                  "[r8169] usage: r8169 online <BDF> | "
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
              "rx_slot | txb | txpoll | msix)\n");
    return fail_now();
}

const kshell_v2_cmd_t g_r8169_command_table[] = {
    {"r8169",
     "Realtek RTL8168H: online <BDF> | offline | status | "
     "tx [count] | tx burst <len> <n> [wait_ms] | "
     "tx batch <len> <wire_s> [wait_ms] | tx job | "
     "rx_slot | txb | txpoll | msix",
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
