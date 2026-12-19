/**
 * pcie_kshell_commands.cpp —— kshell `lspci`（ECAM 只读诊断）
 *
 * 设计要点（与 Docs/Debug/offline_observability_draft.md 对应）：
 *   · 两条“派”：
 *       raw   —— ECAM 原始字节十六进制 dump（流式 32 位读，不建缓冲）
 *       parse —— 先用 32 位读把配置空间抓成 256B 快照，再按 PCIe/base.h 的
 *                结构体逐字段解码（结构体布局由静态断言钉死）
 *     由 `-f raw|parse|both[:len]` 显式指定，避免“打了什么、打了多长”不可推断；
 *   · `-v/-vv/-vvv` 只控制解析深度，不改变输出表示；
 *   · `-B`（BAR 大小探测）是唯一破坏性动作：先关闭 Command.Memory/Io 解码，
 *     写全 1 读回掩码再立即恢复，且必须走 confirm_subcommand() 二次确认；
 *   · 枚举自己实现，不复用 PCIe.cpp 的 pcie_bus_scan —— 后者会触发
 *     pcie_nvme_on_device() 注册回调，只读命令不能有这种副作用。
 */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "arch/x86_64/PCIe/pcie_config.h"

namespace {

using pcie_cfg::bdf_t;

// ── 小工具 ───────────────────────────────────────────────────────

bool tok_is(const token_t& t, const char* s)
{
    const size_t n = (size_t)strlen_in_kernel(s);
    return t.len == n && strcmp_in_kernel(t.str, s, (uint32_t)n) == 0;
}

bool parse_hex_span(const char* s, size_t n, uint32_t* out)
{
    if (out == nullptr || n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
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

struct span_t { const char* p; size_t n; };

// ── 设备过滤（-s）────────────────────────────────────────────────
//
// 接受：[seg:]bus:dev.func / [seg:]bus:dev / [seg:]bus:
// 至少一个冒号；无冒号的段数形式一律拒绝，避免“06.0 是 bus 还是 dev”的歧义。
struct filter_t {
    bool     enabled = false;
    bool     has_seg = false, has_bus = false, has_dev = false, has_func = false;
    uint16_t seg = 0;
    uint8_t  bus = 0, dev = 0, func = 0;
};

bool parse_filter(const token_t& t, filter_t* f)
{
    span_t parts[3];
    int np = 0;
    size_t start = 0;
    for (size_t i = 0; i < t.len && np < 3; ++i) {
        if (t.str[i] == ':') {
            parts[np++] = span_t{ t.str + start, i - start };
            start = i + 1;
        }
    }
    // 先把最后一段补进数组，再做“至少一个冒号”的判定：
    // 对 "00:06.0" 来说循环里只看到 1 个冒号（np==1），最后一段 "06.0"
    // 必须追加后 np 才到 2。旧顺序先判 np<2 会把所有 bus:dev.func 直接拒掉
    // （2026-11-07 CI 实测：-s 全部报 bad selector）。
    if (np >= 3)
        return false;                     // 冒号多于两个（形如 a:b:c:d）一律拒绝
    parts[np++] = span_t{ t.str + start, t.len - start };
    if (np < 2)
        return false;                     // 没冒号或格式非法

    span_t seg_s{}, bus_s{}, dev_s{}, func_s{};
    bool has_seg = false, has_func = false;

    if (np == 3) {
        seg_s = parts[0];
        bus_s = parts[1];
        dev_s = parts[2];
        has_seg = true;
    } else {
        bus_s = parts[0];
        dev_s = parts[1];
    }

    // dev 段可能带 ".func"
    for (size_t i = 0; i < dev_s.n; ++i) {
        if (dev_s.p[i] == '.') {
            func_s = span_t{ dev_s.p + i + 1, dev_s.n - i - 1 };
            dev_s.n = i;
            has_func = true;
            break;
        }
    }

    filter_t out{};
    out.enabled = true;

    uint32_t v = 0;
    if (has_seg) {
        if (!parse_hex_span(seg_s.p, seg_s.n, &v) || v > 0xFFFF) return false;
        out.seg = (uint16_t)v;
        out.has_seg = true;
    }
    if (bus_s.n == 0) return false;
    if (!parse_hex_span(bus_s.p, bus_s.n, &v) || v > 0xFF) return false;
    out.bus = (uint8_t)v;
    out.has_bus = true;

    if (dev_s.n == 0) {                   // "bus:"：只选总线
        *f = out;
        return true;
    }
    // 语法层只校验“能装进 8 位”，不做 dev<=31 / func<=7 的硬件范围检查：
    // `-s 99:99.9` 这类越界选择器应当得到“0 个匹配”，而不是“参数非法”。
    if (!parse_hex_span(dev_s.p, dev_s.n, &v) || v > 0xFF) return false;
    out.dev = (uint8_t)v;
    out.has_dev = true;

    if (has_func) {
        if (func_s.n == 0) return false;
        if (!parse_hex_span(func_s.p, func_s.n, &v) || v > 0xFF) return false;
        out.func = (uint8_t)v;
        out.has_func = true;
    }

    *f = out;
    return true;
}

bool filter_match(const filter_t& f, const bdf_t& b)
{
    if (!f.enabled) return true;
    if (f.has_seg  && f.seg  != b.seg)  return false;
    if (f.has_bus  && f.bus  != b.bus)  return false;
    if (f.has_dev  && f.dev  != b.dev)  return false;
    if (f.has_func && f.func != b.func) return false;
    return true;
}

bool filter_single(const filter_t& f)
{
    return f.enabled && f.has_bus && f.has_dev && f.has_func;
}

// ── 格式参数（-f）────────────────────────────────────────────────

enum class fmt_t : uint8_t { none, parse, raw, both };

struct format_t {
    fmt_t    fmt = fmt_t::none;
    uint32_t len = 256;                   // raw/both 的字节数，默认 256
};

enum class fmt_parse_t : uint8_t { ok, unknown_name, bad_len, bad_align };

bool parse_dec_span(const char* s, size_t n, uint32_t* out)
{
    if (n == 0 || n > 10)
        return false;

    uint64_t v = 0;
    uint32_t base = 10;
    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
        n -= 2;
        if (n == 0) return false;
    }

    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return false;
        v = v * base + d;
        if (v > 0xFFFFFFFFull) return false;
    }
    *out = (uint32_t)v;
    return true;
}

fmt_parse_t parse_format(const token_t& t, format_t* out)
{
    // 形如 raw / parse / both[:len]。len 默认十进制，允许 0x 前缀。
    // （2026-11-07 CI 实测踩坑：旧版把 len 当十六进制，"256" 被读成 0x256 →
    //   4 对齐校验失败，"64" 被读成 0x64=100 字节。长度是用户直觉的十进制量，
    //   不能拿 BDF 的十六进制解析器复用。）
    size_t name_len = t.len;
    uint32_t len = 256;
    for (size_t i = 0; i < t.len; ++i) {
        if (t.str[i] == ':') {
            name_len = i;
            uint32_t v = 0;
            if (!parse_dec_span(t.str + i + 1, t.len - i - 1, &v))
                return fmt_parse_t::bad_len;
            if (v < 4 || v > 4096)
                return fmt_parse_t::bad_len;
            if ((v & 0x3u) != 0)
                return fmt_parse_t::bad_align;
            len = v;
            break;
        }
    }

    fmt_t f;
    if (name_len == 3 && strcmp_in_kernel(t.str, "raw", 3) == 0)          f = fmt_t::raw;
    else if (name_len == 1 && t.str[0] == 'x')                            f = fmt_t::raw;
    else if (name_len == 3 && strcmp_in_kernel(t.str, "hex", 3) == 0)     f = fmt_t::raw;
    else if (name_len == 5 && strcmp_in_kernel(t.str, "parse", 5) == 0)   f = fmt_t::parse;
    else if (name_len == 1 && t.str[0] == 'p')                            f = fmt_t::parse;
    else if (name_len == 6 && strcmp_in_kernel(t.str, "struct", 6) == 0)  f = fmt_t::parse;
    else if (name_len == 4 && strcmp_in_kernel(t.str, "both", 4) == 0)    f = fmt_t::both;
    else if (name_len == 3 && strcmp_in_kernel(t.str, "all", 3) == 0)     f = fmt_t::both;
    else if (name_len == 1 && t.str[0] == 'a')                            f = fmt_t::both;
    else return fmt_parse_t::unknown_name;

    out->fmt = f;
    out->len = len;
    return fmt_parse_t::ok;
}

// ── 名称表 ───────────────────────────────────────────────────────

const char* class_name(uint8_t base, uint8_t sub)
{
    struct ent_t { uint8_t b, s; const char* name; };
    static const ent_t table[] = {
        { 0x00, 0x00, "Unclassified" },
        { 0x01, 0x00, "SCSI storage" },
        { 0x01, 0x01, "IDE controller" },
        { 0x01, 0x06, "SATA controller" },
        { 0x01, 0x08, "NVM controller" },
        { 0x02, 0x00, "Ethernet" },
        { 0x03, 0x00, "VGA" },
        { 0x03, 0x80, "Display other" },
        { 0x04, 0x03, "Audio" },
        { 0x05, 0x00, "RAM" },
        { 0x06, 0x00, "Host bridge" },
        { 0x06, 0x01, "ISA bridge" },
        { 0x06, 0x04, "PCI bridge" },
        { 0x0C, 0x03, "USB controller" },
        { 0x0C, 0x05, "SMBus" },
        { 0x10, 0x00, "Encryption" },
        { 0x12, 0x00, "Processing accelerator" },
    };
    for (uint32_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (table[i].b == base && table[i].s == sub)
            return table[i].name;

    switch (base) {
        case 0x01: return "Mass storage";
        case 0x02: return "Network";
        case 0x03: return "Display";
        case 0x04: return "Multimedia";
        case 0x05: return "Memory";
        case 0x06: return "Bridge";
        case 0x07: return "Communication";
        case 0x08: return "System peripheral";
        case 0x09: return "Input";
        case 0x0A: return "Docking";
        case 0x0B: return "Processor";
        case 0x0C: return "Serial bus";
        case 0x0D: return "Wireless";
        case 0x0E: return "Intelligent IO";
        case 0x0F: return "Satellite";
        case 0x10: return "Encryption";
        case 0x11: return "Signal processing";
        case 0x12: return "Processing accel";
        case 0x13: return "Non-essential";
        default:   return "Unknown";
    }
}

const char* vendor_name(uint16_t vid)
{
    switch (vid) {
        case 0x8086: return "Intel";
        case 0x1B36: return "Red Hat";
        case 0x1AF4: return "Virtio";
        case 0x10EC: return "Realtek";
        case 0x14E4: return "Broadcom";
        case 0x15AD: return "VMware";
        case 0x1234: return "QEMU";
        default:     return nullptr;
    }
}

const char* cap_name(uint8_t id)
{
    switch (id) {
        case 0x01: return "PM";
        case 0x02: return "AGP";
        case 0x03: return "VPD";
        case 0x04: return "SlotID";
        case 0x05: return "MSI";
        case 0x07: return "PCX";
        case 0x08: return "HyperTransport";
        case 0x09: return "Vendor";
        case 0x0A: return "Debug port";
        case 0x0B: return "CompactPCI";
        case 0x0C: return "PCI Hot Plug";
        case 0x0D: return "PCIe/SSE bridge";
        case 0x0E: return "AGP8x";
        case 0x0F: return "Secure device";
        case 0x10: return "PCIe";
        case 0x11: return "MSI-X";
        case 0x12: return "SATA data";
        case 0x13: return "AF";
        case 0x14: return "Enhanced allocation";
        default:   return "Unknown";
    }
}

const char* ext_cap_name(uint16_t id)
{
    switch (id) {
        case 0x0001: return "AER";
        case 0x0002: return "Virtual Channel";
        case 0x0003: return "Device Serial Number";
        case 0x0004: return "Power Budgeting";
        case 0x0005: return "Root Complex Link";
        case 0x0006: return "Root Complex Event Collector";
        case 0x0007: return "Multi-Function VC";
        case 0x0008: return "VF Resizable BAR";
        case 0x0009: return "VC2";
        case 0x000A: return "RCRB";
        case 0x000B: return "Vendor Specific";
        case 0x000C: return "Config Access";
        case 0x000D: return "ACS";
        case 0x000E: return "ARI";
        case 0x000F: return "ATS";
        case 0x0010: return "SR-IOV";
        case 0x0011: return "MR-IOV";
        case 0x0012: return "Multicast";
        case 0x0013: return "PRI";
        case 0x0014: return "AMD reserved";
        case 0x0015: return "Resizable BAR";
        case 0x0016: return "DPA";
        case 0x0017: return "TPH";
        case 0x0018: return "LTR";
        case 0x0019: return "Secondary PCIe";
        case 0x001A: return "PMUX";
        case 0x001B: return "PASID";
        case 0x001C: return "LNR";
        case 0x001D: return "DPC";
        case 0x001E: return "L1 PM Substates";
        case 0x001F: return "Precision Time";
        case 0x0020: return "PCIe over M-PHY";
        default:     return "Unknown";
    }
}

const char* pcie_speed_name(uint32_t enc)
{
    switch (enc) {
        case 1: return "2.5GT/s";
        case 2: return "5.0GT/s";
        case 3: return "8.0GT/s";
        case 4: return "16.0GT/s";
        case 5: return "32.0GT/s";
        case 6: return "64.0GT/s";
        default: return "reserved";
    }
}

// ── 一行摘要 ─────────────────────────────────────────────────────

void print_summary(const bdf_t& b, const uint8_t* cfg, bool numeric,
                   exec_log_slice& out)
{
    const uint16_t vendor = *(const uint16_t*)(cfg + 0x00);
    const uint16_t device = *(const uint16_t*)(cfg + 0x02);
    const uint8_t  base_cls = cfg[0x0B];
    const uint8_t  sub_cls  = cfg[0x0A];
    const uint8_t  hdr      = cfg[0x0E] & PCI_HEADER_TYPE_MASK;
    const char*    cls      = class_name(base_cls, sub_cls);

    if (numeric) {
        out.print(klog::level::INFO,
                  "%04x:%02x:%02x.%x  class=%02x%02x  %04x:%04x  hdr=%02x\n",
                  (unsigned)b.seg, (unsigned)b.bus, (unsigned)b.dev,
                  (unsigned)b.func, (unsigned)base_cls, (unsigned)sub_cls,
                  (unsigned)vendor, (unsigned)device, (unsigned)hdr);
    } else {
        const char* vn = vendor_name(vendor);
        if (vn != nullptr) {
            out.print(klog::level::INFO,
                      "%04x:%02x:%02x.%x  %02x%02x %-18s  %04x:%04x [%s]  hdr=%02x\n",
                      (unsigned)b.seg, (unsigned)b.bus, (unsigned)b.dev,
                      (unsigned)b.func, (unsigned)base_cls, (unsigned)sub_cls,
                      cls, (unsigned)vendor, (unsigned)device, vn,
                      (unsigned)hdr);
        } else {
            out.print(klog::level::INFO,
                      "%04x:%02x:%02x.%x  %02x%02x %-18s  %04x:%04x  hdr=%02x\n",
                      (unsigned)b.seg, (unsigned)b.bus, (unsigned)b.dev,
                      (unsigned)b.func, (unsigned)base_cls, (unsigned)sub_cls,
                      cls, (unsigned)vendor, (unsigned)device,
                      (unsigned)hdr);
        }
    }
}

// ── 原始派 ───────────────────────────────────────────────────────

void dump_raw(const bdf_t& b, uint32_t len, exec_log_slice& out)
{
    out.print(klog::level::INFO, "[raw] %04x:%02x:%02x.%x  ECAM[0..%u)\n",
              (unsigned)b.seg, (unsigned)b.bus, (unsigned)b.dev, (unsigned)b.func,
              (unsigned)len);

    // len 只要求 4 对齐，不要求 16：最后一行可能不足 4 个 dword，
    // 按剩余长度逐 dword 打印，绝不越过 len 多读。
    //
    // 一次 out.print = 一条记录（前端逐记录渲染成行），所以必须先在栈上
    // 拼完整行再一次 print；逐 dword print 会把“一行 16 字节”拆成多行。
    for (uint32_t off = 0; off < len; off += 16) {
        char line[80];
        uint32_t p = 0;
        line[p++] = ' ';
        line[p++] = ' ';
        for (int shift = 8; shift >= 0; shift -= 4) {
            const uint32_t d = (off >> shift) & 0xFu;
            line[p++] = (char)(d < 10 ? ('0' + d) : ('a' + d - 10));
        }
        line[p++] = ':';

        for (uint32_t j = 0; j < 16 && off + j < len; j += 4) {
            const uint32_t dw = pcie_cfg::read32(b, (uint16_t)(off + j));
            line[p++] = ' ';
            for (int shift = 28; shift >= 0; shift -= 4) {
                const uint32_t d = (dw >> shift) & 0xFu;
                line[p++] = (char)(d < 10 ? ('0' + d) : ('a' + d - 10));
            }
        }
        line[p++] = '\n';
        line[p] = '\0';
        out.print(klog::level::INFO, "%s", line);
    }
}

// ── 解析派：头部 ─────────────────────────────────────────────────

void print_command(const uint8_t* cfg, exec_log_slice& out)
{
    const uint16_t raw = *(const uint16_t*)(cfg + 0x04);
    pci_command_t c{ .value = raw };
    out.print(klog::level::INFO,
              "  command=0x%04x  [io=%u mem=%u bm=%u serr=%u intx_dis=%u]\n",
              (unsigned)raw,
              (unsigned)c.fields.io_space, (unsigned)c.fields.memory_space,
              (unsigned)c.fields.bus_master, (unsigned)c.fields.serr_enable,
              (unsigned)c.fields.interrupt_disable);
}

void print_status(const uint8_t* cfg, exec_log_slice& out)
{
    const uint16_t raw = *(const uint16_t*)(cfg + 0x06);
    pci_status_t s{ .value = raw };
    out.print(klog::level::INFO,
              "  status=0x%04x  [cap_list=%u intx=%u mdp_err=%u sig_ta=%u rcv_ta=%u rcv_ma=%u sig_se=%u det_pe=%u]\n",
              (unsigned)raw,
              (unsigned)s.fields.capabilities_list,
              (unsigned)s.fields.interrupt_status,
              (unsigned)s.fields.master_data_parity_error,
              (unsigned)s.fields.signaled_target_abort,
              (unsigned)s.fields.received_target_abort,
              (unsigned)s.fields.received_master_abort,
              (unsigned)s.fields.signaled_system_error,
              (unsigned)s.fields.detected_parity_error);
}

void print_bars(const uint32_t* bars, uint32_t count, exec_log_slice& out)
{
    for (uint32_t i = 0; i < count; ++i) {
        bar_t bar{ .value = bars[i] };
        if (bar.value == 0) {
            out.print(klog::level::INFO, "  bar%u = unused\n", (unsigned)i);
            continue;
        }
        if (bar.io_field.identifier) {
            out.print(klog::level::INFO,
                      "  bar%u = 0x%08x IO  (size class bits=0x%x)\n",
                      (unsigned)i, (unsigned)(bar.value & ~0x3u),
                      (unsigned)(bar.value >> 2));
            continue;
        }
        if (bar.mem_field.mem_type == PCI_BAR_TYPE_64BIT) {
            if (i + 1 >= count) {
                out.print(klog::level::INFO,
                          "  bar%u = 0x%08x MEM64 (incomplete: no upper dword)\n",
                          (unsigned)i, (unsigned)bar.value);
                continue;
            }
            const uint64_t base = ((uint64_t)(bar.value & ~0xFu))
                                | ((uint64_t)bars[i + 1] << 32);
            out.print(klog::level::INFO,
                      "  bar%u = 0x%llx MEM64 prefetch=%u (upper dword at bar%u)\n",
                      (unsigned)i, (unsigned long long)base,
                      (unsigned)bar.mem_field.mem_prefetchable, (unsigned)(i + 1));
            ++i;
            continue;
        }
        out.print(klog::level::INFO,
                  "  bar%u = 0x%08x MEM32 (mem_type=%u prefetch=%u)\n",
                  (unsigned)i, (unsigned)(bar.value & ~0xFu),
                  (unsigned)bar.mem_field.mem_type,
                  (unsigned)bar.mem_field.mem_prefetchable);
    }
}

void print_endpoint_header(const pci_header_endpoint_t* h, exec_log_slice& out)
{
    out.print(klog::level::INFO,
              "  vendor=0x%04x device=0x%04x rev=0x%02x prog_if=0x%02x "
              "class=%02x%02x\n",
              (unsigned)h->vendor_id, (unsigned)h->device_id,
              (unsigned)h->revision_id, (unsigned)h->prog_if,
              (unsigned)h->base_class, (unsigned)h->sub_class);
    out.print(klog::level::INFO,
              "  cache_line=%u latency=%u header=0x%02x bist=0x%02x\n",
              (unsigned)h->cache_line_size, (unsigned)h->latency_timer,
              (unsigned)h->header_type, (unsigned)h->bist);

    print_command((const uint8_t*)h, out);
    print_status((const uint8_t*)h, out);
    uint32_t ep_bars[6];
    for (uint32_t i = 0; i < 6; ++i) ep_bars[i] = h->bars[i];
    print_bars(ep_bars, 6, out);

    out.print(klog::level::INFO,
              "  subsys=%04x:%04x  rom=0x%08x  cap_ptr=0x%02x\n",
              (unsigned)h->subsystem_vendor_id, (unsigned)h->subsystem_id,
              (unsigned)h->expansion_rom_base, (unsigned)h->capabilities_ptr);
    out.print(klog::level::INFO,
              "  int_line=%u int_pin=%u min_grant=0x%02x max_latency=0x%02x\n",
              (unsigned)h->interrupt_line, (unsigned)h->interrupt_pin,
              (unsigned)h->min_grant, (unsigned)h->max_latency);
}

void print_bridge_header(const pci_header_pci_bridge_t* h, exec_log_slice& out)
{
    out.print(klog::level::INFO,
              "  vendor=0x%04x device=0x%04x rev=0x%02x prog_if=0x%02x "
              "class=%02x%02x\n",
              (unsigned)h->vendor_id, (unsigned)h->device_id,
              (unsigned)h->revision_id, (unsigned)h->prog_if,
              (unsigned)h->base_class, (unsigned)h->sub_class);
    out.print(klog::level::INFO,
              "  cache_line=%u latency=%u header=0x%02x bist=0x%02x\n",
              (unsigned)h->cache_line_size, (unsigned)h->latency_timer,
              (unsigned)h->header_type, (unsigned)h->bist);

    print_command((const uint8_t*)h, out);
    print_status((const uint8_t*)h, out);
    uint32_t br_bars[2];
    for (uint32_t i = 0; i < 2; ++i) br_bars[i] = h->bars[i];
    print_bars(br_bars, 2, out);

    out.print(klog::level::INFO,
              "  bus: primary=%u secondary=%u subordinate=%u sec_latency=%u\n",
              (unsigned)h->primary_bus, (unsigned)h->secondary_bus,
              (unsigned)h->subordinate_bus, (unsigned)h->secondary_latency_timer);
    out.print(klog::level::INFO,
              "  io_base=0x%02x io_limit=0x%02x mem_base=0x%04x mem_limit=0x%04x\n",
              (unsigned)h->io_base, (unsigned)h->io_limit,
              (unsigned)h->memory_base, (unsigned)h->memory_limit);
    out.print(klog::level::INFO,
              "  pref_base=0x%04x pref_limit=0x%04x pref_base_hi=0x%08x "
              "pref_limit_hi=0x%08x io_base_hi=0x%04x io_limit_hi=0x%04x\n",
              (unsigned)h->prefetchable_memory_base,
              (unsigned)h->prefetchable_memory_limit,
              (unsigned)h->prefetchable_memory_base_upper,
              (unsigned)h->prefetchable_memory_limit_upper,
              (unsigned)h->io_base_upper, (unsigned)h->io_limit_upper);
    out.print(klog::level::INFO,
              "  sec_status=0x%04x bridge_ctrl=0x%04x int_line=%u int_pin=%u\n",
              (unsigned)h->secondary_status, (unsigned)h->bridge_control,
              (unsigned)h->interrupt_line, (unsigned)h->interrupt_pin);
}

// ── 解析派：能力链 ───────────────────────────────────────────────

void print_cap_pm(const uint8_t* p, exec_log_slice& out)
{
    const pci_pm_cap_t* pm = (const pci_pm_cap_t*)p;
    out.print(klog::level::INFO,
              "    PM: version=%u pme_clock=%u dsi=%u aux_current=%u "
              "d1=%u d2=%u pme_support=0x%02x\n",
              (unsigned)pm->cap.version, (unsigned)pm->cap.pme_clock,
              (unsigned)pm->cap.device_specific_init,
              (unsigned)pm->cap.aux_current,
              (unsigned)pm->cap.d1_support, (unsigned)pm->cap.d2_support,
              (unsigned)pm->cap.pme_support);
    out.print(klog::level::INFO,
              "    PM: power_state=%u no_soft_reset=%u PME_En=%u "
              "data_select=%u data_scale=%u PME_Status=%u\n",
              (unsigned)pm->ctrl_status.power_state,
              (unsigned)pm->ctrl_status.no_soft_reset,
              (unsigned)pm->ctrl_status.PME_En,
              (unsigned)pm->ctrl_status.Data_Select,
              (unsigned)pm->ctrl_status.Data_Scale,
              (unsigned)pm->ctrl_status.PME_Status);
}

void print_cap_msi(const uint8_t* p, exec_log_slice& out)
{
    const msi_ctl_t* ctrl = (const msi_ctl_t*)(p + 2);
    out.print(klog::level::INFO,
              "    MSI: enable=%u mmc=%u mme=%u addr64=%u per_vec_mask=%u emd=%u\n",
              (unsigned)ctrl->msi_enable, (unsigned)ctrl->multi_message_capable,
              (unsigned)ctrl->multi_message_enable,
              (unsigned)ctrl->address_64_capable,
              (unsigned)ctrl->per_vector_mask_capable,
              (unsigned)ctrl->extended_message_data_capable);

    if (ctrl->address_64_capable) {
        const pci_msi_64_cap_t* m = (const pci_msi_64_cap_t*)p;
        out.print(klog::level::INFO,
                  "    MSI: addr=0x%08x%08x data=0x%04x\n",
                  (unsigned)m->address_high, (unsigned)m->address_low,
                  (unsigned)m->data);
        if (ctrl->per_vector_mask_capable)
            out.print(klog::level::INFO,
                      "    MSI: mask=0x%08x pending=0x%08x\n",
                      (unsigned)m->mask, (unsigned)m->pending);
    } else {
        const pci_msi_32_cap_t* m = (const pci_msi_32_cap_t*)p;
        out.print(klog::level::INFO,
                  "    MSI: addr=0x%08x data=0x%04x\n",
                  (unsigned)m->address, (unsigned)m->data);
        if (ctrl->per_vector_mask_capable)
            out.print(klog::level::INFO,
                      "    MSI: mask=0x%08x pending=0x%08x\n",
                      (unsigned)m->mask, (unsigned)m->pending);
    }
}

void print_cap_msix(const uint8_t* p, int verbosity, exec_log_slice& out)
{
    const pci_msix_cap_t* mx = (const pci_msix_cap_t*)p;
    pci_msix_ctrl_t c{ .value = mx->ctrl };
    out.print(klog::level::INFO,
              "    MSI-X: table_size=%u function_mask=%u enable=%u\n",
              (unsigned)c.fields.table_size + 1,
              (unsigned)c.fields.function_mask,
              (unsigned)c.fields.enable);

    const uint32_t tbl = mx->table_offset;
    const uint32_t pba = mx->pba_offset;
    out.print(klog::level::INFO,
              "    MSI-X: table BIR=%u offset=0x%x  pba BIR=%u offset=0x%x\n",
              (unsigned)(tbl & 0x7u), (unsigned)(tbl & ~0x7u),
              (unsigned)(pba & 0x7u), (unsigned)(pba & ~0x7u));

    if (verbosity >= 3)
        out.print(klog::level::INFO,
                  "    MSI-X: table/PBA live in BAR MMIO; not dereferenced by this command\n");
}

void print_cap_pcie(const uint8_t* p, exec_log_slice& out)
{
    const pci_express_cap_t* ex = (const pci_express_cap_t*)p;
    out.print(klog::level::INFO,
              "    PCIe: cap_ver=%u device_type=%u slot_impl=%u irq_msg=%u\n",
              (unsigned)ex->pcie_cap.cap_ver, (unsigned)ex->pcie_cap.device_type,
              (unsigned)ex->pcie_cap.slot_implemented,
              (unsigned)ex->pcie_cap.inter_message_number);

    const uint32_t dc = *(const uint32_t*)&ex->dev_cap;
    const uint32_t lc = ex->link_cap;
    out.print(klog::level::INFO,
              "    PCIe: dev_cap=0x%08x [mps=%u phantom=%u ext_tag=%u l0s=%u l1=%u rber=%u flr=%u]\n",
              (unsigned)dc, (unsigned)ex->dev_cap.max_payload_size_supported,
              (unsigned)ex->dev_cap.phantom_function_support,
              (unsigned)ex->dev_cap.ext_tag_field_supported,
              (unsigned)ex->dev_cap.endpoint_l0s_acceptance_latency,
              (unsigned)ex->dev_cap.endpoint_l1_acceptance_latency,
              (unsigned)ex->dev_cap.role_based_error_reporting,
              (unsigned)ex->dev_cap.function_level_reset_capable);
    out.print(klog::level::INFO,
              "    PCIe: dev_ctrl=0x%04x dev_status=0x%04x\n",
              (unsigned)ex->dev_ctrl, (unsigned)ex->dev_sta);
    out.print(klog::level::INFO,
              "    PCIe: link_cap=0x%08x [speed=%s width=x%u]\n",
              (unsigned)lc, pcie_speed_name(lc & 0xFu), (unsigned)((lc >> 4) & 0x3Fu));
    out.print(klog::level::INFO,
              "    PCIe: link_ctrl=0x%04x link_status=0x%04x\n",
              (unsigned)ex->link_ctrl, (unsigned)ex->link_sta);
    out.print(klog::level::INFO,
              "    PCIe: slot_cap=0x%08x slot_ctrl=0x%04x slot_status=0x%04x\n",
              (unsigned)ex->slot_cap, (unsigned)ex->slot_ctrl,
              (unsigned)ex->slot_sta);
    out.print(klog::level::INFO,
              "    PCIe: root_ctrl=0x%04x root_cap=0x%04x root_status=0x%08x\n",
              (unsigned)ex->root_ctrl, (unsigned)ex->root_cap,
              (unsigned)ex->root_sta);
    out.print(klog::level::INFO,
              "    PCIe: dev_cap2=0x%08x dev_ctrl2=0x%04x dev_status2=0x%04x\n",
              (unsigned)ex->dev_cap2, (unsigned)ex->dev_ctrl2,
              (unsigned)ex->dev_sta2);
    out.print(klog::level::INFO,
              "    PCIe: link_cap2=0x%08x link_ctrl2=0x%04x link_status2=0x%04x\n",
              (unsigned)ex->link_cap2, (unsigned)ex->link_ctrl2,
              (unsigned)ex->link_sta2);
    out.print(klog::level::INFO,
              "    PCIe: slot_cap2=0x%08x slot_ctrl2=0x%04x slot_status2=0x%04x\n",
              (unsigned)ex->slot_cap2, (unsigned)ex->slot_ctrl2,
              (unsigned)ex->slot_sta2);
}

void print_caps(const uint8_t* cfg, int verbosity, exec_log_slice& out)
{
    const uint8_t hdr_type = cfg[0x0E] & PCI_HEADER_TYPE_MASK;
    uint8_t off = cfg[0x34] & 0xFCu;
    if (off < 0x40)
        return;

    out.print(klog::level::INFO, "  capabilities:\n");
    uint32_t guard = 0;
    while (off >= 0x40 && off < 0x100 && guard++ < 64) {
        const uint8_t id = cfg[off];
        const uint8_t next = cfg[off + 1];
        out.print(klog::level::INFO, "    cap @0x%02x id=0x%02x (%s) next=0x%02x\n",
                  (unsigned)off, (unsigned)id, cap_name(id), (unsigned)next);

        // 解析派只对 256B 快照做 cast：能力起点靠近 0xF0 时，“全字段布局”
        // 可能跨出快照。先算需要多少字节，越界就不解码，避免读栈上其它数据。
        uint32_t need = 2;
        if (id == PCI_CAP_ID_PM) {
            need = (uint32_t)sizeof(pci_pm_cap_t);
        } else if (id == PCI_CAP_ID_MSI) {
            need = (uint32_t)sizeof(pci_msi_32_cap_t);
            if (off + 4 <= 0x100) {
                const msi_ctl_t* mc = (const msi_ctl_t*)(cfg + off + 2);
                if (mc->address_64_capable)
                    need = (uint32_t)sizeof(pci_msi_64_cap_t);
            }
        } else if (id == PCI_CAP_ID_MSIX) {
            need = (uint32_t)sizeof(pci_msix_cap_t);
        } else if (id == PCI_CAP_ID_EXP) {
            need = (uint32_t)sizeof(pci_express_cap_t);
        }

        if (verbosity >= 2) {
            if ((uint32_t)off + need > 0x100) {
                out.print(klog::level::WARNING,
                          "      (cap body needs 0x%x bytes, beyond the 256B snapshot; "
                          "use -f both to see raw beyond 0x100)\n", (unsigned)need);
            } else {
                switch (id) {
                    case PCI_CAP_ID_PM:   print_cap_pm(cfg + off, out); break;
                    case PCI_CAP_ID_MSI:  print_cap_msi(cfg + off, out); break;
                    case PCI_CAP_ID_MSIX: print_cap_msix(cfg + off, verbosity, out); break;
                    case PCI_CAP_ID_EXP:  print_cap_pcie(cfg + off, out); break;
                    default: break;
                }
            }
        }

        if (next == off || next < 0x40)
            break;
        off = next & 0xFCu;
    }
    (void)hdr_type;
}

// ── 解析派：PCIe 扩展能力（0x100+，-vvv）────────────────────────

void print_ext_caps(const bdf_t& b, exec_log_slice& out)
{
    out.print(klog::level::INFO, "  extended capabilities:\n");

    uint32_t shown = 0;
    uint32_t off = 0x100;
    uint32_t guard = 0;
    while (off >= 0x100 && off + 4 <= 0x1000 && guard++ < 64) {
        const uint32_t hdr = pcie_cfg::read32(b, (uint16_t)off);
        const uint16_t id = (uint16_t)(hdr & 0xFFFFu);
        const uint8_t ver = (uint8_t)((hdr >> 16) & 0xFu);
        const uint32_t next = (hdr >> 20) & 0xFFCu;

        if (id == 0x0000 || id == 0xFFFFu)
            break;

        ++shown;
        out.print(klog::level::INFO,
                  "    ext @0x%03x id=0x%04x (%s) ver=%u next=0x%03x\n",
                  (unsigned)off, (unsigned)id, ext_cap_name(id),
                  (unsigned)ver, (unsigned)next);

        if (id == 0x0001) {                       // AER：只读 4 个状态/掩码 + 控制
            out.print(klog::level::INFO,
                      "      AER: uncor_status=0x%08x uncor_mask=0x%08x\n",
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x04)),
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x08)));
            out.print(klog::level::INFO,
                      "      AER: cor_status=0x%08x cor_mask=0x%08x cap_control=0x%08x\n",
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x0C)),
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x10)),
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x14)));
        } else if (id == 0x0003) {                // DSN
            const uint32_t lo = pcie_cfg::read32(b, (uint16_t)(off + 0x04));
            const uint32_t hi = pcie_cfg::read32(b, (uint16_t)(off + 0x08));
            out.print(klog::level::INFO, "      DSN: 0x%08x%08x\n",
                      (unsigned)hi, (unsigned)lo);
        } else if (id == 0x000D) {                // ACS
            out.print(klog::level::INFO,
                      "      ACS: cap=0x%04x ctrl=0x%04x\n",
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x04)),
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x06)));
        } else if (id == 0x0010) {                // SR-IOV
            const uint32_t sr_cap = pcie_cfg::read32(b, (uint16_t)(off + 0x04));
            const uint32_t sr_ctrl = pcie_cfg::read32(b, (uint16_t)(off + 0x08));
            const uint32_t sr_sta = pcie_cfg::read32(b, (uint16_t)(off + 0x0C));
            out.print(klog::level::INFO,
                      "      SR-IOV: cap=0x%08x ctrl=0x%08x status=0x%08x "
                      "initial_vfs=%u total_vfs=%u\n",
                      (unsigned)sr_cap, (unsigned)sr_ctrl, (unsigned)sr_sta,
                      (unsigned)(pcie_cfg::read32(b, (uint16_t)(off + 0x10)) & 0xFFFFu),
                      (unsigned)(pcie_cfg::read32(b, (uint16_t)(off + 0x12)) & 0xFFFFu));
        } else {
            out.print(klog::level::INFO, "      raw[+4]=0x%08x\n",
                      (unsigned)pcie_cfg::read32(b, (uint16_t)(off + 0x04)));
        }

        if (next == off || next < 0x100)
            break;
        off = next;
    }

    if (shown == 0)
        out.print(klog::level::INFO, "    (none)\n");
}

// ── 解析派：入口 ─────────────────────────────────────────────────

void parse_one(const bdf_t& b, int verbosity, exec_log_slice& out)
{
    uint8_t cfg[256];
    if (!pcie_cfg::snapshot(b, cfg, sizeof(cfg))) {
        out.print(klog::level::ERROR, "[lspci] snapshot failed for %04x:%02x:%02x.%x\n",
                  (unsigned)b.seg, (unsigned)b.bus, (unsigned)b.dev, (unsigned)b.func);
        return;
    }

    out.print(klog::level::INFO, "=== %04x:%02x:%02x.%x ===\n",
              (unsigned)b.seg, (unsigned)b.bus, (unsigned)b.dev, (unsigned)b.func);

    const uint8_t hdr = cfg[0x0E] & PCI_HEADER_TYPE_MASK;
    if (hdr == PCI_HEADER_TYPE_ENDPOINT) {
        out.print(klog::level::INFO, "  header type: endpoint (0)\n");
        print_endpoint_header((const pci_header_endpoint_t*)cfg, out);
    } else if (hdr == PCI_HEADER_TYPE_PCI_BRIDGE) {
        out.print(klog::level::INFO, "  header type: PCI-PCI bridge (1)\n");
        print_bridge_header((const pci_header_pci_bridge_t*)cfg, out);
    } else {
        out.print(klog::level::WARNING,
                  "  header type: %u (only 0/1 decoded)\n", (unsigned)hdr);
    }

    // 深度表：-v = 头字段；-vv = +标准能力（base.h 全部结构）；
    //         -vvv = +PCIe 扩展能力（0x100+）。
    if (verbosity >= 2)
        print_caps(cfg, verbosity, out);
    if (verbosity >= 3)
        print_ext_caps(b, out);
}

// ── BAR 大小探测（-B，破坏性）────────────────────────────────────

struct bar_probe_t {
    uint32_t size[6];
    bool     valid[6];
};

void probe_bars(const bdf_t& b, bool is_bridge, bar_probe_t* res)
{
    const uint32_t nbars = is_bridge ? 2u : 6u;
    for (uint32_t i = 0; i < 6; ++i) { res->size[i] = 0; res->valid[i] = false; }

    const uint16_t cmd = pcie_cfg::read16(b, 0x04);
    // 关闭 IO/MEM 解码：探测期间设备不会响应全 1 地址。
    pcie_cfg::write16(b, 0x04, (uint16_t)(cmd & ~0x3u));

    for (uint32_t i = 0; i < nbars; ++i) {
        const uint16_t off = (uint16_t)(0x10 + i * 4);
        const uint32_t orig = pcie_cfg::read32(b, off);
        if (orig == 0 || orig == 0xFFFFFFFFu)
            continue;

        pcie_cfg::write32(b, off, 0xFFFFFFFFu);
        const uint32_t mask = pcie_cfg::read32(b, off);
        pcie_cfg::write32(b, off, orig);

        const bool is_io = (orig & 0x1u) != 0;
        bar_t bar{ .value = orig };

        if (!is_io && bar.mem_field.mem_type == PCI_BAR_TYPE_64BIT && i + 1 < nbars) {
            const uint16_t off_hi = (uint16_t)(off + 4);
            const uint32_t orig_hi = pcie_cfg::read32(b, off_hi);
            pcie_cfg::write32(b, off_hi, 0xFFFFFFFFu);
            const uint32_t mask_hi = pcie_cfg::read32(b, off_hi);
            pcie_cfg::write32(b, off_hi, orig_hi);

            const uint64_t m64 = (uint64_t)(mask & ~0xFull)
                               | ((uint64_t)mask_hi << 32);
            res->size[i] = (uint32_t)(~m64 + 1);
            res->valid[i] = true;
            ++i;                                  // 上 32 位已消费
            continue;
        }

        if (is_io) {
            const uint32_t m = mask & ~0x3u;
            res->size[i] = (~m + 1) & 0xFFFFu;    // I/O 空间 16 位
            res->valid[i] = true;
        } else {
            const uint32_t m = mask & ~0xFu;
            res->size[i] = ~m + 1;
            res->valid[i] = true;
        }
    }

    pcie_cfg::write16(b, 0x04, cmd);
}

void print_bar_probe(const bdf_t& b, bool is_bridge, bool numeric,
                     exec_log_slice& out)
{
    bar_probe_t pr{};
    probe_bars(b, is_bridge, &pr);

    out.print(klog::level::WARNING,
              "  [BAR size probe] command decode disabled during probe; "
              "values are masks, not mappings\n");
    for (uint32_t i = 0; i < 6; ++i) {
        if (!pr.valid[i])
            continue;
        out.print(klog::level::INFO, "    bar%u size=%u bytes (0x%x)\n",
                  (unsigned)i, (unsigned)pr.size[i], (unsigned)pr.size[i]);
    }
    (void)numeric;
}

// ── 选项 ─────────────────────────────────────────────────────────

struct opts_t {
    filter_t filter{};
    format_t format{};
    int      verbosity = 0;
    bool     numeric = false;
    bool     bar_size = false;
};

void print_usage(exec_log_slice& out)
{
    out.print(klog::level::ERROR,
              "[ERROR] Usage: lspci [-n] [-s <BDF>] [-f raw|parse|both[:len]] "
              "[-v|-vv|-vvv] [-B]\n"
              "        -s  过滤：[seg:]bus:dev.func / [seg:]bus:dev / [seg:]bus:\n"
              "        -f  输出格式：raw（十六进制）、parse（结构体解析）、both\n"
              "            raw/both 可带 :len（十进制或 0x 前缀，4..4096，4 对齐，默认 256）\n"
              "        -v  解析深度：-v 头字段 / -vv +标准能力 / -vvv +扩展能力\n"
              "        -B  BAR 大小探测（破坏性，需确认）\n"
              "        注意：-f raw/both 要求 -s 精确到 dev.func\n");
}

bool parse_opts(const line_t* line, opts_t* o, exec_log_slice& out)
{
    for (size_t i = 1; i < line->token_count; ++i) {
        const token_t& t = line->tokens[i];
        if (tok_is(t, "-n")) {
            o->numeric = true;
        } else if (tok_is(t, "-B")) {
            o->bar_size = true;
        } else if (tok_is(t, "-v")) {
            o->verbosity = 1;
        } else if (tok_is(t, "-vv")) {
            o->verbosity = 2;
        } else if (tok_is(t, "-vvv")) {
            o->verbosity = 3;
        } else if (tok_is(t, "-s")) {
            if (++i >= line->token_count || !parse_filter(line->tokens[i], &o->filter)) {
                out.print(klog::level::ERROR, "[ERROR] lspci: bad -s selector\n");
                return false;
            }
        } else if (tok_is(t, "-f")) {
            if (++i >= line->token_count) {
                out.print(klog::level::ERROR, "[ERROR] lspci: -f needs a format\n");
                return false;
            }
            switch (parse_format(line->tokens[i], &o->format)) {
                case fmt_parse_t::ok: break;
                case fmt_parse_t::unknown_name:
                    out.print(klog::level::ERROR,
                              "[ERROR] lspci: unknown -f format (want raw|parse|both)\n");
                    return false;
                case fmt_parse_t::bad_len:
                    out.print(klog::level::ERROR,
                              "[ERROR] lspci: -f length must be decimal (or 0x..), 4..4096\n");
                    return false;
                case fmt_parse_t::bad_align:
                    out.print(klog::level::ERROR,
                              "[ERROR] lspci: -f length must be 4-byte aligned\n");
                    return false;
            }
        } else {
            out.print(klog::level::ERROR, "[ERROR] lspci: unknown option\n");
            return false;
        }
    }

    if ((o->format.fmt == fmt_t::raw || o->format.fmt == fmt_t::both) &&
        !filter_single(o->filter)) {
        out.print(klog::level::ERROR,
                  "[ERROR] lspci: -f raw/both requires -s with bus:dev.func\n");
        return false;
    }
    if (o->bar_size && !filter_single(o->filter)) {
        out.print(klog::level::ERROR,
                  "[ERROR] lspci: -B requires -s with bus:dev.func\n");
        return false;
    }
    return true;
}

// ── 匹配收集 ─────────────────────────────────────────────────────

constexpr uint32_t kMaxMatchStore = 16;

struct match_ctx_t {
    const filter_t* filter;
    bdf_t  list[kMaxMatchStore];
    uint32_t count;
};

void match_cb(const bdf_t& b, void* ud)
{
    auto* m = (match_ctx_t*)ud;
    if (!filter_match(*m->filter, b))
        return;
    if (m->count < kMaxMatchStore)
        m->list[m->count] = b;
    ++m->count;
}

struct walk_ctx_t {
    const filter_t* filter;
    const opts_t*   opts;
    exec_log_slice* out;
    uint32_t        printed;
};

void print_cb(const bdf_t& b, void* ud)
{
    auto* w = (walk_ctx_t*)ud;
    if (!filter_match(*w->filter, b))
        return;

    if (w->opts->format.fmt == fmt_t::none && w->opts->verbosity == 0) {
        uint8_t cfg[64];
        if (!pcie_cfg::snapshot(b, cfg, sizeof(cfg))) {
            w->out->print(klog::level::WARNING,
                          "[lspci] snapshot failed for %04x:%02x:%02x.%x\n",
                          (unsigned)b.seg, (unsigned)b.bus,
                          (unsigned)b.dev, (unsigned)b.func);
            return;
        }
        print_summary(b, cfg, w->opts->numeric, *w->out);
    } else if (w->opts->format.fmt == fmt_t::raw) {
        dump_raw(b, w->opts->format.len, *w->out);
    } else if (w->opts->format.fmt == fmt_t::both) {
        parse_one(b, w->opts->verbosity >= 1 ? w->opts->verbosity : 1, *w->out);
        dump_raw(b, w->opts->format.len, *w->out);
    } else {
        parse_one(b, w->opts->verbosity, *w->out);
    }

    if (w->opts->bar_size) {
        // 头部的 header type 从快照取；10 位以内，不值得再读一次 256B。
        uint8_t hdr = pcie_cfg::read8(b, 0x0E) & PCI_HEADER_TYPE_MASK;
        print_bar_probe(b, hdr == PCI_HEADER_TYPE_PCI_BRIDGE,
                        w->opts->numeric, *w->out);
    }

    ++w->printed;
}

}  // namespace

// ── 命令入口 ─────────────────────────────────────────────────────

int cmd_lspci(const line_t* line, exec_log_slice& out)
{
    opts_t opts{};
    if (!parse_opts(line, &opts, out)) {
        print_usage(out);
        return 0;
    }

    // -B 是唯一破坏性动作：必须二次确认，且在真正探测前先确认“目标唯一”。
    if (opts.bar_size) {
        match_ctx_t m{ &opts.filter, {}, 0 };
        pcie_cfg::enumerate(match_cb, &m);
        if (m.count != 1) {
            out.print(klog::level::ERROR,
                      "[ERROR] lspci -B: expected exactly 1 match, got %u\n",
                      (unsigned)m.count);
            return 0;
        }
        if (!kshell_v2::confirm_subcommand("lspci -B")) {
            out.print(klog::level::WARNING, "[lspci] BAR size probe cancelled\n");
            return 0;
        }
    }

    // -f raw/both 要求唯一目标：先数一遍，避免在几百台设备上刷出几 MB 十六进制。
    if (opts.format.fmt == fmt_t::raw || opts.format.fmt == fmt_t::both) {
        match_ctx_t m{ &opts.filter, {}, 0 };
        pcie_cfg::enumerate(match_cb, &m);
        if (m.count != 1) {
            out.print(klog::level::ERROR,
                      "[ERROR] lspci: -f raw/both needs exactly 1 match, got %u\n",
                      (unsigned)m.count);
            if (m.count > 1) {
                const uint32_t show = m.count < kMaxMatchStore ? m.count : kMaxMatchStore;
                for (uint32_t i = 0; i < show; ++i)
                    out.print(klog::level::INFO, "        %04x:%02x:%02x.%x\n",
                              (unsigned)m.list[i].seg, (unsigned)m.list[i].bus,
                              (unsigned)m.list[i].dev, (unsigned)m.list[i].func);
            }
            return 0;
        }
    }

    walk_ctx_t w{ &opts.filter, &opts, &out, 0 };
    pcie_cfg::enumerate(print_cb, &w);

    if (w.printed == 0)
        out.print(klog::level::WARNING, "[lspci] no matching PCI function\n");
    else
        out.print(klog::level::INFO, "[lspci] %u function(s)\n", (unsigned)w.printed);

    return 0;
}

// ── kshell 命令表 ────────────────────────────────────────────────

KSH_V2_INT_HANDLER(cmd_lspci_legacy, cmd_lspci)

const kshell_v2_cmd_t g_pcie_v2_command_table[] = {
    {"lspci",
     "PCIe ECAM diagnostic: list / -s BDF / -f raw|parse|both / -v..-vvv / -B",
     cmd_lspci_legacy, command_risk_level_t::SAFE, false},
};

void register_pcie_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_pcie_v2_command_table,
        sizeof(g_pcie_v2_command_table) / sizeof(g_pcie_v2_command_table[0]));
}
