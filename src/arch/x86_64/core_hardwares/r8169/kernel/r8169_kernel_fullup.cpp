// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 full-up must be compiled with R8169_KERNEL_LAYER"
#endif

/**
 * r8169_kernel_fullup.cpp — M2a 的「完全体」bring-up
 *
 * 一条命令要按对的顺序做的事（M1a/M1b 实机节拍）：
 *
 *   online（locate/reset/PHY/环/TSAD）
 *     → board on          （L2 环 / 订阅者槽 / 文本环）
 *     → worker start      （RX 环的唯一读者）
 *     → sub start ×4      （只消费 start 之后发布的事件）
 *     → msix on           （管线建立，FunctionMask=1，不放开事件源）
 *     → msix arm          （IntrMask=RX|TX + 表项 Mask=0 + FunctionMask=0）
 *
 * 顺序为什么不能换：
 *   · 订阅者必须**先于** arm 起步 —— L2 不追溯历史，先断后订阅会看到
 *     "published 非 0 而 matched=0"的假失败；
 *   · worker 必须**先于**订阅者 —— 订阅者等的是 L2，而 L2 由 worker 发布；
 *   · arm 必须**最后** —— 在环/线程都就绪前放开事件源，只会把初始化
 *     期的窗口变成 stray/rx 计数。
 *
 * 回滚：任何一步失败都按相反顺序拆掉本次已建立的部分，再 call offline，
 * 返回时与调用前一致（offline）。**不做静默降级** —— 半套状态比失败更难查。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_isr.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_msix.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_sub.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;

namespace r8169 {
namespace kernel {

namespace {

void mac_from_regs(uint32_t mac0, uint32_t mac4, uint8_t mac[6])
{
    mac[0] = static_cast<uint8_t>(mac0);
    mac[1] = static_cast<uint8_t>(mac0 >> 8);
    mac[2] = static_cast<uint8_t>(mac0 >> 16);
    mac[3] = static_cast<uint8_t>(mac0 >> 24);
    mac[4] = static_cast<uint8_t>(mac4);
    mac[5] = static_cast<uint8_t>(mac4 >> 8);
}

}  // namespace

loc_code_t full_up(const pcie_cfg::bdf_t& bdf)
{
    kernel_platform& plat = active_platform();

    // ① 画板 —— **必须先于 online**。
    //
    //    `board_create()` 里的 `tx_construct()` 对 BSS 上的 TX 环做 placement
    //    new：它重建 g_tx，**把 `ready` 归零**（构造就是初值）。而 `ready=1`
    //    的唯一发布点是 `online()` 末尾的 `tx_reset()`。所以顺序只能是
    //    「建板 → online」；反过来（先 online 再建板）会把刚竖起来的 ready
    //    抹掉，症状是 `r8169 dump mem` / `tx ping` 一律
    //    "TX channel not ready"（2026-11-20 实机撞到：
    //    `0a6da37` 把 tx_construct 塞进 board_create 之后，full 路径的
    //    online→board 顺序就再也没跑通过）。
    //
    //    画板本身不访问设备（r8169_board.h 头注："分配发生在碰设备之前"），
    //    提前到第一步没有副作用；失败就 fail-fast，不留半套状态。
    bool board_made = false;
    if (board() == nullptr) {
        if (board_create()) {
            board_made = true;
        } else {
            plat.log(log_level::error, "full: board_create failed");
            return SRC_LOC();
        }
    }

    // ② 设备本身。online 失败时它已经自己回滚到 offline。
    const loc_code_t dev_rc = online(bdf, online_opts{});
    if (dev_rc != 0) {
        if (board_made)
            board_destroy();
        return dev_rc;
    }

    bool ok = true;

    // ③ worker（RX 环唯一读者）
    if (ok && !rx_worker_active()) {
        if (rx_worker_start(plat) != 0) {
            plat.log(log_level::error, "full: rx_worker_start failed");
            ok = false;
        }
    }

    // ④ 四个订阅者（只消费 start 之后的事件）
    if (ok && !rx_sub_active()) {
        if (rx_sub_start(plat) != 0) {
            plat.log(log_level::error, "full: rx_sub_start failed");
            ok = false;
        }
    }

    // ⑤ MSI-X 管线（FunctionMask=1，此时一个事件都不来）
    if (ok && !msix_active()) {
        const kernel_device* dev = online_device();
        if (dev == nullptr) {
            plat.log(log_level::error, "full: no online device");
            ok = false;
        } else if (msix_up(plat, *dev) != 0) {
            plat.log(log_level::error, "full: msix_up failed");
            ok = false;
        }
    }

    // ⑥ 放开事件源：RX 组 + TX 完成组（单向量、ISR 先 TX 后 RX）
    if (ok && !msix_armed()) {
        controller* ctl = online_controller();
        if (ctl == nullptr) {
            plat.log(log_level::error, "full: no controller before arm");
            ok = false;
        } else {
            isr_reset();   // 判据里"中断确实来过"要从 0 起
            const uint16_t mask =
                static_cast<uint16_t>(kRxIntrMask | kTxIntrMask);
            if (msix_arm(plat, *ctl, mask) != 0) {
                plat.log(log_level::error, "full: msix_arm failed");
                ok = false;
            }
        }
    }

    if (!ok) {
        // 反向拆：先中断、再订阅者、再 worker、再画板、最后设备。
        if (msix_active())
            (void)msix_down(plat);
        if (rx_sub_active())
            (void)rx_sub_stop(plat);
        if (rx_worker_active())
            (void)rx_worker_stop(plat);
        if (board_made)
            board_destroy();
        (void)offline();
        plat.log(log_level::error, "full: bring-up failed — rolled back to offline");
        return SRC_LOC();
    }

    uint8_t mac[6] = {};
    controller* ctl = online_controller();
    if (ctl != nullptr)
        mac_from_regs(ctl->r32(R::MAC0), ctl->r32(R::MAC4), mac);

    plat.log(log_level::info,
             "full: ready — online + worker + 4 sub + msix armed "
             "(mask=0x%04x) | mac=%02x:%02x:%02x:%02x:%02x:%02x",
             static_cast<unsigned>(kRxIntrMask | kTxIntrMask),
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return 0;
}

}  // namespace kernel
}  // namespace r8169
