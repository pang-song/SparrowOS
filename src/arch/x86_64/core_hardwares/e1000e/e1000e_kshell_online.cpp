/**
 * e1000e_kshell_online.cpp — `e1000e online` / `e1000e offline`
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * online 是作业启动器：参数校验 / 自动定位 / 构造对象后立即返回，`probe()`
 * 在 per-job kthread 里跑（PHY 段是秒级等待，不能在 shell 线程上无界等待）。
 * offline 保持**同步**：它只含有界等待，而且它是恢复路径——作业 pending 时
 * 不能抢硬件，只能 BUSY。
 *
 * 对象生命周期留在 shell 线程（`status` / `regs` 在 pending 时可以只读地看
 * 它）；作业体只调 `probe()`，不新建、不销毁对象。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "log/printk.h"
#include "memory/kpoolmemmgr.h"                  // placement new
#include "net/netdev_bringup.h"                  // netdev::claimed / release

namespace e1000e_shell {


/// online / hello 共用的 probe 入口：正文与 H1 一致，只换落点（作业 sink）。
/// 返回值就是 `probe()` 的 loc_code；失败时 phase 已由 probe 置 failed。
loc_code_t probe_in_job()
{
    g_dev->set_log_sink(g_job_log_sink);
    job_note(klog::level::INFO, "[e1000e] probe: begin\n");
    const loc_code_t rc = g_dev->probe();
    job_note(rc == 0 ? klog::level::INFO : klog::level::ERROR,
             "[e1000e] probe: rc=%lu phase=%s\n",
             (unsigned long)rc, phase_name(g_dev->phase()));
    g_dev->set_log_sink(e1000e_log_sink{nullptr, nullptr});
    return rc;
}

/// `e1000e online jumbo` 的开关（单实例、单作业，静态位足够）。
/// 默认 false：H4 巨帧 PHY workaround 的 enable 分支在本机硅片上会把 RX 弄坏
/// （实机 A/B 见 device_v1.hpp 的 `set_jumbo_phy()` 注释）。
/// 由 `do_online` 在启动作业前置位，`online_body` 在作业线程里应用到设备对象。
static uint32_t g_jumbo_phy_mask = 0;

KURD_t online_body(void*)
{
    const job_snapshot_t snap = job_snapshot();

    g_dev->set_jumbo_phy_mask(g_jumbo_phy_mask);
    job_note(klog::level::INFO, "[e1000e] online_body: enter jumbo_mask=0x%x\n",
             (unsigned)g_jumbo_phy_mask);
    const loc_code_t rc = probe_in_job();

    if (rc != 0) {
        job_note(klog::level::ERROR,
                 "[e1000e] probe failed: phase=%s dev=%04x:%04x bdf=%02x:%02x.%x\n",
                 phase_name(g_dev->phase()),
                 (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id(),
                 (unsigned)g_bdf.bus, (unsigned)g_bdf.dev, (unsigned)g_bdf.func);
        job_finish(job_kind_t::online, snap.id, rc);
        return KURD_t{};
    }

    job_note(klog::level::INFO,
             "[e1000e] online: phase=%s dev=%04x:%04x tx_ready free_slots=%u\n",
             phase_name(g_dev->phase()),
             (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id(),
             (unsigned)g_dev->tx_free_slots());
    job_finish(job_kind_t::online, snap.id, 0);
    return KURD_t{};
}

/// `e1000e online` —— 作业启动器：参数校验 / 自动定位 + 起 kthread，立即返回。
/// 对象生命周期留在 shell 线程（`status` / `regs` 在 pending 时可以只读地看它）；
/// 作业体只调 `probe()`，不新建、不销毁对象 —— 否则 status 会踩到已析构的对象。
KURD_t do_online(const line_t* line, exec_log_slice& out)
{
    // SPDB 前端已经占用本驱动实例：不允许 kshell 命令重新 probe 同一张卡
    // （两个对象扫同一 BDF 会互相拆环）。offline 同理，见下。
    if (netdev::claimed("e1000e")) {
        out.print(klog::level::ERROR,
                  "[e1000e] online: device is claimed by the kshell net frontend\n");
        return fail();
    }
    if (refuse_if_job_busy(out, "online"))
        return fail();

    // 可选 `jumbo` / `jumbo=<mask>` / `nojumbo`（D0b1 的 A/B 与 bisect 开关）。
    // 默认**不跑** H4 巨帧 PHY workaround；`jumbo` = 全开（mask=0xF），
    // `jumbo=<1|2|4|8|...>` 逐组打开（bit0 KMRN CTRL / bit1 769.23 /
    // bit2 769.16 / bit3 776.20+776.23），`nojumbo` 是历史脚本的别名。
    uint32_t jumbo_mask = 0;
    const token_t* argv[8] = {};
    uint32_t argc = 0;
    for (uint32_t i = 0; i < line->token_count && argc < 8; ++i) {
        if (i == 2 && tok_is(line->tokens[i], "nojumbo"))
            continue;
        if (i == 2 && tok_is(line->tokens[i], "jumbo")) {
            jumbo_mask = e1000e_device_v1_t::kJumboMaskMacOnly;
            continue;
        }
        bool is_jumbo_eq = false;
        if (i == 2 && line->tokens[i].len > 6) {
            const char* k = "jumbo=";
            is_jumbo_eq = true;
            for (uint32_t c = 0; c < 6; ++c) {
                if (line->tokens[i].str[c] != k[c]) {
                    is_jumbo_eq = false;
                    break;
                }
            }
        }
        if (is_jumbo_eq) {
            jumbo_mask = 0;
            for (size_t k = 6; k < line->tokens[i].len; ++k) {
                const char c = line->tokens[i].str[k];
                const uint32_t d = (c >= '0' && c <= '9') ? uint32_t(c - '0')
                                                          : 0xFFFFu;
                if (d > 15u)
                    break;
                jumbo_mask = (jumbo_mask << 4) | d;
            }
            if (jumbo_mask > e1000e_device_v1_t::kJumboMaskAll) {
                out.print(klog::level::ERROR,
                          "[e1000e] online: jumbo mask must be 0..31\n");
                return fail();
            }
            continue;
        }
        argv[argc++] = &line->tokens[i];
    }
    const uint32_t eff_count = argc;

    pcie_cfg::bdf_t bdf{};
    if (eff_count < 3) {
        // 省略 BDF = 自动定位（CI 82574L / 实体机 I219 共用脚本）。
        auto_locate_ctx ctx{};
        pcie_cfg::enumerate(auto_locate_cb, &ctx);
        if (ctx.count == 0) {
            out.print(klog::level::ERROR,
                      "[e1000e] auto-locate: no Intel Ethernet controller (class 02/00)\n");
            return fail();
        }
        if (ctx.count > 1) {
            out.print(klog::level::ERROR,
                      "[e1000e] auto-locate: %u Intel Ethernet controllers; "
                      "pass BDF explicitly\n", (unsigned)ctx.count);
            return fail();
        }
        bdf = ctx.first;
        out.print(klog::level::INFO,
                  "[e1000e] auto-locate: bdf=%04x:%02x:%02x.%x\n",
                  (unsigned)bdf.seg, (unsigned)bdf.bus,
                  (unsigned)bdf.dev, (unsigned)bdf.func);
    } else if (!parse_bdf(*argv[2], &bdf)) {
        out.print(klog::level::ERROR, "[e1000e] bad BDF (expect bb:dd.f)\n");
        return fail();
    }

    // 同一 BDF 复用对象（generation 不清）；换 BDF 才重建。
    if (g_dev != nullptr && !same_bdf(g_bdf, bdf)) {
        (void)g_dev->offline();
        g_dev->~e1000e_device_v1_t();
        g_dev = nullptr;
    }
    if (g_dev == nullptr) {
        g_dev = ::new (static_cast<void*>(g_dev_storage)) e1000e_device_v1_t(bdf);
        g_bdf = bdf;
    }

    g_jumbo_phy_mask = jumbo_mask;

    uint32_t id = 0;
    if (!job_launch(job_kind_t::online, online_body, 0, 0, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=online bdf=%04x:%02x:%02x.%x "
              "jumbo_mask=0x%x\n",
              (unsigned)id, (unsigned)bdf.seg, (unsigned)bdf.bus,
              (unsigned)bdf.dev, (unsigned)bdf.func, (unsigned)jumbo_mask);
    out.print(klog::level::INFO,
              "[e1000e] online: started (probe runs in the job thread; "
              "`e1000e status` collects its log)\n");
    return KURD_t{};
}

KURD_t do_offline(exec_log_slice& out)
{
    if (netdev::claimed("e1000e")) {
        out.print(klog::level::ERROR,
                  "[e1000e] offline: device is claimed by the kshell net frontend\n");
        return fail();
    }
    // offline 保持**同步**：它只含 ≤20 ms 的有界等待（offline 内部的 drain），
    // 而且它是恢复路径 —— 作业 pending 时不能抢硬件，只能 BUSY。
    if (refuse_if_job_busy(out, "offline"))
        return fail();

    if (g_dev == nullptr) {
        out.print(klog::level::WARNING, "[e1000e] offline: no device object\n");
        return KURD_t{};
    }
    const loc_code_t rc = g_dev->offline();
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] offline: phase=%s rc=%lu\n",
              phase_name(g_dev->phase()), (unsigned long)rc);
    return rc == 0 ? KURD_t{} : fail();
}


}  // namespace e1000e_shell
