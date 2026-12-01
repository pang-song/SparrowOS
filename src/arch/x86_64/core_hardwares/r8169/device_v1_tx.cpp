/**
 * device_v1_tx.cpp — TX 环：建立 / 提交 / 回收 / 等待 / 拆除
 * （r8169 设备对象 v1）
 *
 * 形状照 e1000e v1，只替换硬件语义：
 *   · e1000e 的 `TDBAL/TDBAH/TDLEN/TDH/TDT` → RTL 的
 *     `TxDescStartAddrLow/High`（没有长度/头尾指针寄存器）；
 *   · `TCTL.EN` → `ChipCmd.CmdTxEnb`；`TCTL` 的 burst/IFG → `TxConfig`；
 *   · `TIDV/TADV=0` → `IntrMitigate=0`（保持 0，完成不延迟）；
 *   · `RS + DD` → **没有**；完成判据是硬件清批尾槽的 `DescOwn`；
 *   · `TDT` 门铃 → `TxPoll.NPQ`。
 *
 * 批次语义（与 e1000e 同构）
 * -------------------------
 *   一次 `send_frame_async` 提交 N 帧，每帧一个描述符（不分段、不做 TSO），
 *   整批一个 handle，handle 记在批尾槽。中间帧没有独立完成事件，回收只看
 *   批尾槽的 DescOwn；整批释放、批尾 generation +1。
 *
 * 两条硬纪律
 * ----------
 *   1. 满环时软件游标与硬件取指指针不可区分 → 永远留一个空槽；
 *      可用槽数 = 环深 - 在飞 - 1。
 *   2. `IntrMitigate` 保持 0：中断只负责“有完成”，判定仍看描述符。
 *
 * 锁与内存序：`TX_lock` 保护位图/游标/handle/批尾表；描述符必须先于
 * `TxPoll.NPQ` 门铃可见（`tx_store_fence()`）。唤醒纪律：
 * 锁内只翻谓词/取走 task*，出锁后才 `bq_flush_pending()`。
 */

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"

#include "Scheduler/bq_system.h"                     // blocked_tasks_clamps_t
#include "Scheduler/kthread_abi.h"                   // block_if_equal_slot
#include "ktime.h"                                   // get_microsecond_stamp
#include "log/printk.h"                              // klog::level
#include "log/init_printk.h"                         // 临时追踪：TX 阻塞路径上屏
#include "memory/AddresSpace.h"                      // kernel_va_to_phys_contiguous
#include "memory/FreePagesAllocator.h"               // FreePagesAllocator
#include "memory/main_phyaddr_access_window.h"       // PHYACC_VA
#include "memory/memory_base.h"                      // page_state_t
#include "util/lock.h"                               // spinlock_interrupt_about_guard

namespace {

namespace regs = r8169_abi::regs;
namespace rbits = r8169_abi::bits;
namespace dabi = r8169_abi::desc;
namespace phyabi = r8169_abi::phy;

/**
 * TX 阻塞路径的上屏追踪开关（默认关）。
 *
 * 2026-12-01 实机出现一次「第 2 轮 online 后 tx 睡死」的偶发卡死：把这里改 true
 * 重编，`init_printk` 会把 TXSUB / TXBLK / TXWOKE 打到 GOP（需 boot.cfg 的
 * log.gop=1），卡住时屏幕停在最后一行即可判定是「没提交」「睡下没被叫醒」
 * 还是「正常唤醒」。平时保持 false —— 每条帧一次格式化输出，别拿它当常态。
 */
constexpr bool kTxTrace = false;

/// 描述符/门铃之间的写屏障：描述符必须先于 NPQ 门铃可见。
inline void tx_store_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/**
 * 隔离区：offline 的回读不通过时，把 TSAD 指到这里再释放原环。
 * 页对齐 + 4096 B（256 × 16），全零 —— 环里没有可执行项。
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
                reinterpret_cast<vaddr_t>(g_isolated_ring),
                sizeof(g_isolated_ring), &pa))
            return false;
        g_isolated_ring_pa = pa;
    }
    *out = g_isolated_ring_pa;
    return true;
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// hw_start_8168h_1 — B 组：Linux `rtl_hw_start_8168h_1` 的等价物
// ════════════════════════════════════════════════════════════════

/**
 * 8168H 专属 MAC 初始化（Linux r8169_main.c:3555-3612，VER_46 分支）。
 *
 * 为什么单独成函数：这段是「芯片代际的固定咒语」，和环/描述符无关；
 * 放在 tx_setup 里会把本该一眼看懂的门铃/TSAD 顺序埋掉。
 *
 * 与 Linux 的唯一差异：`rtl_set_def_aspm_entry_latency(0x27)`（配置空间
 * 0x070f 字节写）没有搬 —— `pcie_cfg` 的写入口只对 Command / MSI(-X)
 * 控制位开放（见 `pcie_config.h` 的纪律），且我们不开 ASPM，L0s/L1 进入
 * 延迟与 TX 完成中断无关。要做必须单独开一个「配置空间延迟写」入口。
 */
loc_code_t r8169_device_v1_t::hw_start_8168h_1()
{
    // ① EPHY 表（Linux e_info_8168h_1）：每项读-改-写。
    struct ephy_fixup { uint32_t reg; uint16_t mask; uint16_t bits; };
    static constexpr ephy_fixup kEphy[] = {
        {0x1e, 0x0800, 0x0001},
        {0x1d, 0x0000, 0x0800},
        {0x05, 0xffff, 0x2089},
        {0x06, 0xffff, 0x5881},
        {0x04, 0xffff, 0x854a},
        {0x01, 0xffff, 0x068b},
    };
    for (const ephy_fixup& e : kEphy) {
        uint16_t v = 0;
        if (!ephy_read(e.reg, &v))
            return SRC_LOC();
        if (!ephy_write(e.reg, static_cast<uint16_t>((v & ~e.mask) | e.bits)))
            return SRC_LOC();
    }

    // ② B1：TX/RX FIFO 尺寸 + pause 门限（TXCFG_AUTO_FIFO 必须配套这四条）。
    //    Linux rtl_set_fifo_size(0x08, 0x10, 0x02, 0x06)。
    if (!eri_write(0x0c8, rbits::ERIAR_MASK_1111, (0x08u << 16) | 0x02u))
        return SRC_LOC();
    if (!eri_write(0x0e8, rbits::ERIAR_MASK_1111, (0x10u << 16) | 0x06u))
        return SRC_LOC();
    if (!eri_write(0x0cc, rbits::ERIAR_MASK_0001, 0x38u))   // low
        return SRC_LOC();
    if (!eri_write(0x0d0, rbits::ERIAR_MASK_0001, 0x48u))   // high
        return SRC_LOC();

    // ③ 包过滤器复位（Linux rtl_reset_packet_filter：bit0 先清后置的一个脉冲）。
    if (!eri_modify(0x0dc, 0u, 1u << 0))
        return SRC_LOC();
    if (!eri_modify(0x0dc, 1u << 0, 0u))
        return SRC_LOC();
    if (!eri_modify(0x0dc, 0x001cu, 0u))
        return SRC_LOC();

    // ④ 其余 ERI 固定值（Linux 同源）。
    if (!eri_write(0x5f0, rbits::ERIAR_MASK_0011, 0x4f87u))
        return SRC_LOC();
    if (!eri_write(0x0c0, rbits::ERIAR_MASK_0011, 0x0000u))
        return SRC_LOC();
    if (!eri_write(0x0b8, rbits::ERIAR_MASK_0011, 0x0000u))
        return SRC_LOC();
    if (!eri_modify(0x1b0, 0u, 1u << 12))
        return SRC_LOC();

    // ⑤ DLLPR / MISC_1：关 PFM 与 10M 省电（Linux 逐位清）。
    write_reg8(regs::DLLPR, static_cast<uint8_t>(
        read_reg8(regs::DLLPR) & ~rbits::PFM_EN));
    write_reg8(regs::MISC_1, static_cast<uint8_t>(
        read_reg8(regs::MISC_1) & ~rbits::PFM_D3COLD_EN));
    write_reg8(regs::DLLPR, static_cast<uint8_t>(
        read_reg8(regs::DLLPR) & ~rbits::TX_10M_PS_EN));

    // ⑥ 关 RXDV gate（Linux rtl_disable_rxdvgate，MISC 是 32 位）。
    write_reg(regs::MISC, read_reg(regs::MISC) & ~rbits::RXDV_GATED_EN);

    // ⑦ PCIe L2/L3 状态保护（Linux rtl_pcie_state_l2l3_disable）。
    write_reg8(regs::Config3, static_cast<uint8_t>(
        read_reg8(regs::Config3) & ~rbits::Rdy_to_L23));

    // ⑧ rg_saw_cnt 换算 1 ms 分频（Linux：page 0x0c42 reg 0x13 低 14 位）。
    {
        uint16_t saw = 0;
        if (gphy_ocp_read(phyabi::paged_phy_addr(0x0c42u, 0x13u), &saw)) {
            const uint32_t cnt = static_cast<uint32_t>(saw & 0x3fffu);
            if (cnt > 0) {
                const uint16_t ini = static_cast<uint16_t>(
                    (16000000u / cnt) & 0x0fffu);
                (void)mac_ocp_modify(0xd412, 0x0fff, ini);
            }
        }
    }

    // ⑨ MAC OCP 尾段（Linux 逐条 modify / write）。
    (void)mac_ocp_modify(0xe056, 0x00f0, 0x0000);
    (void)mac_ocp_modify(0xe052, 0x6000, 0x8008);
    (void)mac_ocp_modify(0xe0d6, 0x01ff, 0x017f);
    (void)mac_ocp_modify(0xd420, 0x0fff, 0x047f);
    (void)mac_ocp_write(0xe63e, 0x0001);
    (void)mac_ocp_write(0xe63e, 0x0000);
    (void)mac_ocp_write(0xc094, 0x0000);
    (void)mac_ocp_write(0xc09e, 0x0000);

    return 0;
}

// ════════════════════════════════════════════════════════════════
// tx_setup — quiesced → TX 环 / TSAD / MTPS / CmdTxEnb / TxConfig
// ════════════════════════════════════════════════════════════════

loc_code_t r8169_device_v1_t::tx_setup()
{
    if (regs_ == nullptr ||
        (phase_ != phase_t::quiesced && phase_ != phase_t::phy_ready))
        return SRC_LOC();

    // 上一轮 teardown 若因 ISR 在飞保留了环，先补收；isr 仍在飞则拒绝双开。
    if (TX.ring_pa != 0) {
        if (__atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE) != 0)
            return SRC_LOC();
        (void)FreePagesAllocator::free(
            TX.ring_pa, uint64_t(tx_desc_count) * sizeof(dabi::tx_desc));
        TX.ring_pa = 0;
        TX.ring = nullptr;
    }

    const uint64_t ring_bytes = uint64_t(tx_desc_count) * sizeof(dabi::tx_desc);

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;                  // 环基址 4 KiB 对齐

    KURD_t kurd{};
    const phyaddr_t ring_pa = FreePagesAllocator::alloc(
        ring_bytes, params, page_state_t::kernel_pinned, kurd);
    if (ring_pa == 0 || ring_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd))
        return SRC_LOC();

    auto* ring = reinterpret_cast<dabi::tx_desc*>(
        static_cast<uintptr_t>(PHYACC_VA(ring_pa)));

    // 环是字节区，不是对象：允许整片清零。
    __builtin_memset(static_cast<void*>(ring), 0, ring_bytes);

    TX.ring_pa       = ring_pa;
    TX.ring          = ring;
    TX.next_to_use   = 0;
    TX.next_to_clean = 0;
    TX.free_slots    = tx_desc_count - 1;    // 永远留一个空槽

    TX.flying_slots.enable(TX.flying_slots_raw_map, tx_desc_count);
    for (uint32_t i = 0; i < 4; ++i)
        TX.flying_slots_raw_map[i] = 0;
    for (uint16_t i = 0; i < tx_desc_count; ++i) {
        TX.batch_last_slot[i] = 0;
        TX.block_tokens[i]    = token_none;
        TX.wait_slots[i]      = nullptr;
        // slot_generation[] 保留上一周期（从 1 起，只增不减）
    }

    // ① 解锁 9346 配置窗口 → B5 CPlusCmd → B6 EEE TX-idle → MaxTxPacketSize → 锁回。
    //    8168H 属于 evl_up，Linux 的取值是 EarlySize。
    write_reg8(regs::Cfg9346, static_cast<uint8_t>(rbits::Cfg9346_Unlock));

    // B5：CPlusCmd —— Linux probe 期读 & CPCMD_MASK、hw_start 原样写回。
    // 手册 A-1 把它列为 "Step1: 在配置其它寄存器之前" 的钥匙寄存器。
    write_reg16(regs::CPlusCmd,
                static_cast<uint16_t>(read_reg16(regs::CPlusCmd) &
                                      rbits::CPCMD_MASK));

    // B6：EEE TX-idle timer（Linux rtl_set_eee_txidle_timer，VER_46 走 MAC OCP
    // 0xe048）：mtu + ETH_HLEN + 0x20 = 1500 + 14 + 32。
    (void)mac_ocp_write(0xe048, static_cast<uint16_t>(1500u + 14u + 0x20u));

    if (r8169_abi::device::is_8168evl_up(mac_version_))
        write_reg8(regs::MaxTxPacketSize,
                   static_cast<uint8_t>(rbits::EarlySize));

    // ①' B1+B2：8168H 专属 MAC 初始化（Linux rtl_hw_start_8168 →
    //     rtl_hw_config → rtl_hw_start_8168h_1），仍在 Cfg9346 解锁窗口内。
    if (hw_start_8168h_1() != 0) {
        log_line(klog::level::ERROR, "tx: hw_start_8168h_1 failed");
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
        return SRC_LOC();
    }

    // 中断抑制保持 0（Linux rtl_hw_start_8168 同位置同值）。
    write_reg16(regs::IntrMitigate, 0x0000);

    write_reg8(regs::Cfg9346, static_cast<uint8_t>(rbits::Cfg9346_Lock));

    // ② TSAD：Linux 的 magic spell 是先 high 后 low。
    write_reg(regs::TxDescStartAddrHigh,
              static_cast<uint32_t>(ring_pa >> 32));
    write_reg(regs::TxDescStartAddrLow,
              static_cast<uint32_t>(ring_pa & 0xFFFFFFFFu));
    flush_mmio();

    const uint64_t tsad_back =
        static_cast<uint64_t>(read_reg(regs::TxDescStartAddrLow)) |
        (static_cast<uint64_t>(read_reg(regs::TxDescStartAddrHigh)) << 32);
    if (tsad_back != ring_pa) {
        log_line(klog::level::ERROR,
                 "tx: TSAD write-back mismatch (wrote 0x%lx read 0x%lx)",
                 static_cast<unsigned long>(ring_pa),
                 static_cast<unsigned long>(tsad_back));
        (void)FreePagesAllocator::free(ring_pa, ring_bytes);
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
        return SRC_LOC();
    }

    // ③ B4：使能 TX 前先读一次 ChipCmd —— 等价 Linux `rtl_pci_commit()`，
    //    把 TSAD/配置的 posted write 落盘，避免 CmdTxEnb 先于它们生效。
    //    （RMW 自身读 ChipCmd，但这里显式 flush 一次，语义与 Linux 对齐。）
    flush_mmio();
    write_reg8(regs::ChipCmd,
               static_cast<uint8_t>(read_reg8(regs::ChipCmd) | rbits::CmdTxEnb));
    flush_mmio();

    // ④ TxConfig = burst | IFG | auto-FIFO（Linux rtl_set_tx_config_registers）。
    const uint32_t txcfg =
        (7u << rbits::TxDMAShift) |                 // MXDMA=111（unlimited）
        (3u << rbits::TxInterFrameGapShift) |       // IFG=3（最短帧间隔）
        rbits::TXCFG_AUTO_FIFO;
    write_reg(regs::TxConfig, txcfg);

    // ⑤ 中断保持全关；清掉上一任留下的挂起位。
    write_reg16(regs::IntrMask, 0x0000);
    write_reg16(regs::IntrStatus, 0xFFFF);
    flush_mmio();

    // ⑥ 站 MAC：MAC0/MAC4（小端）。环已建立，后续不会再被本驱动改。
    const uint32_t mac0 = read_reg(regs::MAC0);
    const uint32_t mac4 = read_reg(regs::MAC4);
    mac_[0] = static_cast<uint8_t>(mac0);
    mac_[1] = static_cast<uint8_t>(mac0 >> 8);
    mac_[2] = static_cast<uint8_t>(mac0 >> 16);
    mac_[3] = static_cast<uint8_t>(mac0 >> 24);
    mac_[4] = static_cast<uint8_t>(mac4);
    mac_[5] = static_cast<uint8_t>(mac4 >> 8);
    mac_valid_ = true;

    log_line(klog::level::INFO,
             "tx: ring 256x16B @pa=0x%lx tsad_back=0x%lx txconfig=0x%08x "
             "chipcmd=0x%02x maxpkt=0x%02x mac=%02x:%02x:%02x:%02x:%02x:%02x",
             static_cast<unsigned long>(ring_pa),
             static_cast<unsigned long>(tsad_back),
             static_cast<unsigned>(txcfg),
             static_cast<unsigned>(read_reg8(regs::ChipCmd)),
             static_cast<unsigned>(read_reg8(regs::MaxTxPacketSize)),
             static_cast<unsigned>(mac_[0]), static_cast<unsigned>(mac_[1]),
             static_cast<unsigned>(mac_[2]), static_cast<unsigned>(mac_[3]),
             static_cast<unsigned>(mac_[4]), static_cast<unsigned>(mac_[5]));

    return 0;
}

// ════════════════════════════════════════════════════════════════
// tx_teardown — 停 TX / 放弃在飞批次 / 零化回读 / 释放环
// ════════════════════════════════════════════════════════════════

void r8169_device_v1_t::tx_teardown()
{
    if (regs_ == nullptr)
        return;

    // ① 停 TX。
    write_reg8(regs::ChipCmd,
               static_cast<uint8_t>(read_reg8(regs::ChipCmd) &
                                    static_cast<uint8_t>(~rbits::CmdTxEnb)));
    flush_mmio();

    // ② 有界等 MAC 放下描述符（最多 5 ms）。
    const uint64_t deadline = ktime::get_microsecond_stamp() + 5000ull;
    while (TX.ring != nullptr &&
           ktime::get_microsecond_stamp() < deadline) {
        bool owned = false;
        for (uint16_t i = 0; i < tx_desc_count; ++i) {
            if ((TX.ring[i].opts1 & dabi::DescOwn) != 0) {
                owned = true;
                break;
            }
        }
        if (!owned)
            break;
        ktime::microsecond_polling(50);
    }

    // ③ 放弃所有在飞批次：清 handle、++generation、取走等待者。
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
                if (waiter != nullptr &&
                    clamp.batch_count < (uint8_t)(sizeof(clamp.arr) / sizeof(task*)))
                    clamp.arr[clamp.batch_count++] = waiter;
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

    // ④ 零化三组环基址并回读；不通过 → 隔离区兜底后再释放原环。
    const uint32_t ring_regs[6] = {
        regs::TxDescStartAddrLow,  regs::TxDescStartAddrHigh,
        regs::RxDescAddrLow,       regs::RxDescAddrHigh,
        regs::CounterAddrLow,      regs::CounterAddrHigh,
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
    stats_.quiesce_zero_verified = clean;

    if (!clean) {
        phyaddr_t iso_pa = 0;
        if (isolated_ring_pa(&iso_pa)) {
            write_reg(regs::TxDescStartAddrHigh,
                      static_cast<uint32_t>(iso_pa >> 32));
            write_reg(regs::TxDescStartAddrLow,
                      static_cast<uint32_t>(iso_pa & 0xFFFFFFFFu));
            flush_mmio();
            log_line(klog::level::WARNING,
                     "tx: teardown zero readback failed; TSAD -> isolated ring "
                     "pa=0x%lx (original ring will be freed)",
                     static_cast<unsigned long>(iso_pa));
        }
    }

    // ⑤ 失引之后才 free；ISR 仍在飞则不释放（宁可泄漏一页）。
    const uint32_t inflight =
        __atomic_load_n(&isr_inflight_, __ATOMIC_ACQUIRE);
    if (inflight == 0) {
        if (TX.ring_pa != 0)
            (void)FreePagesAllocator::free(
                TX.ring_pa, uint64_t(tx_desc_count) * sizeof(dabi::tx_desc));
        TX.ring_pa = 0;
        TX.ring = nullptr;
        TX.free_slots = 0;
        TX.flying_slots.disable();
    } else {
        ++stats_.teardown_isr_busy;
    }
}

// ════════════════════════════════════════════════════════════════
// 数据面
// ════════════════════════════════════════════════════════════════

uint16_t r8169_device_v1_t::free_slots_locked() const
{
    return TX.free_slots;
}

uint16_t r8169_device_v1_t::tx_free_slots()
{
    spinlock_interrupt_about_guard g(TX.TX_lock);
    return TX.free_slots;
}

loc_code_t r8169_device_v1_t::send_frame_async(
    r8169_frame_descriptor_t* desc_arr, uint16_t descs_count,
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
        if (desc_arr[i].len < min_frame_bytes ||
            desc_arr[i].len > max_frame_bytes) {
            ++stats_.rejected_bad_len;
            return SRC_LOC();
        }
    }
    if (TX.free_slots < descs_count) {
        ++stats_.rejected_no_room;
        return SRC_LOC();
    }

    const uint16_t first = TX.next_to_use;
    const uint16_t last = static_cast<uint16_t>(
        (first + descs_count - 1) % tx_desc_count);

    uint16_t slot = first;
    for (uint16_t i = 0; i < descs_count; ++i) {
        dabi::tx_desc& d = TX.ring[slot];
        d.opts2 = 0;
        d.addr = desc_arr[i].frame_base;

        uint32_t opts1 = static_cast<uint32_t>(desc_arr[i].len) &
                         dabi::DESC_LEN_MASK;
        opts1 |= dabi::FirstFrag | dabi::LastFrag;
        if (slot == tx_desc_count - 1u)
            opts1 |= dabi::RingEnd;   // 环属性，不是批次属性

        // 先写不带 OWN 的内容，屏障后再置 OWN，避免硬件看到半截描述符。
        d.opts1 = opts1;
        TX.flying_slots[slot] = true;
        TX.batch_last_slot[slot] = (i == 0) ? last : 0;
        TX.block_tokens[slot] = token_none;
        --TX.free_slots;
        slot = next_index(slot);
    }

    // 整批一个 handle：槽号取批尾，generation 取该槽当前代数。
    const uint64_t handle = make_handle(
        last, 0, TX.slot_generation[last]);
    TX.block_tokens[last] = handle;
    TX.next_to_use = slot;

    ++stats_.batches_submitted;
    stats_.frames_submitted += descs_count;

    // 描述符（含批尾的 OWN）全部落地后再敲门铃。
    tx_store_fence();
    for (uint16_t i = 0; i < descs_count; ++i) {
        const uint16_t idx = static_cast<uint16_t>(
            (first + i) % tx_desc_count);
        TX.ring[idx].opts1 |= dabi::DescOwn;
    }
    tx_store_fence();

    write_reg8(regs::TxPoll, static_cast<uint8_t>(rbits::NPQ));
    ++stats_.doorbells;

    if constexpr (kTxTrace) {
        // 门铃已敲：确认提交成功、拿到 handle。
        init_printk("R8169 TXSUB h=%lx n=%u\n",
                    static_cast<unsigned long>(handle),
                    static_cast<unsigned>(descs_count));
    }

    *out_wait_token = handle;
    return 0;
}

uint16_t r8169_device_v1_t::tx_reclaim_core(bool* woke_out)
{
    if (woke_out != nullptr)
        *woke_out = false;

    if (phase_ < phase_t::quiesced || TX.ring == nullptr)
        return 0;

    constexpr uint8_t clamp_cap =
        (uint8_t)(sizeof(blocked_tasks_clamps_t::arr) / sizeof(task*));
    blocked_tasks_clamps_t clamp;
    uint16_t reclaimed = 0;
    bool any_stalled = false;   // B7：本轮回收是否因「队头未完成」而 stall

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

                // 完成判据：硬件清批尾槽的 DescOwn。
                tx_store_fence();
                if ((TX.ring[tail].opts1 & dabi::DescOwn) != 0) {
                    ++stats_.tx_stuck_polls;
                    stalled = true;
                    break;
                }

                const uint64_t done_handle = TX.block_tokens[tail];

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

                task* waiter = TX.wait_slots[tail];
                TX.wait_slots[tail] = nullptr;
                if (waiter != nullptr && clamp.batch_count < clamp_cap)
                    clamp.arr[clamp.batch_count++] = waiter;

                if (done_handle != token_none) {
                    stats_.last_completed_handle = done_handle;
                    ++stats_.batches_completed;
                    stats_.frames_completed +=
                        static_cast<uint64_t>(
                            (tail + tx_desc_count - head) % tx_desc_count) + 1;
                }
                stats_.reclaimed_slots +=
                    static_cast<uint64_t>(
                        (tail + tx_desc_count - head) % tx_desc_count) + 1;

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
        if (stalled)
            any_stalled = true;
        if (stalled || !clamp_full)
            break;
    }

    // B7：Linux 8168 erratum —— "TxPoll requests are lost when the Tx packets
    // are too close"。回收正好 stall（队头批尾 OWN 仍置位）说明硬件可能没被
    // 门铃叫醒/被别的时序吞过；补敲一次 NPQ 让它重新扫环（Linux 在 rtl_tx
    // 里检测到仍有在飞描述符时同样补敲）。写 1 无效、硬件发完自清，重复敲
    // 无副作用。
    if (any_stalled) {
        bool in_flight = false;
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            in_flight = (TX.next_to_clean != TX.next_to_use);
        }
        if (in_flight) {
            write_reg8(regs::TxPoll, static_cast<uint8_t>(rbits::NPQ));
            ++stats_.doorbell_rekicks;
        }
    }

    return reclaimed;
}

uint16_t r8169_device_v1_t::tx_reclaim()
{
    bool woke = false;
    const uint16_t n = tx_reclaim_core(&woke);
    (void)woke;
    return n;
}

loc_code_t r8169_device_v1_t::tx_wait_on(uint64_t wait_token)
{
    if (wait_token == token_none)
        return SRC_LOC();

    const uint16_t slot = handle_slot(wait_token);
    const uint8_t  qid  = handle_qid(wait_token);
    const uint32_t gen  = handle_gen(wait_token);

    if (slot >= tx_desc_count || qid != 0 || gen == 0)
        return SRC_LOC();

    ++stats_.wait_calls;
    bool first_probe = true;

    for (;;) {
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
        if constexpr (kTxTrace) {
            // 即将睡下：若之后没有 TXWOKE，就是“睡下没被叫醒”。
            init_printk("R8169 TXBLK h=%lx slot=%u\n",
                        static_cast<unsigned long>(wait_token),
                        static_cast<unsigned>(slot));
        }
        const uint64_t woke = block_if_equal_slot(&TX.TX_lock,
                                  &TX.wait_slots[slot],
                                  &TX.block_tokens[slot],
                                  wait_token,
                                  task::event_type_t::wait_io);
        if constexpr (kTxTrace) {
            init_printk("R8169 TXWOKE h=%lx r=%lu\n",
                        static_cast<unsigned long>(wait_token),
                        static_cast<unsigned long>(woke));
        }

        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            if (phase_ != phase_t::tx_ready) {
                ++stats_.wait_aborted;
                return SRC_LOC();
            }
            if (TX.block_tokens[slot] != wait_token) {
                ++stats_.wait_wakeups;
                return 0;
            }
        }

        ++stats_.wait_spurious;
    }
}

// ════════════════════════════════════════════════════════════════
// 诊断：轮询版等待 + 批尾描述符现场
// ════════════════════════════════════════════════════════════════

uint32_t r8169_device_v1_t::tx_head_opts1()
{
    if (TX.ring == nullptr)
        return 0;
    spinlock_interrupt_about_guard g(TX.TX_lock);
    if (TX.next_to_clean == TX.next_to_use)
        return 0;
    const uint16_t tail = TX.batch_last_slot[TX.next_to_clean];
    if (tail >= tx_desc_count)
        return 0xFFFFFFFFu;
    return TX.ring[tail].opts1;
}

loc_code_t r8169_device_v1_t::tx_wait_on_poll(uint64_t wait_token,
                                             uint32_t timeout_ms,
                                             uint32_t* waited_ms)
{
    if (waited_ms != nullptr)
        *waited_ms = 0;
    if (wait_token == token_none)
        return SRC_LOC();

    const uint16_t slot = handle_slot(wait_token);
    const uint8_t  qid  = handle_qid(wait_token);
    const uint32_t gen  = handle_gen(wait_token);
    if (slot >= tx_desc_count || qid != 0 || gen == 0)
        return SRC_LOC();

    ++stats_.wait_calls;
    const uint64_t start = ktime::get_microsecond_stamp();
    for (;;) {
        bool woke = false;
        (void)tx_reclaim_core(&woke);
        {
            spinlock_interrupt_about_guard g(TX.TX_lock);
            if (phase_ != phase_t::tx_ready)
                return SRC_LOC();
            if (TX.block_tokens[slot] != wait_token)
                return 0;
        }
        const uint32_t elapsed = static_cast<uint32_t>(
            (ktime::get_microsecond_stamp() - start) / 1000ull);
        if (waited_ms != nullptr)
            *waited_ms = elapsed;
        if (elapsed >= timeout_ms)
            return SRC_LOC();
        ktime::microsecond_polling(50);
    }
}
