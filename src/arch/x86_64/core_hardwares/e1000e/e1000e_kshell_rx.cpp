/**
 * e1000e_kshell_rx.cpp — `e1000e rx [ms]`（R0 / D0 裸轮询验证）
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 只回答一个问题：**`BSEX=1 + SZ_16384` 在这块硬件上能不能把整帧收进单个
 * 描述符**。所以不建槽环、不解析 EtherType、不开中断：`rx_setup` → 窗口内
 * 紧轮询 `rx_service()` → 打印计数与前 8 条取样 → `rx_teardown`。
 *
 * `buf` 参数（1024 / 2048 / 4096 / 8192 / 16384）是 D0 的**自变量**：
 * 「9 K 帧没收到」既可能是尺寸编码没生效，也可能是 PCH 巨帧 workaround
 * 没做；只有同一条流上对比两档缓冲（16384 vs 4096）才能把两者分开。
 *
 * 判据（作业成败）：setup/teardown 失败 → failed；窗口内 `frames == 0` →
 * failed；`non_eop / bad_frame / len_saturated` 只告警，要与对端 pcap 一起判读。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"  // RCTL / RFCTL 位
#include "Scheduler/kthread_abi.h"               // kthread_yield
#include "ktime.h"                               // get_microsecond_stamp
#include "log/printk.h"

namespace e1000e_shell {

namespace {

namespace regs  = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;


/// `RCTL` 尺寸编码的人读形式（只用于 R0 的 D0 判读行，不参与任何判定逻辑）。
///
/// `SZ_1024` 与 `SZ_16384` 共用 bits 16..17，唯一区别是 `BSEX`，所以解码
/// 必须先看 `BSEX` —— 这正是 D0 要盯的坑（回读「看到 0x10000」不等于 16 K）。
const char* rctl_bsize_name(uint32_t rctl)
{
    const uint32_t size = rctl & 0x00030000u;
    if ((rctl & cbits::rctl::BSEX) == 0) {
        switch (size) {
        case cbits::rctl::SZ_2048: return "2048";
        case cbits::rctl::SZ_1024: return "1024";
        case cbits::rctl::SZ_512:  return "512";
        case cbits::rctl::SZ_256:  return "256";
        default:                   return "reserved";
        }
    }
    switch (size) {
    case cbits::rctl::SZ_16384: return "16384";
    case cbits::rctl::SZ_8192:  return "8192";
    case cbits::rctl::SZ_4096:  return "4096";
    default:                    return "reserved";
    }
}

/// R0 观测窗口的默认/上限（毫秒）。上限只防误输入，不是硬件约束。
constexpr uint32_t kRxDefaultMs = 3000;
constexpr uint32_t kRxMaxMs     = 60000;

/// D0b1 取证：`e1000e rxbad` 把一个窗口的 RCTL 放宽（清 SECRC、置 SBP），
/// 让坏 FCS / 长度坏的帧照样进描述符环，从而能看到**帧本身**（长度 + 前
/// 16 B）。单实例、单作业，静态位足够；`e1000e rx` 会把它复位成 false。
bool g_rx_capture_bad = false;

}  // namespace


/**
 * R0 / D0：裸 RX 验证作业体（草案 §9.1）。
 *
 * 只回答一个问题：**`BSEX=1 + SZ_16384` 在这块硬件上能不能把整帧收进
 * 单个描述符**。所以这里不建槽环、不解析 EtherType、不开中断：
 *
 *   建环（`rx_setup`，含 RCTL/RDLEN 回读自证）
 *   → 打印 D0 判读行（rctl / rdlen / rdh / rdt / pba）
 *   → 窗口内紧轮询 `rx_service()`（`ms` 由命令参数给；空转用 `pause`，
 *     每 4096 次空轮让一次 CPU —— R0 是取证，不是线速压测）
 *   → 打印计数 + 前 8 条取样（length/status/前 16 B）
 *   → 拆环（`rx_teardown`，停 EN → 10 ms → 零环回读 → 释放）
 *
 * 判据（作业成败）：
 *   · setup / teardown 失败 → failed（带 phase 与回读值）；
 *   · `frames == 0` → failed：窗口内一帧没收到，说明对端没发或 RX 不通，
 *     两种情况都必须先解决才能谈 D0 通过；
 *   · `non_eop / bad_frame / len_saturated` 非 0 → 只在日志里告警，**不**
 *     自动判失败：它们是「16 K 编码没生效」或「线上坏帧」的证据，
 *     要与对端 pcap 一起判读（草案 §9.1 的三项关键判读）。
 */
KURD_t rx_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const uint32_t ms  = snap.n;
    const uint32_t buf = snap.len ? snap.len
                                  : e1000e_device_v1_t::rx_default_buffer_bytes;

    job_note(klog::level::INFO,
             "[e1000e] rx_body: enter ms=%u buf=%u capture_bad=%u\n",
             (unsigned)ms, (unsigned)buf, g_rx_capture_bad ? 1u : 0u);

    if (g_dev->phase() != e1000e_device_v1_t::phase_t::tx_ready) {
        job_note(klog::level::ERROR,
                 "[e1000e] rx: not ready phase=%s dev=%04x:%04x "
                 "(run `e1000e online` first)\n",
                 phase_name(g_dev->phase()),
                 (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id());
        job_finish(job_kind_t::rx, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }

    const loc_code_t src = g_dev->rx_setup(buf, g_rx_capture_bad);
    if (src != 0) {
        const e1000e_device_v1_t::rx_report_t& r = g_dev->rx_report();
        job_note(klog::level::ERROR,
                 "[e1000e] rx: setup failed rctl_before=0x%08x cfg=0x%08x "
                 "after=0x%08x rdlen=0x%08x phase=%s\n",
                 (unsigned)r.rctl_before, (unsigned)r.rctl_configured,
                 (unsigned)r.rctl_after, (unsigned)r.rdlen_readback,
                 phase_name(g_dev->phase()));
        job_finish(job_kind_t::rx, snap.id, (uint64_t)src);
        return KURD_t{};
    }

    {
        const e1000e_device_v1_t::rx_report_t& r = g_dev->rx_report();
        // D0 判读行：字段固定，脚本/人工都能一眼对上。
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: rctl_before=0x%08x rctl=0x%08x "
                 "bsex=%u bsize=%s secrc=%u en=%u lpe=%u bam=%u\n",
                 (unsigned)r.rctl_before, (unsigned)r.rctl_after,
                 (r.rctl_after & cbits::rctl::BSEX) ? 1u : 0u,
                 rctl_bsize_name(r.rctl_after),
                 (r.rctl_after & cbits::rctl::SECRC) ? 1u : 0u,
                 (r.rctl_after & cbits::rctl::EN) ? 1u : 0u,
                 (r.rctl_after & cbits::rctl::LPE) ? 1u : 0u,
                 (r.rctl_after & cbits::rctl::BAM) ? 1u : 0u);
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: rdlen=0x%08x rdh=%u rdt=%u "
                 "rfctl=0x%08x exten=%u pba=0x%06x depth=%u buf=%u\n",
                 (unsigned)r.rdlen_readback, (unsigned)r.rdh_at_setup,
                 (unsigned)r.rdt_at_setup, (unsigned)r.rfctl_after,
                 (r.rfctl_after & cbits::rfctl::EXTEN) ? 1u : 0u,
                 (unsigned)r.pba,
                 (unsigned)e1000e_device_v1_t::rx_desc_count,
                 (unsigned)r.buffer_bytes);
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: buf_pa=0x%llx ring0.buffer_addr=0x%llx %s\n",
                 (unsigned long long)r.buf_pa_at_setup,
                 (unsigned long long)r.ring0_buf_addr,
                 (r.buf_pa_at_setup == r.ring0_buf_addr) ? "match" : "MISMATCH");
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: hw_at_setup gprc=%u mpc=%u rnbc=%u "
                 "crcerrs=%u ruc=%u roc=%u\n",
                 (unsigned)r.at_setup.gprc, (unsigned)r.at_setup.mpc,
                 (unsigned)r.at_setup.rnbc, (unsigned)r.at_setup.crcerrs,
                 (unsigned)r.at_setup.ruc, (unsigned)r.at_setup.roc);
    }

    // ── 观测窗口：紧轮询（R0 不去睡：20 ms 的唤醒粒度会漏掉整段证据）──
    const uint64_t t0_us  = ktime::get_microsecond_stamp();
    const uint64_t until  = t0_us + uint64_t(ms) * 1000ull;
    uint64_t drained_total = 0;
    uint32_t rounds = 0;
    uint32_t empty_rounds = 0;

    while (ktime::get_microsecond_stamp() < until) {
        const uint32_t got = g_dev->rx_service(0);
        ++rounds;
        drained_total += got;
        if (got == 0) {
            ++empty_rounds;
            asm volatile("pause" ::: "memory");
            // 每 4096 次空轮让一次 CPU：R0 是取证窗口，不能让同核的 shell
            // 线程完全饿死（H2b 实机教训）。这**不是**丢帧风险来源：
            // 环里 256 个槽兜着，且 kthread_yield 只是一次调度点。
            if ((empty_rounds & 0xFFFu) == 0)
                kthread_yield();
        }
    }

    const uint64_t dt_us = ktime::get_microsecond_stamp() - t0_us;
    const e1000e_device_v1_t::rx_stats_t st = g_dev->rx_stats();
    const uint32_t nsamp = g_dev->rx_sample_count();
    e1000e_device_v1_t::rx_sample_t samples[e1000e_device_v1_t::rx_sample_capacity];
    for (uint32_t i = 0; i < nsamp; ++i)
        samples[i] = g_dev->rx_samples()[i];

    // 环指针必须在 **teardown 之前**采样：`rx_teardown()` 会把 RDLEN/RDH/RDT
    // 零化，之后再读只会看到 0 —— 上一版就是在这里读的，`rdlen=0` 那条证据
    // 因此是废的（看着像「DMA 没动」，其实只是环已经拆了）。
    const uint32_t rdh_end   = g_dev->read_reg(e1000e_abi::regs::RDH(0));
    const uint32_t rdt_end   = g_dev->read_reg(e1000e_abi::regs::RDT(0));
    const uint32_t rdlen_end = g_dev->read_reg(e1000e_abi::regs::RDLEN(0));

    const loc_code_t trc = g_dev->rx_teardown();
    const e1000e_device_v1_t::rx_report_t& r = g_dev->rx_report();

    job_note(klog::level::INFO,
             "[e1000e] rx: done buf=%u frames=%lu bytes=%lu min=%u max=%u "
             "polls=%lu drained=%lu empty_rounds=%u elapsed_ms=%lu\n",
             (unsigned)r.buffer_bytes,
             (unsigned long)st.frames, (unsigned long)st.bytes,
             st.frames ? (unsigned)st.min_len : 0u, (unsigned)st.max_len,
             (unsigned long)st.polls, (unsigned long)drained_total,
             (unsigned)empty_rounds, (unsigned long)(dt_us / 1000ull));
    job_note(klog::level::INFO,
             "[e1000e] rx_cls: arp=%lu ipv4=%lu ipv6=%lu spdb=%lu other=%lu "
             "vlan_seen=%lu (R2b：只数通过帧级校验的帧；VLAN 同时按内层归类)\n",
             (unsigned long)st.cls_arp, (unsigned long)st.cls_ipv4,
             (unsigned long)st.cls_ipv6, (unsigned long)st.cls_spdb,
             (unsigned long)st.cls_other, (unsigned long)st.cls_vlan_seen);
    job_note(klog::level::INFO,
             "[e1000e] rx: drop non_eop=%lu bad_frame=%lu runt=%lu "
             "oversize=%lu len_saturated=%lu (non_eop>0 = 帧跨描述符；"
             "saturated = length 撞到本环缓冲 %u)\n",
             (unsigned long)st.non_eop, (unsigned long)st.bad_frame,
             (unsigned long)st.runt, (unsigned long)st.oversize,
             (unsigned long)st.len_saturated, (unsigned)r.buffer_bytes);

    // 硬件 delta：`R/clr` 只能做差。判读规则见草案 §5.4。
    const long dgprc = (long)r.at_teardown.gprc - (long)r.at_setup.gprc;
    const long dmpc  = (long)r.at_teardown.mpc  - (long)r.at_setup.mpc;
    const long drnbc = (long)r.at_teardown.rnbc - (long)r.at_setup.rnbc;
    const long dcrc  = (long)r.at_teardown.crcerrs - (long)r.at_setup.crcerrs;
    job_note(klog::level::INFO,
             "[e1000e] rx: hw_delta gprc=%ld mpc=%ld rnbc=%ld crcerrs=%ld "
             "(gprc 是 MAC 到底收了多少；mpc/rnbc > 0 表示 FIFO/环耗尽)\n",
             dgprc, dmpc, drnbc, dcrc);

    // D0b1：RX 全坏时 crcerrs 一个数不够。按**层**分开看：
    //   algnerrc > 0 → 符号/对齐错，PHY 模拟通路（PLL/均衡/回声抵消）；
    //   rlec     > 0 → 长度错，PHY→MAC 的字节对齐（preamble 剥层数）；
    //   cexterr  > 0 → 半双工/速率不匹配的旁证；
    //   ruc/roc  > 0 → 尺寸口径不对（undersize/oversize），与 §9.1 的判据直接相关；
    //   rxerrc 是总口径，用来交叉验证上面几项之和。
    const long dalgn = (long)r.at_teardown.algnerrc - (long)r.at_setup.algnerrc;
    const long drlec = (long)r.at_teardown.rlec     - (long)r.at_setup.rlec;
    const long drxerr= (long)r.at_teardown.rxerrc   - (long)r.at_setup.rxerrc;
    const long dcext = (long)r.at_teardown.cexterr  - (long)r.at_setup.cexterr;
    const long druc  = (long)r.at_teardown.ruc      - (long)r.at_setup.ruc;
    const long droc  = (long)r.at_teardown.roc      - (long)r.at_setup.roc;
    const long dfcruc= (long)r.at_teardown.fcruc    - (long)r.at_setup.fcruc;
    job_note(klog::level::INFO,
             "[e1000e] rx: hw_delta2 algnerrc=%ld rlec=%ld rxerrc=%ld "
             "cexterr=%ld ruc=%ld roc=%ld fcruc=%ld "
             "(algnerrc>0 = 符号/对齐错；rlec>0 = 长度错)\n",
             dalgn, drlec, drxerr, dcext, druc, droc, dfcruc);
    // 窗口末的环指针：区分「MAC 交给 DMA 了但描述符没 DD」与「MAC 压根没交」。
    // setup 时是 rdh=0/rdt=depth-1；窗口内只要前进过就说明 DMA 真的动过。
    // 采样点在 teardown 之前（见上），所以这里的 rdh/rdt/rdlen 是窗口末的
    // 真实值：rdh 前进过 = DMA 确实动过；rdh 仍在 0 而 crcerrs 在涨 =
    // 帧在 MAC 里就被丢了，跟描述符环无关。
    job_note(klog::level::INFO,
             "[e1000e] rx: ring_at_end rdh=%u rdt=%u rdlen=0x%08x "
             "(teardown 前采样)\n",
             (unsigned)rdh_end, (unsigned)rdt_end, (unsigned)rdlen_end);

    // D0b1：每个样本打印**前 64 B**（4 行）+ **尾 16 B**（1 行）。
    // 16 B 只够看到 EtherType；要判「字节对不对」必须看到 payload 里的
    // 自证字段（payload_len / seq），要判「少的字节在头还是在尾」必须看尾。
    for (uint32_t i = 0; i < nsamp; ++i) {
        const e1000e_device_v1_t::rx_sample_t& s = samples[i];
        job_note(klog::level::INFO,
                 "[e1000e] rx_sample[%u]: idx=%u len=%u status=0x%08x "
                 "(hdr=前 64 B，tail=后 16 B)\n",
                 (unsigned)i, (unsigned)s.desc_idx, (unsigned)s.length,
                 (unsigned)s.status_error);
        for (uint32_t row = 0; row < 4; ++row) {
            const uint32_t b = row * 16;
            job_note(klog::level::INFO,
                     "[e1000e]   hdr[%02u] %02x %02x %02x %02x %02x %02x "
                     "%02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\n",
                     (unsigned)b,
                     s.hdr[b + 0], s.hdr[b + 1], s.hdr[b + 2], s.hdr[b + 3],
                     s.hdr[b + 4], s.hdr[b + 5], s.hdr[b + 6], s.hdr[b + 7],
                     s.hdr[b + 8], s.hdr[b + 9], s.hdr[b + 10], s.hdr[b + 11],
                     s.hdr[b + 12], s.hdr[b + 13], s.hdr[b + 14], s.hdr[b + 15]);
        }
        job_note(klog::level::INFO,
                 "[e1000e]   tail    %02x %02x %02x %02x %02x %02x %02x %02x"
                 " | %02x %02x %02x %02x %02x %02x %02x %02x\n",
                 s.tail[0], s.tail[1], s.tail[2], s.tail[3],
                 s.tail[4], s.tail[5], s.tail[6], s.tail[7],
                 s.tail[8], s.tail[9], s.tail[10], s.tail[11],
                 s.tail[12], s.tail[13], s.tail[14], s.tail[15]);
    }

    if (trc != 0) {
        job_note(klog::level::ERROR,
                 "[e1000e] rx: teardown failed (ring regs not clearable) "
                 "rdlen=0x%08x rdh=%u rdt=%u\n",
                 (unsigned)g_dev->read_reg(regs::RDLEN(0)),
                 (unsigned)g_dev->read_reg(regs::RDH(0)),
                 (unsigned)g_dev->read_reg(regs::RDT(0)));
        job_finish(job_kind_t::rx, snap.id, (uint64_t)trc);
        return KURD_t{};
    }

    if (st.frames == 0) {
        job_note(klog::level::ERROR,
                 "[e1000e] rx: no frames in %u ms window "
                 "(tester silent, or RX path broken)\n", (unsigned)ms);
        job_finish(job_kind_t::rx, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }

    job_finish(job_kind_t::rx, snap.id, 0);
    return KURD_t{};
}

/// `e1000e rx <ms>` —— R0 / D0 的裸 RX 验证启动器。
/// 命令只校验参数并起 worker，立即返回；观测窗口在 worker 里跑。
/// `rx` / `rxbad` 的共同前半段：解析 + 启动作业。`capture_bad` 只改 RCTL 的
/// 取证口径（见 device_v1.hpp 的 rx_setup 注释），不影响判据结构。
static KURD_t rx_start(const line_t* line, exec_log_slice& out, bool capture_bad,
                       const char* name)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] %s: online first\n", name);
        return fail();
    }

    uint32_t ms = kRxDefaultMs;
    if (line->token_count >= 3 &&
        (!token_u32(line->tokens[2], kRxMaxMs, &ms) || ms == 0)) {
        out.print(klog::level::ERROR,
                  "[e1000e] %s: bad ms (1..%u)\n", name, (unsigned)kRxMaxMs);
        return fail();
    }

    // 可选 buf：合法值只有 RCTL 能编码的那几档（设备侧再校验一次，命令侧
    // 只做「一眼能看出拼错」的拒绝，避免把非法尺寸带进作业线程）。
    uint32_t buf = e1000e_device_v1_t::rx_default_buffer_bytes;
    if (line->token_count >= 4 && !token_u32(line->tokens[3], 65536, &buf)) {
        out.print(klog::level::ERROR, "[e1000e] %s: bad buf\n", name);
        return fail();
    }
    if (buf != 1024 && buf != 2048 && buf != 4096 && buf != 8192 &&
        buf != 16384) {
        out.print(klog::level::ERROR,
                  "[e1000e] %s: buf must be 1024/2048/4096/8192/16384\n", name);
        return fail();
    }

    if (refuse_if_job_busy(out, name))
        return fail();

    g_rx_capture_bad = capture_bad;

    uint32_t id = 0;
    if (!job_launch(job_kind_t::rx, rx_body, buf, ms, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=rx ms=%u buf=%u capture_bad=%u\n",
              (unsigned)id, (unsigned)ms, (unsigned)buf,
              capture_bad ? 1u : 0u);
    return KURD_t{};
}

KURD_t do_rx(const line_t* line, exec_log_slice& out)
{
    return rx_start(line, out, false, "rx");
}

/// D0b1 取证：同 `rx`，但清 `RCTL.SECRC` / 置 `RCTL.SBP`，让坏帧也进环。
KURD_t do_rxbad(const line_t* line, exec_log_slice& out)
{
    return rx_start(line, out, true, "rxbad");
}


}  // namespace e1000e_shell
