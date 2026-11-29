/**
 * e1000e_kshell_burst.cpp — `e1000e burst <len> <n>`
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 压的是**环回收**而不是 PHY：槽位泄漏、handle generation 的 ABA、批尾 DD
 * 在高批量下是否漏唤醒。分块契约是「块大小现场由 `tx_free_slots()` 决定」，
 * 不写死常量（写死就等于把 `tx_desc_count` 的推论当契约用）。
 *
 * burst 有**自己的** DMA 区（每帧独立物理地址 + 大端 seq），与 tx / hello 的
 * `g_frame_pa` 互不影响；理由见下方 `g_burst_pa` 的头注。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "ktime.h"                               // get_microsecond_stamp（burst 计时）
#include "log/printk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA
#include "memory/memory_base.h"

namespace e1000e_shell {

namespace {


// ── H3.1 压测参数（计划 §3 H3.1 §4.2）──────────────────────────────
// 这些是**命令参数边界与日志节流**，不是硬件契约：
//   · 硬件契约（`tx_free_slots >= descs_count`）由 device_v1_tx.cpp 执行；
//   · 块大小一律现场由 `tx_free_slots()` 决定，**不在这里写死**。
constexpr uint32_t kBurstDefaultLen     = 64;
constexpr uint32_t kBurstDefaultN       = 1000;
constexpr uint32_t kBurstMaxN           = 4096;
constexpr uint32_t kBurstProgressStride = 256;   // 每累计这么多帧打一条进度
/// 单块的描述符数组容量。正常 take <= tx_desc_count-1（255，free_slots 上界）；
/// 取 256 = tx_desc_count 只是数组兜底，`take` 仍会被 clamp（不改变提交语义）。
constexpr uint32_t kBurstMaxBlock = 256;
/// 单帧最大长度（不含 FCS），与 `e1000e burst` 的命令参数上界一致。
/// H4 起跟随默认 MTU 9000 → 9014（原来 1514）。
constexpr uint32_t kBurstMaxLen   = kMaxFrameLen;

/// burst 专用 DMA 区：每帧独立地址，stride = len，总字节 = 256 × 9014 ≈ 2.2 MiB。
constexpr uint64_t kBurstBufferBytes =
    (uint64_t)kBurstMaxBlock * (uint64_t)kBurstMaxLen;

// ── H3.1.1 burst 专用帧缓冲（每帧独立物理地址）────────────────────────
//
// 为什么不再复用 `g_frame_pa`：H3.1 实机里一批 255 个描述符全指向同一块缓冲，
// 批内帧逐字节相同，对端 pcap 少 1 帧时无法归因到具体帧（报告
// `../real_mechain_test/logs/20261126-2128_pslaptop_h31_burst.md` §3）。
// 这里按 `burst_pa + i * len` 给每帧独立地址，并在 payload 前 4 B 写大端 seq。
// tx / hello 的 `g_frame_pa` 不动，两套缓冲互不影响。
phyaddr_t g_burst_pa = 0;
uint8_t*  g_burst_va = nullptr;
uint64_t  g_burst_bytes = 0;

bool ensure_burst_buffer()
{
    if (g_burst_pa != 0)
        return true;

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    g_burst_pa = FreePagesAllocator::alloc(
        kBurstBufferBytes, params, page_state_t::kernel_pinned, kurd);
    if (g_burst_pa == 0 || g_burst_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        g_burst_pa = 0;
        return false;
    }
    g_burst_va = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(g_burst_pa)));
    g_burst_bytes = kBurstBufferBytes;
    __builtin_memset(g_burst_va, 0, g_burst_bytes);
    return true;
}

/// 写第 `slot` 帧的固定部分：14 B 头 + 偏移 18..len-1 的图案。
/// seq 由调用方按块覆盖（`write_burst_seq`），这样每块只改 4 B。
void init_burst_frame(uint32_t slot, uint32_t len)
{
    uint8_t* f = g_burst_va + (uint64_t)slot * (uint64_t)len;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                         // dst：广播
    f[6] = 0x02; f[7] = 0x00; f[8] = 0x5E;
    f[9] = 0x00; f[10] = 0x53; f[11] = 0x01; // src：本地管理地址
    f[12] = 0x88; f[13] = 0xB5;              // ethertype：与 tx 测试帧一致
    for (uint32_t i = 14; i < len; ++i)
        f[i] = (uint8_t)(0x40 + (i & 0x3F));
}

/// 偏移 14..17 = 大端 32 位 seq（需 len >= 18）。
void write_burst_seq(uint32_t slot, uint32_t len, uint32_t seq)
{
    uint8_t* f = g_burst_va + (uint64_t)slot * (uint64_t)len;
    f[14] = (uint8_t)(seq >> 24);
    f[15] = (uint8_t)(seq >> 16);
    f[16] = (uint8_t)(seq >> 8);
    f[17] = (uint8_t)seq;
}

}  // namespace


/**
 * H3.1：TX 压测作业体（计划 §3 H3.1 §4.1/§4.2）。
 *
 * 压的是**环回收**而不是 PHY：槽位泄漏、handle generation 的 ABA、批尾 DD
 * 在高批量下是否漏唤醒。
 *
 * 分块契约（设计方口径，与 device_v1_tx.cpp 的准入判据同口径）：
 * ```
 * 剩余 = n
 * while 剩余 > 0:
 *     cap  = tx_free_slots()          # 现场值，已扣掉留空槽，不再减 1
 *     if cap == 0: 失败收尾（打印已发数），不忙等、不重试
 *     take = min(剩余, cap)
 *     填 take 个描述符（burst_pa + i*len，每帧独立）→ send_frame_async → tx_wait_on(块尾)
 *     剩余 -= take
 * ```
 * **块大小不写死**：写成常量就等于把 `tx_desc_count` 的推论当契约用。
 * 一次 `send_frame_async` 最多 `tx_desc_count - 1` 是 free_slots 的上界推论，
 * 由驱动检查；这里只按现场可用槽数切块，于是 1000 帧 = 255+255+255+235
 * 四块（256 环）。
 *
 * 帧内容（H3.1.1）：14 B 头与 `e1000e tx` 一致；偏移 14..17 = 大端 32 位 seq，
 * 每轮从 1 开始（块内接续全局帧号）；偏移 18..len-1 保持 `0x40 + (i & 0x3F)`
 * 图案。len < 18 时 seq 放不下，该组降级为不带 seq（日志 `seq=off`）。
 * 每帧物理地址 = `burst_pa + i * len`，**不再让一批描述符指向同一地址**，
 * 便于对端 pcap 逐帧归因（H3.1 实机 1500B 组丢 1 帧无法定位）。
 * 缓冲一次性分配 `kBurstMaxBlock × kBurstMaxLen`（H4 起 ≈2.2 MiB，覆盖 9K
 * 巨帧），与 tx / hello 的 `g_frame_pa` 互不影响。
 *
 * 日志有界（8 KiB 静态环）：每 256 帧一行进度，收尾一行汇总（CI grep 用），
 * 失败一行带 free/剩余；绝不逐帧打印。计时用现成的 ktime 微秒时钟，
 * 不新造全局时间服务。
 */
KURD_t burst_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const uint32_t len = snap.len;
    const uint32_t n   = snap.n;
    // seq 放在 payload 前 4 B（偏移 14..17），len < 18 放不下 → 该组不带 seq。
    const bool seq_on  = (len >= 18);

    job_note(klog::level::INFO, "[e1000e] burst_body: enter len=%u n=%u seq=%s\n",
             (unsigned)len, (unsigned)n, seq_on ? "on" : "off");

    // 与 `e1000e tx` 一致：**不**自己 probe，phase 不对就显式失败收尾。
    if (g_dev->phase() != e1000e_device_v1_t::phase_t::tx_ready) {
        job_note(klog::level::ERROR,
                 "[e1000e] burst: not ready phase=%s dev=%04x:%04x "
                 "(run `e1000e online` first)\n",
                 phase_name(g_dev->phase()),
                 (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id());
        job_finish(job_kind_t::burst, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }

    if (!ensure_burst_buffer()) {
        job_note(klog::level::ERROR,
                 "[e1000e] burst: frame DMA buffer alloc failed len=%u\n",
                 (unsigned)len);
        job_finish(job_kind_t::burst, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }
    for (uint32_t i = 0; i < kBurstMaxBlock; ++i)
        init_burst_frame(i, len);

    static mac_frame_descriptors_t frames[kBurstMaxBlock];

    const uint64_t frames0  = g_dev->stats().frames_completed;
    const uint64_t batches0 = g_dev->stats().batches_completed;
    const uint64_t irqs0    = g_dev->stats().tx_irqs;

    const uint64_t t0_us = ktime::get_microsecond_stamp();
    uint32_t remaining = n;
    uint32_t done      = 0;
    uint32_t blocks    = 0;
    uint32_t next_progress = kBurstProgressStride;

    while (remaining > 0) {
        const uint32_t cap = g_dev->tx_free_slots();   // 已扣留空槽
        if (cap == 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] burst: free_slots=0 (stuck) len=%u done=%u/%u "
                     "blocks=%u phase=%s\n",
                     (unsigned)len, (unsigned)done, (unsigned)n,
                     (unsigned)blocks, phase_name(g_dev->phase()));
            job_finish(job_kind_t::burst, snap.id, (uint64_t)SRC_LOC());
            return KURD_t{};
        }

        uint32_t take = (remaining < cap) ? remaining : cap;
        if (take > kBurstMaxBlock)                     // 数组兜底；正常不会触发
            take = kBurstMaxBlock;

        // 每帧独立物理地址（burst_pa + i*len）；块内 seq 接续全局计数。
        for (uint32_t i = 0; i < take; ++i) {
            frames[i].frame_base = g_burst_pa + (phyaddr_t)((uint64_t)i * (uint64_t)len);
            frames[i].len        = (uint16_t)len;
            if (seq_on)
                write_burst_seq(i, len, done + i + 1);
        }

        uint64_t handle = 0;
        const loc_code_t src = g_dev->send_frame_async(frames, (uint16_t)take, &handle);
        if (src != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] burst: send rejected block=%u take=%u phase=%s "
                     "free=%u remaining=%u done=%u/%u\n",
                     (unsigned)(blocks + 1), (unsigned)take,
                     phase_name(g_dev->phase()),
                     (unsigned)g_dev->tx_free_slots(),
                     (unsigned)remaining, (unsigned)done, (unsigned)n);
            job_finish(job_kind_t::burst, snap.id, (uint64_t)src);
            return KURD_t{};
        }

        const loc_code_t wrc = g_dev->tx_wait_on(handle);
        if (wrc != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] burst: wait failed handle=0x%lx block=%u take=%u "
                     "done=%u/%u phase=%s\n",
                     (unsigned long)handle, (unsigned)(blocks + 1),
                     (unsigned)take, (unsigned)done, (unsigned)n,
                     phase_name(g_dev->phase()));
            job_finish(job_kind_t::burst, snap.id, (uint64_t)wrc);
            return KURD_t{};
        }

        done      += take;
        remaining -= take;
        ++blocks;

        // 有界进度：跨过分段点才打一条（0/<n> 时不打，收尾行会覆盖）。
        while (done >= next_progress && next_progress < n) {
            job_note(klog::level::INFO,
                     "[e1000e] burst: progress n=%u/%u blocks=%u\n",
                     (unsigned)done, (unsigned)n, (unsigned)blocks);
            next_progress += kBurstProgressStride;
        }
    }

    const uint64_t dt_us = ktime::get_microsecond_stamp() - t0_us;
    const uint64_t frames_done   = g_dev->stats().frames_completed - frames0;
    const uint64_t batches_done  = g_dev->stats().batches_completed - batches0;
    const uint64_t irqs         = g_dev->stats().tx_irqs - irqs0;
    const uint64_t elapsed_ms   = dt_us / 1000ull;
    const uint64_t fps = (dt_us != 0) ? (frames_done * 1000000ull / dt_us) : 0ull;

    // CI 契约行：字段顺序/拼写固定，`batches` 用来对账 blocks（应相等）。
    job_note(klog::level::INFO,
             "[e1000e] burst: done len=%u n=%u blocks=%u frames=%lu/%lu "
             "irqs=%lu elapsed_ms=%lu fps=%lu\n",
             (unsigned)len, (unsigned)n, (unsigned)blocks,
             (unsigned long)frames_done, (unsigned long)n,
             (unsigned long)irqs, (unsigned long)elapsed_ms,
             (unsigned long)fps);
    job_note(klog::level::INFO,
             "[e1000e] burst: batches=%lu/%lu reclaimed=%lu free_slots=%u\n",
             (unsigned long)batches_done, (unsigned long)blocks,
             (unsigned long)g_dev->stats().reclaimed_slots,
             (unsigned)g_dev->tx_free_slots());
    if (seq_on)
        job_note(klog::level::INFO,
                 "[e1000e] burst: seq=1..%u stride=%u\n",
                 (unsigned)n, (unsigned)len);
    else
        job_note(klog::level::INFO,
                 "[e1000e] burst: seq=off stride=%u\n",
                 (unsigned)len);

    job_finish(job_kind_t::burst, snap.id, 0);
    return KURD_t{};
}

/// `e1000e burst <len> <n>` —— H3.1 压测作业启动器。
/// 默认 len=64 / n=1000；len 14..9014（H4 巨帧），n 1..4096
/// （kTxCaseMaxFrames 只给 tx/txhold，压测有独立上限）。
/// 命令只校验参数并起 worker，立即返回。
KURD_t do_burst(const line_t* line, exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] burst: online first\n");
        return fail();
    }

    uint32_t len = kBurstDefaultLen;
    uint32_t n   = kBurstDefaultN;
    if (line->token_count >= 3 &&
        (!token_u32(line->tokens[2], kMaxFrameLen, &len) || len < 14)) {
        len = 0;
    }
    if (line->token_count >= 4 &&
        (!token_u32(line->tokens[3], kBurstMaxN, &n) || n == 0)) {
        n = 0;
    }
    if (len < 14 || len > kMaxFrameLen || n == 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] burst: bad args (len 14..%u, n 1..%u)\n",
                  (unsigned)kMaxFrameLen, (unsigned)kBurstMaxN);
        return fail();
    }

    if (refuse_if_job_busy(out, "burst"))
        return fail();

    uint32_t id = 0;
    if (!job_launch(job_kind_t::burst, burst_body, len, n, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=burst len=%u n=%u\n",
              (unsigned)id, (unsigned)len, (unsigned)n);
    return KURD_t{};
}


}  // namespace e1000e_shell
