/**
 * e1000e_kshell_diag.cpp — 只读诊断命令：status / jobs / regs / phy / phyrd
 * / phywr
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 这一组刻意放在一起：它们共享同一条纪律 —— **ICR 是读清且必须单消费者**，
 * `msi_active()` 或作业 pending 时绝不能在 kshell 里顺手读一下，否则会把
 * TXDW 原因偷走，等待者永远等不到唤醒。拆散到各文件迟早有人忘掉。
 *
 * `phy` / `phyrd` / `phywr` 在作业 pending 时一律 BUSY（会并行写硬件）；
 * 只读诊断走 `status` / `regs`。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"  // STATUS / FWSM / RCTL 位
#include "log/printk.h"
#include "memory/kpoolmemmgr.h"                  // placement new（do_phy 构造设备对象）

namespace e1000e_shell {

namespace {

namespace regs  = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;

// IEEE 802.3 clause 22 位（Linux e1000e phy.h：BMCR_PDOWN / BMSR_LSTATUS）。
// 只用于 `e1000e phy` 的行内解码；寄存器访问在 device_v1_*.cpp。
constexpr uint16_t kBmcrPdown   = 0x0800;
constexpr uint16_t kBmsrLstatus = 0x0004;

/// R0.5：`e1000e nvm <word> [count]` 单次最多导出的 NVM 字数。
/// 128 字 = 256 B，够覆盖扩展配置区（本机 22 项）与 MAC/校验和区，再大就分次读
/// —— 缓冲在 kshell 线程栈上，不给它机会堆出大对象。
constexpr uint32_t kMaxNvmDumpWords = 128;

/// EMI 间接访问的两个寄存器（Linux `I82579_EMI_ADDR` / `I82579_EMI_DATA`）。
constexpr uint32_t kEmiAddrReg = 0x10;
constexpr uint32_t kEmiDataReg = 0x11;


/// 状态快照。`job_pending` = 有作业在跑时**不读 ICR**（读清是单消费者语义，
/// 会偷走 ISR 的 TXDW 原因，让等待者永远等不到唤醒）。
void print_status(exec_log_slice& out, e1000e_device_v1_t& d, bool job_pending)
{
    const auto& s = d.stats();
    out.print(klog::level::INFO,
              "[e1000e] phase=%s dev=%04x:%04x mac=%u bdf=%04x:%02x:%02x.%x\n",
              phase_name(d.phase()),
              (unsigned)d.vendor_id(), (unsigned)d.device_id(),
              (unsigned)d.mac_type(),
              (unsigned)g_bdf.seg, (unsigned)g_bdf.bus,
              (unsigned)g_bdf.dev, (unsigned)g_bdf.func);
    // H1：PHY / 链路只观测（不是 online 的成败条件）。speed=0 打印 unknown，
    // 不拿编码 0 冒充 10M。
    if (d.link_speed() == 0) {
        out.print(klog::level::INFO,
                  "[e1000e] link: state=%s speed=unknown fd=%u phy_id=0x%08x\n",
                  link_name(d.link_state()), d.link_full_duplex() ? 1u : 0u,
                  (unsigned)d.phy_id());
    } else {
        out.print(klog::level::INFO,
                  "[e1000e] link: state=%s speed=%u fd=%u phy_id=0x%08x\n",
                  link_name(d.link_state()), (unsigned)d.link_speed(),
                  d.link_full_duplex() ? 1u : 0u, (unsigned)d.phy_id());
    }
    out.print(klog::level::INFO,
              "[e1000e] tx free_slots=%u batches=%lu/%lu frames=%lu/%lu "
              "doorbells=%lu reclaimed=%lu\n",
              (unsigned)d.tx_free_slots(),
              (unsigned long)s.batches_submitted,
              (unsigned long)s.batches_completed,
              (unsigned long)s.frames_submitted,
              (unsigned long)s.frames_completed,
              (unsigned long)s.doorbells,
              (unsigned long)s.reclaimed_slots);
    out.print(klog::level::INFO,
              "[e1000e] reject: not_ready=%lu no_room=%lu bad_len=%lu bad_arg=%lu "
              "bad_status=%lu stuck=%lu last_handle=0x%lx\n",
              (unsigned long)s.rejected_not_ready,
              (unsigned long)s.rejected_no_room,
              (unsigned long)s.rejected_bad_len,
              (unsigned long)s.rejected_bad_arg,
              (unsigned long)s.bad_status_slots,
              (unsigned long)s.tx_stuck_polls,
              (unsigned long)s.last_completed_handle);
    {
        const auto& r = d.rx_stats();
        out.print(klog::level::INFO,
                  "[e1000e] rx: state=%s frames=%lu bytes=%lu arp=%lu ipv4=%lu "
                  "ipv6=%lu spdb=%lu other=%lu vlan=%lu bad=%lu runt=%lu "
                  "oversize=%lu unhandled=%lu/%lu/%lu/%lu/%lu sink=%lu woke=%lu\n",
                  d.rx_ready() ? "ready" : "off",
                  (unsigned long)r.frames, (unsigned long)r.bytes,
                  (unsigned long)r.cls_arp, (unsigned long)r.cls_ipv4,
                  (unsigned long)r.cls_ipv6, (unsigned long)r.cls_spdb,
                  (unsigned long)r.cls_other, (unsigned long)r.cls_vlan_seen,
                  (unsigned long)r.bad_frame, (unsigned long)r.runt,
                  (unsigned long)r.oversize,
                  (unsigned long)r.unhandled[0], (unsigned long)r.unhandled[1],
                  (unsigned long)r.unhandled[2], (unsigned long)r.unhandled[3],
                  (unsigned long)r.unhandled[4],
                  (unsigned long)r.sink_delivered, (unsigned long)r.sink_woke);
    }
    out.print(klog::level::INFO,
              "[e1000e] irq: msi=%u vec=%u cap=0x%02x ims_armed=0x%08x "
              "irqs=%lu entries=%lu spurious=%lu unhandled=%lu\n",
              d.msi_active() ? 1u : 0u, (unsigned)d.msi_vector(),
              (unsigned)d.msi_cap_offset(), (unsigned)d.msi_ims_armed(),
              (unsigned long)s.tx_irqs,
              (unsigned long)s.isr_entries,
              (unsigned long)s.isr_spurious,
              (unsigned long)s.isr_unhandled);
    out.print(klog::level::INFO,
              "[e1000e] wait: calls=%lu blocks=%lu wakeups=%lu races=%lu "
              "spurious=%lu aborted=%lu teardown_busy=%lu\n",
              (unsigned long)s.wait_calls,
              (unsigned long)s.wait_blocks,
              (unsigned long)s.wait_wakeups,
              (unsigned long)s.wait_races,
              (unsigned long)s.wait_spurious,
              (unsigned long)s.wait_aborted,
              (unsigned long)s.teardown_isr_busy);
    out.print(klog::level::INFO,
              "[e1000e] regs: TCTL=0x%08x TDLEN=0x%08x TDH=%u TDT=%u "
              "IMS=0x%08x icr_read=%s\n",
              (unsigned)d.read_reg(regs::TCTL),
              (unsigned)d.read_reg(regs::TDLEN(0)),
              (unsigned)d.read_reg(regs::TDH(0)),
              (unsigned)d.read_reg(regs::TDT(0)),
              (unsigned)d.read_reg(regs::IMS),
              d.msi_active() ? "suppressed(armed)"
                             : (job_pending ? "suppressed(job pending)" : "below"));
    // ICR 是**读清**且必须单消费者（§4.9.7）：ISR armed 时绝不能在 kshell 里
    // 顺手读一下，否则会把 TXDW 原因偷走，等待者永远等不到唤醒。
    // H1.5：作业 pending 时同理（作业体可能正要被这条原因唤醒）。
    if (!d.msi_active() && !job_pending) {
        out.print(klog::level::INFO,
                  "[e1000e] icr (disarmed, diagnostic read-clear): 0x%08x\n",
                  (unsigned)d.read_reg(regs::ICR));
    }
}

}  // namespace


/// 寄存器快照（`e1000e regs`）。`job_pending` 与 print_status 同义：不读 ICR。
void do_regs(exec_log_slice& out, const e1000e_device_v1_t& d, bool job_pending)
{
    out.print(klog::level::INFO,
              "[e1000e] CTRL=0x%08x STATUS=0x%08x CTRL_EXT=0x%08x\n",
              (unsigned)d.read_reg(regs::CTRL),
              (unsigned)d.read_reg(regs::STATUS),
              (unsigned)d.read_reg(regs::CTRL_EXT));
    out.print(klog::level::INFO,
              "[e1000e] TCTL=0x%08x TIPG=0x%08x TIDV=0x%08x TADV=0x%08x "
              "TXDCTL0=0x%08x\n",
              (unsigned)d.read_reg(regs::TCTL),
              (unsigned)d.read_reg(regs::TIPG),
              (unsigned)d.read_reg(regs::TIDV),
              (unsigned)d.read_reg(regs::TADV),
              (unsigned)d.read_reg(regs::TXDCTL(0)));
    out.print(klog::level::INFO,
              "[e1000e] TDBAL0=0x%08x TDBAH0=0x%08x TDLEN0=0x%08x TDH0=%u TDT0=%u\n",
              (unsigned)d.read_reg(regs::TDBAL(0)),
              (unsigned)d.read_reg(regs::TDBAH(0)),
              (unsigned)d.read_reg(regs::TDLEN(0)),
              (unsigned)d.read_reg(regs::TDH(0)),
              (unsigned)d.read_reg(regs::TDT(0)));
    out.print(klog::level::INFO,
              "[e1000e] RCTL=0x%08x RDBAL0=0x%08x RDLEN0=0x%08x "
              "IMS=0x%08x IAM=0x%08x ITR=0x%08x EITR0=0x%08x\n",
              (unsigned)d.read_reg(regs::RCTL),
              (unsigned)d.read_reg(regs::RDBAL(0)),
              (unsigned)d.read_reg(regs::RDLEN(0)),
              (unsigned)d.read_reg(regs::IMS),
              (unsigned)d.read_reg(regs::IAM),
              (unsigned)d.read_reg(regs::ITR),
              (unsigned)d.read_reg(e1000e_abi::regs::e82574::EITR(0)));

    // MSI 能力字段直读（配置空间只读；写路径在 isr_setup 里）。
    const uint8_t cap = d.msi_cap_offset();
    if (cap != 0) {
        const uint16_t ctrl = pcie_cfg::read16(g_bdf, (uint16_t)(cap + 2));
        const bool is64 = (ctrl & 0x0080u) != 0;
        out.print(klog::level::INFO,
                  "[e1000e] msi cap=0x%02x msix_cap_ctrl=0x%04x ctrl=0x%04x "
                  "addr=0x%08x:%08x data=0x%04x vector=%u\n",
                  (unsigned)cap, (unsigned)d.msix_ctrl_at_probe(),
                  (unsigned)ctrl,
                  (unsigned)pcie_cfg::read32(g_bdf, (uint16_t)(cap + 4)),
                  (unsigned)(is64 ? pcie_cfg::read32(g_bdf, (uint16_t)(cap + 8)) : 0u),
                  (unsigned)pcie_cfg::read16(g_bdf, (uint16_t)(cap + (is64 ? 12 : 8))),
                  (unsigned)d.msi_vector());
    }

    // ICR 读清且必须单消费者：armed 时不在诊断命令里读，避免偷走 TXDW。
    if (!d.msi_active() && !job_pending) {
        out.print(klog::level::INFO,
                  "[e1000e] ICR=0x%08x IMC_read=0x%08x (disarmed diagnostic)\n",
                  (unsigned)d.read_reg(regs::ICR),
                  (unsigned)d.read_reg(regs::IMC));
    }
}

/// H0 只读取证输出。格式是计划文档 §3 H0 的行序；CV_SMB_CTRL 因 HV 分页
/// 在 H2 才实现，这里降级为 n/a（不猜 addr/reg 编码）。
void print_phy_report(exec_log_slice& out, const e1000e_device_v1_t::phy_report_t& r)
{
    if (r.id_ok) {
        out.print(klog::level::INFO,
                  "[e1000e] phy id=0x%08x rev=0x%x (expect 0x%08x) "
                  "mdic ready=%u err=%u echo=%s\n",
                  (unsigned)r.phy_id, (unsigned)(r.phy_id & 0xFu),
                  (unsigned)r.expect_id,
                  r.mdic_ready ? 1u : 0u, r.mdic_error ? 1u : 0u,
                  r.mdic_echo_ok ? "ok" : "bad");
    } else {
        out.print(klog::level::ERROR,
                  "[e1000e] phy id=read-failed mdic ready=%u err=%u echo=%s\n",
                  r.mdic_ready ? 1u : 0u, r.mdic_error ? 1u : 0u,
                  r.mdic_echo_ok ? "ok" : "bad");
    }

    out.print(klog::level::INFO,
              "[e1000e] phy FWSM=0x%08x FW_VALID=%u RSPCIPHY=%u ULP_CFG_DONE=%u\n",
              (unsigned)r.fwsm,
              (unsigned)((r.fwsm & cbits::fwsm::FW_VALID) != 0),
              (unsigned)((r.fwsm & cbits::fwsm::RSPCIPHY) != 0),
              (unsigned)((r.fwsm & cbits::fwsm::ULP_CFG_DONE) != 0));

    out.print(klog::level::INFO,
              "[e1000e] phy EXTCNF_CTRL=0x%08x SWFLAG=%u GATE_PHY_CFG=%u\n",
              (unsigned)r.extcnf_ctrl,
              (unsigned)((r.extcnf_ctrl & cbits::extcnf_ctrl::SWFLAG) != 0),
              (unsigned)((r.extcnf_ctrl & cbits::extcnf_ctrl::GATE_PHY_CFG) != 0));

    // H2e：link 速率的 MAC 侧判据。三条一起看：
    //   · FEXTNVM.SW_CONFIG_ICH8M=1 → LCD/OEM 必须由软件补（sw_lcd/oem_bits 非空操作）；
    //   · EXTCNF_SIZE 的 ext-length=0 → NVM 里没有扩展配置区，sw_lcd 即使跑也无内容；
    //   · PHY_CTRL 的 GBE_DISABLE/LPLU 决定 oem_bits_config 写进 PHY 的两位。
    const uint32_t ext_len =
        (r.extcnf_size & cbits::extcnf_size::EXT_PCIE_LENGTH_MASK) >>
        cbits::extcnf_size::EXT_PCIE_LENGTH_SHIFT;
    out.print(klog::level::INFO,
              "[e1000e] phy FEXTNVM=0x%08x SW_CONFIG=0x%08x EXTCNF_SIZE=0x%08x "
              "ext_len=%u PHY_CTRL=0x%08x GBE_DIS=%u LPLU(D0a)=%u\n",
              (unsigned)r.fextnvm,
              (unsigned)(r.fextnvm & cbits::fextnvm::SW_CONFIG_ICH8M),
              (unsigned)r.extcnf_size, (unsigned)ext_len,
              (unsigned)r.phy_ctrl,
              (unsigned)((r.phy_ctrl & cbits::phy_ctrl::GBE_DISABLE) != 0),
              (unsigned)((r.phy_ctrl & cbits::phy_ctrl::D0A_LPLU) != 0));

    out.print(klog::level::INFO,
              "[e1000e] phy CV_SMB_CTRL(769.23)=n/a FORCE_SMBUS(phy)=n/a "
              "CTRL_EXT=0x%08x FORCE_SMBUS(mac)=%u\n",
              (unsigned)r.ctrl_ext,
              (unsigned)((r.ctrl_ext & cbits::ctrl_ext::FORCE_SMBUS) != 0));

    // STATUS.SPEED 只在 LU=1 时有意义；LU=0 时按计划示例打 `--`，
    // 不要用编码 0（=10M）冒充一个假速率。
    const bool lu = (r.status & cbits::status::LU) != 0;
    const uint32_t speed_code = r.status & cbits::status::SPEED_MASK;
    const char* speed = "--";
    if (lu) {
        switch (speed_code) {
        case cbits::status::SPEED_1000: speed = "1000"; break;
        case cbits::status::SPEED_100:  speed = "100";  break;
        case cbits::status::SPEED_10:   speed = "10";   break;
        default:                        speed = "?";    break;  // 保留编码
        }
    }
    const char* fd = lu ? (((r.status & cbits::status::FD) != 0) ? "1" : "0") : "--";

    out.print(klog::level::INFO,
              "[e1000e] phy BMCR=0x%04x PDOWN=%u BMSR=0x%04x LSTATUS=%u "
              "STATUS=0x%08x LU=%u speed=%s fd=%s\n",
              (unsigned)r.bmcr,
              (unsigned)((r.bmcr & kBmcrPdown) != 0),
              (unsigned)r.bmsr,
              (unsigned)((r.bmsr & kBmsrLstatus) != 0),
              (unsigned)r.status,
              (unsigned)(lu ? 1u : 0u),
              speed,
              fd);

    out.print(klog::level::INFO,
              "[e1000e] phy KMRNCTRLSTA=0x%08x RAR0=%02x:%02x:%02x:%02x:%02x:%02x "
              "PBA=0x%08x\n",
              (unsigned)r.kmrnctrlsta,
              (unsigned)r.rar[0], (unsigned)r.rar[1], (unsigned)r.rar[2],
              (unsigned)r.rar[3], (unsigned)r.rar[4], (unsigned)r.rar[5],
              (unsigned)r.pba);
}

KURD_t do_phy(const line_t* line, exec_log_slice& out)
{
    // 作业 pending 时 phy 会与作业并行写硬件 → BUSY（只读诊断走 `status`）。
    if (refuse_if_job_busy(out, "phy"))
        return fail();

    pcie_cfg::bdf_t bdf{};
    if (line->token_count < 3) {
        if (!auto_locate_one(out, &bdf))
            return fail();
    } else if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR, "[e1000e] bad BDF (expect bb:dd.f)\n");
        return fail();
    }

    // 与 online 相同的对象复用规则：换 BDF 才重建，同 BDF 保留既有映射
    // （有映射时 read_phy_report 直接读，不再改 Command）。
    if (g_dev != nullptr && !same_bdf(g_bdf, bdf)) {
        (void)g_dev->offline();
        g_dev->~e1000e_device_v1_t();
        g_dev = nullptr;
    }
    if (g_dev == nullptr) {
        g_dev = ::new (static_cast<void*>(g_dev_storage)) e1000e_device_v1_t(bdf);
        g_bdf = bdf;
    }

    e1000e_device_v1_t::phy_report_t report{};
    const loc_code_t rc = g_dev->read_phy_report(&report);
    print_phy_report(out, report);
    return rc == 0 ? KURD_t{} : fail();
}

/// H1：单条 PHY 分页读。对象没有已映射窗口时，`phy_read` 内部走与
/// `read_phy_report` 相同的临时只读挂载（只碰 Command.MEM 并还原）。
KURD_t do_phyrd(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "phyrd"))
        return fail();

    uint32_t page = 0;
    uint32_t reg = 0;
    if (line->token_count < 4 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: usage: e1000e phyrd <page 0..0xffff> <reg 0..31>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: no family profile (PCH lands in H2)\n");
        return fail();
    }

    uint16_t value = 0;
    const loc_code_t rc = g_dev->phy_read(page, reg, &value);
    if (rc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: page=%u reg=%u read failed phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(klog::level::INFO, "[e1000e] phyrd: page=%u reg=%u => 0x%04x\n",
              (unsigned)page, (unsigned)reg, (unsigned)value);
    return KURD_t{};
}

/// H1：单条 PHY 分页写（DANGEROUS，仅排障）。写完回读校验。
KURD_t do_phywr(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "phywr"))
        return fail();

    uint32_t page = 0;
    uint32_t reg = 0;
    uint32_t value = 0;
    if (line->token_count < 5 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg) ||
        !token_u32(line->tokens[4], 0xFFFFu, &value)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: usage: e1000e phywr <page> <reg 0..31> <value 0..0xffff>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: no family profile (PCH lands in H2)\n");
        return fail();
    }

    const loc_code_t wrc = g_dev->phy_write(page, reg, (uint16_t)value);
    uint16_t back = 0;
    const loc_code_t rrc = (wrc == 0) ? g_dev->phy_read(page, reg, &back) : SRC_LOC();
    if (wrc != 0 || rrc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: page=%u reg=%u write/readback failed phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(back == (uint16_t)value ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] phywr: page=%u reg=%u write=0x%04x readback=0x%04x %s\n",
              (unsigned)page, (unsigned)reg, (unsigned)value, (unsigned)back,
              back == (uint16_t)value ? "ok" : "MISMATCH");
    return back == (uint16_t)value ? KURD_t{} : fail();
}

/**
 * `e1000e phymod <page> <reg> <or_mask> <and_mask>` —— 对 PHY 寄存器做一次
 * **读-改-写**，并打印 before / after。
 *
 * 为什么需要它：`phywr` 只能写整值，而 PHY 的大多数寄存器（尤其
 * `772.25` = LANWAKE# Control，里面藏着 "jumbo fix" 三位）**只对 power-good
 * 复位**，其余位必须原样保留。用 `phywr` 得先 `phyrd` 一次再人工拼值，
 * 脚本化会变成「读一次、写一次」两次命令，中间还可能被 `online` 打断。
 *
 * 语义：**new = (old | or_mask) & and_mask**（先 or 再 and）。
 *
 * ⚠ 这个次序意味着「把某字段强制设成 X」做不到：`and_mask` 会在 or 之后
 * 把那些位再清掉。2026-11-29 的实测就栽在这里 —— `phymod 770 21 0x0a00
 * 0xf03f` 本意是把 K1 exit timeout 设回 0x28，实际写成了 0（bits 11:6 全清），
 * 结果 RX 直接全死（frames=0、gprc=0）。要强制字段值请分两步，或改成
 * `(old & and_mask) | (or_mask & ~and_mask)` 语义的新命令。
 *
 * 顺带记下那次实测的结论：`770.21` bits11:6（K1 exit timeout）= 0 会让
 * I219 的 in-band 通路完全不工作 —— 该字段是 RX 存活的硬依赖，
 * 不是「越小越快」。
 * 用途仅限取证/实验（与 `phywr` 同级风险，命令表标 DANGEROUS）。
 */
KURD_t do_phymod(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "phymod"))
        return fail();

    uint32_t page = 0;
    uint32_t reg = 0;
    uint32_t or_mask = 0;
    uint32_t and_mask = 0;
    if (line->token_count < 6 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg) ||
        !token_u32(line->tokens[4], 0xFFFFu, &or_mask) ||
        !token_u32(line->tokens[5], 0xFFFFu, &and_mask)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phymod: usage: e1000e phymod <page> <reg 0..31> "
                  "<or_mask> <and_mask>\n");
        return fail();
    }
    if (g_dev == nullptr || !g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phymod: need `e1000e phy` (family profile) first\n");
        return fail();
    }

    uint16_t old_v = 0;
    if (g_dev->phy_read(page, reg, &old_v) != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phymod: page=%u reg=%u read failed\n",
                  (unsigned)page, (unsigned)reg);
        return fail();
    }
    const uint16_t new_v = static_cast<uint16_t>(
        (static_cast<uint32_t>(old_v) | or_mask) & and_mask);

    const loc_code_t wrc = g_dev->phy_write(page, reg, new_v);
    uint16_t back = 0;
    const loc_code_t rrc = (wrc == 0) ? g_dev->phy_read(page, reg, &back)
                                      : SRC_LOC();
    if (wrc != 0 || rrc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phymod: page=%u reg=%u write/readback failed "
                  "phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(back == new_v ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] phymod: page=%u reg=%u 0x%04x -> 0x%04x "
              "(or=0x%04x and=0x%04x) readback=0x%04x %s\n",
              (unsigned)page, (unsigned)reg, (unsigned)old_v, (unsigned)new_v,
              (unsigned)or_mask, (unsigned)and_mask, (unsigned)back,
              back == new_v ? "ok" : "MISMATCH");
    return back == new_v ? KURD_t{} : fail();
}

/// 收割作业日志：库存在静态环里的「未读」行，逐行倒进本命令切片。
/// 每行先拷到 ≤160 B 栈缓冲，**锁外**打印（环锁只在 pop 期间持有）。
void drain_job_log(exec_log_slice& out)
{
    char line[160];
    while (job_log_pop_line(line, (uint32_t)sizeof(line)) > 0)
        out.print(klog::level::INFO, "%s", line);
}

/// `e1000e status` —— 只读、绝不 join。
/// 返回值语义：pending 或最近一次作业 failed → 本条命令失败，
/// 于是脚本的 `status` 行把作业失败传播成 `##SCRIPT_DONE## status=FAIL`。
KURD_t do_status(exec_log_slice& out)
{
    const job_snapshot_t job = job_snapshot();

    // ① 作业日志（作业体不持有命令切片，日志只能落在这里）
    drain_job_log(out);

    // ② 设备状态（pending 时不读 ICR：读清是单消费者，会偷走 TXDW）
    if (g_dev == nullptr) {
        out.print(klog::level::INFO, "[e1000e] status: no device object\n");
    } else {
        print_status(out, *g_dev, job.state == job_state_t::pending);
        // D2 单消费者槽环的实时快照：作业 pending 时也读，
        // 用来判断「卡在 block 还是卡在 ISR」。D1 下 waits/wakes 恒 0。
        const e1000e_device_v1_t::rx_slot_ring_t& rr = g_dev->rx_slots();
        out.print(klog::level::INFO,
                  "[e1000e] rx_slot: irqs=%lu head=%llu tail=%llu enq=%llu cons=%llu "
                  "drop=%llu waits=%llu wakes=%llu wake_calls=%llu safety=%llu "
                  "consumer=%u armed=%u\n",
                  (unsigned long)g_dev->stats().rx_irqs,
                  (unsigned long long)rr.head, (unsigned long long)rr.tail,
                  (unsigned long long)rr.enqueued, (unsigned long long)rr.consumed,
                  (unsigned long long)rr.dropped, (unsigned long long)rr.wait_calls,
                  (unsigned long long)rr.wait_wakes, (unsigned long long)rr.wake_calls,
                  (unsigned long long)rr.wake_safety,
                  rr.consumer == nullptr ? 0u : 1u,
                  rr.buf == nullptr ? 0u : 1u);
    }

    // ③ 作业状态行（脚本判据）
    out.print(klog::level::INFO,
              "[e1000e] job: state=%s id=%u kind=%s rc=%lu\n",
              job_state_name(job.state), (unsigned)job.id,
              job_kind_name(job.kind), (unsigned long)job.rc);

    if (job.state == job_state_t::pending) {
        out.print(klog::level::WARNING,
                  "[e1000e] status: job still pending (not joined) -> FAIL\n");
        return fail();
    }
    if (job.state == job_state_t::failed)
        return fail();
    return KURD_t{};
}

/// `e1000e jobs` —— 只读快照（排障用；判据仍在 `status` 上）。
KURD_t do_jobs(exec_log_slice& out)
{
    const job_snapshot_t job = job_snapshot();
    out.print(klog::level::INFO,
              "[e1000e] job: state=%s id=%u kind=%s rc=%lu len=%u n=%u\n",
              job_state_name(job.state), (unsigned)job.id,
              job_kind_name(job.kind), (unsigned long)job.rc,
              (unsigned)job.len, (unsigned)job.n);
    return KURD_t{};
}

/// D0b1：读一个 EMI 寄存器（`0x10` = 地址锁存、`0x11` = 数据，都在 page 0）。
///
/// 用途只有一个：**验证 `sw_lcd` 写进去的 AFE 调校是否真的站住**。
/// 扩展配置区里有 8 条是「先把 16 位地址写 0x10、再把值写 0x11」的 EMI 写，
/// 它们不能像普通 PHY 寄存器那样回读；要读回来就必须重放一次地址锁存。
/// 只写地址锁存，不写任何配置值 → 与 `phyrd` 同级，SAFE。
KURD_t do_emird(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "emird"))
        return fail();

    uint32_t addr = 0;
    if (line->token_count < 3 || !token_u32(line->tokens[2], 0xFFFFu, &addr)) {
        out.print(klog::level::ERROR,
                  "[e1000e] emird: usage: e1000e emird <emi_addr 0..0xffff>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] emird: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] emird: no family profile\n");
        return fail();
    }

    // 锁存地址（Linux `e1000_write_emi_reg_locked` 的第一步就是这一句）
    if (g_dev->phy_write(0, kEmiAddrReg, static_cast<uint16_t>(addr)) != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] emird: latch failed addr=0x%04x\n", (unsigned)addr);
        return fail();
    }
    uint16_t value = 0;
    if (g_dev->phy_read(0, kEmiDataReg, &value) != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] emird: read failed addr=0x%04x\n", (unsigned)addr);
        return fail();
    }
    out.print(klog::level::INFO, "[e1000e] emird: 0x%04x => 0x%04x\n",
              (unsigned)addr, (unsigned)value);
    return KURD_t{};
}

/// R0.5：NVM 字读（只读诊断，与 `phyrd` 同级）。
///
/// 用法：`e1000e nvm <word> [count]`；`word` / `count` 都是 NVM **字**，
/// count 默认 16、上限 128。输出按 NVM 字地址对齐、每行 8 字，可以直接和
/// Linux `ethtool -e <dev> offset <word*2> length <count*2>` 的 dump 对账。
///
/// 为什么先给命令而不直接接回灌：flash 协议抄错时最容易「读到看似合理的
/// 垃圾」，所以第一步必须能在实机上逐字节对账（D0b1 判据 1）；对上了再谈写 PHY。
KURD_t do_nvm(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "nvm"))
        return fail();

    uint32_t word = 0;
    uint32_t count = 16;
    if (line->token_count < 3 || !token_u32(line->tokens[2], 0xFFFFu, &word) ||
        (line->token_count >= 4 &&
         (!token_u32(line->tokens[3], kMaxNvmDumpWords, &count) || count == 0))) {
        out.print(klog::level::ERROR,
                  "[e1000e] nvm: usage: e1000e nvm <word 0..0xffff> "
                  "[count 1..%u]  (NVM 字，不是字节)\n",
                  (unsigned)kMaxNvmDumpWords);
        return fail();
    }
    if (word + count > 0xFFFFu) {
        out.print(klog::level::ERROR,
                  "[e1000e] nvm: range overflow word=0x%04x count=%u\n",
                  (unsigned)word, (unsigned)count);
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] nvm: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_nvm_reader()) {
        out.print(klog::level::ERROR,
                  "[e1000e] nvm: no NVM reader for this family "
                  "(82574 家族的 NVM 走 EERD，本轮只实现 PCH flash)\n");
        return fail();
    }

    uint16_t words[kMaxNvmDumpWords];
    const loc_code_t rc =
        g_dev->nvm_read((uint16_t)word, (uint16_t)count, words);
    if (rc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] nvm: read failed word=0x%04x count=%u phase=%s "
                  "(flash cycle 未完成或 NVM bank 无效)\n",
                  (unsigned)word, (unsigned)count, phase_name(g_dev->phase()));
        return fail();
    }

    out.print(klog::level::INFO,
              "[e1000e] nvm: word=0x%04x count=%u (每行 8 字)\n",
              (unsigned)word, (unsigned)count);
    for (uint32_t i = 0; i < count; i += 8) {
        const uint16_t* w = &words[i];
        const uint32_t left = count - i;
        const uint32_t at = word + i;
        if (left >= 8) {
            out.print(klog::level::INFO,
                      "[e1000e] nvm: %04x: %04x %04x %04x %04x %04x %04x %04x %04x\n",
                      (unsigned)at, (unsigned)w[0], (unsigned)w[1],
                      (unsigned)w[2], (unsigned)w[3], (unsigned)w[4],
                      (unsigned)w[5], (unsigned)w[6], (unsigned)w[7]);
            continue;
        }
        // 尾行：按剩余个数逐档收窄，避免打印未初始化项。
        switch (left) {
        case 1:
            out.print(klog::level::INFO, "[e1000e] nvm: %04x: %04x\n",
                      (unsigned)at, (unsigned)w[0]);
            break;
        case 2:
            out.print(klog::level::INFO, "[e1000e] nvm: %04x: %04x %04x\n",
                      (unsigned)at, (unsigned)w[0], (unsigned)w[1]);
            break;
        case 3:
            out.print(klog::level::INFO, "[e1000e] nvm: %04x: %04x %04x %04x\n",
                      (unsigned)at, (unsigned)w[0], (unsigned)w[1],
                      (unsigned)w[2]);
            break;
        default:
            out.print(klog::level::INFO,
                      "[e1000e] nvm: %04x: %04x %04x %04x %04x\n",
                      (unsigned)at, (unsigned)w[0], (unsigned)w[1],
                      (unsigned)w[2], (unsigned)w[3]);
            break;
        }
    }
    return KURD_t{};
}


}  // namespace e1000e_shell
