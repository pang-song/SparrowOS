// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel tx stress must be compiled with R8169_KERNEL_LAYER"
#endif

/**
 * r8169_kernel_tx_stress.cpp — `r8169 tx burst <len> <n>` 的作业体（H1）
 *
 * 设计正本：`Docs/r8169/tx_rx_stress_draft.md` §3。
 *
 * 只压一条链：**提交 → 门铃 → ISR 回收 → 唤醒**。不掺 RX、不掺 SpDB 协议、
 * 不掺 ACK。压的是环回收与门铃在高批量下的持续状态。
 *
 * 骨架照 `e1000e burst`（`cff7df6` 前的 `e1000e_kshell_burst.cpp`）：
 *   · 后台 kthread，命令立即返回；
 *   · 分块现场取 `tx_free_slots()`，不写死环容量；
 *   · 每帧独立物理地址 + 偏移 14..17 大端 32 位 seq（丢帧可归因）；
 *   · 只等块尾一张 cookie（r8169 环按 `dirty..cur` 顺序回收，块尾完成
 *     ⇒ 块内全部完成）；
 *   · 有界进度 + 固定字段汇总行；`free_slots==0` 直接失败收尾。
 *
 * 帧缓冲的释放纪律（DMA 安全）
 * ---------------------------
 *   只有**确认所有描述符都已回收**（每个块的块尾 `tx_wait` 成功）之后才
 *   `dma_free`。任何一次提交/等待失败都意味着环里可能还有 OWN=1 的描述符
 *   指着这块内存 —— 此时宁可泄漏一轮缓冲区，也不让 DMA 读已释放页。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx_stress.h"

#include "Scheduler/kthread_abi.h"                  /* creat_kthread / zombie_observe */
#include "arch/x86_64/cpuid_intel.h"                /* fast_get_processor_id */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_msix.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "abi/os_error_definitions.h"               /* error_kurd */
#include "ktime.h"                                  /* get_microsecond_stamp */
#include "shell/kshell_v2.h"                         /* kshell_v2_job_register */

namespace R = r8169::regs;

namespace r8169 {
namespace kernel {

namespace {

/// 单块描述符上限 = 环容量 - 1（数组兜底；正常 take 由 `tx_free_slots()` 决定）。
constexpr uint32_t kStressMaxBlock = kTxDescCount - 1u;

/// 每累计这么多帧打一行进度（日志有界；卡死时最后一行能定位到块号）。
constexpr uint32_t kProgressStride = 1024;

/// 收尸上一轮 kthread 的有界等待。
constexpr uint64_t kReapBudgetUs = 200000;
constexpr uint64_t kReapPollUs = 5000;

/// 作业槽：单设备单作业，命令线程与作业线程共用（字段用原子访问）。
struct burst_slot {
    volatile uint32_t phase;        ///< tx_burst_state
    volatile uint32_t id;
    volatile uint32_t len;
    volatile uint32_t n;
    volatile uint32_t done;
    volatile uint32_t blocks;
    volatile uint32_t merge;
    volatile uint64_t rc;
    volatile uint64_t launched_us;
    volatile uint64_t elapsed_us;
    volatile uint64_t tid;
    uint8_t           dst_mac[6];
};

burst_slot g_burst{};              // BSS 零初始化；无全局构造函数
uint32_t   g_burst_next_id = 0;

/// 单作业独占，静态数组避免把 255×(24+24) B 压进 kthread 栈。
tx_batch_item g_items[kStressMaxBlock];
tx_cookie     g_cookies[kStressMaxBlock];

inline uint32_t phase_of(const burst_slot& s)
{
    return __atomic_load_n(&s.phase, __ATOMIC_ACQUIRE);
}

inline void store_phase(uint32_t v)
{
    __atomic_store_n(&g_burst.phase, v, __ATOMIC_RELEASE);
}

void mac_from_regs(uint32_t mac0, uint32_t mac4, uint8_t mac[6])
{
    mac[0] = static_cast<uint8_t>(mac0);
    mac[1] = static_cast<uint8_t>(mac0 >> 8);
    mac[2] = static_cast<uint8_t>(mac0 >> 16);
    mac[3] = static_cast<uint8_t>(mac0 >> 24);
    mac[4] = static_cast<uint8_t>(mac4);
    mac[5] = static_cast<uint8_t>(mac4 >> 8);
}

/// 写一帧的固定部分；seq 由调用方按块覆盖（偏移 14..17，大端）。
void init_frame(uint8_t* f, uint32_t len, const uint8_t src[6],
                const uint8_t dst[6])
{
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = dst[i];
    for (uint32_t i = 0; i < 6; ++i)
        f[6 + i] = src[i];
    f[12] = 0x88;
    f[13] = 0xB5;
    for (uint32_t i = 18; i < len; ++i)
        f[i] = static_cast<uint8_t>(0x40 + (i & 0x3Fu));
}

void write_seq(uint8_t* f, uint32_t seq)
{
    f[14] = static_cast<uint8_t>(seq >> 24);
    f[15] = static_cast<uint8_t>(seq >> 16);
    f[16] = static_cast<uint8_t>(seq >> 8);
    f[17] = static_cast<uint8_t>(seq);
}

/// 作业收尾：先写日志，再翻状态（顺序与 e1000e `job_finish` 同）。
void finish(uint32_t state, uint64_t rc, uint64_t elapsed_us)
{
    __atomic_store_n(&g_burst.rc, rc, __ATOMIC_RELEASE);
    __atomic_store_n(&g_burst.elapsed_us, elapsed_us, __ATOMIC_RELEASE);
    store_phase(state);
}

KURD_t burst_body(void*)
{
    kernel_platform& plat = active_platform();

    const uint32_t len = __atomic_load_n(&g_burst.len, __ATOMIC_RELAXED);
    const uint32_t n = __atomic_load_n(&g_burst.n, __ATOMIC_RELAXED);
    const bool merge = __atomic_load_n(&g_burst.merge, __ATOMIC_RELAXED) != 0;

    const uint64_t t0 = ktime::get_microsecond_stamp();
    __atomic_store_n(&g_burst.launched_us, t0, __ATOMIC_RELAXED);

    controller* ctl = online_controller();
    if (ctl == nullptr) {
        plat.log(log_level::error, "tx burst: no online controller");
        finish(static_cast<uint32_t>(tx_burst_state::failed), (uint64_t)SRC_LOC(),
               ktime::get_microsecond_stamp() - t0);
        return KURD_t{};
    }
    if (!tx_ready()) {
        plat.log(log_level::error, "tx burst: TX channel not ready");
        finish(static_cast<uint32_t>(tx_burst_state::failed), (uint64_t)SRC_LOC(),
               ktime::get_microsecond_stamp() - t0);
        return KURD_t{};
    }

    uint8_t src_mac[6];
    mac_from_regs(ctl->r32(R::MAC0), ctl->r32(R::MAC4), src_mac);

    // 缓冲容量按「本次最多会用到的块」分配，9K × 255 ≈ 2.3 MiB。
    uint32_t cap_frames = (n < kStressMaxBlock) ? n : kStressMaxBlock;
    if (cap_frames == 0) {
        plat.log(log_level::error, "tx burst: n=0");
        finish(static_cast<uint32_t>(tx_burst_state::failed), (uint64_t)SRC_LOC(),
               ktime::get_microsecond_stamp() - t0);
        return KURD_t{};
    }

    const uint64_t need = static_cast<uint64_t>(cap_frames) *
                          static_cast<uint64_t>(len);
    const dma_buffer buf = plat.dma_alloc(need, 4096);
    if (!buf.valid()) {
        plat.log(log_level::error,
                 "tx burst: dma_alloc(%lu) failed (cap=%u len=%u)",
                 static_cast<unsigned long>(need),
                 static_cast<unsigned>(cap_frames), static_cast<unsigned>(len));
        finish(static_cast<uint32_t>(tx_burst_state::failed), (uint64_t)SRC_LOC(),
               ktime::get_microsecond_stamp() - t0);
        return KURD_t{};
    }

    auto* base = static_cast<uint8_t*>(buf.va);
    for (uint32_t i = 0; i < cap_frames; ++i)
        init_frame(base + static_cast<uint64_t>(i) * len, len,
                   src_mac, g_burst.dst_mac);

    plat.log(log_level::info,
             "tx burst: start id=%u len=%u n=%u merge=%u cap=%u buf=%lu B",
             static_cast<unsigned>(__atomic_load_n(&g_burst.id, __ATOMIC_RELAXED)),
             static_cast<unsigned>(len), static_cast<unsigned>(n),
             merge ? 1u : 0u, static_cast<unsigned>(cap_frames),
             static_cast<unsigned long>(need));

    uint32_t done = 0;
    uint32_t blocks = 0;
    uint32_t remaining = n;
    uint32_t next_progress = kProgressStride;

    while (remaining > 0) {
        const uint16_t free_now = tx_free_slots();
        if (free_now == 0) {
            plat.log(log_level::error,
                     "tx burst: free_slots=0 (stuck) blocks=%u done=%u/%u "
                     "submitted=%lu completed=%lu in_flight=%u",
                     static_cast<unsigned>(blocks), static_cast<unsigned>(done),
                     static_cast<unsigned>(n),
                     static_cast<unsigned long>(tx_current().submitted),
                     static_cast<unsigned long>(tx_current().completed),
                     static_cast<unsigned>(tx_current().in_flight));
            // 有在飞帧：缓冲不释放（DMA 可能还在读）。
            finish(static_cast<uint32_t>(tx_burst_state::failed),
                   (uint64_t)SRC_LOC(), ktime::get_microsecond_stamp() - t0);
            return KURD_t{};
        }

        uint32_t take = (remaining < static_cast<uint32_t>(free_now))
                            ? remaining : static_cast<uint32_t>(free_now);
        if (take > cap_frames)
            take = cap_frames;

        for (uint32_t i = 0; i < take; ++i) {
            uint8_t* f = base + static_cast<uint64_t>(i) * len;
            write_seq(f, done + i + 1u);
            g_items[i].frame = f;
            g_items[i].len = len;
            g_items[i].cookie = &g_cookies[i];
            g_cookies[i].done = 0;
            g_cookies[i].status = 0;
        }

        loc_code_t rc;
        uint32_t posted = 0;
        if (merge) {
            rc = tx_submit_many(plat, g_items, take, &posted);
        } else {
            rc = 0;
            for (uint32_t i = 0; i < take; ++i) {
                if (tx_submit(plat, g_items[i].frame, g_items[i].len,
                              g_items[i].cookie) != 0) {
                    rc = SRC_LOC();
                    break;
                }
                ++posted;
            }
        }
        if (rc != 0) {
            plat.log(log_level::error,
                     "tx burst: submit failed blocks=%u take=%u posted=%u "
                     "done=%u/%u free=%u — 缓冲区保留（可能有在飞帧）",
                     static_cast<unsigned>(blocks + 1),
                     static_cast<unsigned>(take), static_cast<unsigned>(posted),
                     static_cast<unsigned>(done), static_cast<unsigned>(n),
                     static_cast<unsigned>(tx_free_slots()));
            finish(static_cast<uint32_t>(tx_burst_state::failed),
                   (uint64_t)rc, ktime::get_microsecond_stamp() - t0);
            return KURD_t{};
        }

        // 只等块尾：环按序回收，块尾完成 ⇒ 块内全部完成。
        rc = tx_wait(plat, &g_cookies[take - 1u]);
        if (rc != 0) {
            plat.log(log_level::error,
                     "tx burst: wait failed blocks=%u take=%u done=%u/%u "
                     "submitted=%lu completed=%lu in_flight=%u — 缓冲区保留",
                     static_cast<unsigned>(blocks + 1),
                     static_cast<unsigned>(take),
                     static_cast<unsigned>(done), static_cast<unsigned>(n),
                     static_cast<unsigned long>(tx_current().submitted),
                     static_cast<unsigned long>(tx_current().completed),
                     static_cast<unsigned>(tx_current().in_flight));
            finish(static_cast<uint32_t>(tx_burst_state::failed),
                   (uint64_t)rc, ktime::get_microsecond_stamp() - t0);
            return KURD_t{};
        }

        done += take;
        remaining -= take;
        ++blocks;
        __atomic_store_n(&g_burst.done, done, __ATOMIC_RELEASE);
        __atomic_store_n(&g_burst.blocks, blocks, __ATOMIC_RELEASE);

        while (done >= next_progress && next_progress < n) {
            plat.log(log_level::info,
                     "tx burst: progress done=%u/%u blocks=%u",
                     static_cast<unsigned>(done), static_cast<unsigned>(n),
                     static_cast<unsigned>(blocks));
            next_progress += kProgressStride;
        }
    }

    const uint64_t dt_us = ktime::get_microsecond_stamp() - t0;
    const tx_stats st = tx_current();

    // 到这里所有描述符都已回收，缓冲区可以安全归还。
    plat.dma_free(buf);

    plat.log(log_level::info,
             "tx burst: done len=%u n=%u blocks=%u frames=%u/%u "
             "elapsed_ms=%lu fps=%lu merge=%u",
             static_cast<unsigned>(len), static_cast<unsigned>(n),
             static_cast<unsigned>(blocks), static_cast<unsigned>(done),
             static_cast<unsigned>(n),
             static_cast<unsigned long>(dt_us / 1000ull),
             static_cast<unsigned long>(dt_us != 0
                 ? (static_cast<uint64_t>(done) * 1000000ull / dt_us) : 0ull),
             merge ? 1u : 0u);
    plat.log(log_level::info,
             "tx burst: stats submitted=%lu completed=%lu in_flight=%u "
             "full_waits=%lu doorbells=%lu rekicks=%lu not_contig=%lu bad_len=%lu",
             static_cast<unsigned long>(st.submitted),
             static_cast<unsigned long>(st.completed),
             static_cast<unsigned>(st.in_flight),
             static_cast<unsigned long>(st.full_waits),
             static_cast<unsigned long>(st.doorbells),
             static_cast<unsigned long>(st.rekicks),
             static_cast<unsigned long>(st.not_contig),
             static_cast<unsigned long>(st.bad_len));

    finish(static_cast<uint32_t>(tx_burst_state::done), 0, dt_us);
    return KURD_t{};
}

bool job_pending_cb(void*)
{
    return tx_burst_pending();
}

int job_result_cb(void*)
{
    return tx_burst_result();
}

}  // namespace

bool tx_burst_pending()
{
    return phase_of(g_burst) == static_cast<uint32_t>(tx_burst_state::pending);
}

bool tx_burst_thread_alive()
{
    return __atomic_load_n(&g_burst.tid, __ATOMIC_ACQUIRE) != 0;
}

loc_code_t tx_burst_reap(platform& plat)
{
    const uint64_t tid = __atomic_load_n(&g_burst.tid, __ATOMIC_ACQUIRE);
    if (tid == 0)
        return 0;

    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    (void)zombie_observe(tid, &zr);
    if (zr != ZOMBIE_DEAD && zr != ZOMBIE_TID_NOT_FOUND) {
        (void)plat;
        return SRC_LOC();
    }

    (void)release_kthread(tid);
    __atomic_store_n(&g_burst.tid, 0ull, __ATOMIC_RELEASE);
    plat.log(log_level::info, "tx burst: tid=%lu reaped",
             static_cast<unsigned long>(tid));
    return 0;
}

int tx_burst_result()
{
    const uint32_t ph = phase_of(g_burst);
    if (ph == static_cast<uint32_t>(tx_burst_state::failed))
        return -1;
    return 0;
}

tx_burst_snapshot tx_burst_current()
{
    tx_burst_snapshot s{};
    s.state = static_cast<tx_burst_state>(phase_of(g_burst));
    s.id = __atomic_load_n(&g_burst.id, __ATOMIC_RELAXED);
    s.len = __atomic_load_n(&g_burst.len, __ATOMIC_RELAXED);
    s.n = __atomic_load_n(&g_burst.n, __ATOMIC_RELAXED);
    s.done = __atomic_load_n(&g_burst.done, __ATOMIC_RELAXED);
    s.blocks = __atomic_load_n(&g_burst.blocks, __ATOMIC_RELAXED);
    s.merge = static_cast<uint8_t>(
        __atomic_load_n(&g_burst.merge, __ATOMIC_RELAXED));
    for (uint32_t i = 0; i < 6; ++i)
        s.dst_mac[i] = g_burst.dst_mac[i];
    s.rc = __atomic_load_n(&g_burst.rc, __ATOMIC_RELAXED);
    s.elapsed_us = __atomic_load_n(&g_burst.elapsed_us, __ATOMIC_RELAXED);
    s.launched_us = __atomic_load_n(&g_burst.launched_us, __ATOMIC_RELAXED);
    return s;
}

loc_code_t tx_burst_launch(platform& plat, const tx_burst_params& params)
{
    if (params.len < kTxBurstMinLen || params.len > kTxBurstMaxLen ||
        params.n == 0 || params.n > kTxBurstMaxN) {
        plat.log(log_level::error,
                 "tx burst: bad params len=%u n=%u (len %u..%u, n 1..%u)",
                 static_cast<unsigned>(params.len), static_cast<unsigned>(params.n),
                 static_cast<unsigned>(kTxBurstMinLen),
                 static_cast<unsigned>(kTxBurstMaxLen),
                 static_cast<unsigned>(kTxBurstMaxN));
        return SRC_LOC();
    }
    if (tx_burst_pending()) {
        plat.log(log_level::warn, "tx burst: BUSY — previous job still pending");
        return SRC_LOC();
    }
    if (!tx_ready()) {
        plat.log(log_level::error, "tx burst: TX channel not ready (run `r8169 online`)");
        return SRC_LOC();
    }

    // 上一轮失败可能留下 OWN=1 的帧；此时 g_cookies/g_items 仍被 ISR 的
    // owner 指针引用，复用会写坏新作业的凭据。宁可要求先 offline 重置。
    {
        const tx_stats st = tx_current();
        if (st.in_flight != 0) {
            plat.log(log_level::error,
                     "tx burst: %u frame(s) still in flight from a previous run "
                     "— run `r8169 offline` + `r8169 online` first",
                     static_cast<unsigned>(st.in_flight));
            return SRC_LOC();
        }
    }
    if (!msix_armed()) {
        plat.log(log_level::error,
                 "tx burst: MSI-X not armed — no completion interrupt");
        return SRC_LOC();
    }
    if (online_controller() == nullptr) {
        plat.log(log_level::error, "tx burst: no online controller");
        return SRC_LOC();
    }

    // 上一轮可能刚结束、kthread 还在退出：给它一个有界窗口收尸。
    {
        const uint64_t deadline = ktime::get_microsecond_stamp() + kReapBudgetUs;
        for (;;) {
            if (tx_burst_reap(plat) == 0)
                break;
            if (ktime::get_microsecond_stamp() > deadline) {
                plat.log(log_level::error,
                         "tx burst: previous kthread did not exit within %lu us",
                         static_cast<unsigned long>(kReapBudgetUs));
                return SRC_LOC();
            }
            kthread_sleep(kReapPollUs);
        }
    }

    const uint32_t id = ++g_burst_next_id;

    __atomic_store_n(&g_burst.id, id, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.len, params.len, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.n, params.n, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.done, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.blocks, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.merge, params.merge ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.rc, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.launched_us, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_burst.elapsed_us, 0ull, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < 6; ++i)
        g_burst.dst_mac[i] = params.dst_mac[i];

    // phase 先置 pending，再 spawn：顺序引擎在 spawn 成功后绝不会看到 idle。
    store_phase(static_cast<uint32_t>(tx_burst_state::pending));

    kthread_creating_package pkg{};
    pkg.func_raw = reinterpret_cast<uint64_t>(&burst_body);
    pkg.launch_pid = fast_get_processor_id();

    KURD_t kurd{};
    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd)) {
        store_phase(static_cast<uint32_t>(tx_burst_state::idle));
        plat.log(log_level::error, "tx burst: creat_kthread failed");
        return SRC_LOC();
    }

    __atomic_store_n(&g_burst.tid, tid, __ATOMIC_RELEASE);
    (void)kshell_v2_job_reset_wait("r8169");
    plat.log(log_level::info,
             "tx burst: job id=%u spawned tid=%lu len=%u n=%u merge=%u",
             static_cast<unsigned>(id), static_cast<unsigned long>(tid),
             static_cast<unsigned>(params.len), static_cast<unsigned>(params.n),
             params.merge ? 1u : 0u);
    return 0;
}

void tx_burst_register_job()
{
    static const kshell_v2_job_ops ops{
        "r8169", job_pending_cb, job_result_cb, nullptr,
    };
    (void)kshell_v2_job_register(ops);
}

}  // namespace kernel
}  // namespace r8169
