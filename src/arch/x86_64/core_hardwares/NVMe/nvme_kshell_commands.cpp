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
              "idx  BDF               state         sq/cq  ns  bar0(pa)           bar0(va)\n");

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
                  "%u    %04x:%02x:%02x.%x  %-13s %u/%-3u %u   0x%llx         0x%llx\n",
                  (unsigned)i, (unsigned)node.pcie_seg, (unsigned)node.pcie_bus,
                  (unsigned)node.pcie_dev, (unsigned)node.pcie_func,
                  state_name(c->get_state()),
                  (unsigned)c->get_sq_count(), (unsigned)c->get_cq_count(),
                  (unsigned)c->get_ns_count(),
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

}  // namespace

KURD_t cmd_nvme(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[ERROR] Usage: nvme <list|regs [idx] [raw <off_dword> <count>]>\n");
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

    out.print(klog::level::ERROR, "[ERROR] nvme: unknown subcommand\n");
    return KURD_t{};
}

const kshell_v2_cmd_t g_nvme_v2_command_table[] = {
    {"nvme", "NVMe controller diagnostics <list|regs [idx] [raw <off> <count>]>",
        cmd_nvme, command_risk_level_t::SAFE, false},
};

void register_nvme_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_nvme_v2_command_table,
        sizeof(g_nvme_v2_command_table) / sizeof(g_nvme_v2_command_table[0]));
}
