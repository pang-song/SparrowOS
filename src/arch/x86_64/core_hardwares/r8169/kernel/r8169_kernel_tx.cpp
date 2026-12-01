// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是 kernel 专有层：可以有锁/线程/中断，但接口只在 kernel.elf 里可见。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel tx must be compiled with R8169_KERNEL_LAYER"
#endif

/**
 * r8169_kernel_tx.cpp — TX 通道（M2a）
 *
 * 设计正本：`Docs/r8169/rx_delivery_draft.md` §0.3 / §2.1。
 * 本文件只实现「提交 → 门铃 → ISR 收割 → 唤醒」这一条链，不掺 RX。
 *
 * 三个关键顺序（写死，不要"顺手优化"）
 * ---------------------------------
 *   ① 提交：先写 opts2/addr/长度+分段位，`fence`，最后才置 DescOwn；
 *   ② 完成：ISR 先写 `cookie->status` / `cookie->done`（release），再翻
 *      `block_token=FREE`；等待者观察到 done 时状态已可见；
 *   ③ 唤醒：`ring_lock` 内只翻 token/收索引，**出锁后**才逐 entry
 *      「锁内 pop → 出锁 flush」；不在 ring_lock 里嵌套 waitq.lock。
 *
 * 为什么环复用 `controller` 的那条
 * -----------------------------
 *   `bring_up()` 已经分配 256 × 16 B 的环并用 `tx_program()` 把 TSAD 指过去。
 *   kernel 层再分配一条环只会多一次 `tx_program()` 和一份所有权，收益为零。
 *   §0.2 的 16 KiB 专用帧池在零拷贝裁定下删除；kernel 路径的
 *   `tx_setup(false)` 连那块缓冲都不分配（poll_test/init 世界仍要它）。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"

#include "Scheduler/bq_system.h"        /* blocked_tasks_clamps_t / bq_pop_all / bq_flush_pending */
#include "Scheduler/kthread_abi.h"      /* block_if_equal */
#include "Scheduler/task.h"             /* task::event_type_t */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "memory/AddresSpace.h"         /* kernel_va_to_phys_contiguous */

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace r8169 {
namespace kernel {

namespace {

/// block_token 的两个值。用 0/1 而不是指针值：等待谓词直接比字。
constexpr uint64_t kFree = 0;
constexpr uint64_t kBusy = 1;

/// 一帧一描述符的长度上限：环/缓冲都是 16 KiB 量级（与 RX 同）。
constexpr uint32_t kMinFrameBytes = 60;
constexpr uint32_t kMaxFrameBytes = 16384;

/// ISR 单轮最多收多少个完成（栈上索引数组上限）。超过则下一轮继续，
/// 不把 256 个下标压进中断栈。
constexpr uint32_t kReapBatch = 32;

struct tx_entry {
    volatile uint64_t block_token;   ///< kFree / kBusy（等待谓词字）
    tx_cookie*        owner;         ///< 在飞时指向调用方 cookie
    Ktemplats::locked_list<task*> waitq;  ///< 本条描述符专用队列
};

struct tx_ring_state {
    tx_entry entry[kTxDescCount];
    volatile uint64_t cur;           ///< 已提交尾（单调）
    volatile uint64_t dirty;         ///< MAC 已消费头（单调）
    spinlock_cpp_t    ring_lock;     ///< 保护 desc 写入 + cur/dirty/token/owner

    // 观测计数（单写者：提交侧写 submitted/full_waits/...，ISR 写 completed）
    volatile uint64_t submitted;
    volatile uint64_t completed;
    volatile uint64_t full_waits;
    volatile uint64_t not_contig;
    volatile uint64_t doorbells;
    volatile uint64_t rekicks;       ///< ISR 补敲次数（只在「回收过 + 仍有在途」时 +1）
    volatile uint64_t bad_len;
    volatile uint64_t last_pa;       ///< 最近提交帧的物理地址（诊断 >4G/DAC）
    volatile uint32_t ready;
};

tx_ring_state g_tx;

inline uint32_t idx_of(uint64_t seq)
{
    return static_cast<uint32_t>(seq & (kTxDescCount - 1u));
}

inline void dma_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

}  // namespace

void tx_construct()
{
    /* BSS 只保证全零，不跑构造。g_tx 每个 entry 内嵌多态 locked_list，
     * vptr 必须由构造函数落下（见 Ktemplats.h 头注「构造纪律」）。 */
    new (&g_tx) tx_ring_state();
}

bool tx_ready()
{
    return __atomic_load_n(&g_tx.ready, __ATOMIC_ACQUIRE) != 0;
}

void tx_reset()
{
    // 只允许在环已就绪、没有在飞提交时调用（online 成功之后）。
    for (uint32_t i = 0; i < kTxDescCount; ++i) {
        g_tx.entry[i].block_token = kFree;
        g_tx.entry[i].owner = nullptr;
    }
    __atomic_store_n(&g_tx.cur, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tx.dirty, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tx.submitted, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.completed, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.full_waits, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.not_contig, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.doorbells, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.rekicks, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.bad_len, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.last_pa, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tx.ready, 1u, __ATOMIC_RELEASE);
}

void tx_teardown()
{
    if (__atomic_load_n(&g_tx.ready, __ATOMIC_ACQUIRE) == 0)
        return;

    __atomic_store_n(&g_tx.ready, 0u, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < kTxDescCount; ++i) {
        g_tx.entry[i].block_token = kFree;
        g_tx.entry[i].owner = nullptr;
    }
    __atomic_store_n(&g_tx.cur, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tx.dirty, 0ull, __ATOMIC_RELEASE);
}

loc_code_t tx_setup_check(platform& plat)
{
    if (!tx_ready()) {
        plat.log(log_level::error, "tx: channel not ready (run `r8169 online`)");
        return SRC_LOC();
    }
    controller* ctl = online_controller();
    if (ctl == nullptr || ctl->tx_ring_descs() == nullptr) {
        plat.log(log_level::error, "tx: controller/ring missing");
        return SRC_LOC();
    }
    if (controller::tx_ring_descriptors() != kTxDescCount) {
        // 两条环容量若分叉，"环满"与 ISR 扫描的边界就错了。
        plat.log(log_level::error, "tx: ring capacity mismatch (%u != %u)",
                 static_cast<unsigned>(controller::tx_ring_descriptors()),
                 static_cast<unsigned>(kTxDescCount));
        return SRC_LOC();
    }
    return 0;
}

namespace {

/**
 * 占一张描述符并写入（**不敲门铃**）：`tx_submit` 与 `tx_submit_many` 的公共体。
 *
 * 为什么拆出来（2026-11-10）：合并门铃要求"多帧写完才敲一次"，而写描述符这
 * 60 行是文件头 ① 写死的顺序，复制一份就等于两条实现。这里是**纯搬家**：
 * 行为与拆分前 `tx_submit` 的前半段逐位一致（含 bad_len / not_contig /
 * full_waits 计数与失败日志），门铃与 submitted 计数仍留在调用方。
 *
 * @param kick_before_block 等槽位之前先补敲一次门铃。只有批量路径传 true：
 *                          批内"已写好的描述符"还没被 MAC 看见过，卡在等一张
 *                          永远轮不到的 entry 上时，补敲是唯一能把它推下去的
 *                          东西。单帧路径传 false —— 它每帧都敲，没有这个盲区。
 */
loc_code_t tx_submit_one(platform& plat, const void* frame, uint32_t len,
                         tx_cookie* cookie, bool kick_before_block)
{
    if (cookie == nullptr || frame == nullptr) {
        plat.log(log_level::error, "tx: submit with null frame/cookie");
        return SRC_LOC();
    }
    if (len < kMinFrameBytes || len > kMaxFrameBytes) {
        __atomic_add_fetch(&g_tx.bad_len, 1ull, __ATOMIC_RELAXED);
        plat.log(log_level::error,
                 "tx: bad frame length %u (want %u..%u; caller pads to 60 B)",
                 static_cast<unsigned>(len),
                 static_cast<unsigned>(kMinFrameBytes),
                 static_cast<unsigned>(kMaxFrameBytes));
        return SRC_LOC();
    }

    const loc_code_t pre = tx_setup_check(plat);
    if (pre != 0)
        return pre;

    // 零拷贝的唯一前提：线性缓冲在物理上真的连续。失败就报错，不拷贝。
    phyaddr_t pa = 0;
    if (!kernel_va_to_phys_contiguous(reinterpret_cast<vaddr_t>(frame), len, &pa)) {
        __atomic_add_fetch(&g_tx.not_contig, 1ull, __ATOMIC_RELAXED);
        plat.log(log_level::error,
                 "tx: frame buffer is not physically contiguous / not mapped "
                 "(va=0x%lx len=%u) — zero-copy submit refuses to bounce",
                 static_cast<unsigned long>(reinterpret_cast<uintptr_t>(frame)),
                 static_cast<unsigned>(len));
        return SRC_LOC();
    }

    controller* ctl = online_controller();
    controller::tx_desc* desc = ctl->tx_ring_descs();

    // ── 等目标 entry 空出来（环满时**阻塞在这条 entry 自己的队列上**）──
    for (;;) {
        uint32_t idx = 0;
        {
            spinlock_interrupt_about_guard g(g_tx.ring_lock);
            idx = idx_of(__atomic_load_n(&g_tx.cur, __ATOMIC_RELAXED));
            tx_entry& e = g_tx.entry[idx];
            if (__atomic_load_n(&e.block_token, __ATOMIC_ACQUIRE) == kFree) {
                // 仍是 FREE：现在就占住它，写描述符，推进 cur。
                e.owner = cookie;
                cookie->done = 0;
                cookie->status = 0;
                cookie->entry = idx;

                controller::tx_desc* d = &desc[idx];
                d->opts2 = 0;                     // 不做 VLAN / 校验和卸载
                d->addr = pa;
                uint32_t opts1 = len & 0xFFFFu;
                opts1 |= D::FirstFrag | D::LastFrag;   // 一帧一描述符（裁定）
                if (idx == (kTxDescCount - 1u))
                    opts1 |= D::RingEnd;
                d->opts1 = opts1;
                dma_fence();
                d->opts1 = opts1 | D::DescOwn;    // 交所有权给 NIC，最后一步
                dma_fence();

                __atomic_store_n(&e.block_token, kBusy, __ATOMIC_RELEASE);
                __atomic_store_n(&g_tx.cur, g_tx.cur + 1ull, __ATOMIC_RELEASE);
                break;
            }
        }

        // 目标 entry 在飞：等它的完成路径把 token 翻回 FREE。
        // 队列归 entry、谓词也是 entry 的 token —— 醒来后回到循环顶部重判 cur。
        //
        // 批内补敲（仅批量路径）：这个 entry 之所以 BUSY，是**上一批**的帧还没被
        // MAC 收走；而本批已经写好的那些描述符同样可能还没被扫过 —— 不补这一下，
        // 就没人再去叫 MAC，等的这张 entry 永远不会完成，线程死在这条 waitq 上。
        // 位置：`ring_lock` 之外（锁内不做 MMIO，见 LockDiscipline §3.3）。
        if (kick_before_block) {
            ctl->w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
            __atomic_add_fetch(&g_tx.doorbells, 1ull, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&g_tx.full_waits, 1ull, __ATOMIC_RELAXED);
        tx_entry& wait_entry = g_tx.entry[idx];
        (void)block_if_equal(&wait_entry.waitq,
                             (uint64_t*)&wait_entry.block_token, kBusy,
                             task::event_type_t::wait_io);
    }

    __atomic_store_n(&g_tx.last_pa, static_cast<uint64_t>(pa), __ATOMIC_RELAXED);
    return 0;
}

}  // namespace

loc_code_t tx_submit(platform& plat, const void* frame, uint32_t len,
                     tx_cookie* cookie)
{
    const loc_code_t rc = tx_submit_one(plat, frame, len, cookie, false);
    if (rc != 0)
        return rc;

    controller* ctl = online_controller();
    if (ctl == nullptr)   // 刚过 tx_submit_one 里的 tx_setup_check；这里只兜并发 offline
        return SRC_LOC();

    // ── 门铃（单帧一次；批量路径见 `tx_submit_many`）──
    ctl->w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
    __atomic_add_fetch(&g_tx.submitted, 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_tx.doorbells, 1ull, __ATOMIC_RELAXED);
    return 0;
}

loc_code_t tx_submit_many(platform& plat, const tx_batch_item* items,
                          uint32_t n, uint32_t* posted)
{
    if (posted != nullptr)
        *posted = 0;
    if (n == 0)
        return 0;
    if (items == nullptr) {
        plat.log(log_level::error, "tx: batch with null items (n=%u)",
                 static_cast<unsigned>(n));
        return SRC_LOC();
    }

    // 逐帧写描述符（每帧自己的等待谓词不变），**整个循环只在最后敲一次门铃**。
    // 中途失败就停在这一帧：前面那些已经 OWN=1，必须照样敲出去当孤儿也得让
    // 它们发完/被收割，否则它们会一直占着 entry。
    uint32_t done = 0;
    for (; done < n; ++done) {
        if (tx_submit_one(plat, items[done].frame, items[done].len,
                          items[done].cookie, true) != 0)
            break;
        __atomic_add_fetch(&g_tx.submitted, 1ull, __ATOMIC_RELAXED);
    }
    if (posted != nullptr)
        *posted = done;

    if (done == 0)
        return SRC_LOC();   // 一帧都没进去，没有门铃可敲（失败点已在 tx_submit_one 打过）

    controller* ctl = online_controller();
    if (ctl == nullptr)
        return SRC_LOC();

    // ── 整批一次门铃：合并路径的全部意义就在这一行 ──
    ctl->w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
    __atomic_add_fetch(&g_tx.doorbells, 1ull, __ATOMIC_RELAXED);

    if (done != n) {
        plat.log(log_level::error,
                 "tx: batch posted %u/%u (已敲门铃，剩余帧未提交)",
                 static_cast<unsigned>(done), static_cast<unsigned>(n));
        return SRC_LOC();
    }
    return 0;
}

loc_code_t tx_wait(platform& plat, tx_cookie* cookie)
{
    if (cookie == nullptr || cookie->entry >= kTxDescCount) {
        plat.log(log_level::error, "tx: wait with bad cookie");
        return SRC_LOC();
    }

    // 谓词归 cookie、队列归 entry（§0.3 的实现约束）：
    // 拿 entry.block_token 当谓词会在"entry 被下一帧重写"时吃掉本次完成。
    tx_entry& e = g_tx.entry[cookie->entry];
    (void)block_if_equal(&e.waitq, (uint64_t*)&cookie->done, 0ull,
                         task::event_type_t::wait_io);

    const uint64_t st = __atomic_load_n(&cookie->status, __ATOMIC_ACQUIRE);
    if (st != 0) {
        plat.log(log_level::error, "tx: frame on entry %u finished with status 0x%lx",
                 static_cast<unsigned>(cookie->entry),
                 static_cast<unsigned long>(st));
        return SRC_LOC();
    }
    return 0;
}

void tx_reap_isr()
{
    if (__atomic_load_n(&g_tx.ready, __ATOMIC_ACQUIRE) == 0)
        return;

    controller* ctl = online_controller();
    if (ctl == nullptr)
        return;
    controller::tx_desc* desc = ctl->tx_ring_descs();
    if (desc == nullptr)
        return;

    // 分批：ring_lock 只用来翻 token/收索引；唤醒在锁外做。
    uint32_t done_idx[kReapBatch];
    bool reaped = false;
    for (;;) {
        uint32_t n = 0;
        {
            spinlock_interrupt_about_guard g(g_tx.ring_lock);
            while (__atomic_load_n(&g_tx.dirty, __ATOMIC_RELAXED) !=
                       __atomic_load_n(&g_tx.cur, __ATOMIC_RELAXED) &&
                   n < kReapBatch) {
                const uint32_t idx = idx_of(__atomic_load_n(&g_tx.dirty,
                                                            __ATOMIC_RELAXED));
                if ((desc[idx].opts1 & D::DescOwn) != 0)
                    break;                       // 这一帧还没发完，后面的更没完
                tx_entry& e = g_tx.entry[idx];
                if (e.owner != nullptr) {
                    // 先写 payload，再翻谓词（release）：等待者看到 done 时
                    // status 一定已可见。
                    e.owner->status = 0;
                    __atomic_store_n(&e.owner->done, 1ull, __ATOMIC_RELEASE);
                    e.owner = nullptr;
                }
                __atomic_store_n(&e.block_token, kFree, __ATOMIC_RELEASE);
                __atomic_store_n(&g_tx.dirty, g_tx.dirty + 1ull, __ATOMIC_RELEASE);
                done_idx[n++] = idx;
            }
        }

        // 出 ring_lock 之后逐 entry 两段式唤醒（不嵌套 ring_lock）。
        for (uint32_t i = 0; i < n; ++i) {
            blocked_tasks_clamps_t clamps;
            {
                tx_entry& e = g_tx.entry[done_idx[i]];
                spinlock_interrupt_about_guard w(e.waitq.lock);
                bq_pop_all(&e.waitq, &clamps);
            }
            bq_flush_pending(&clamps);
        }

        if (n != 0) {
            reaped = true;
            __atomic_add_fetch(&g_tx.completed, n, __ATOMIC_RELAXED);
        }
        if (n < kReapBatch)
            break;
    }

    // ── 补敲门铃：Linux `rtl_tx()` 的 8168 quirk workaround ──────────
    // 原文（r8169_main.c:4744）：
    //   "8168 hack: TxPoll requests are lost when the Tx packets are
    //    too close. Let's kick an extra TxPoll request when a burst of
    //    start_xmit activity is detected."
    //
    // 判据与 Linux 一致：**这一轮真的回收到了东西**（否则是空转），且回收后
    // 环里**仍有 OWN=1 的在途描述符**——那说明 MAC 手里还压着没取走的帧，
    // 补一次 `TxPoll=NPQ` 让它重新扫环。丢一次门铃的后果是那张描述符一直
    // OWN=1；前面几帧的 TxOK 中断照来，这里就能把它捞回来。
    //
    // 为什么不在提交侧每帧多敲一次：正常路径已经是每帧一次，再多敲只会在
    // 「上一帧的门铃还没被消化」时更堵；这里要的是「漏了才补」。
    // 为什么放在锁外：ring_lock 内不做 MMIO（见 §3.3 锁纪律）。
    if (reaped) {
        const uint64_t dirty = __atomic_load_n(&g_tx.dirty, __ATOMIC_ACQUIRE);
        const uint64_t cur = __atomic_load_n(&g_tx.cur, __ATOMIC_ACQUIRE);
        if (cur != dirty) {
            ctl->w8(R::TxPoll, static_cast<uint8_t>(D::NPQ));
            __atomic_add_fetch(&g_tx.rekicks, 1ull, __ATOMIC_RELAXED);
        }
    }
}

uint16_t tx_free_slots()
{
    if (!tx_ready())
        return 0;

    const uint64_t cur = __atomic_load_n(&g_tx.cur, __ATOMIC_RELAXED);
    const uint64_t dirty = __atomic_load_n(&g_tx.dirty, __ATOMIC_RELAXED);
    const uint64_t inflight = (cur >= dirty) ? (cur - dirty) : 0;
    if (inflight >= kTxDescCount)
        return 0;
    return static_cast<uint16_t>(kTxDescCount - inflight - 1u);
}

tx_stats tx_current()
{
    tx_stats s{};
    s.submitted = __atomic_load_n(&g_tx.submitted, __ATOMIC_RELAXED);
    s.completed = __atomic_load_n(&g_tx.completed, __ATOMIC_RELAXED);
    s.full_waits = __atomic_load_n(&g_tx.full_waits, __ATOMIC_RELAXED);
    s.not_contig = __atomic_load_n(&g_tx.not_contig, __ATOMIC_RELAXED);
    s.doorbells = __atomic_load_n(&g_tx.doorbells, __ATOMIC_RELAXED);
    s.rekicks = __atomic_load_n(&g_tx.rekicks, __ATOMIC_RELAXED);
    s.bad_len = __atomic_load_n(&g_tx.bad_len, __ATOMIC_RELAXED);
    s.cur_seq = __atomic_load_n(&g_tx.cur, __ATOMIC_RELAXED);
    s.dirty_seq = __atomic_load_n(&g_tx.dirty, __ATOMIC_RELAXED);
    s.in_flight = static_cast<uint32_t>(s.cur_seq - s.dirty_seq);
    s.ready = __atomic_load_n(&g_tx.ready, __ATOMIC_ACQUIRE);
    s.last_pa = __atomic_load_n(&g_tx.last_pa, __ATOMIC_RELAXED);
    return s;
}

}  // namespace kernel
}  // namespace r8169
