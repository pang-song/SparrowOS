/**
 * device_v1_tx.cpp — TX 环：建立 / 提交 / 回收 / 等待 / 拆除
 * （e1000e 设备对象 v1）
 *
 * 从 `device_v1.cpp` 拆出（纯移动，无逻辑变化）。本文件只实现
 * 「提交 → 门铃 → DD 回收 → 唤醒」这一条链，不掺 RX / PHY / MSI 建立；
 * ISR 入口在 `device_v1_isr.cpp`，但它调的 `reclaim_core()` 在这里。
 *
 * 批次语义（为什么「一批一个 RS」）
 * --------------------------------
 *   `send_frame_async` 一次提交 N 帧，每帧**一个**描述符（不做帧内分段、
 *   不做 TSO）。每帧置 `EOP | IFCS`，**只有整批最后一帧置 `RS`**。
 *   因此：
 *     · 硬件只对「带 RS 的那个描述符」写回 DD —— 中间帧的描述符**永远不会**
 *       被写回。回收必须按「批」而不是按「槽」推进，见 `reclaim_core()`；
 *     · 只对整个批次发一次唤醒（`block_token` 记在最后那个槽）；
 *     · 批次内前面的帧不能单独释放 —— 这是拿「唤醒次数=提交次数」换来的，
 *       与 Linux `next_to_watch` 只在每包最后一个描述符上判 DD 是同一个道理。
 *
 * 两条硬纪律（都来自硬件，不是风格）
 * ---------------------------------
 *   1. 满环时 `TDT == TDH` 与空环不可区分 → **永远留一个空槽**；
 *      可用槽数 = `tx_desc_count - 在飞槽数 - 1`，与 Linux `e1000_desc_unused()`
 *      的 `count + clean - use - 1` 一致。
 *   2. 不置 `IDE`，`TIDV/TADV` 保持 0：DD 在帧发完立刻写回，中断看到的延迟
 *      只剩投递本身。`IDE` 延迟的是**写回本身**，不只是中断。
 *
 * 锁与内存序：`TX_lock` 保护位图/游标/handle/批尾表；描述符必须先于 TDT
 * 门铃可见（`tx_store_fence()`）。唤醒纪律见 `reclaim_core()` 的头注。
 *
 * 生命周期与整体背景见 `device_v1_lifecycle.cpp` 顶部注释。
 */

#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"   // TCTL 位
#include "Scheduler/bq_system.h"                         // blocked_tasks_clamps_t / bq_flush_pending
#include "Scheduler/kthread_abi.h"                       // block_if_equal_slot
#include "ktime.h"                                       // get_microsecond_stamp
#include "memory/AddresSpace.h"                          // kernel_va_to_phys_contiguous（隔离区）
#include "memory/FreePagesAllocator.h"                   // FreePagesAllocator
#include "memory/main_phyaddr_access_window.h"           // PHYACC_VA
#include "memory/memory_base.h"                          // page_state_t / BUDDY_ALLOC_DEFAULT_FLAG
#include "util/lock.h"                                   // spinlock_interrupt_about_guard

#include "device_v1_internal.hpp"                        // kDrainTimeoutUs

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;
namespace dbits = e1000e_abi::desc::bits;
namespace desc = e1000e_abi::desc;

using e1000e_v1_detail::kDrainTimeoutUs;

/// 描述符/门铃之间的写屏障。x86 的普通存储已保序，这里仍显式给编译器
/// 一道 release 栅栏：描述符必须先于 TDT 门铃可见（不能靠「看起来对」）。
inline void tx_store_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/**
 * 隔离区：offline 的环寄存器回读不通过时，把 DMA 引子指到这里再释放原环。
 * 它**必须**一直有效（静态存储），且全零（描述符环里没有可执行项）。
 * 用页对齐 + 4096 B = 本跳最大合法环长（256 × 16）。
 */
alignas(4096) uint8_t g_isolated_ring[4096];
uint64_t g_isolated_ring_pa = 0;

bool isolated_ring_pa(phyaddr_t* out)
{
    if (out == nullptr)
        return false;
    if (g_isolated_ring_pa == 0) {
        phyaddr_t pa = 0;
        if (!kernel_va_to_phys_contiguous(
                reinterpret_cast<vaddr_t>(g_isolated_ring), sizeof(g_isolated_ring), &pa)) {
            return false;
        }
        g_isolated_ring_pa = pa;
    }
    *out = g_isolated_ring_pa;
    return true;
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// tx_setup — → tx_ready：环 + 寄存器 + EN
// ════════════════════════════════════════════════════════════════

loc_code_t e1000e_device_v1_t::tx_setup()
{
    if (regs_ == nullptr || phase_ < phase_t::quiesced)
        return SRC_LOC();

    // 上一轮 teardown 若因「ISR 仍在飞」保留了环（teardown_isr_busy），
    // 这里补收：probe 是单线程路径，进入本函数前 isr_teardown 已经等过
    // in-flight，若仍不为 0 就不要再分配第二张环（宁可失败，不双开）。
    if (TX.ring_pa != 0) {
        if (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0)
            return SRC_LOC();
        (void)FreePagesAllocator::free(
            TX.ring_pa, uint64_t(tx_desc_count) * sizeof(desc::tx));
        TX.ring_pa = 0;
        TX.ring = nullptr;
    }

    const uint64_t ring_bytes = uint64_t(tx_desc_count) * sizeof(desc::tx);

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;                   // 环基址 16 B 对齐的充分条件

    KURD_t kurd{};
    const phyaddr_t ring_pa = FreePagesAllocator::alloc(
        ring_bytes, params, page_state_t::kernel_pinned, kurd);
    if (ring_pa == 0 || ring_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd))
        return SRC_LOC();

    auto* ring = reinterpret_cast<desc::tx*>(
        static_cast<uintptr_t>(PHYACC_VA(ring_pa)));

    // 环是**字节区**（DMA ring），不是对象：允许整片清零。
    __builtin_memset(static_cast<void*>(ring), 0, ring_bytes);

    TX.ring_pa       = ring_pa;
    TX.ring          = ring;
    TX.next_to_use   = 0;
    TX.next_to_clean = 0;
    TX.free_slots    = tx_desc_count - 1;     // 永远留一个空槽

    // 位图重新 enable（offline 会 disable）；generation **不清**：
    // 跨 offline/probe 的旧 handle 必须继续被判为「已完成」。
    TX.flying_slots.enable(TX.flying_slots_raw_map, tx_desc_count);
    for (uint32_t i = 0; i < 4; ++i)
        TX.flying_slots_raw_map[i] = 0;
    for (uint16_t i = 0; i < tx_desc_count; ++i) {
        TX.batch_last_slot[i] = 0;
        TX.block_tokens[i]    = token_none;
        TX.wait_slots[i]      = nullptr;
        // slot_generation[] 保留上一周期的值（从 1 起，只增不减）
    }

    // ① 环基址 / 长度 / 游标。TDLEN 必须是 128 的倍数（4096 满足）。
    write_reg(regs::TDBAL(0), static_cast<uint32_t>(ring_pa & 0xFFFFFFFFu));
    write_reg(regs::TDBAH(0), static_cast<uint32_t>(ring_pa >> 32));
    write_reg(regs::TDLEN(0), static_cast<uint32_t>(ring_bytes));
    write_reg(regs::TDH(0), 0);
    write_reg(regs::TDT(0), 0);

    // ② 本跳不延迟写回：TIDV/TADV=0，DD 在帧发完立刻回写，轮询才看得到。
    write_reg(regs::TIDV, 0);
    write_reg(regs::TADV, 0);

    // ③ TIPG 初始化归家族（H3）：`IPGT` 是运行期参数、`IPGR1/IPGR2` 是厂商
    //    缺省值，两件事不能混在一个整写里。
    //    · 82574：这份代码路径没有链接速率维护者，写 82543 缺省（行为不变）；
    //    · PCH（I219）：`IPGT` 只由 `link_up` 按速率读-改-写
    //      （Linux `e1000_configure_tx` 根本不写 TIPG；`ich8lan.c:1560` 掩
    //      `E1000_TIPG_IPGT_MASK`），整写会把实机 NVM 的 `IPGR2=9` 改成 6。
    //    共用层不出现 `if (pch)`：差异压进 profile 的这个可选 op。
    if (profile_->ops->tx_tipg_init != nullptr)
        profile_->ops->tx_tipg_init(regs_);

    // ④ TCTL：照 Linux e1000_configure_tx 的读-改-写节奏，先落配置再单独置 EN。
    uint32_t tctl = read_reg(regs::TCTL);
    tctl &= ~cbits::tctl::CT;
    tctl |= cbits::tctl::PSP | cbits::tctl::RTLC |
            (cbits::tctl::COLLISION_THRESHOLD << cbits::tctl::CT_SHIFT);
    write_reg(regs::TCTL, tctl);
    flush_mmio();
    tctl = read_reg(regs::TCTL);
    write_reg(regs::TCTL, tctl | cbits::tctl::EN);
    flush_mmio();

    // ⑤ 回读确认：环长与 EN 都必须站起来，否则这次 tx_setup 不算数。
    const uint32_t len_after = read_reg(regs::TDLEN(0));
    const uint32_t tctl_after = read_reg(regs::TCTL);
    if (len_after != static_cast<uint32_t>(ring_bytes) ||
        (tctl_after & cbits::tctl::EN) == 0) {
        // 停 TX 并把环寄存器清回 0，再释放（顺序不能反：先失引后 free）。
        write_reg(regs::TCTL, read_reg(regs::TCTL) & ~cbits::tctl::EN);
        write_reg(regs::TDBAL(0), 0);
        write_reg(regs::TDBAH(0), 0);
        write_reg(regs::TDLEN(0), 0);
        write_reg(regs::TDH(0), 0);
        write_reg(regs::TDT(0), 0);
        flush_mmio();
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
        return SRC_LOC();
    }

    phase_ = phase_t::tx_ready;

    // H3：缓存站地址（RAR0）。hello 每轮组帧都要 src，没必要逐轮走 MMIO；
    // RAL0 是 MAC[0..3]（小端），RAH0 低 16 位是 MAC[4..5]，与
    // read_phy_report 同一解包口径。环已建立，RAR0 不会再被本驱动改。
    const uint32_t ral = read_reg(regs::RAL(0));
    const uint32_t rah = read_reg(regs::RAH(0));
    mac_[0] = static_cast<uint8_t>(ral);
    mac_[1] = static_cast<uint8_t>(ral >> 8);
    mac_[2] = static_cast<uint8_t>(ral >> 16);
    mac_[3] = static_cast<uint8_t>(ral >> 24);
    mac_[4] = static_cast<uint8_t>(rah);
    mac_[5] = static_cast<uint8_t>(rah >> 8);
    mac_valid_ = true;
    return 0;
}

bool e1000e_device_v1_t::station_mac(uint8_t out[6]) const
{
    if (out == nullptr || !mac_valid_)
        return false;
    for (uint32_t i = 0; i < 6; ++i)
        out[i] = mac_[i];
    return true;
}

// ════════════════════════════════════════════════════════════════
// tx_teardown — 拆环（offline() 的 TX 侧实现）
// ════════════════════════════════════════════════════════════════


void e1000e_device_v1_t::tx_teardown()
{
    if (regs_ == nullptr)
        return;

    // ① 停 TX。之后不再有新描述符被取走。
    write_reg(regs::TCTL, read_reg(regs::TCTL) & ~cbits::tctl::EN);
    flush_mmio();

    // ② 有界等 TDH 追上 TDT（在飞 DMA 停）。只是上界，不做定时器。
    const uint64_t deadline = ktime::get_microsecond_stamp() + kDrainTimeoutUs;
    while (read_reg(regs::TDH(0)) != read_reg(regs::TDT(0)) &&
           ktime::get_microsecond_stamp() < deadline) {
        ktime::microsecond_polling(50);
    }

    // ③ 放弃所有在飞批次：清 handle、++generation、**取走等待者并唤醒**。
    //    锁内只搬 task*，出锁后才 bq_flush_pending（锁序 TX_lock > task_lock）。
    {
        blocked_tasks_clamps_t clamp;
        clamp.batch_count = 0;
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            uint16_t idx = TX.next_to_clean;
            uint32_t walked = 0;
            while (idx != TX.next_to_use && walked++ < tx_desc_count) {
                const uint16_t tail = TX.batch_last_slot[idx];
                if (tail >= tx_desc_count)
                    break;

                uint16_t cur = idx;
                for (uint32_t n = 0; n <= tx_desc_count; ++n) {
                    TX.flying_slots[cur] = false;
                    if (cur == tail)
                        break;
                    cur = next_index(cur);
                }

                ++TX.slot_generation[tail];
                task* waiter = TX.wait_slots[tail];
                TX.wait_slots[tail] = nullptr;
                TX.block_tokens[tail] = token_none;
                if (waiter != nullptr && clamp.batch_count <
                        (uint8_t)(sizeof(clamp.arr) / sizeof(task*))) {
                    clamp.arr[clamp.batch_count++] = waiter;
                }
                idx = next_index(tail);
            }
            TX.next_to_use = 0;
            TX.next_to_clean = 0;
            TX.free_slots = tx_desc_count - 1;
            for (uint16_t i = 0; i < tx_desc_count; ++i) {
                TX.batch_last_slot[i] = 0;
                TX.block_tokens[i] = token_none;
            }
        }
        if (clamp.batch_count != 0)
            bq_flush_pending(&clamp);
    }

    // ④ 零化环寄存器并回读；不通过 → 隔离区兜底后再释放原环。
    const uint32_t ring_regs[10] = {
        regs::TDBAL(0), regs::TDBAH(0), regs::TDLEN(0), regs::TDH(0), regs::TDT(0),
        regs::RDBAL(0), regs::RDBAH(0), regs::RDLEN(0), regs::RDH(0), regs::RDT(0),
    };
    for (uint32_t off : ring_regs)
        write_reg(off, 0);
    flush_mmio();

    bool clean = true;
    for (uint32_t off : ring_regs) {
        if (read_reg(off) != 0) {
            clean = false;
            break;
        }
    }

    if (!clean) {
        phyaddr_t iso_pa = 0;
        if (isolated_ring_pa(&iso_pa)) {
            write_reg(regs::TDBAL(0), static_cast<uint32_t>(iso_pa & 0xFFFFFFFFu));
            write_reg(regs::TDBAH(0), static_cast<uint32_t>(iso_pa >> 32));
            write_reg(regs::TDLEN(0),
                      static_cast<uint32_t>(tx_desc_count * sizeof(desc::tx)));
            write_reg(regs::TDH(0), 0);
            write_reg(regs::TDT(0), 0);
            flush_mmio();
        }
    }

    // ⑤ 失引之后才 free；但若仍有 ISR 在飞（isr_teardown 的有界等待没等到），
    //    **不释放**环，宁可泄漏一页也不让 ISR 读已释放内存。
    const uint32_t inflight = __atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE);
    if (inflight == 0) {
        if (TX.ring_pa != 0) {
            const KURD_t kurd = FreePagesAllocator::free(
                TX.ring_pa, uint64_t(tx_desc_count) * sizeof(desc::tx));
            (void)kurd;   // 失败也只是泄漏一页；不在这里 panic
        }
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
    } else {
        ++stats_.teardown_isr_busy;
        // 环指针保留：对象下一次 probe 会先 offline() 再重新分配，届时
        // isr_inflight 必然已归零；若仍不归零，重复 offline 只会再记一次。
    }
}

// ════════════════════════════════════════════════════════════════
// 数据面
// ════════════════════════════════════════════════════════════════

uint16_t e1000e_device_v1_t::free_slots_locked() const
{
    return TX.free_slots;
}

uint16_t e1000e_device_v1_t::tx_free_slots()
{
    spinlock_interrupt_about_guard g(TX.TX_lock);
    return TX.free_slots;
}

loc_code_t e1000e_device_v1_t::send_frame_async(mac_frame_descriptors_t* desc_arr,
                                                uint16_t descs_count,
                                                uint64_t* out_wait_token)
{
    if (desc_arr == nullptr || out_wait_token == nullptr) {
        spinlock_interrupt_about_guard g(TX.TX_lock);
        ++stats_.rejected_bad_arg;
        return SRC_LOC();
    }

    spinlock_interrupt_about_guard g(TX.TX_lock);

    if (phase_ != phase_t::tx_ready) {
        ++stats_.rejected_not_ready;
        return SRC_LOC();
    }
    if (descs_count == 0 || descs_count > tx_desc_count - 1) {
        ++stats_.rejected_bad_arg;
        return SRC_LOC();
    }
    for (uint16_t i = 0; i < descs_count; ++i) {
        if (desc_arr[i].len < min_frame_bytes || desc_arr[i].len > max_frame_bytes) {
            ++stats_.rejected_bad_len;
            return SRC_LOC();
        }
    }
    if (TX.free_slots < descs_count) {
        ++stats_.rejected_no_room;
        return SRC_LOC();
    }

    // 先算出批尾槽：唯一带 RS 的描述符，也是 handle 的槽号来源。
    const uint16_t first = TX.next_to_use;
    const uint16_t last  = static_cast<uint16_t>(
        (first + descs_count - 1) % tx_desc_count);

    uint16_t slot = first;
    for (uint16_t i = 0; i < descs_count; ++i) {
        desc::tx& d = TX.ring[slot];
        d.buffer_addr = desc_arr[i].frame_base;
        d.lower.data = 0;
        d.lower.flags.length = desc_arr[i].len;
        d.lower.flags.cso    = 0;
        d.lower.flags.cmd    = static_cast<uint8_t>(
            dbits::txd_cmd::EOP | dbits::txd_cmd::IFCS |
            (i + 1 == descs_count ? dbits::txd_cmd::RS : 0));
        d.upper.data = 0;       // 清 DD/错误位，回收只看本次的写回

        TX.flying_slots[slot] = true;
        TX.batch_last_slot[slot] = (i == 0) ? last : 0;
        TX.block_tokens[slot] = token_none;

        --TX.free_slots;
        slot = next_index(slot);
    }

    // 整批一个 handle：槽号取批尾，generation 取该槽的当前代数。
    // 只把 handle 记在批尾槽上；中间槽永远不参与等待/唤醒。
    const uint64_t handle = make_handle(
        last, tx_queue_id_, TX.slot_generation[last]);
    TX.block_tokens[last] = handle;

    TX.next_to_use = slot;
    ++stats_.batches_submitted;
    stats_.frames_submitted += descs_count;

    // 描述符必须全部落地后再敲门铃。
    tx_store_fence();
    write_reg(regs::TDT(0), TX.next_to_use);
    ++stats_.doorbells;

    *out_wait_token = handle;
    return 0;
}

uint16_t e1000e_device_v1_t::reclaim_core(bool* woke_out)
{
    if (woke_out != nullptr)
        *woke_out = false;

    if (phase_ < phase_t::tx_ready || TX.ring == nullptr)
        return 0;

    constexpr uint8_t clamp_cap =
        (uint8_t)(sizeof(blocked_tasks_clamps_t::arr) / sizeof(task*));
    blocked_tasks_clamps_t clamp;
    uint16_t reclaimed = 0;

    // 一次可能完成很多批；clamp 只有 64 格，装满就先出锁冲刷再回来。
    // 谓词翻掉之后是重入安全的（等待者槽已被取走），不会重复唤醒。
    for (;;) {
        bool clamp_full = false;
        bool stalled = false;

        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            clamp.batch_count = 0;

            while (TX.next_to_clean != TX.next_to_use) {
                const uint16_t head = TX.next_to_clean;
                const uint16_t tail = TX.batch_last_slot[head];
                if (tail >= tx_desc_count) {
                    stalled = true;
                    break;
                }

                // 中间帧永远没有 DD：只看批尾槽。
                const uint8_t st = TX.ring[tail].upper.fields.status;
                if ((st & dbits::txd_stat::DD) == 0) {
                    ++stats_.tx_stuck_polls;
                    stalled = true;
                    break;
                }

                const uint64_t done_handle = TX.block_tokens[tail];
                if ((st & (dbits::txd_stat::EC | dbits::txd_stat::LC | dbits::txd_stat::TU)) != 0)
                    ++stats_.bad_status_slots;

                // 整批释放：位图逐槽清，批尾槽的 handle 清掉并推进 generation。
                uint16_t cur = head;
                for (uint32_t n = 0; n <= tx_desc_count; ++n) {
                    TX.flying_slots[cur] = false;
                    ++TX.free_slots;
                    ++reclaimed;
                    if (cur == tail)
                        break;
                    cur = next_index(cur);
                }

                ++TX.slot_generation[tail];
                TX.block_tokens[tail] = token_none;

                // 锁内只「取走」等待者，唤醒放到出锁之后。
                task* waiter = TX.wait_slots[tail];
                TX.wait_slots[tail] = nullptr;
                if (waiter != nullptr && clamp.batch_count < clamp_cap)
                    clamp.arr[clamp.batch_count++] = waiter;

                if (done_handle != token_none) {
                    stats_.last_completed_handle = done_handle;
                    ++stats_.batches_completed;
                    stats_.frames_completed +=
                        static_cast<uint64_t>((tail + tx_desc_count - head) % tx_desc_count) + 1;
                }
                stats_.reclaimed_slots +=
                    static_cast<uint64_t>((tail + tx_desc_count - head) % tx_desc_count) + 1;

                TX.next_to_clean = next_index(tail);

                if (clamp.batch_count == clamp_cap) {
                    clamp_full = (TX.next_to_clean != TX.next_to_use);
                    break;
                }
            }
        }

        if (clamp.batch_count != 0) {
            bq_flush_pending(&clamp);
            if (woke_out != nullptr)
                *woke_out = true;
        }

        if (stalled || !clamp_full)
            break;
    }

    return reclaimed;
}

uint16_t e1000e_device_v1_t::tx_reclaim()
{
    bool woke = false;
    const uint16_t n = reclaim_core(&woke);
    (void)woke;   // 唤醒已在 reclaim_core 内完成
    return n;
}

loc_code_t e1000e_device_v1_t::tx_wait_on(uint64_t wait_token)
{
    if (wait_token == token_none)
        return SRC_LOC();

    const uint16_t slot = handle_slot(wait_token);
    const uint8_t  qid  = handle_qid(wait_token);
    const uint32_t gen  = handle_gen(wait_token);

    // 槽号越界 / 队列号不属于本对象 / generation 为 0（= 槽空闲哨兵）都是
    // 参数错误：不要把 SRC_LOC() 当「未完成」去重试。
    if (slot >= tx_desc_count || qid != tx_queue_id_ || gen == 0)
        return SRC_LOC();

    ++stats_.wait_calls;
    bool first_probe = true;

    for (;;) {
        // 先锁内判一次谓词：批次可能在 send 之后、wait 之前就完成了。
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            if (phase_ != phase_t::tx_ready)
                return SRC_LOC();
            if (TX.block_tokens[slot] != wait_token) {
                if (first_probe)
                    ++stats_.wait_races;
                return 0;
            }
        }
        first_probe = false;

        ++stats_.wait_blocks;
        // 本原语内部完成「读谓词 → set_blocked → 落槽」，与唤醒侧互斥；
        // 返回 0 = 谓词已翻没睡，1 = 睡下后被唤醒。两种都要重判谓词。
        (void)block_if_equal_slot(&TX.TX_lock,
                                  &TX.wait_slots[slot],
                                  &TX.block_tokens[slot],
                                  wait_token,
                                  task::event_type_t::wait_io);

        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            // offline() 放弃批次时也会翻谓词叫醒我们：先看 phase，避免把
            // 「被丢弃」当成「已完成」。
            if (phase_ != phase_t::tx_ready) {
                ++stats_.wait_aborted;
                return SRC_LOC();
            }
            if (TX.block_tokens[slot] != wait_token) {
                ++stats_.wait_wakeups;
                return 0;
            }
        }

        // 伪唤醒（谓词仍相等）：睡回去。正常路径不会到这里。
        ++stats_.wait_spurious;
    }
}
