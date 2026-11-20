// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel dump must be compiled with R8169_KERNEL_LAYER"
#endif

/**
 * r8169_kernel_dump.cpp — kshell 全量内存转储（M2c）
 *
 * 分工：
 *   · 引擎 `src/utils/spdb_memdump.cpp`：单线程状态机（probe/meta/data/end），
 *     三世界共用，不碰寄存器/中断；
 *   · 本文件：kernel.elf 的 `spdb_md_platform` 实现 + 线程生命周期。
 *
 * TX：`tx_submit`（零拷贝、立即返回）+ `tx_wait`（ISR 唤醒）。
 *     引擎负责流水（先提交整 burst 再等），本文件只按 slot 存 cookie。
 * RX：ACK/DONE 都是 ≤64 B 的控制帧，从 L2 事件环里按自己的 cursor 取；
 *     L2 的唯一生产者仍是 rx_worker。
 * 时间：ktime；日志：走 kernel_platform（切片不在时落 printk）。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_dump.h"

#include <stdarg.h>

#include <arch/x86_64/cpuid_intel.h>      /* fast_get_x2apic_id */
#include "ktime.h"
#include "log/vprintkv2.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/task.h"
#include "boot/panic_v2.h"
#include "abi/panic_v2.h"
#include "KImage_Introspection.h"         /* g_kernel_identity / kernel_identity_known */
#include "memory/memory_base.h"
#include "arch/x86_64/mem_init.h"         /* Kspace_phyaddr_access_window */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_l2.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_msix.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_isr.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "memory/AddresSpace.h"           /* kernel_va_to_phys_contiguous */
#include "util/spdb_memdump.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace r8169 {
namespace kernel {

namespace {

constexpr uint64_t kDumpReapBudgetUs = 2000ull * 1000ull;
constexpr uint64_t kDumpReapPollUs = 1000ull;
constexpr uint32_t kDumpSlots = spdb_md_ctrl_slot + 1;   // N 数据 + 1 控制

uint64_t g_tid = 0;
tx_cookie g_cookie[kDumpSlots];

// 线程内使用的请求参数（spawn 前由命令线程填好）。
uint64_t g_dump_limit_bytes = 0;
uint32_t g_dump_l2_propose = 0;   ///< 提议的数据帧 L2 载荷（命令层已校验）
uint64_t g_l2_cursor = 0;

// ── 合并发送路径（`r8169 dump mem --merge`，2026-11-10 设计方「合并流派」）──
//
// 引擎的契约写在 `util/spdb_memdump.h` 头注里：TX 分 `tx_post`（非阻塞提交）
// 与 `tx_wait`（等完成）两步，**先提交整 burst、再按序等完成**（流水是 1 Gbps
// 空转率的关键）。平台因此可以在两次回调之间攒帧：`tx_post` 只登记，
// 等到第一次 `tx_wait`（= 引擎把这批都提交完了）再一次性交给
// `tx_submit_many()` —— 整批只敲一次门铃。
//
// 不开 `--merge` 时这段完全不参与：`tx_post_cb` 直接 `tx_submit`，行为与
// 旧版逐位相同。同一个镜像里两条路径并存，A/B 只看这一个开关。
bool g_dump_merge = false;

struct pending_frame {
    const void* frame;
    uint32_t    len;
    uint32_t    slot;
};
pending_frame g_pending[kDumpSlots];
uint32_t      g_pending_n = 0;

/// 把攒下的帧一次交给 TX 通道（整批一个门铃）。没有攒下帧时是空操作。
///
/// @return 0 = 全部交出；非 0 = 有帧交不出去（`tx_submit_many` 已打失败点）
int flush_pending()
{
    if (g_pending_n == 0)
        return 0;

    tx_batch_item items[kDumpSlots];
    for (uint32_t i = 0; i < g_pending_n; ++i) {
        items[i].frame  = g_pending[i].frame;
        items[i].len    = g_pending[i].len;
        items[i].cookie = &g_cookie[g_pending[i].slot];
    }
    const uint32_t n = g_pending_n;
    g_pending_n = 0;   // 先清再交：`tx_submit_many` 里可能阻塞，重入不能重交

    uint32_t posted = 0;
    const loc_code_t rc = tx_submit_many(active_platform(), items, n, &posted);
    if (rc != 0) {
        active_platform().log(log_level::error,
                              "dump: batch post 失败（%u/%u 帧已交出，"
                              "剩下的不提交、由 ISR 收割已交出的）",
                              static_cast<unsigned>(posted),
                              static_cast<unsigned>(n));
        return -1;
    }
    return 0;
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

// ── 平台回调 ────────────────────────────────────────────────────────

/// 定义在文件后段（tally 采样器）；`tx_post_cb` 要在这里调用它。
void tally_sample(bool force);

int tx_post_cb(void*, const void* frame, uint32_t len, uint32_t slot)
{
    // tally 采样挂在这里而不是引擎进度行上：进度行只在「一个 burst + 补洞
    // 都成功」之后才打，引擎一卡就断流，而那正是最该采样的窗口。
    // `tx_post` 每提交一帧都会走，墙钟 1 秒闸门保证稳定 1 Hz。
    tally_sample(false);

    if (slot >= kDumpSlots)
        return -1;

    if (!g_dump_merge)
        return tx_submit(active_platform(), frame, len, &g_cookie[slot]) == 0 ? 0 : -1;

    // 攒批：帧先不交给硬件，等第一次 `tx_wait`（= 引擎把整 burst 提交完了）再一起交。
    //
    // 两道兜底，都是"契约被破坏时别静默丢帧"：
    //   · 同一 slot 再次出现 = 引擎没等上一批就又提交了 → 先把上一批交出去，
    //     否则第一帧会被覆盖、永远发不出去；
    //   · 攒满 = 一批超过了 TX 通道的 slot 数 → 同样先交。
    bool conflict = false;
    for (uint32_t i = 0; i < g_pending_n; ++i) {
        if (g_pending[i].slot == slot) {
            conflict = true;
            break;
        }
    }
    if ((conflict || g_pending_n >= kDumpSlots) && flush_pending() != 0)
        return -1;

    g_pending[g_pending_n].frame = frame;
    g_pending[g_pending_n].len = len;
    g_pending[g_pending_n].slot = slot;
    ++g_pending_n;
    return 0;
}

int tx_wait_cb(void*, uint32_t slot, uint32_t)
{
    if (slot >= kDumpSlots)
        return -1;
    // 合并路径：引擎"先整批提交、再按序等"，所以**第一次 wait 就是"这批提交
    // 完了"的信号** —— 在这里把攒下的帧一次交出去（整批一个门铃）。
    if (g_dump_merge && flush_pending() != 0)
        return -1;
    return tx_wait(active_platform(), &g_cookie[slot]) == 0 ? 0 : -1;
}

/**
 * 从 L2 事件环里收一帧 SpDB 控制帧。
 *
 * 只看快照里已有的字节（控制帧 ≤64 B，正好是 kL2HeadBytes）；更长的帧
 * 不是本协议的控制帧，直接跳过。cursor 是线程私有的。
 */
int rx_poll_cb(void*, uint8_t* buf, uint32_t cap, uint32_t timeout_us,
               uint32_t* out_len)
{
    r8169_board* b = board();
    if (b == nullptr || buf == nullptr || out_len == nullptr)
        return -1;

    uint64_t& cursor = g_l2_cursor;   // 单线程 dump，文件内静态即可
    const uint64_t deadline = ktime::get_microsecond_stamp() + timeout_us;

    for (;;) {
        rx_l2_event evs[8];
        for (;;) {
            const l2_read_result rr = l2_read_batch(b->l2, cursor, evs, 8);
            if (rr.n == 0)
                break;
            for (uint32_t i = 0; i < rr.n; ++i) {
                const rx_l2_event& ev = evs[i];
                if (ev.ethertype != 0x88B5)
                    continue;
                if (ev.len < 14 + sizeof(spdb::md::hdr) || ev.len > kL2HeadBytes)
                    continue;
                const auto* h = reinterpret_cast<const spdb::md::hdr*>(
                    ev.head + 14);
                if (h->magic != spdb::md::kMagic ||
                    h->stream != spdb::md::kStream)
                    continue;
                uint32_t n = ev.len;
                if (n > cap)
                    n = cap;
                for (uint32_t k = 0; k < n; ++k)
                    buf[k] = ev.head[k];
                *out_len = n;
                return 0;
            }
        }

        if (ktime::get_microsecond_stamp() >= deadline)
            return -1;
        kthread_sleep(100);   // 100 us：控制帧频率是"每 burst 一帧"
    }
}

uint64_t now_us_cb(void*) { return ktime::get_microsecond_stamp(); }

// ── 引擎线程日志环 ──────────────────────────────────────────────────
// 为什么需要它：`kernel_platform::log` 只有在**命令上下文**里才有 sink
// （`sink_scope` 在命令返回时 `rebind_sink(nullptr)`）。dump 线程里打的日志
// 落到全局环（`klog::printk`），而 kshell 日志卷只 drain 会话环 —— 于是引擎
// 每秒的进度行到不了日志文件（M2c 复跑实证：`dump: spawned` 在，`memdump: ...`
// 全丢）。这里自带一个文本环，`r8169 dump log` 在命令上下文吐出来，
// 行才真正落盘，且 dump 线程卡死时环里留下的最后几行就是现场。
//
// 容量 160 B × 2048 行 ≈ 320 KiB BSS。逐秒现在是 3 行（`memdump:` + `tx|` +
// `tally|`），约 11 分钟覆盖，比全量转储的 ~9 分钟留出余量；多出来的那行
// `tally|` 是欠载计数器，16 位必须每秒采，不能稀释成"每 5 秒一行"。
constexpr uint32_t kLogLineBytes = 160;
constexpr uint32_t kLogRingLines = 2048;
char g_log_ring[kLogRingLines][kLogLineBytes];
volatile uint64_t g_log_head = 0;   // 已写入行数（单调；读侧据此推窗口）
uint64_t g_log_read = 0;            // `dump log` 的读游标（只在命令上下文动）

void log_ring_push(const char* s, uint32_t n)
{
    if (n >= kLogLineBytes)
        n = kLogLineBytes - 1u;
    const uint64_t head = __atomic_load_n(&g_log_head, __ATOMIC_RELAXED);
    char* dst = g_log_ring[head % kLogRingLines];
    for (uint32_t i = 0; i < n; ++i) dst[i] = s[i];
    for (uint32_t i = n; i < kLogLineBytes; ++i) dst[i] = '\0';
    __atomic_store_n(&g_log_head, head + 1ull, __ATOMIC_RELEASE);
}

/// 把一行格式化后压进文本环（不落 platform.log）。
void log_ring_printf(const char* fmt, ...)
{
    char tmp[192];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed =
        klog::vprintkv2(fmt, ap, tmp, static_cast<uint32_t>(sizeof(tmp)));
    va_end(ap);
    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= sizeof(tmp))
        n = sizeof(tmp) - 1u;
    tmp[n] = '\0';
    log_ring_push(tmp, n);
}

/// 纯格式化到调用方缓冲（不碰日志环）—— 给命令层即时回显用。
uint32_t format_into(char* buf, uint32_t cap, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, buf, cap);
    va_end(ap);
    return static_cast<uint32_t>(packed & 0xFFFFFFFFull);
}

// ── tally 计数器采样（DTCCR）────────────────────────────────────────
//
// 为什么要它：`TxUndrn` 是这颗芯片唯一署名 "underrun" 的观测面
// （8168B 寄存器手册 §2.2："Tx underrun and discard packets"）。TX 描述符
// 没有错误状态位，ISR 的 TER 只报 excessive collisions（全双工不会置位），
// 所以"帧在线上坏掉"在发送侧只剩这一个窗口可看。
//
// **只读 TxUndrn 是不诚实的**：它天然可以是 0，而 0 有两种完全不同的含义
// ——"真的没欠载"和"根本没读到"。所以同一次 dump 必须把 `TxOk` 一起读出来
// 当证人：`TxOk` 要跟着 `tx submitted` 涨，否则这条 DMA 通路就是坏的，
// `undrn=0` 不能当结论。首采还会把前 16 B 原始字节打出来，布局不对时一眼
// 能看穿（8168H 沿用 8168B 的 13 项布局是**推断**，不是手册保证）。
//
// 采样时刻必须与引擎进度解耦：引擎一进 `fill_holes` 就不再打进度行，而那
// 正是要采样的那几十秒（2026-11-20 的 4K 轮：3 个采样点全落在数据开跑
// 之前的同一毫秒里）。所以采样挂在 `tx_post`（每提交一帧都会走）上，用
// **墙钟** 1 秒闸门；另外在 `dump stats` 与引擎返回前各强制采一次。
//
// 并发：dump 线程与 kshell（`dump stats`）可能同时进来 → 忙标志串行化，
// 抢不到就跳过本次。宁可少一个采样点，也不要两个写者同时改 DTCCR。
//
// `CounterDump`(bit3) 是非破坏性快照；清零是 `CounterReset`(bit0)，这里不用。
constexpr uint64_t kTallySampleIntervalUs = 1000ull * 1000ull;
constexpr uint64_t kTallyDumpTimeoutUs = 10ull * 1000ull;

alignas(64) uint8_t g_tally[D::TallyBytes];   // CntrAddr 要求 64 B 对齐
uint64_t g_tally_pa = 0;
bool     g_tally_pa_ok = false;
bool     g_tally_baselined = false;   ///< 是否已取过基线（首次只取基线不算增量）
bool     g_tally_raw_done = false;    ///< 原始字节是否已打（只打一次）
bool     g_tally_skip_warned = false;
bool     g_tally_fail_warned = false;
bool     g_tally_suspect_warned = false;
uint16_t g_undrn_prev = 0;
uint64_t g_undrn_total = 0;
uint64_t g_tally_next_us = 0;
volatile uint32_t g_tally_busy = 0;   ///< 采样互斥（dump 线程 vs kshell）

struct tally_snapshot {
    uint64_t txok;
    uint64_t txer;
    uint16_t txabt;
    uint16_t undrn;
};

inline uint16_t rd_le16(const uint8_t* p)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rd_le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t rd_le64(const uint8_t* p)
{
    return static_cast<uint64_t>(rd_le32(p)) |
           (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
}

/// 触发一次 DTCCR dump 并把四个字段解出来。不做节流、不打印、不判死。
///
/// 调用点保证：RxEnb=1（tally dump 要求接收器使能，见 Linux
/// `rtl8169_update_counters` 的注释）、已持有 `g_tally_busy`。
bool tally_dump_once(controller* ctl, tally_snapshot* out)
{
    if (!g_tally_pa_ok) {
        // BSS 里 64 B 对齐的 64 B 对象必然落在一页之内 → 物理连续。
        if (!kernel_va_to_phys_contiguous(reinterpret_cast<vaddr_t>(g_tally),
                                          D::TallyBytes, &g_tally_pa))
            return false;
        g_tally_pa_ok = true;
    }

    // 每次重写地址，顺序照抄 Linux `rtl8169_do_counters()`：
    // High → PCI commit → Low(地址) → Low(地址|命令)。
    ctl->w32(R::CounterAddrHigh, static_cast<uint32_t>(g_tally_pa >> 32));
    (void)ctl->r8(R::ChipCmd);   // PCI commit（rtl_pci_commit）
    ctl->w32(R::CounterAddrLow, static_cast<uint32_t>(g_tally_pa));
    ctl->w32(R::CounterAddrLow,
             static_cast<uint32_t>(g_tally_pa) | D::CounterDump);

    // 等 CounterDump 自清（Linux `rtl_counters_cond` 同一判据）。
    const uint64_t deadline = ktime::get_microsecond_stamp() + kTallyDumpTimeoutUs;
    while ((ctl->r32(R::CounterAddrLow) &
            (D::CounterReset | D::CounterDump)) != 0) {
        if (ktime::get_microsecond_stamp() >= deadline)
            return false;
    }

    out->txok = rd_le64(&g_tally[D::TallyTxOkOffset]);
    out->txer = rd_le64(&g_tally[D::TallyTxErrorOffset]);
    out->txabt = rd_le16(&g_tally[D::TallyTxAbortOffset]);
    out->undrn = rd_le16(&g_tally[D::TallyTxUnderrunOffset]);
    return true;
}

/// 一次采集的结果。`busy` 是并发退让，不算故障；其余三种都要报出来，
/// 因为它们区分的是"没采到"的不同原因 —— 混成一个 false 就没法诊断。
enum class tally_rc : uint8_t {
    ok = 0,
    busy,      ///< 另一个上下文正在采（dump 线程 vs kshell），本次让路
    no_dev,    ///< 控制器不在（offline / 未 online）
    rx_off,    ///< RxEnb=0：tally dump 在这个状态下读不出来（Linux 同款限制）
    timeout,   ///< CounterDump 没有自清
};

/// 采集一次（含基线与 16 位回绕展开）。不打印。
tally_rc tally_acquire(tally_snapshot* s, uint16_t* delta)
{
    if (__atomic_exchange_n(&g_tally_busy, 1u, __ATOMIC_ACQUIRE) != 0)
        return tally_rc::busy;

    tally_rc rc = tally_rc::no_dev;
    controller* ctl = online_controller();
    if (ctl != nullptr) {
        const uint8_t chip = ctl->r8(R::ChipCmd);
        if ((chip & D::CmdRxEnb) == 0 || chip == 0xFFu) {
            rc = tally_rc::rx_off;
        } else if (!tally_dump_once(ctl, s)) {
            rc = tally_rc::timeout;
        } else {
            if (!g_tally_baselined) {
                // 首次只取基线：计数器是**开机以来**累计的，把历史值算进来
                // 没有意义。
                g_tally_baselined = true;
                g_undrn_prev = s->undrn;
            }
            *delta = static_cast<uint16_t>(s->undrn - g_undrn_prev);
            g_undrn_prev = s->undrn;
            g_undrn_total += *delta;
            rc = tally_rc::ok;
        }
    }

    __atomic_store_n(&g_tally_busy, 0u, __ATOMIC_RELEASE);
    return rc;
}

/// 采样一次并打到日志环。`force` = 跳过 1 秒闸门（引擎退出 / 命令层强制）。
///
/// 输出（首采多一行原始字节，用于核对 8168H 的 tally 布局）：
///   tally| raw 0x........ 0x........ 0x........ 0x........
///   tally| ok=<TxOk> er=<TxER> abt=<TxAbt> undrn=<会话累计> d=<本秒>
///
/// 自证：`ok` 必须跟着提交数涨。`ok==0 && sub>0` 会额外打一条 SUSPECT ——
/// 意思是这条 DMA 通路根本没读到东西，此时 undrn 的任何值都不可用。
void tally_sample(bool force)
{
    const uint64_t now = ktime::get_microsecond_stamp();
    if (!force && now < g_tally_next_us)
        return;
    g_tally_next_us = now + kTallySampleIntervalUs;

    tally_snapshot s{};
    uint16_t d = 0;
    const tally_rc rc = tally_acquire(&s, &d);
    if (rc == tally_rc::busy)
        return;

    if (rc != tally_rc::ok) {
        // 每种原因只报一次，避免每秒刷屏；`busy` 不算故障，不报。
        if (rc == tally_rc::rx_off && !g_tally_skip_warned) {
            g_tally_skip_warned = true;
            log_ring_printf("tally| skipped: rx disabled — tally dump 读不出");
        } else if (rc != tally_rc::rx_off && !g_tally_fail_warned) {
            g_tally_fail_warned = true;
            log_ring_printf("tally| dump failed (%s) — 读数不可用",
                            (rc == tally_rc::no_dev) ? "no controller"
                                                     : "counter dump timeout");
        }
        return;
    }

    if (!g_tally_raw_done) {
        g_tally_raw_done = true;
        log_ring_printf("tally| raw 0x%08x 0x%08x 0x%08x 0x%08x",
                        static_cast<unsigned>(rd_le32(&g_tally[0])),
                        static_cast<unsigned>(rd_le32(&g_tally[4])),
                        static_cast<unsigned>(rd_le32(&g_tally[8])),
                        static_cast<unsigned>(rd_le32(&g_tally[12])));
    }

    log_ring_printf("tally| ok=%lu er=%lu abt=%lu undrn=%lu d=%lu",
                    static_cast<unsigned long>(s.txok),
                    static_cast<unsigned long>(s.txer),
                    static_cast<unsigned long>(s.txabt),
                    static_cast<unsigned long>(g_undrn_total),
                    static_cast<unsigned long>(d));

    // 自证：通路活着的话 TxOk 一定跟着提交数走。
    const uint64_t sub = tx_current().submitted;
    if (s.txok == 0 && sub != 0 && !g_tally_suspect_warned) {
        g_tally_suspect_warned = true;
        log_ring_printf("tally| SUSPECT ok=0 而 sub=%lu — dump 通路没读到东西",
                        static_cast<unsigned long>(sub));
    }
}

void log_cb(void*, const char* fmt, ...)
{
    char tmp[192];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed =
        klog::vprintkv2(fmt, ap, tmp, static_cast<uint32_t>(sizeof(tmp)));
    va_end(ap);
    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= sizeof(tmp))
        n = sizeof(tmp) - 1u;
    tmp[n] = '\0';
    log_ring_push(tmp, n);
    active_platform().log(log_level::info, "%s", tmp);

    // 引擎的逐秒行后面再跟一行 TX/ISR 快照：把「发出去的」和「芯片报的」
    // 对齐到同一秒。判据：
    //   · sub/cmp 同步增长、fl 很小   → 提交侧没积压（帧确实交给 MAC 了）；
    //   · full 涨得快                 → 环满，引擎被自己的描述符挡住；
    //   · err / st 的 TxDescUnavail   → 芯片报了发送侧异常；
    //   · pa 落在 >4 GB               → 描述符地址超出 32 位（DAC 没开就会
    //                                   读错内存，表现为对面 CRC 错 + 静默丢帧）。
    // 只对「每秒的 memdump: t=… 行」跟一条快照；同秒里的
    // `memdump: timing …`（墙钟分解）不再重复触发一次。
    if (tmp[0] == 'm' && tmp[1] == 'e' && tmp[9] == 't' && tmp[10] == '=') {
        const tx_stats ts = tx_current();
        const isr_stats& is = isr_current();
        log_ring_printf("tx| sub=%lu cmp=%lu fl=%lu full=%lu dbell=%lu "
                        "rekick=%lu ncontig=%lu badlen=%lu pa=0x%lx | isr irq=%lu "
                        "tx=%lu err=%lu oth=%lu stray=%lu st=0x%04x",
                        (unsigned long)ts.submitted,
                        (unsigned long)ts.completed, (unsigned long)ts.in_flight,
                        (unsigned long)ts.full_waits,
                        (unsigned long)ts.doorbells,
                        (unsigned long)ts.rekicks,
                        (unsigned long)ts.not_contig,
                        (unsigned long)ts.bad_len,
                        (unsigned long)ts.last_pa,
                        (unsigned long)is.irqs, (unsigned long)is.tx,
                        (unsigned long)is.tx_err, (unsigned long)is.other,
                        (unsigned long)is.stray,
                        static_cast<unsigned>(is.last_status));

        // 中断体的墙钟：`平均` 才是判据。若平均 ≈ 每帧耗时的量级（几百 µs），
        // 那 3,300 次/秒就把一个核吃满，提交/等待再怎么改都没用，方向必须是
        // 「让 ISR 变短」；若只有几微秒，中断无罪，继续查 checkpoint 往返。
        const uint64_t entries = is.us_entries;
        log_ring_printf("isr| n=%lu avg=%luus max=%luus",
                        (unsigned long)entries,
                        (unsigned long)((entries != 0) ? is.us_total / entries : 0),
                        (unsigned long)is.us_max);
    }
}

spdb_md_platform make_platform()
{
    spdb_md_platform p{};
    p.ctx = nullptr;
    p.tx_post = &tx_post_cb;
    p.tx_wait = &tx_wait_cb;
    p.rx_poll = &rx_poll_cb;
    p.now_us = &now_us_cb;
    p.log = &log_cb;
    return p;
}

KURD_t dump_entry(void*)
{
    r8169_board* b = board();
    kernel_platform& plat = active_platform();
    if (b == nullptr) {
        plat.log(log_level::error, "dump: board gone");
        return KURD_t{};
    }

    if (phymem_segments == nullptr || phymem_segments_count == 0) {
        plat.log(log_level::error, "dump: no pure memory view");
        b->dump.last_err =
            static_cast<uint64_t>(spdb::md::status::bad_state);
        b->dump.phase = static_cast<uint64_t>(spdb_md_phase::failed);
        return KURD_t{};
    }

    // 元数据静态部分：与 vmcore note 同源（init 交接的 bbs）。
    SparrowOS_note_struct_t note{};
    note.executor_x2apic_id = fast_get_x2apic_id();
    if (const panic_bbs_t* bbs = panic_v2_bbs()) {
        note.logical_processor_count = bbs->logical_processor_count;
        note.GS_complex_base = bbs->GS_complex_base;
        for (uint32_t i = 0; i < 4; ++i)
            note.kintervals[i] = bbs->kimg_4_sges[i];
        note.kernel_id = bbs->kernel_id;   // v2：身份原样搬，不重算
    }
    // bbs 里没有（老 init / 资产缺失）时退到 kernel 自己 `.bss` 的那一份：
    // 两者本来就是同一份资产，这里只是"别因为一次交接失败就把身份丢掉"。
    if (!kernel_identity_is_usable(&note.kernel_id) && kernel_identity_known())
        note.kernel_id = g_kernel_identity;

    // "身份字段存在过"的活体证据：dump 前留一行（网络 dump 没有串口旁证，
    // 日志就是唯一的地方）。
    {
        char hex[2 * KERNEL_BUILD_ID_MAX + 1];
        static const char k_digits[] = "0123456789abcdef";
        const uint32_t n = (note.kernel_id.build_id_len > KERNEL_BUILD_ID_MAX)
                               ? KERNEL_BUILD_ID_MAX
                               : note.kernel_id.build_id_len;
        for (uint32_t i = 0; i < n; ++i) {
            hex[2 * i]     = k_digits[(note.kernel_id.build_id[i] >> 4) & 0xF];
            hex[2 * i + 1] = k_digits[note.kernel_id.build_id[i] & 0xF];
        }
        hex[2 * n] = '\0';
        plat.log(log_level::info,
                 "dump: note v2 identity build_id=%s segs=%u/4 usable=%s",
                 (n != 0) ? hex : "(none)",
                 (unsigned)__builtin_popcount(note.kernel_id.seg_hash_mask),
                 kernel_identity_is_usable(&note.kernel_id) ? "yes" : "NO");
    }

    spdb_md_request req{};
    req.segs = phymem_segments;
    req.segs_count = phymem_segments_count;
    req.note = &note;
    req.window_vbase = Kspace_phyaddr_access_window.vbase();
    req.window_bytes = Kspace_phyaddr_access_window.byte_cnt();
    for (uint32_t i = 0; i < 6; ++i)
        req.dst_mac[i] = b->dump_dst_mac[i];
    controller* ctl = online_controller();
    if (ctl != nullptr)
        mac_from_regs(ctl->r32(R::MAC0), ctl->r32(R::MAC4), req.src_mac);
    req.session = 0;   // 引擎用 now_us 生成
    req.burst = b->dump_burst;
    req.limit_bytes = 0;   // 由 dump_start 写进 dump 的 bytes 预算（见下）
    req.l2_propose = g_dump_l2_propose;
    req.stop = &b->dump_stop;

    // limit 通过一个静态变量传进来（spawn 参数只有 8 字节）。
    req.limit_bytes = g_dump_limit_bytes;

    spdb_md_platform pf = make_platform();
    const int rc = spdb_memdump_run(&pf, &req, &b->dump);

    b->dump.last_err = static_cast<uint64_t>(rc);
    b->dump.phase = static_cast<uint64_t>(
        (rc == 0) ? spdb_md_phase::done : spdb_md_phase::failed);
    plat.log(rc == 0 ? log_level::info : log_level::error,
             "dump: thread done rc=%d err=%lu session=0x%lx",
             rc, static_cast<unsigned long>(b->dump.last_err),
             static_cast<unsigned long>(b->dump.session));

    // 收尾强制采一次：引擎一失败就不再走 tx_post，逐秒采样也跟着停，
    // 而"这一轮欠载了多少"正是跑完之后最需要的那个数。
    tally_sample(true);
    return KURD_t{};
}

bool reap_finished(kernel_platform& plat)
{
    if (g_tid == 0)
        return true;
    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    (void)zombie_observe(g_tid, &zr);
    if (zr != ZOMBIE_DEAD && zr != ZOMBIE_TID_NOT_FOUND)
        return false;
    (void)release_kthread(g_tid);
    plat.log(log_level::info, "dump: tid=%lu reaped", (unsigned long)g_tid);
    g_tid = 0;
    r8169_board* b = board();
    if (b != nullptr)
        b->dump_tid = 0;
    return true;
}

}  // namespace

uint32_t dump_log_drain(void (*fn)(void* ctx, const char* line), void* ctx,
                        uint32_t* skipped)
{
    if (skipped != nullptr)
        *skipped = 0;
    if (fn == nullptr)
        return 0;
    const uint64_t head = __atomic_load_n(&g_log_head, __ATOMIC_ACQUIRE);
    uint64_t from = g_log_read;
    const uint64_t oldest = (head > kLogRingLines) ? (head - kLogRingLines) : 0;
    if (from > head)
        from = head;                       // 环被 `dump mem` reset 过
    if (from < oldest) {
        if (skipped != nullptr)            // 环被覆盖：这几行永远拿不到了
            *skipped = static_cast<uint32_t>(oldest - from);
        from = oldest;
    }
    for (uint64_t i = from; i < head; ++i)
        fn(ctx, &g_log_ring[i % kLogRingLines][0]);
    g_log_read = head;
    return static_cast<uint32_t>(head - from);
}

void dump_log_reset()
{
    __atomic_store_n(&g_log_head, 0ull, __ATOMIC_RELEASE);
    g_log_read = 0;
}

bool dump_active() { return g_tid != 0; }

/// 立即采一次 tally 计数器并格式化到调用方缓冲（供 `r8169 dump stats`）。
///
/// 为什么要"随时可采"：引擎卡死/失败之后，逐秒采样也跟着停；而"这一轮到底
/// 欠载了多少次"偏偏是跑完之后最想知道的那一个数。计数器是非破坏性的，
/// 命令层读一次不影响后续采样。
///
/// @return 写入长度（不含 NUL）；0 = 没采到，`buf` 里有原因说明。
uint32_t dump_tally_report(char* buf, uint32_t cap)
{
    if (buf == nullptr || cap < 64)
        return 0;

    tally_snapshot s{};
    uint16_t d = 0;
    const tally_rc rc = tally_acquire(&s, &d);
    if (rc != tally_rc::ok) {
        const char* why = "unknown";
        switch (rc) {
        case tally_rc::busy:    why = "busy（另一个上下文正在采，稍后再敲）"; break;
        case tally_rc::no_dev:  why = "no controller（先 r8169 online）"; break;
        case tally_rc::rx_off:  why = "rx disabled（tally dump 要求 RxEnb=1）"; break;
        case tally_rc::timeout: why = "counter dump timeout"; break;
        case tally_rc::ok:      break;
        }
        return format_into(buf, cap, "tally: 读取失败 — %s", why);
    }

    return format_into(buf, cap,
                       "tally: ok=%lu er=%lu abt=%lu undrn=%lu d=%lu",
                       static_cast<unsigned long>(s.txok),
                       static_cast<unsigned long>(s.txer),
                       static_cast<unsigned long>(s.txabt),
                       static_cast<unsigned long>(g_undrn_total),
                       static_cast<unsigned long>(d));
}


uint64_t dump_tid() { return g_tid; }

uint32_t dump_max_burst() { return spdb_md_window; }

loc_code_t dump_start(platform& plat, const uint8_t dst_mac[6],
                      uint32_t burst, uint64_t limit_bytes,
                      uint32_t l2_propose, bool merge)
{
    r8169_board* b = board();
    if (b == nullptr) {
        plat.log(log_level::error,
                 "dump: no board — run `r8169 online <BDF>` first");
        return SRC_LOC();
    }
    if (g_tid != 0) {
        // 上一轮已结束但没报道：先尝试收尸，收不掉就拒绝。
        if (!reap_finished(active_platform())) {
            plat.log(log_level::error,
                     "dump: previous tid=%lu still running — `r8169 dump stop`",
                     (unsigned long)g_tid);
            return SRC_LOC();
        }
    }
    if (!tx_ready()) {
        plat.log(log_level::error, "dump: TX channel not ready");
        return SRC_LOC();
    }
    if (!msix_armed()) {
        plat.log(log_level::error,
                 "dump: MSI-X not armed — no TX completion interrupt");
        return SRC_LOC();
    }
    if (!rx_worker_active()) {
        plat.log(log_level::error,
                 "dump: rx_worker not running — ACK frames would be lost");
        return SRC_LOC();
    }
    // 提议值只做区间检查；真正的帧长由对端在 probe_ack 里点头（见
    // spdb_memdump_draft §3.1）。这里拒绝"没给"和"超过协议上限"。
    if (l2_propose < spdb::md::kMinL2Payload ||
        l2_propose > spdb::md::kMaxL2Payload) {
        plat.log(log_level::error,
                 "dump: l2_propose=%u 越界（%u..%u）",
                 (unsigned)l2_propose,
                 (unsigned)spdb::md::kMinL2Payload,
                 (unsigned)spdb::md::kMaxL2Payload);
        return SRC_LOC();
    }

    for (uint32_t i = 0; i < 6; ++i)
        b->dump_dst_mac[i] = dst_mac[i];
    b->dump_burst = (burst == 0) ? spdb_md_window : burst;
    if (b->dump_burst > spdb_md_window)
        b->dump_burst = spdb_md_window;
    g_dump_limit_bytes = limit_bytes;
    g_dump_l2_propose = l2_propose;

    b->dump = spdb_md_progress{};
    b->dump_stop = 0;
    // 发送路径按本次命令的开关走。上一轮若留下没收尾的攒批帧（引擎在 post 与
    // wait 之间被叫停），直接丢弃 —— 它们从没交给硬件，没有资源要回收。
    g_dump_merge = merge;
    g_pending_n = 0;
    dump_log_reset();     // 新一轮从干净的日志环开始（否则会混上一轮的行）
    g_l2_cursor = __atomic_load_n(&b->l2.published, __ATOMIC_ACQUIRE);

    KURD_t kurd{};
    kthread_creating_package pkg{};
    pkg.func_raw = (uint64_t)(uintptr_t)&dump_entry;
    pkg.args[0] = 0;
    pkg.launch_pid = fast_get_processor_id();

    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd)) {
        plat.log(log_level::error, "dump: creat_kthread failed");
        return SRC_LOC();
    }

    g_tid = tid;
    b->dump_tid = tid;
    plat.log(log_level::info,
             "dump: spawned tid=%lu burst=%u l2_propose=%u limit=%lu MB "
             "merge=%d dst=%02x:%02x:%02x:%02x:%02x:%02x",
             (unsigned long)tid, (unsigned)b->dump_burst,
             (unsigned)l2_propose,
             (unsigned long)(limit_bytes >> 20), merge ? 1 : 0,
             dst_mac[0], dst_mac[1], dst_mac[2], dst_mac[3], dst_mac[4],
             dst_mac[5]);
    return 0;
}

loc_code_t dump_stop(platform& plat)
{
    r8169_board* b = board();
    if (b != nullptr)
        __atomic_store_n(&b->dump_stop, 1ull, __ATOMIC_RELEASE);
    if (g_tid == 0)
        return 0;

    const uint64_t deadline = ktime::get_microsecond_stamp() + kDumpReapBudgetUs;
    bool reaped = false;
    for (;;) {
        zombie_observe_results_t zr = ZOMBIE_ALIVE;
        (void)zombie_observe(g_tid, &zr);
        if (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND) {
            reaped = true;
            break;
        }
        if (ktime::get_microsecond_stamp() > deadline)
            break;
        kthread_sleep(kDumpReapPollUs);
    }

    if (!reaped) {
        plat.log(log_level::error,
                 "dump: tid=%lu did not exit within %lu us — 保留现场",
                 (unsigned long)g_tid, (unsigned long)kDumpReapBudgetUs);
        return SRC_LOC();
    }

    (void)release_kthread(g_tid);
    plat.log(log_level::info, "dump: tid=%lu reaped (stop)", (unsigned long)g_tid);
    g_tid = 0;
    if (b != nullptr)
        b->dump_tid = 0;
    return 0;
}

}  // namespace kernel
}  // namespace r8169
