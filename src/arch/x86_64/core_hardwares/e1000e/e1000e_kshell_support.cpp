/**
 * e1000e_kshell_support.cpp — 命令面的共享工具：设备句柄 / 解析 / 命名 /
 * 自动定位 / 共享帧缓冲
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。这里放
 * 「两条以上命令都要用」的东西：
 *   · 静态设备对象（placement new 的唯一落点）；
 *   · token / BDF 解析与 phase/link 名字（日志与参数校验共用）；
 *   · 无 BDF 自动定位（CI 82574L / 实体机 I219 共用一份脚本）；
 *   · tx / hello 共用的那块 DMA 帧缓冲（burst 有自己的一块，见 burst.cpp）。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "arch/x86_64/PCIe/pcie_config.h"
#include "log/printk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA
#include "memory/memory_base.h"

namespace e1000e_shell {

// ── 静态设备实例 ──────────────────────────────────────────────────
alignas(64) uint8_t g_dev_storage[sizeof(e1000e_device_v1_t)];
e1000e_device_v1_t* g_dev = nullptr;
pcie_cfg::bdf_t     g_bdf{};


bool same_bdf(const pcie_cfg::bdf_t& a, const pcie_cfg::bdf_t& b)
{
    return a.seg == b.seg && a.bus == b.bus && a.dev == b.dev && a.func == b.func;
}

const char* phase_name(e1000e_device_v1_t::phase_t p)
{
    switch (p) {
    case e1000e_device_v1_t::phase_t::absent:    return "absent";
    case e1000e_device_v1_t::phase_t::located:   return "located";
    case e1000e_device_v1_t::phase_t::quiesced:  return "quiesced";
    case e1000e_device_v1_t::phase_t::phy_ready: return "phy_ready";
    case e1000e_device_v1_t::phase_t::tx_ready:  return "tx_ready";
    case e1000e_device_v1_t::phase_t::failed:    return "failed";
    default:                                     return "?";
    }
}

const char* link_name(e1000e_device_v1_t::link_state_t s)
{
    switch (s) {
    case e1000e_device_v1_t::link_state_t::unknown: return "unknown";
    case e1000e_device_v1_t::link_state_t::down:    return "down";
    case e1000e_device_v1_t::link_state_t::up:      return "up";
    default:                                        return "?";
    }
}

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

/// 取一个非负整数 token（十进制 / 0x 十六进制 / 0b 二进制都接受；上限由调用方给）。
bool token_u32(const token_t& t, uint32_t limit, uint32_t* out)
{
    if (out == nullptr)
        return false;
    if (t.type != TOKEN_TYPE_NUM_DEC && t.type != TOKEN_TYPE_NUM_HEX &&
        t.type != TOKEN_TYPE_NUM_BIN)
        return false;
    if (t.num_value < 0 || t.num_value > static_cast<int64_t>(limit))
        return false;
    *out = static_cast<uint32_t>(t.num_value);
    return true;
}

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

// ── 无 BDF 自动定位（CI / 实体机共用脚本）────────────────────────
//
// 脚本前端不支持变量/分支，所以 BDF 不能写死在脚本里：QEMU 的 82574L
// 与 PSLaptop 的 I219 不在同一个位置。这里只按「Intel 以太网控制器」
// （vendor 0x8086 + PCI class base 0x02）找唯一个功能；找到后仍交给
// e1000e_device_v1_t::locate() 做家族门禁，**不放宽设备白名单**。
// 真机上若未来出现多颗 Intel 以太网，明确报多目标而不是猜一颗。

void auto_locate_cb(const pcie_cfg::bdf_t& bdf, void* ud)
{
    auto* c = static_cast<auto_locate_ctx*>(ud);
    if (pcie_cfg::read16(bdf, 0x00) != 0x8086u)   // Vendor ID
        return;
    if (pcie_cfg::read8(bdf, 0x0B) != 0x02u)      // Class code（base class = network）
        return;
    if (pcie_cfg::read8(bdf, 0x0A) != 0x00u)      // Subclass 00 = Ethernet（排除 0280 Wi-Fi）
        return;
    ++c->count;
    if (c->count == 1)
        c->first = bdf;
}

/// 省略 BDF 时的自动定位（class 02/00 + vendor Intel，唯一命中）。
/// 与 do_online 内联的那段同义；do_phy 先单独抽出，online 暂不挪动。
bool auto_locate_one(exec_log_slice& out, pcie_cfg::bdf_t* out_bdf)
{
    auto_locate_ctx ctx{};
    pcie_cfg::enumerate(auto_locate_cb, &ctx);
    if (ctx.count == 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] auto-locate: no Intel Ethernet controller (class 02/00)\n");
        return false;
    }
    if (ctx.count > 1) {
        out.print(klog::level::ERROR,
                  "[e1000e] auto-locate: %u Intel Ethernet controllers; "
                  "pass BDF explicitly\n", (unsigned)ctx.count);
        return false;
    }
    *out_bdf = ctx.first;
    out.print(klog::level::INFO,
              "[e1000e] auto-locate: bdf=%04x:%02x:%02x.%x\n",
              (unsigned)out_bdf->seg, (unsigned)out_bdf->bus,
              (unsigned)out_bdf->dev, (unsigned)out_bdf->func);
    return true;
}

// ── TX 用例的帧缓冲（DMA，多个描述符共享同一块内容）────────────────
phyaddr_t g_frame_pa = 0;
uint8_t*  g_frame_va = nullptr;
uint64_t  g_frame_bytes = 0;

namespace {

/// 单帧缓冲：16 KiB（4 页）覆盖 9014 B 巨帧，还剩头部/对齐余量。
constexpr uint64_t kFrameBufferBytes = 16384;
static_assert(kFrameBufferBytes >= kMaxFrameLen,
              "单帧 DMA 缓冲必须装得下最大帧");

}  // namespace


/**
 * 一页 DMA 的测试帧：广播目的 + 固定源 MAC + 0x88B5 实验以太类型。
 * 内容写进 PHYACC 映射的物理页。
 *
 * cache 纪律（计划 §3 H3.4，x86 事实）：x86-64 上 PCIe DMA 对 WB 内存是
 * cache-coherent（设备读会 snoop CPU cache），所以默认**不需要** clflush、
 * 也不需要 invalidate；只有页面属性为 WC/UC 时才需要 sfence。真机若出现
 * 「描述符/帧内容不是我们写的那份」，先查页属性，不要先加无条件 clflush
 * （那会掩盖真正的问题）。
 */
bool ensure_frame_buffer(uint16_t len)
{
    if (len > kFrameBufferBytes)
        return false;

    if (g_frame_pa == 0) {
        buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
        params.align_log2 = 12;
        KURD_t kurd{};
        g_frame_pa = FreePagesAllocator::alloc(
            kFrameBufferBytes, params, page_state_t::kernel_pinned, kurd);
        if (g_frame_pa == 0 || g_frame_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
            error_kurd(kurd)) {
            g_frame_pa = 0;
            return false;
        }
        g_frame_va = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(g_frame_pa)));
        g_frame_bytes = kFrameBufferBytes;
        __builtin_memset(g_frame_va, 0, g_frame_bytes);
    }

    uint8_t* f = g_frame_va;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                         // dst：广播
    f[6] = 0x02; f[7] = 0x00; f[8] = 0x5E;
    f[9] = 0x00; f[10] = 0x53; f[11] = 0x01; // src：本地管理地址
    f[12] = 0x88; f[13] = 0xB5;              // ethertype：实验用
    for (uint16_t i = 14; i < len; ++i)
        f[i] = (uint8_t)(0x40 + (i & 0x3F));
    return true;
}


}  // namespace e1000e_shell
