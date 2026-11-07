/**
 * nvme_kshell_commands.cpp —— kshell `nvme`（控制器状态 + BAR0 头寄存器）
 *
 * 定位（offline 观测）：
 *   · `nvme list`  —— 每台控制器的软件状态（ctrl_state_t）、队列数、namespace 数、
 *                    Identify 拿到的 model/serial、BAR0 映射（物理 + 虚拟）。
 *   · `nvme regs`  —— 按 NVMe::head_regs_t（BAR0 0x0000-0x0FFF 的二进制契约）
 *                    解码 CAP/VS/INTMS/INTMC/CC/CSTS/AQA/ASQ/ACQ/CMB/NSSD/CRTO。
 *                    `nvme regs <i> raw <off> <count>` 做原始 dword 扫描。
 *
 * 边界：
 *   · 只读。不写任何寄存器，不改变生命周期状态；
 *   · offline 后 `head_regs` 仍指向 BAR 映射（当前 offline 不 unmap BAR），但一旦
 *     草案 §8 第 9 项落地，必须靠 `bar_intervals[0].vpn == 0` 拦住——本文件已按
 *     这个未来契约写好 guard；
 *   · OFF LINING / SHUTTING_DOWN 是瞬态：允许读，但先打印软件状态并提示“值可能
 *     处于迁移中间态”，不替硬件猜。
 */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "block_device.hpp"          // kblk::gendisk 的完整类型（name/capacity_lbas）
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"

namespace {

bool tok_is(const token_t& t, const char* s)
{
    const size_t n = (size_t)strlen_in_kernel(s);
    return t.len == n && strcmp_in_kernel(t.str, s, (uint32_t)n) == 0;
}

const char* state_name(NVMe::ctrl_state_t s)
{
    switch (s) {
        case NVMe::CTRL_UNINIT:        return "UNINIT";
        case NVMe::CTRL_ENABLING:      return "ENABLING";
        case NVMe::CTRL_READY:         return "READY";
        case NVMe::CTRL_OFFLINING:     return "OFFLINING";
        case NVMe::CTRL_SHUTTING_DOWN: return "SHUTTING_DOWN";
        case NVMe::CTRL_SHUTDOWN:      return "SHUTDOWN";
        case NVMe::CTRL_FAULT:         return "FAULT";
        default:                       return "?";
    }
}

// Identify 字符串是空格填充的定长数组，不保证 NUL 结尾。
void copy_trim(const uint8_t* src, uint32_t n, char* dst, uint32_t cap)
{
    uint32_t len = n;
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\0'))
        --len;
    if (len >= cap) len = cap - 1;
    for (uint32_t i = 0; i < len; ++i)
        dst[i] = (char)src[i];
    dst[len] = '\0';
}

NVMe_Controller* ctrl_at(uint32_t idx)
{
    if (NVMe_Controller::node_array == nullptr ||
        idx >= NVMe_Controller::controllers_count)
        return nullptr;
    return NVMe_Controller::node_array[idx].controller;
}

// ── list ────────────────────────────────────────────────────────

void nvme_list(exec_log_slice& out)
{
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        out.print(klog::level::WARNING, "[nvme] no controller present\n");
        return;
    }

    out.print(klog::level::INFO,
              "idx  BDF               state         sq/cq  ns  pin  bar0(pa)           bar0(va)\n");

    for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
        const auto& node = NVMe_Controller::node_array[i];
        NVMe_Controller* c = node.controller;
        if (c == nullptr) {
            out.print(klog::level::WARNING,
                      "%u    %04x:%02x:%02x.%x  <detached>\n",
                      (unsigned)i, (unsigned)node.pcie_seg, (unsigned)node.pcie_bus,
                      (unsigned)node.pcie_dev, (unsigned)node.pcie_func);
            continue;
        }

        const vm_interval bar0 = c->get_bar_interval(0);
        out.print(klog::level::INFO,
                  "%u    %04x:%02x:%02x.%x  %-13s %u/%-3u %u   %u    0x%llx         0x%llx\n",
                  (unsigned)i, (unsigned)node.pcie_seg, (unsigned)node.pcie_bus,
                  (unsigned)node.pcie_dev, (unsigned)node.pcie_func,
                  state_name(c->get_state()),
                  (unsigned)c->get_sq_count(), (unsigned)c->get_cq_count(),
                  (unsigned)c->get_ns_count(),
                  (unsigned)c->get_fs_pin_count(),
                  (unsigned long long)bar0.pbase(),
                  (unsigned long long)bar0.vbase());

        char model[41];
        char serial[21];
        const NVMe_Controller::Identity& id = c->get_identity();
        copy_trim(id.model, sizeof(id.model), model, sizeof(model));
        copy_trim(id.serial, sizeof(id.serial), serial, sizeof(serial));
        out.print(klog::level::INFO,
                  "      vid:did=%04x:%04x cntlid=%u model=\"%s\" serial=\"%s\"\n",
                  (unsigned)id.vid, (unsigned)id.did, (unsigned)id.cntlid,
                  model, serial);

        for (uint32_t j = 0; j < c->get_ns_count(); ++j) {
            kblk::gendisk* d = c->get_gendisk(j);
            if (d == nullptr) {
                out.print(klog::level::WARNING, "      ns[%u] gendisk=null\n",
                          (unsigned)j);
                continue;
            }
            out.print(klog::level::INFO, "      ns[%u] name=%s capacity_lbas=%llu\n",
                      (unsigned)j, d->name(),
                      (unsigned long long)d->capacity_lbas());
        }
    }
}

// ── regs ────────────────────────────────────────────────────────

bool regs_guard(NVMe_Controller* c, uint32_t idx, exec_log_slice& out)
{
    const NVMe::ctrl_state_t st = c->get_state();
    out.print(klog::level::INFO, "nvme%u state=%s\n", (unsigned)idx,
              state_name(st));
    if (st == NVMe::CTRL_OFFLINING || st == NVMe::CTRL_SHUTTING_DOWN)
        out.print(klog::level::WARNING,
                  "[nvme] transient state: register values may be mid-transition\n");

    if (c->get_head_regs() == nullptr) {
        out.print(klog::level::ERROR,
                  "[nvme] BAR0 not mapped (head_regs=null); register access refused\n");
        return false;
    }
    const vm_interval bar0 = c->get_bar_interval(0);
    if (bar0.vpn == 0) {
        // 未来 offline 会 unmap BAR：这里提前按契约拒绝，不踩已解除映射的 VA。
        out.print(klog::level::ERROR,
                  "[nvme] BAR0 unmapped (bar_intervals[0].vpn=0); register access refused\n");
        return false;
    }
    return true;
}

void nvme_regs(uint32_t idx, exec_log_slice& out)
{
    NVMe_Controller* c = ctrl_at(idx);
    if (c == nullptr) {
        out.print(klog::level::ERROR, "[nvme] controller index %u out of range\n",
                  (unsigned)idx);
        return;
    }
    if (!regs_guard(c, idx, out))
        return;

    const volatile NVMe::head_regs_t* r = c->get_head_regs();
    const vm_interval bar0 = c->get_bar_interval(0);

    const uint64_t cap_raw = r->cap;
    NVMe::cap_reg_t cap{ .value = cap_raw };
    const uint32_t cc_raw = r->controller_configuration;
    NVMe::controler_ctrl_t cc{ .value = cc_raw };
    const uint32_t csts = r->controller_status;
    const uint32_t aqa = r->admin_queue_attributes;

    out.print(klog::level::INFO, "BAR0: pa=0x%llx va=0x%llx size=%llu\n",
              (unsigned long long)bar0.pbase(),
              (unsigned long long)bar0.vbase(),
              (unsigned long long)bar0.byte_cnt());

    out.print(klog::level::INFO,
              "CAP   = 0x%016llx  MQES=%u CQR=%u AMS=%u TO=%u DSTRD=%u NSSRS=%u "
              "CSS=0x%02x BPS=%u CPS=%u MPSMIN=%u MPSMAX=%u PMRS=%u CMBS=%u NSSS=%u CRMS=%u\n",
              (unsigned long long)cap_raw,
              (unsigned)cap.field.mqes, (unsigned)cap.field.cqr,
              (unsigned)cap.field.ams, (unsigned)cap.field.to,
              (unsigned)cap.field.DSTRD, (unsigned)cap.field.nssrs,
              (unsigned)cap.field.css, (unsigned)cap.field.bps,
              (unsigned)cap.field.cps, (unsigned)cap.field.mps_min,
              (unsigned)cap.field.mqs_max, (unsigned)cap.field.PMRS,
              (unsigned)cap.field.CMBS, (unsigned)cap.field.NSSS,
              (unsigned)cap.field.CRMS);
    // NVMe VS 编码（Base Spec Figure 8）：31:16 major，15:8 minor，7:0 tertiary。
    out.print(klog::level::INFO,
              "VS    = 0x%08x  (major=%u minor=%u tertiary=%u)\n",
              (unsigned)r->vs, (unsigned)(r->vs >> 16),
              (unsigned)((r->vs >> 8) & 0xFFu), (unsigned)(r->vs & 0xFFu));
    out.print(klog::level::INFO,
              "INTMS = 0x%08x  INTMC = 0x%08x\n",
              (unsigned)r->interrupt_mask_set,
              (unsigned)r->interrupt_mask_clear);
    out.print(klog::level::INFO,
              "CC    = 0x%08x  EN=%u CSS=%u MPS=%u AMS=%u SHN=%u IOSQES=%u IOCQES=%u CRIME=%u\n",
              (unsigned)cc_raw, (unsigned)cc.field.EN, (unsigned)cc.field.CSS,
              (unsigned)cc.field.MPS, (unsigned)cc.field.AMS,
              (unsigned)cc.field.SHN, (unsigned)cc.field.IOSQES,
              (unsigned)cc.field.IOCQES, (unsigned)cc.field.CRIME);
    out.print(klog::level::INFO,
              "CSTS  = 0x%08x  RDY=%u CFS=%u SHST=%u NSSRO=%u PP=%u ST=%u\n",
              (unsigned)csts, (unsigned)(csts & 0x1u),
              (unsigned)((csts >> 1) & 0x1u), (unsigned)((csts >> 2) & 0x3u),
              (unsigned)((csts >> 4) & 0x1u), (unsigned)((csts >> 5) & 0x1u),
              (unsigned)((csts >> 6) & 0x1u));
    out.print(klog::level::INFO,
              "AQA   = 0x%08x  ASQS=%u ACQS=%u\n",
              (unsigned)aqa, (unsigned)(aqa & 0xFFFu),
              (unsigned)((aqa >> 16) & 0xFFFu));
    out.print(klog::level::INFO,
              "ASQ   = 0x%016llx\nACQ   = 0x%016llx\n",
              (unsigned long long)r->admin_submission_queue_base,
              (unsigned long long)r->admin_completion_queue_base);

    const uint32_t cmbloc = r->controller_memory_buffer_location;
    const uint32_t cmbsz  = r->controller_memory_buffer_size;
    out.print(klog::level::INFO,
              "CMBLOC= 0x%08x  BIR=%u OFST=0x%x\n",
              (unsigned)cmbloc, (unsigned)(cmbloc & 0x7u),
              (unsigned)((cmbloc >> 12) & 0xFFFFFu));
    out.print(klog::level::INFO,
              "CMBSZ = 0x%08x  SZ=%u (4KB units) WDS=%u RDS=%u LISTS=%u CQDS=%u "
              "SQS=%u CQS=%u\n",
              (unsigned)cmbsz, (unsigned)(cmbsz & 0xFFFFFu),
              (unsigned)((cmbsz >> 20) & 0x1u), (unsigned)((cmbsz >> 21) & 0x1u),
              (unsigned)((cmbsz >> 22) & 0x1u), (unsigned)((cmbsz >> 23) & 0x1u),
              (unsigned)((cmbsz >> 24) & 0x1u), (unsigned)((cmbsz >> 25) & 0x1u));

    out.print(klog::level::INFO,
              "NSSD  = 0x%08x  NSSRC=%u\n",
              (unsigned)r->NVM_subsystem_shutdown,
              (unsigned)(r->NVM_subsystem_shutdown & 0xFu));
    out.print(klog::level::INFO,
              "CRTO  = 0x%08x  RTD3E=%u us\n",
              (unsigned)r->controller_ready_timeouts,
              (unsigned)r->controller_ready_timeouts);

    out.print(klog::level::INFO,
              "SW: sq_count=%u cq_count=%u ns_count=%u shutdown_budget=%u us\n",
              (unsigned)c->get_sq_count(), (unsigned)c->get_cq_count(),
              (unsigned)c->get_ns_count(), (unsigned)c->get_shutdown_timeout_us());
}

void nvme_regs_raw(uint32_t idx, uint32_t off, uint32_t count, exec_log_slice& out)
{
    NVMe_Controller* c = ctrl_at(idx);
    if (c == nullptr) {
        out.print(klog::level::ERROR, "[nvme] controller index %u out of range\n",
                  (unsigned)idx);
        return;
    }
    if (!regs_guard(c, idx, out))
        return;

    constexpr uint32_t kDwords = 0x1000 / 4;
    if (off >= kDwords || count == 0 || count > 256 || off + count > kDwords) {
        out.print(klog::level::ERROR,
                  "[nvme] raw range invalid: off=%u count=%u (off<1024, count<=256)\n",
                  (unsigned)off, (unsigned)count);
        return;
    }

    const volatile uint32_t* p = (const volatile uint32_t*)c->get_head_regs();
    for (uint32_t i = 0; i < count; ++i) {
        out.print(klog::level::INFO, "  %04x: %08x\n",
                  (unsigned)((off + i) * 4), (unsigned)p[off + i]);
    }
}

// ── 生命周期命令（online / offline / shutdown）───────────────────
//
// 语义与顺序以 Docs/Drivers/NVMe/ctrl_lifecycle_draft.md 为唯一权威：
//   online   : UNINIT → device_init → READY（READY 幂等 NOOP；SHUTDOWN 拒绝）
//   offline  : READY → offline() → UNINIT（不写 SHN；释放到可重新 device_init）
//   shutdown : READY → shutdown() → SHUTDOWN（写 SHN；主机资源保留，kernel.elf 内
//              终态，不能复活）
//
// 危险点：
//   · offline 会拆掉块设备，后续 `blk` 访问返回 not_ready；拆前确认；
//   · shutdown 是不可逆 latch（本映像内），同样确认；
//   · online 只是重建资源，不写 SHN，不需要确认——它正是 offline 的复位手段。

enum class lifecycle_op_t : uint8_t { online, offline, shutdown };

const char* lifecycle_op_name(lifecycle_op_t op)
{
    switch (op) {
        case lifecycle_op_t::online:   return "online";
        case lifecycle_op_t::offline:  return "offline";
        case lifecycle_op_t::shutdown: return "shutdown";
    }
    return "?";
}

const char* shutdown_reason_name(uint16_t r)
{
    namespace reasons = DEVICES_locs::NVMe_events::shutdown_results::fail_reasons;
    switch (r) {
        case reasons::not_ready:                  return "not_ready";
        case reasons::busy:                       return "busy";
        case reasons::drain_timeout:              return "drain_timeout";
        case reasons::io_queue_delete_fail:       return "io_queue_delete_fail";
        case reasons::shst_timeout:               return "shst_timeout";
        case reasons::controller_fatal:           return "controller_fatal";
        case reasons::controller_disable_timeout: return "controller_disable_timeout";
        case reasons::fs_mounted:                 return "fs_mounted";
        default:                                  return "?";
    }
}

const char* offline_reason_name(uint16_t r)
{
    namespace reasons = DEVICES_locs::NVMe_events::offline_results::fail_reasons;
    switch (r) {
        case reasons::fs_mounted: return "fs_mounted";
        default:                  return "?";
    }
}

const char* lifecycle_reason_name(uint8_t event, uint16_t reason)
{
    if (event == DEVICES_locs::NVMe_events::Shutdown)
        return shutdown_reason_name(reason);
    if (event == DEVICES_locs::NVMe_events::Offline)
        return offline_reason_name(reason);
    return "non-lifecycle event";
}

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parse_hex_span_u32(const char* p, size_t n, uint32_t* out)
{
    if (n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        const int d = hex_nibble(p[i]);
        if (d < 0) return false;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return true;
}

struct target_bdf_t {
    uint16_t seg;
    uint8_t  bus;
    uint8_t  dev;
    uint8_t  func;
    bool     has_seg;
};

// 只接受 [seg:]bus:dev.func（与 `lspci -s` 的精确形式一致；生命周期命令拒绝
// “按总线批量”，避免一条命令误伤同总线上无关设备）。
bool parse_target_bdf(const token_t& t, target_bdf_t* out)
{
    size_t colon[2] = {0, 0};
    int    nc = 0;
    size_t dot = t.len;
    for (size_t i = 0; i < t.len; ++i) {
        const char c = t.str[i];
        if (c == ':') {
            if (nc >= 2) return false;
            colon[nc++] = i;
        } else if (c == '.') {
            if (dot != t.len) return false;
            dot = i;
        }
    }
    if (nc == 0 || dot == t.len || dot < (size_t)(nc == 2 ? colon[1] : colon[0]))
        return false;

    size_t seg_n = 0, bus_n = 0, dev_n = 0, func_n = 0;
    const char* seg_p = nullptr;
    if (nc == 2) {
        seg_p = t.str;
        seg_n = colon[0];
        bus_n = colon[1] - colon[0] - 1;
        dev_n = dot - colon[1] - 1;
    } else {
        bus_n = colon[0];
        dev_n = dot - colon[0] - 1;
    }
    func_n = t.len - dot - 1;

    uint32_t seg = 0, bus = 0, dev = 0, func = 0;
    if (nc == 2) {
        if (!parse_hex_span_u32(seg_p, seg_n, &seg) || seg > 0xFFFF) return false;
    }
    const size_t bus_off = (nc == 2) ? colon[0] + 1 : 0;
    if (!parse_hex_span_u32(t.str + bus_off, bus_n, &bus) || bus > 0xFF) return false;
    if (!parse_hex_span_u32(t.str + dot - dev_n, dev_n, &dev) || dev > 0x1F) return false;
    if (!parse_hex_span_u32(t.str + dot + 1, func_n, &func) || func > 0x7) return false;

    out->seg = (uint16_t)seg;
    out->bus = (uint8_t)bus;
    out->dev = (uint8_t)dev;
    out->func = (uint8_t)func;
    out->has_seg = (nc == 2);
    return true;
}

constexpr uint32_t kMaxTargets = 64;

// 目标解析：all | <idx> | [seg:]bus:dev.func。失败时已打印原因。
bool collect_targets(const line_t* line, lifecycle_op_t op, uint32_t* idxs,
                     uint32_t* count, exec_log_slice& out)
{
    *count = 0;
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        out.print(klog::level::WARNING, "[nvme] no controller present\n");
        return false;
    }

    const token_t& t = line->tokens[2];
    if (tok_is(t, "all")) {
        for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
            if (NVMe_Controller::node_array[i].controller == nullptr) {
                out.print(klog::level::WARNING,
                          "[nvme] skip idx %u: detached (controller=null)\n",
                          (unsigned)i);
                continue;
            }
            if (*count >= kMaxTargets) break;
            idxs[(*count)++] = i;
        }
        if (*count == 0) {
            out.print(klog::level::WARNING, "[nvme] no live controller to operate\n");
            return false;
        }
        return true;
    }

    uint64_t v = 0;
    if (token_to_uint64(t, &v)) {
        if (v >= NVMe_Controller::controllers_count) {
            out.print(klog::level::ERROR,
                      "[ERROR] nvme: controller index %llu out of range (0..%u)\n",
                      (unsigned long long)v,
                      (unsigned)(NVMe_Controller::controllers_count - 1));
            return false;
        }
        if (NVMe_Controller::node_array[v].controller == nullptr) {
            out.print(klog::level::ERROR,
                      "[ERROR] nvme: idx %llu detached (controller=null)\n",
                      (unsigned long long)v);
            return false;
        }
        idxs[0] = (uint32_t)v;
        *count = 1;
        return true;
    }

    target_bdf_t want{};
    if (!parse_target_bdf(t, &want)) {
        out.print(klog::level::ERROR,
                  "[ERROR] nvme %s: bad target (want all|<idx>|[seg:]bus:dev.func)\n",
                  lifecycle_op_name(op));
        return false;
    }

    uint32_t matched = 0;
    for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
        const auto& node = NVMe_Controller::node_array[i];
        if (node.controller == nullptr) continue;
        if (node.pcie_bus != want.bus || node.pcie_dev != want.dev ||
            node.pcie_func != want.func)
            continue;
        if (want.has_seg && node.pcie_seg != want.seg)
            continue;
        if (matched >= kMaxTargets) break;
        idxs[matched++] = i;
    }
    if (matched == 0) {
        out.print(klog::level::WARNING,
                  "[nvme] no matching controller for %.32s\n", t.str);
        return false;
    }
    if (matched > 1) {
        out.print(klog::level::ERROR,
                  "[ERROR] nvme: target matched %u controllers; use seg or index\n",
                  (unsigned)matched);
        return false;
    }
    *count = matched;
    return true;
}

// 读硬件侧 CC/CSTS（BAR 仍映射时才有意义）。
void print_cc_csts(NVMe_Controller* c, exec_log_slice& out)
{
    const NVMe::head_regs_t* r = c->get_head_regs();
    const vm_interval bar0 = c->get_bar_interval(0);
    if (r == nullptr || bar0.vpn == 0) {
        out.print(klog::level::WARNING,
                  "      hw: BAR0 not mapped; hardware state unavailable "
                  "(use `lspci -f parse -s <BDF>`)\n");
        return;
    }
    const uint32_t cc = r->controller_configuration;
    const uint32_t csts = r->controller_status;
    out.print(klog::level::INFO,
              "      hw: CC=0x%08x EN=%u SHN=%u | CSTS=0x%08x RDY=%u CFS=%u "
              "SHST=%u ST=%u\n",
              (unsigned)cc, (unsigned)(cc & 0x1u), (unsigned)((cc >> 14) & 0x3u),
              (unsigned)csts, (unsigned)(csts & 0x1u),
              (unsigned)((csts >> 1) & 0x1u), (unsigned)((csts >> 2) & 0x3u),
              (unsigned)((csts >> 6) & 0x1u));
}

void report_kurd(const char* verb, uint32_t idx, KURD_t k, exec_log_slice& out)
{
    out.print(klog::level::ERROR,
              "[nvme] %s nvme%u FAILED kurd=0x%016llx event=%u reason=%u (%s)\n",
              verb, (unsigned)idx, (unsigned long long)kurd_get_raw(k),
              (unsigned)k.event_code, (unsigned)k.reason,
              lifecycle_reason_name(k.event_code, k.reason));
}

// 返回 true = 到达目标终态且 KURD 无错（幂等 NOOP 也算 true）。
bool do_lifecycle_one(lifecycle_op_t op, uint32_t idx, exec_log_slice& out)
{
    NVMe_Controller* c = NVMe_Controller::node_array[idx].controller;
    if (c == nullptr) {
        out.print(klog::level::ERROR, "[nvme] idx %u detached\n", (unsigned)idx);
        return false;
    }
    const NVMe::ctrl_state_t before = c->get_state();
    const auto& node = NVMe_Controller::node_array[idx];
    out.print(klog::level::INFO,
              "nvme%u (%04x:%02x:%02x.%x) %s: state=%s\n",
              (unsigned)idx, (unsigned)node.pcie_seg, (unsigned)node.pcie_bus,
              (unsigned)node.pcie_dev, (unsigned)node.pcie_func,
              lifecycle_op_name(op), state_name(before));

    switch (op) {
        case lifecycle_op_t::online: {
            if (before == NVMe::CTRL_READY) {
                out.print(klog::level::INFO,
                          "      -> already READY (idempotent, noop)\n");
                return true;
            }
            if (before == NVMe::CTRL_SHUTDOWN) {
                out.print(klog::level::ERROR,
                          "      -> refused: SHUTDOWN is a terminal latch in "
                          "kernel.elf (revive only via panic.elf or reboot)\n");
                return false;
            }
            if (before != NVMe::CTRL_UNINIT) {
                out.print(klog::level::ERROR,
                          "      -> refused: transient/busy state %s\n",
                          state_name(before));
                return false;
            }
            KURD_t k = NVMe_Controller::device_init(c);
            const NVMe::ctrl_state_t after = c->get_state();
            if (error_kurd(k)) {
                report_kurd("online", idx, k, out);
                out.print(klog::level::ERROR, "      -> state=%s (init failed)\n",
                          state_name(after));
                return false;
            }
            out.print(klog::level::INFO, "      -> %s -> %s (ok)\n",
                      state_name(before), state_name(after));
            out.print(klog::level::INFO,
                      "      sq/cq=%u/%u ns=%u\n",
                      (unsigned)c->get_sq_count(), (unsigned)c->get_cq_count(),
                      (unsigned)c->get_ns_count());
            print_cc_csts(c, out);
            return true;
        }

        case lifecycle_op_t::offline: {
            if (before == NVMe::CTRL_UNINIT) {
                out.print(klog::level::INFO,
                          "      -> already UNINIT (idempotent, noop)\n");
                return true;
            }
            if (before == NVMe::CTRL_SHUTDOWN) {
                out.print(klog::level::ERROR,
                          "      -> refused: SHUTDOWN has no offline edge "
                          "(host resources already released/retained by design)\n");
                return false;
            }
            if (before != NVMe::CTRL_READY) {
                out.print(klog::level::ERROR,
                          "      -> refused: transient/busy state %s\n",
                          state_name(before));
                return false;
            }
            KURD_t k = c->offline(0);
            const NVMe::ctrl_state_t after = c->get_state();
            if (error_kurd(k)) {
                report_kurd("offline", idx, k, out);
                if (k.reason == DEVICES_locs::NVMe_events::offline_results::fail_reasons::fs_mounted) {
                    out.print(klog::level::ERROR,
                              "      -> refused: FS still mounted (pin=%u); "
                              "umount it first, nothing was torn down\n",
                              (unsigned)c->get_fs_pin_count());
                } else {
                    out.print(klog::level::ERROR,
                              "      -> state=%s (reclaim completed with failure)\n",
                              state_name(after));
                }
                return false;
            }
            out.print(klog::level::INFO, "      -> %s -> %s (ok)\n",
                      state_name(before), state_name(after));
            out.print(klog::level::INFO,
                      "      BAR0 unmapped; hardware state now only visible "
                      "through `lspci -f parse -s <BDF>`\n");
            return true;
        }

        case lifecycle_op_t::shutdown: {
            if (before == NVMe::CTRL_SHUTDOWN) {
                out.print(klog::level::INFO,
                          "      -> already SHUTDOWN (idempotent, noop)\n");
                print_cc_csts(c, out);
                return true;
            }
            if (before != NVMe::CTRL_READY && before != NVMe::CTRL_UNINIT) {
                out.print(klog::level::ERROR,
                          "      -> refused: transient/busy state %s\n",
                          state_name(before));
                return false;
            }
            KURD_t k = c->shutdown(0);
            const NVMe::ctrl_state_t after = c->get_state();
            if (error_kurd(k)) {
                report_kurd("shutdown", idx, k, out);
                if (k.reason == DEVICES_locs::NVMe_events::shutdown_results::fail_reasons::fs_mounted) {
                    out.print(klog::level::ERROR,
                              "      -> refused: FS still mounted (pin=%u); "
                              "umount it first, nothing was torn down\n",
                              (unsigned)c->get_fs_pin_count());
                } else {
                    out.print(klog::level::ERROR,
                              "      -> state=%s (shutdown completed with failure)\n",
                              state_name(after));
                }
                return false;
            }
            out.print(klog::level::INFO, "      -> %s -> %s (ok)\n",
                      state_name(before), state_name(after));
            out.print(klog::level::INFO,
                      "      host resources retained (ring/BAR/MSI-X); "
                      "kernel.elf will not revive this controller\n");
            print_cc_csts(c, out);
            return true;
        }
    }
    return false;
}

void nvme_lifecycle(lifecycle_op_t op, const line_t* line, exec_log_slice& out)
{
    uint32_t idxs[kMaxTargets];
    uint32_t count = 0;
    if (!collect_targets(line, op, idxs, &count, out))
        return;

    // 子命令级确认：顶层 `nvme` 仍是 SAFE（list/regs 只读），只有真正会
    // 破坏设备可用性的 offline/shutdown 才问一次。
    if (op != lifecycle_op_t::online) {
        const char* what = (op == lifecycle_op_t::offline) ? "nvme offline"
                                                           : "nvme shutdown";
        if (!kshell_v2::confirm_subcommand(what))
            return;
    }

    uint32_t ok = 0, failed = 0;
    for (uint32_t i = 0; i < count; ++i) {
        // 计数口径：KURD 成功且终态到达才算 ok（幂等 NOOP 也算）。
        if (do_lifecycle_one(op, idxs[i], out)) ++ok; else ++failed;
    }

    if (failed == 0) {
        out.print(klog::level::INFO,
                  "[nvme] %s: %u/%u controller(s) ok\n",
                  lifecycle_op_name(op), (unsigned)ok, (unsigned)count);
    } else {
        out.print(klog::level::WARNING,
                  "[nvme] %s: %u ok, %u failed (of %u)\n",
                  lifecycle_op_name(op), (unsigned)ok, (unsigned)failed,
                  (unsigned)count);
    }
}

// ── pin / unpin（诊断桩，非生产接口）────────────────────────────
// FS 层（rfs_trimmed）落地前，用它验证「有挂载 → 拒绝 offline/shutdown」
// 这条防呆链路。pin 会**真的**占住计数：此后 offline/shutdown 被拒绝，
// 直到 unpin。它与未来的挂载者共用同一本账（fs_pin_count），不是影子计数。
void nvme_pin(const line_t* line, bool want_pin, exec_log_slice& out)
{
    const char* verb = want_pin ? "pin" : "unpin";
    uint64_t v = 0;
    if (line->token_count < 3 || !token_to_uint64(line->tokens[2], &v) ||
        v >= NVMe_Controller::controllers_count) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: nvme %s <idx>  (idx < %u)\n",
                  verb, (unsigned)NVMe_Controller::controllers_count);
        return;
    }
    NVMe_Controller* c = NVMe_Controller::node_array[v].controller;
    if (c == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] nvme %s: idx %u detached\n",
                  verb, (unsigned)v);
        return;
    }
    if (want_pin) {
        const NVMe::ctrl_state_t st = c->get_state();
        if (!c->try_pin_fs()) {
            out.print(klog::level::ERROR,
                      "[ERROR] nvme pin %u refused: state=%s (need READY)\n",
                      (unsigned)v, state_name(st));
            return;
        }
    } else {
        c->unpin_fs();   // 下溢由 unpin_fs 自己报错留痕，不改账
    }
    out.print(klog::level::INFO, "[nvme] %s nvme%u: pins=%u\n",
              verb, (unsigned)v, (unsigned)c->get_fs_pin_count());
}

}  // namespace

KURD_t cmd_nvme(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: nvme <list|regs [idx] [raw <off_dword> <count>]"
                  "|online|offline|shutdown|pin|unpin <...>>\n");
        return KURD_t{};
    }

    if (tok_is(line->tokens[1], "list")) {
        nvme_list(out);
        return KURD_t{};
    }

    if (tok_is(line->tokens[1], "regs")) {
        uint32_t idx = 0;
        size_t   next = 2;
        if (line->token_count >= 3 && !tok_is(line->tokens[2], "raw")) {
            uint64_t v = 0;
            if (!token_to_uint64(line->tokens[2], &v) || v > 0xFFFF) {
                out.print(klog::level::ERROR, "[ERROR] nvme regs: bad controller index\n");
                return KURD_t{};
            }
            idx = (uint32_t)v;
            next = 3;
        }

        if (line->token_count > next && tok_is(line->tokens[next], "raw")) {
            if (line->token_count < next + 3) {
                out.print(klog::level::ERROR,
                          "[ERROR] Usage: nvme regs <idx> raw <off_dword> <count>\n");
                return KURD_t{};
            }
            uint64_t off = 0, cnt = 0;
            if (!token_to_uint64(line->tokens[next + 1], &off) ||
                !token_to_uint64(line->tokens[next + 2], &cnt)) {
                out.print(klog::level::ERROR, "[ERROR] nvme regs raw: bad number\n");
                return KURD_t{};
            }
            nvme_regs_raw(idx, (uint32_t)off, (uint32_t)cnt, out);
        } else {
            nvme_regs(idx, out);
        }
        return KURD_t{};
    }

    // ── pin / unpin（诊断桩：模拟 FS 挂载钉住，验证 offline/shutdown 防呆）──
    if (tok_is(line->tokens[1], "pin") || tok_is(line->tokens[1], "unpin")) {
        nvme_pin(line, tok_is(line->tokens[1], "pin"), out);
        return KURD_t{};
    }

    // ── 生命周期（online / offline / shutdown）──
    lifecycle_op_t op;
    bool is_lifecycle = true;
    if (tok_is(line->tokens[1], "online"))        op = lifecycle_op_t::online;
    else if (tok_is(line->tokens[1], "offline"))  op = lifecycle_op_t::offline;
    else if (tok_is(line->tokens[1], "shutdown")) op = lifecycle_op_t::shutdown;
    else is_lifecycle = false;

    if (is_lifecycle) {
        if (line->token_count < 3) {
            out.print(klog::level::ERROR,
                      "[ERROR] Usage: nvme %s <all|idx|[seg:]bus:dev.func>\n",
                      lifecycle_op_name(op));
            return KURD_t{};
        }
        nvme_lifecycle(op, line, out);
        return KURD_t{};
    }

    out.print(klog::level::ERROR, "[ERROR] nvme: unknown subcommand\n");
    return KURD_t{};
}

const kshell_v2_cmd_t g_nvme_v2_command_table[] = {
    {"nvme", "NVMe controller diagnostics <list|regs|online|offline|shutdown|pin|unpin>",
        cmd_nvme, command_risk_level_t::SAFE, false},
};

void register_nvme_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_nvme_v2_command_table,
        sizeof(g_nvme_v2_command_table) / sizeof(g_nvme_v2_command_table[0]));
}
