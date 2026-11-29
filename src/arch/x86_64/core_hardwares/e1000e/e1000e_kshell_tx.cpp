/**
 * e1000e_kshell_tx.cpp — `e1000e tx` / `e1000e txhold`
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 提交一批 n 帧（同一块 DMA 缓冲）→ `tx_wait_on` 真阻塞等 DD → 打一条证据行。
 * 命令只做参数校验并起 worker，真正的无界等待在作业线程里跑。
 *
 * txhold 是**唤醒验证脚手架**：先 `IMC=TXDW` 关掉投递（原因仍锁存在 ICR），
 * 再 send + wait，辅助线程睡 100 ms 后写 `IMS=TXDW` 让硬件补发；这样等待者
 * 必然真的睡下去，证明的是 ISR/谓词/唤醒那条路径，而不是「没睡就返回」的快路径。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"  // ICR/IMS 位
#include "Scheduler/kthread_abi.h"               // creat_kthread / kthread_sleep
#include "arch/x86_64/cpuid_intel.h"             // fast_get_processor_id
#include "log/printk.h"

namespace e1000e_shell {

namespace {

namespace regs = e1000e_abi::regs;

constexpr uint16_t kTxCaseMaxFrames = 200;


// ── 测试脚手架：延迟放行线程（只为证明「等待者真的被 ISR 唤醒」）────
//
// 为什么需要它：TX 完成通常在 send 返回后极短时间内就到达（QEMU 用 0-delay
// 定时器投递延迟原因），kshell 往往还没来得及进 tx_wait_on 就看到谓词已翻，
// 于是走「没睡、直接返回」的快路径——那证明不了唤醒。
//
// 做法：先 `IMC=TXDW` 把投递关掉（原因仍会锁存在 ICR），再 send + wait，
// 主线程必然真的睡下去；辅助线程睡 100 ms 后写 `IMS=TXDW`，硬件立刻把已
// 锁存的 TXDW 补发成一条 MSI，ISR 回收并唤醒。这条路径与生产路径用的是
// 同一套 ISR / 谓词 / 唤醒代码，只是人为把「中断晚于 wait」放大。
constexpr uint64_t kHoldReleaseMs   = 100;
constexpr uint64_t kHoldReleaseUs   = kHoldReleaseMs * 1000;
uint64_t g_hold_released = 0;

KURD_t hold_release_entry(void*)
{
    kthread_sleep(kHoldReleaseUs);
    if (g_dev != nullptr && g_dev->msi_active()) {
        // IMS 只置位；ICR 里已锁存的 TXDW 会在这次置位时立刻投递。
        // 先记账再放行：等待者可能在 write_reg 返回前就被 ISR 唤醒。
        __atomic_add_fetch(&g_hold_released, 1ull, __ATOMIC_RELAXED);
        g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
    }
    return KURD_t{};
}

/// 提交 → 等 DD → 打证据。
///
/// H1.5：日志出口从「命令切片」换成 `e1000e_log_sink`。作业体不能持有命令的
/// `exec_log_slice`（命令启动作业后立即返回，切片随即失效），所以正文一律走
/// sink：作业路径是 `g_job_log_sink`（持久环 + 静态环），与设备 PHY 段日志
/// 同一个出口。**格式串与 H1 逐字一致** —— 只是落点变了，正文不变。
///
/// 返回值从 `KURD_t` 收窄成 `loc_code_t`：作业槽里记的就是这个 rc，
/// 命令面的失败语义由 `e1000e status` 传播（见 do_status）。
loc_code_t submit_and_wait(const e1000e_log_sink& sink, uint32_t len, uint32_t n,
                           bool hold_delivery)
{
    if (!ensure_frame_buffer((uint16_t)len)) {
        sink.print(sink.ud, klog::level::ERROR,
                   "[e1000e] tx: frame DMA buffer alloc failed\n");
        return SRC_LOC();
    }

    // 一批 n 帧共享同一块内容；这是驱动层「零拷贝」的直接体现：驱动不复制，
    // 只把物理地址写进描述符。调用方要保证帧在完成前不被复用。
    // 数组必须真有 n 项：send_frame_async 会逐项读 desc_arr[i]。
    static mac_frame_descriptors_t frames[kTxCaseMaxFrames];
    for (uint32_t i = 0; i < n; ++i) {
        frames[i].frame_base = g_frame_pa;
        frames[i].len = (uint16_t)len;
    }

    if (hold_delivery) {
        if (!g_dev->msi_active()) {
            sink.print(sink.ud, klog::level::ERROR,
                       "[e1000e] txhold: MSI 未 armed，无法做唤醒验证\n");
            return SRC_LOC();
        }
        g_dev->write_reg(regs::IMC, e1000e_abi::bits::icr::TXDW);

        kthread_creating_package pkg{};
        pkg.func_raw  = (uint64_t)(uintptr_t)&hold_release_entry;
        pkg.launch_pid = fast_get_processor_id();
        KURD_t kurd{};
        const uint64_t tid = creat_kthread(&pkg, &kurd);
        if (tid == INVALID_TID || error_kurd(kurd)) {
            g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
            sink.print(sink.ud, klog::level::ERROR,
                       "[e1000e] txhold: creat_kthread failed\n");
            return SRC_LOC();
        }
        sink.print(sink.ud, klog::level::INFO,
                   "[e1000e] txhold: TXDW 投递已关，release 线程 tid=%lu 将在 %lu ms 后放行\n",
                   (unsigned long)tid, (unsigned long)kHoldReleaseMs);
    }

    uint64_t handle = 0;
    const loc_code_t rc = g_dev->send_frame_async(frames, (uint16_t)n, &handle);
    if (rc != 0) {
        if (hold_delivery)
            g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
        sink.print(sink.ud, klog::level::ERROR,
                   "[e1000e] tx: send rejected (phase=%s free=%u)\n",
                   phase_name(g_dev->phase()), (unsigned)g_dev->tx_free_slots());
        return SRC_LOC();
    }

    sink.print(sink.ud, klog::level::INFO,
               "[e1000e] tx: submitted n=%u len=%u handle=0x%lx slot=%u gen=%lu\n",
               (unsigned)n, (unsigned)len, (unsigned long)handle,
               (unsigned)e1000e_device_v1_t::handle_slot(handle),
               (unsigned long)e1000e_device_v1_t::handle_gen(handle));

    // 本跳的等待是**真阻塞**：ISR 命中 TXDW → tx_reclaim → 翻谓词 → 唤醒。
    // 打印前后的 blocks/wakeups/irqs，闭环判据是「wait 返回 0 且 wakeups 前进」。
    const uint64_t blocks0 = g_dev->stats().wait_blocks;
    const uint64_t wakes0  = g_dev->stats().wait_wakeups;
    const uint64_t irqs0   = g_dev->stats().tx_irqs;

    const loc_code_t wrc = g_dev->tx_wait_on(handle);

    sink.print(sink.ud, wrc == 0 ? klog::level::INFO : klog::level::ERROR,
               "[e1000e] tx: wait %s handle=0x%lx done=%lu completed=%lu "
               "blocked=%lu woke=%lu tx_irqs=%lu hold_released=%lu\n",
               wrc == 0 ? "OK" : "ABORT/INVALID",
               (unsigned long)handle,
               (unsigned long)g_dev->stats().batches_completed,
               (unsigned long)g_dev->stats().frames_completed,
               (unsigned long)(g_dev->stats().wait_blocks - blocks0),
               (unsigned long)(g_dev->stats().wait_wakeups - wakes0),
               (unsigned long)(g_dev->stats().tx_irqs - irqs0),
               (unsigned long)__atomic_load_n(&g_hold_released, __ATOMIC_RELAXED));
    return wrc == 0 ? 0 : SRC_LOC();
}

bool parse_len_n(const line_t* line, uint32_t* len_out, uint32_t* n_out)
{
    uint32_t len = 60;
    uint32_t n = 1;
    if (line->token_count >= 3) {
        if (line->tokens[2].num_value <= 0)
            return false;
        len = (uint32_t)line->tokens[2].num_value;
    }
    if (line->token_count >= 4) {
        if (line->tokens[3].num_value <= 0)
            return false;
        n = (uint32_t)line->tokens[3].num_value;
    }
    if (len < 14 || len > kMaxFrameLen || n == 0 || n > kTxCaseMaxFrames)
        return false;
    *len_out = len;
    *n_out = n;
    return true;
}

}  // namespace


KURD_t tx_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const loc_code_t rc = submit_and_wait(g_job_log_sink, snap.len, snap.n,
                                          snap.kind == job_kind_t::txhold);
    job_finish(snap.kind, snap.id, rc == 0 ? 0 : (uint64_t)rc);
    return KURD_t{};
}

/// `e1000e tx / txhold` —— 作业启动器。真正的 `tx_wait_on` 在作业线程里跑，
/// 于是即使唤醒永久丢失，shell 照样能 `status` / `kglog` / `log flush`。
KURD_t do_tx(const line_t* line, exec_log_slice& out, bool hold_delivery)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] tx: online first\n");
        return fail();
    }

    uint32_t len = 60;
    uint32_t n = 1;
    if (!parse_len_n(line, &len, &n)) {
        out.print(klog::level::ERROR,
                  "[e1000e] tx: bad args (len 14..%u, n 1..%u)\n",
                  (unsigned)kMaxFrameLen, (unsigned)kTxCaseMaxFrames);
        return fail();
    }

    const job_kind_t kind = hold_delivery ? job_kind_t::txhold : job_kind_t::tx;
    if (refuse_if_job_busy(out, job_kind_name(kind)))
        return fail();

    uint32_t id = 0;
    if (!job_launch(kind, tx_body, len, n, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=%s len=%u n=%u\n",
              (unsigned)id, job_kind_name(kind), (unsigned)len, (unsigned)n);
    return KURD_t{};
}


}  // namespace e1000e_shell
