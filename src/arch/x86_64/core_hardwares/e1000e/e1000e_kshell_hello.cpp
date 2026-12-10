/**
 * e1000e_kshell_hello.cpp — `e1000e hello [cycles]`
 *
 * 从 `e1000e_kshell_commands.cpp` 拆出（纯移动，无逻辑变化）。
 *
 * 每轮 = 组 25 B 帧 → `send_frame_async`（1 个描述符）→ `tx_wait_on`（等 DD）
 * → 一条 `tx_hello` 契约行。日志契约要对端 LpVice `spdb-hello-recv` 逐字符
 * 对账，**字段顺序与拼写不能改**。
 *
 * 模块总览与拆分地图见 `e1000e_kshell_internal.hpp`。
 */

#include "e1000e_kshell_internal.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // IMS/IMC 位
#include "log/printk.h"

namespace e1000e_shell {

namespace {


/// H3 `e1000e hello [cycles]`：默认 3 轮（计划 D6），上限 8（命令参数错误而非截断）。
constexpr uint32_t kHelloDefaultCycles = 3;
constexpr uint32_t kHelloMaxCycles     = 8;

// ── H3：hello 帧（25 B 逻辑帧，不含 FCS）────────────────────────────
//
// 契约（计划 §3.3 / §3.5；对端 LpVice `spdb-hello-recv` 逐字符对账）：
//   0..5   ff:ff:ff:ff:ff:ff
//   6..11  RAR0 MAC
//   12..13 0x88 0xB5（大端：先 88 后 B5）
//   14..24 "Hello,World"（11 B，无 NUL）
// H4 不影响 hello：帧长仍固定 25 B，只是共享缓冲从 4 KiB 抬到 16 KiB。
// `TCTL.PSP` 已置位 → 硬件补到 60 B；描述符 `IFCS` → 硬件加 FCS。
// 缓冲区**复用** `ensure_frame_buffer()` 那一块（g_frame_pa），不另开缓存。
constexpr uint16_t kHelloFrameBytes   = 25;
constexpr uint32_t kHelloPayloadBytes = 11;
/// 11 B 正文 + NUL：帧里只拷前 11 字节（契约要求无 NUL），日志用 `%s`。
constexpr char kHelloPayloadText[] = "Hello,World";
static_assert(sizeof(kHelloPayloadText) - 1 == kHelloPayloadBytes,
              "hello payload must be exactly \"Hello,World\" (11 B)");
static_assert(14 + kHelloPayloadBytes == kHelloFrameBytes,
              "hello frame = 14 B header + payload (no FCS)");

bool build_hello_frame(const uint8_t mac[6], uint16_t* len_out)
{
    if (mac == nullptr || len_out == nullptr)
        return false;
    if (!ensure_frame_buffer(kHelloFrameBytes) || g_frame_va == nullptr)
        return false;

    uint8_t* f = g_frame_va;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                          // dst：广播
    for (uint32_t i = 0; i < 6; ++i)
        f[6 + i] = mac[i];                    // src：RAR0
    f[12] = 0x88;                             // ethertype 高字节先写
    f[13] = 0xB5;
    for (uint32_t i = 0; i < kHelloPayloadBytes; ++i)
        f[14 + i] = static_cast<uint8_t>(kHelloPayloadText[i]);

    *len_out = kHelloFrameBytes;
    return true;
}

}  // namespace


/**
 * H3：`e1000e hello` 的作业体（计划 §3.3 / §3.5）。
 *
 * 每轮 = 组 25 B 帧 → `send_frame_async`（1 个描述符）→ `tx_wait_on`（等 DD）
 * → 一条 `tx_hello` 契约行。任一环失败即 failed 收尾：**不重试、不无界等待**
 * （tx_wait_on 本身无超时，重试只会把失败拖得更长）。
 *
 * 日志契约（对端 LpVice `spdb-hello-recv` RE_SENT/RE_READY/RE_CYCLE 逐字符
 * 对账）：字段顺序与拼写不能改；`len` 必须是 25（= 14 + payload），
 * `frames_sent` 每轮恒 1。
 */
KURD_t hello_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const uint32_t cycles = snap.n;

    job_note(klog::level::INFO, "[e1000e] hello_body: enter cycles=%u\n",
             (unsigned)cycles);

    // ① 还没 online 就先走同一条 probe 路径（不另开一套初始化）。
    if (g_dev->phase() != e1000e_device_v1_t::phase_t::tx_ready) {
        const loc_code_t prc = probe_in_job();
        if (prc != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: probe failed phase=%s dev=%04x:%04x\n",
                     phase_name(g_dev->phase()),
                     (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id());
            job_finish(job_kind_t::hello, snap.id, (uint64_t)prc);
            return KURD_t{};
        }
    }

    // ② src MAC：tx_setup 成功时缓存的 RAR0（与 `e1000e phy` 同一解包口径）。
    uint8_t mac[6];
    if (!g_dev->station_mac(mac)) {
        job_note(klog::level::ERROR,
                 "[e1000e] hello: station MAC unavailable (RAR0 not cached, "
                 "phase=%s)\n", phase_name(g_dev->phase()));
        job_finish(job_kind_t::hello, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }
    job_note(klog::level::INFO,
             "[e1000e] controller ready, src MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
             (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
             (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
    // link 只写进日志，**不是** hello 的成败条件（计划 §3.3：没插线不该被
    // 当成驱动 bug；DD 成功而帧不上线由对端抓包判）。
    if (g_dev->link_speed() == 0) {
        job_note(klog::level::INFO,
                 "[e1000e] hello: link state=%s speed=unknown fd=%u\n",
                 link_name(g_dev->link_state()),
                 g_dev->link_full_duplex() ? 1u : 0u);
    } else {
        job_note(klog::level::INFO,
                 "[e1000e] hello: link state=%s speed=%u fd=%u\n",
                 link_name(g_dev->link_state()),
                 (unsigned)g_dev->link_speed(),
                 g_dev->link_full_duplex() ? 1u : 0u);
    }

    // ③ cycles 轮：每轮一帧、一条 sent 行。
    for (uint32_t c = 1; c <= cycles; ++c) {
        uint16_t len = 0;
        if (!build_hello_frame(mac, &len)) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: frame DMA buffer unavailable (cycle %u/%u)\n",
                     (unsigned)c, (unsigned)cycles);
            job_finish(job_kind_t::hello, snap.id, (uint64_t)SRC_LOC());
            return KURD_t{};
        }

        mac_frame_descriptors_t desc{};
        desc.frame_base = g_frame_pa;
        desc.len        = len;

        uint64_t handle = 0;
        const loc_code_t src = g_dev->send_frame_async(&desc, 1, &handle);
        if (src != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: send rejected cycle %u/%u "
                     "(phase=%s free=%u)\n",
                     (unsigned)c, (unsigned)cycles,
                     phase_name(g_dev->phase()),
                     (unsigned)g_dev->tx_free_slots());
            job_finish(job_kind_t::hello, snap.id, (uint64_t)src);
            return KURD_t{};
        }

        const loc_code_t wrc = g_dev->tx_wait_on(handle);
        if (wrc != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: wait failed cycle %u/%u handle=0x%lx "
                     "phase=%s\n",
                     (unsigned)c, (unsigned)cycles, (unsigned long)handle,
                     phase_name(g_dev->phase()));
            job_finish(job_kind_t::hello, snap.id, (uint64_t)wrc);
            return KURD_t{};
        }

        // 契约行：`wait` 返回 0 = 批尾槽 DD 已写回（tx_wait_on 的成功语义）。
        job_note(klog::level::INFO,
                 "[e1000e] tx_hello: sent %uB "
                 "dst=%02x:%02x:%02x:%02x:%02x:%02x "
                 "src=%02x:%02x:%02x:%02x:%02x:%02x ethertype=0x%04x "
                 "payload=\"%s\" (DD observed, frames_sent=1, cycle %u/%u)\n",
                 (unsigned)len,
                 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
                 (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
                 (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5],
                 0x88B5u, kHelloPayloadText,
                 (unsigned)c, (unsigned)cycles);
    }

    job_finish(job_kind_t::hello, snap.id, 0);
    return KURD_t{};
}

/// `e1000e hello [cycles]` —— H3 作业启动器（默认 3，上限 8；超出是参数错误）。
/// 25 B 帧的组帧与发送全部在 worker 里（`hello_body`），命令立即返回。
KURD_t do_hello(const line_t* line, exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] hello: online first\n");
        return fail();
    }

    uint32_t cycles = kHelloDefaultCycles;
    if (line->token_count >= 3) {
        if (!token_u32(line->tokens[2], kHelloMaxCycles, &cycles) || cycles == 0) {
            out.print(klog::level::ERROR,
                      "[e1000e] hello: bad cycles (1..%u)\n",
                      (unsigned)kHelloMaxCycles);
            return fail();
        }
    }

    if (refuse_if_job_busy(out, "hello"))
        return fail();

    uint32_t id = 0;
    if (!job_launch(job_kind_t::hello, hello_body, 0, cycles, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=hello cycles=%u\n",
              (unsigned)id, (unsigned)cycles);
    return KURD_t{};
}

// ════════════════════════════════════════════════════════════════
// kill_test `queue` 场景的三根钩子（Docs/Sched/kthread_kill_draft.md §8.5）
//
// 为什么放在这个文件而不是 command 面：设备句柄 `g_dev` 只活在本目录的私有
// 头里（`e1000e_kshell_internal.hpp` 不进 `src/include/`），调度器侧的
// `sched_kshell_commands.cpp` 不能直接 include。三个函数用 C 链接导出，让
// 调度器只看到「就绪查询 / 羔羊入口 / 放行等待」三件事，不碰设备类型。
//
// 场景语义：羔羊先 mask TXDW 再提交一帧，硬件照常写回 DD 但没人 reclaim，
// `tx_wait_on()` 于是真阻塞在 `block_if_equal_slot` 上——这正是 §6 的
// 「blocked 态到不了调度点」边界。`request_kill` 只置 kill_pending 叫不醒
// 它；killer 随后调 release_tx 放开 IMS.TXDW，latch 住的 ICR.TXDW 立刻投递
// → ISR reclaim → 唤醒 → 羔羊从 tx_wait_on 返回 → 检查点 B 自裁。
//
// 羔羊**绝不 return**：return 会走 kthread_exit 变 zombie，killer 会把它
// 当成「斩杀成功」，掩盖「根本没阻塞成功」。所有失败路径一律原地自旋，
// 让 `e1000e status` 的 wait_blocks 保持 0，能一眼看出场景没跑起来。
// ════════════════════════════════════════════════════════════════

namespace {

namespace regs  = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;

/// 失败路径与「唤醒后退场」共用的死循环。IF=1（默认），时钟抢占会把它送进
/// `sched()` 的检查点 B——即 normal 路径由这里完成自裁。
[[noreturn]] void killtest_spin_forever()
{
    for (;;) asm volatile("pause" ::: "memory");
}

}  // namespace

/// 羔羊能否进入 queue 场景：设备在线且 TX 环可用。
extern "C" bool e1000e_killtest_queue_ready()
{
    return g_dev != nullptr &&
           g_dev->phase() == e1000e_device_v1_t::phase_t::tx_ready;
}

/// 羔羊主体（creat_kthread 的 5×void* 入口约定，参数不用）。
extern "C" void* e1000e_killtest_queue_victim(void*, void*, void*, void*, void*)
{
    if (!e1000e_killtest_queue_ready() || !ensure_frame_buffer(60))
        killtest_spin_forever();

    // ① 先关 TXDW 投递：DD 仍会写回描述符，但没有 ISR 就没有 reclaim，
    //    tx_wait_on 的谓词不会被翻转 → 真阻塞。
    g_dev->write_reg(regs::IMC, cbits::ims::TXDW);
    g_dev->flush_mmio();

    // ② 一帧 60 B（TCTL.PSP 会补到最小帧长），缓冲用全局 pinned DMA，
    //    **不能用羔羊栈**——栈会被 release_kthread 回收。
    mac_frame_descriptors_t d{};
    d.frame_base = g_frame_pa;
    d.len        = 60;

    uint64_t tok = 0;
    if (g_dev->send_frame_async(&d, 1, &tok) != 0)
        killtest_spin_forever();

    // ③ 真阻塞。killer 置 kill_pending 不会叫醒这里；只有 release_tx
    //    放行 TXDW → ISR reclaim 才会返回。
    (void)g_dev->tx_wait_on(tok);

    // ④ 被唤醒（或被 release 放行后提前完成）→ 等时钟抢占送进检查点 B。
    killtest_spin_forever();
    return nullptr;   // 不可达
}

/// 放行被 mask 掉的 TXDW：latch 住的 ICR.TXDW 会立刻投递，ISR 随后 reclaim。
extern "C" void e1000e_killtest_queue_release_tx()
{
    if (g_dev == nullptr)
        return;
    g_dev->write_reg(regs::IMS, cbits::ims::TXDW);
    g_dev->flush_mmio();
}


}  // namespace e1000e_shell
