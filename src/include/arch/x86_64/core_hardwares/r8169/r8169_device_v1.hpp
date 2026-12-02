#pragma once
/**
 * r8169_device_v1.hpp — kernel.elf 独占的 RTL8168 设备对象（v1：TX 可用）
 *
 * 定位
 * ----
 *   本头**故意**与 kernel 世界耦合：直接用 `pcie_cfg`（ECAM）、
 *   `pcie_type0`（BAR 版面）、`phyaddr_t` / `PHYACC_VA`（DMA 线性映射）、
 *   `spinlock_cpp_t`、`bitmap_base`、调度器的单槽阻塞原语。
 *   硬件契约（寄存器偏移 / 位 / 描述符 / PHY / tally / 固件格式）一律从
 *   `r8169_abi` 取，本头不重复定义任何数值。
 *
 * 本跳边界（2026-12-01 设计方口径）
 * --------------------------------
 *   · **只提供 `online` / `offline` 两个生命周期入口，不提供显式软件复位。**
 *     复位是 `online` 内部的 bring-up 步骤（先静默、后 PHY、再使能），
 *     不作为一个可被任意调用的公共动作暴露。
 *   · **中断只接受 MSI-X**。能力链上没有 MSI-X、或表 BAR 不可映射，
 *     `online` 直接失败，不做 MSI / INTx 回退。
 *   · **RX 正式化（S0，2026-12-02 设计方口径）已落地**：`online()` 末尾
 *     `rx_start()`、`offline()` 开头 `rx_stop()`；ISR 内做「帧级校验 →
 *     14 B 分类 → 五类 EtherType 外部 sink 回调」，驱动不认识协议载荷。
 *     `net::device`（`src/include/net/net_device.h`）是 SpDB 的操作面。
 *     过渡实现：D0 `rx_poll()` 与 D1 槽环（`rx_arm/rx_disarm/rx_slot_*`）
 *     仍在；`rx_arm` 只挂槽环、`rx_disarm` 不拆 online 拥有的环，S0-c
 *     剩余跳里整段删除。
 *   · **放行范围暂时只有 LpVice 上那颗 RTL8168H**：vendor 0x10ec、
 *     device 0x8168、XID 0x541 / `RTL_GIGA_MAC_VER_46`。
 *     其它任何身份都在写硬件之前失败（停在 `located` / `failed`），
 *     不做“尽量试试”的兼容。
 *   · **寄存器窗口取第一个可用内存 BAR**，不绑死 BAR0：RTL8168 在
 *     `Config1.MEMMAP=0` 时 BAR0 是 256 B I/O 窗口。
 *
 * 固件处理的**两层分工**（设计方 2026-12-01 拍板）
 * ----------------------------------------------
 *   1. kshell 层：命令带一个 initramfs.img 地址参数，自己解析
 *      `initramfs_header` 并 `initramfs_lookup("/rtl_nic/rtl8168h-2.fw")`；
 *      解析失败只影响该命令，不影响驱动。
 *   2. 设备层：`online(const r8169_blob_desc* fw)` 只接受一个
 *      **已定位、只读、生命周期由调用方保证** 的字节视图。
 *      本层不认识 initramfs、资产表、文件系统，也不复制字节。
 *   8168H 有厂商 PHY 补丁（契约表 `chip_info::fw_name`）；`fw == nullptr`
 *   时 `online` 显式失败，不偷偷降级成“没固件也试试”。
 *
 * 生命周期（四态 + failed）
 * ------------------------
 *     absent ──online──> located ──online──> quiesced ──online──> phy_ready
 *                                                                   │
 *                                                                   └──online──> tx_ready
 *     tx_ready ──offline──> quiesced（保留 BAR 映射与身份）
 *     failed   ──offline──> quiesced（能拉回就拉回；不能也保持 failed）
 *
 *   · `online()` 在 `tx_ready` 上重入 = 先 `offline()` 再走一遍；
 *   · `offline()` **不 detach**：BAR 映射、身份、代数都保留，
 *     下一次 online 不必重新扫 ECAM/BAR；
 *   · `absent` 之外的阶段都允许 `offline()`，幂等。
 *
 * 为什么阶段里没有 `reset`：
 *   复位只在 `quiesced` 这一步内部发生，而且是**两次**：
 *     ① 接管时：清掉固件/PXE 可能留下的别人的环（复位不清环基址，
 *        必须显式零化并回读，真机已证）；
 *     ② PHY bring-up 之后、置 `CmdTxEnb` 之前：使能位必须在 PHY 之后。
 *   把复位暴露成公共方法会诱导调用方绕过这个顺序 —— Q7 事故的指纹
 *   （门铃被完全忽略、`DescOwn` 永不清）正是顺序错。
 *
 * TX 批次语义
 * -----------
 *   `send_frame_async()` 一次提交 N 帧，每帧**一个描述符**（不做分段、不做
 *   TSO）。描述符 `opts1 = DescOwn | len | FirstFrag | LastFrag`
 *   （环的物理最后一格再加 `RingEnd`）。RTL **没有** e1000e 的 RS/DD：
 *   完成判据是硬件清 `DescOwn`。回收仍按「批」推进（只看批尾槽），
 *   handle 仍按批生成，理由与 e1000e 相同：
 *     · 中间帧没有独立完成事件，按槽判会卡死；
 *     · 一批只唤醒一次，唤醒次数 = 提交次数，便于对账。
 *
 * 两条硬纪律（硬件事实，不是风格）
 * ------------------------------
 *   1. 满环时软件游标与硬件取指指针不可区分 → **永远留一个空槽**；
 *      可用槽数 = `tx_desc_count - 在飞槽数 - 1`。
 *   2. `IntrMitigate` 保持 0、不引入完成延迟；中断只负责“有完成”，
 *      真正判定仍看描述符 `DescOwn`。
 *
 * 对象存放
 * --------
 *   `bitmap_base` 持有指向自身成员的指针 → **禁止拷贝/移动**。
 *   调用方必须把实例放在静态存储上并 `new (ptr) r8169_device_v1_t(bdf)`
 *   （禁止全局 C++ 构造函数；`-Werror=class-memaccess` 也不允许 memset
 *   代替构造）。
 */
#include <stdint.h>

#include "abi/src_loc.h"                                        // loc_code_t / SRC_LOC()
#include "arch/x86_64/PCIe/pcie_config.h"                       // pcie_cfg::bdf_t
#include "arch/x86_64/PCIe/pcie_type0_bars.h"                   // pcie_type0::result
#include "arch/x86_64/core_hardwares/r8169/r8169_abi.hpp"        // 硬件契约
#include "lib/bitmap.h"                                         // bitmap_base
#include "memory/memory_base.h"                                 // phyaddr_t / vm_interval
#include "net/net_device.h"                                     // net::device（SpDB 接口）
#include "util/lock.h"                                          // spinlock_cpp_t

class task;                 // wait_slots[]：单槽等待者
struct interrupt_token_t;   // MSI-X 向量 token

class r8169_device_v1_t;
/// ISR 入口：`interrupt_token_t.func` 直接取它的地址；token_private 存 this。
uint64_t r8169_v1_tx_isr(interrupt_token_t* token);

/**
 * 一帧的物理视图（`net::frame_descriptor_t` 的历史名字）。
 * **缓冲归调用方**：驱动不复制、不分配、不回收帧内存，只把
 * `frame_base` 写进描述符；调用方必须保证这段物理内存在批次完成前
 * 不被释放/复用。
 */
using r8169_frame_descriptor_t = net::frame_descriptor_t;

/**
 * PHY 固件字节视图（设备层唯一认识的固件形态）。
 *
 * 生命周期与地址空间由调用方保证，本对象只读、不接管、不释放：
 *   · 通常是 initramfs 映射窗口内的只读指针；
 *   · kshell 层负责“带地址参数 → 找 initramfs → lookup 路径”；
 *   · 设备层只做格式校验 + opcode 播放。
 */
struct r8169_blob_desc {
    const uint8_t* data = nullptr;
    uint32_t       bytes = 0;

    bool valid() const { return data != nullptr && bytes != 0; }
};

/**
 * PHY 段日志落点。nullptr 的 `print` = 落 `klog::printk` 持久环；
 * kshell 可以传命令输出切片（逐行上串口）。
 */
struct r8169_log_sink {
    void (*print)(void* ud, uint8_t level, const char* fmt, ...);
    void* ud;
};

/**
 * 正式 RX 的协议侧视图（设备无关部分）。
 *
 * 现在这两个名字都变成 `net::` 的别名（`src/include/net/net_device.h`），
 * 公共接口 `net::device` 是唯一真值源；命名空间只作为既有调用点的
 * 兼容壳保留。新代码应直接写 `net::rx_class_t` 等。
 */
namespace r8169_rx {

using rx_class_t      = net::rx_class_t;
using rx_frame_view_t = net::rx_frame_view_t;
using rx_sink_ops     = net::rx_sink_ops;
inline constexpr uint32_t kRxClassCount = net::kRxClassCount;
inline constexpr uint32_t kRxSinkWoke   = net::kRxSinkWoke;

}  // namespace r8169_rx

/**
 * 注册/注销某类 EtherType 的 sink（v1 单设备，注册表是文件内全局表）。
 *
 * 纪律（与 e1000e 逐条一致）：
 *   · **只允许在 RX 停止时调用**（`rx_start()` 之前、`rx_stop()` 之后）；
 *     运行期热插拔返回失败，不做半安全折中；
 *   · 同一类别重复注册相同 (ops, ctx) 幂等成功，不同则失败；
 *   · 未注册的类别只计 `rx_stats().unhandled[class]`，帧照常交还，不是错误；
 *   · `deliver` 内禁止分配 / 阻塞 / 打印 / 睡眠；允许取前端自己的叶锁、
 *     拷贝、推游标、取走一个 `task*`，**出锁后**再 `bq_flush_pending`。
 */
loc_code_t r8169_rx_sink_register(r8169_rx::rx_class_t cls,
                                  const r8169_rx::rx_sink_ops* ops,
                                  void* ctx);
loc_code_t r8169_rx_sink_unregister(r8169_rx::rx_class_t cls);

class r8169_device_v1_t : public net::device {
    friend uint64_t r8169_v1_tx_isr(interrupt_token_t* token);

public:
    /// 本跳能到达的阶段。RX 没有独立阶段：S0 起 `tx_ready` = TX + RX 全开
    /// （`rx_start()` 在 online 末尾执行），避免全仓状态机跟着漂。
    enum class phase_t : uint8_t {
        absent = 0,   ///< 未定位；只有构造后的初值
        located,      ///< 身份 + 寄存器窗口已映射，尚未写设备状态机
        quiesced,     ///< 中断关、TX 停、内部复位完成、环寄存器清零并回读
        phy_ready,    ///< 固件播放 + 自协商 + 链路已起（link 是 online 的硬条件）
        tx_ready,     ///< TX 环 + MSI-X + **RX 环与 RX 中断**全部就绪，数据面双向可用
        failed,       ///< 任意一步失败；offline() 尽量拉回 quiesced
    };

    enum class link_state_t : uint8_t {
        unknown = 0,
        down,
        up,
    };

    /// 统计与证据。所有 TX 写者都在 `TX_lock` 内或 ISR 原子计数里。
    struct stats_t {
        // ── 生命周期证据 ─────────────────────────────────────────
        uint64_t reset_polls_used;      ///< 第一次内部复位实际用掉的轮数
        uint64_t reset2_polls_used;     ///< 第二次（PHY 之后）复位轮数
        bool     quiesce_zero_verified; ///< 环寄存器显式零化后回读一致
        bool     phy_fw_ok;             ///< 固件格式 + 播放都成功
        bool     link_up;               ///< 自协商后链路是否起来
        uint32_t link_waited_ms;        ///< 等链路实际耗时
        uint32_t link_settle_ms;        ///< online 等链路连续稳定实际耗时
        uint64_t link_up_events;        ///< ISR 观察到的 link 0→1 翻转次数
        uint64_t link_down_events;      ///< ISR 观察到的 link 1→0 翻转次数
        uint32_t link_speed_mbps;       ///< 解码后的速率；0 = 未知
        bool     link_full_duplex;

        // ── TX 提交 / 完成 ───────────────────────────────────────
        uint64_t batches_submitted;
        uint64_t frames_submitted;
        uint64_t batches_completed;
        uint64_t frames_completed;
        uint64_t doorbells;             ///< TxPoll.NPQ 写次数（一批一次）
        uint64_t reclaimed_slots;       ///< 回收的槽数累计
        uint64_t rejected_not_ready;    ///< phase != tx_ready 的提交
        uint64_t rejected_no_room;      ///< 留一空槽后仍放不下
        uint64_t rejected_bad_len;      ///< len < 14 或 > max_frame_bytes
        uint64_t rejected_bad_arg;      ///< desc_arr / out_wait_token 为空
        uint64_t tx_stuck_polls;        ///< 队头批次连续未完成的自增计数
        uint64_t last_completed_handle;

        // ── 中断面 ───────────────────────────────────────────────
        uint64_t tx_irqs;               ///< ISR 命中 TX 原因位的次数
        uint64_t isr_entries;           ///< ISR 进入次数（含空 IntrStatus）
        uint64_t isr_spurious;          ///< 进入但 IntrStatus == 0
        uint64_t isr_unhandled;         ///< 读到未 arm 原因的次数（mask-on-fault）
        uint64_t ack_window_events;     ///< A2′：W1C 后 IntrStatus 仍非 0 的次数
                                        ///< （= 处理窗口内新到的事件，重新 arm 后被补发救回）
        uint64_t doorbell_rekicks;      ///< B7：回收 stall 时的补敲门铃次数
                                        ///< （Linux 8168 erratum：TxPoll 在包太密时会丢）
        uint64_t rx_irqs;               ///< ISR 命中 RX 原因位的次数（D1）
        uint64_t rx_overflow_irqs;      ///< 其中 RxOverflow/RxFIFOOver（FIFO 溢出直证）
        uint64_t rx_err_irqs;           ///< 其中 RxErr（MAC 侧接收错误事件）
        uint64_t rx_wakes;              ///< D2：ISR 从槽环取走等待者的次数
        uint64_t wait_calls;            ///< tx_wait_on 调用次数
        uint64_t wait_blocks;           ///< 真的落槽睡下去的次数
        uint64_t wait_wakeups;          ///< 由 ISR/offline 唤醒返回的次数
        uint64_t wait_races;            ///< 进 tx_wait_on 时谓词已翻、直接返回
        uint64_t wait_spurious;         ///< 醒来但谓词仍相等（正常恒 0）
        uint64_t wait_aborted;          ///< 醒来发现 phase 已离开 tx_ready
        uint64_t teardown_isr_busy;     ///< teardown 时 ISR 仍在飞、跳过环释放
    };

    // ── 构造（BDF 由调用方注入；不做内部枚举、不碰硬件、不失败）──────
    /**
     * 构造函数只做「字段初始化 + 绑定 bdf + `flying_slots.enable(raw_map, 256)`」。
     *
     * 为什么必须显式 enable：`bitmap_base` 没有构造函数（`bitmap`/`bitcount`
     * 是裸成员），不 enable 就是野指针；而 `TX_complex_t` 含
     * `spinlock_cpp_t`，不是 POD，不能靠 memset。
     * 这是本头唯一「清零 ≠ 构造」的落点，改动时不要顺手换掉。
     */
    explicit r8169_device_v1_t(const pcie_cfg::bdf_t& bdf);

    r8169_device_v1_t(const r8169_device_v1_t&) = delete;
    r8169_device_v1_t& operator=(const r8169_device_v1_t&) = delete;

    // ── 生命周期（只有 online / offline）──────────────────────────
    /**
     * 把设备从任意阶段带到 `tx_ready`。失败返回 `SRC_LOC()` 并置 `failed`
     * （已分配的资源在返回前释放，不留给下一次猜）。
     *
     * 完整顺序（每一步都是硬顺序，不接受“看起来等价”的重排）：
     *
     *   ① locate（若尚未 located）
     *        vendor/device/revision；ECAM 页；`pcie_type0::probe` 探 BAR；
     *        Command 只置 MEM；**第一个可用内存 BAR** 映射 UC；
     *        读 `TxConfig` 取 XID，查 `r8169_abi::device::get_chip_version`。
     *
     *   ② 身份门禁（写硬件之前）
     *        只放行 vendor=0x10ec / device=0x8168 /
     *        XID=0x541 / version=RTL_GIGA_MAC_VER_46。
     *        其它任何身份 → `failed`，**一个设备寄存器都不写**。
     *
     *   ③ Command |= MEM | BusMaster（DMA 前提）
     *
     *   ④ quiesce（第一次内部复位）
     *        IntrMask=0 → 读 IntrStatus 并 W1C 清残留 → ChipCmd=0
     *        → ChipCmd.CmdReset 并轮询自清（100 × 100 µs）
     *        → 显式零化 TxDescStartAddr / RxDescStartAddr / CounterAddr
     *          并回读。
     *        **不能**用“复位后读回 0”当判据：真机已证复位不清环基址。
     *
     *   ⑤ PHY bring-up（`fw` 在此使用）
     *        固件格式校验 → opcode 播放（GPHY_OCP / MAC OCP 双通道）
     *        → PHY 软复位 → 写通告 → 重启自协商 → 有界等链路。
     *        `fw == nullptr` / 格式非法 / 播放失败 / 链路未起 → `failed`。
     *        **不降级**：8168H 没有厂商补丁不算“可工作的 online”。
     *
     *   ⑥ 第二次内部复位（PHY 之后）
     *        与 ④ 同一份语义。使能位必须在 PHY 之后置（Q7）。
     *
     *   ⑦ tx_setup
     *        分配 256 × 16 B 环（4 KiB，页对齐）；
     *        Cfg9346 解锁 → MaxTxPacketSize（VER_46 属 evl_up → EarlySize）
     *        → 锁回；写 TSAD（先 high 后 low）并回读；
     *        ChipCmd |= CmdTxEnb；TxConfig = burst | IFG | auto-fifo；
     *        IntrMask=0、IntrStatus W1C 清残留。
     *        顺序依据是真机 W-C1 的实测，不是 Linux 字面顺序；
     *        写 TSAD 同时把软件游标归零。
     *
     *   ⑧ isr_setup（MSI-X only）
     *        能力链找 0x11；表所在 BAR 必须可映射；全表项先 Mask；
     *        申请向量；编程 entry[0]；最后 `IntrMask = TX 原因位` +
     *        Enable=1 + FunctionMask=0。
     *        没有 MSI-X / 表 BAR 不可映射 / 向量申请失败 → `failed`，
     *        **不回退 MSI/INTx**。
     *
     *   ⑨ phase = tx_ready（**先置阶段**：`rx_start()` 的前置检查依赖它，
     *        与 e1000e `probe()` 的顺序一致）
     *
     *   ⑩ rx_start（S0：RX 常开）
     *        建 RX 环（`rx_setup()`：256 × 16 KiB，逐块申请）→ 最后把
     *        `rx_intr_mask` OR 进 `intr_mask_armed_` 并写 `IntrMask`。
     *        顺序与 TX 同一纪律：**EN 之后才开中断**，早开只会收到上一任
     *        的残留原因。RX 建环失败 → `failed`，并把 TX 面也拆掉
     *        （不留「只有 TX 的半上线」）。
     *        注册表必须在 `online()` 之前完成注册（`r8169_rx_sink_register`），
     *        `rx_start()` 之后拒绝热插拔。
     *
     * 执行上下文：要求线程上下文且允许睡眠（PHY 自协商会等 2~3 s）。
     * 失败路径要求可分配内存；**panic 路径不能用本函数**。
     */
    loc_code_t online(const r8169_blob_desc* fw);

    /**
     * 从任意阶段回到 `quiesced`（保留 BAR 映射、身份、generation）。
     *
     * 顺序（与 online 反序，任何一步失败都不提前 free 环）：
     *   0. （S0）`rx_stop()`：停 `CmdRxEnb` → 锁内摘 RX 掩码并写回 →
     *      有界等 in-flight ISR → 10 ms 等在飞 DMA → 逐 sink `quiesce`
     *      （叫醒卡在自己环里的消费者）→ `rx_teardown()` 释放环。**必须在
     *      `isr_teardown()` 之前**：否则 `IntrMask` 已关、sink 观察不到
     *      「RX 已停」，消费者会永远等一个已经不存在的环；
     *   1. 若 MSI-X active：`IntrMask=0` → `IntrStatus` W1C 清残留
     *      → 表项 Mask → 配置空间 Enable=0 / FunctionMask=1；
     *   2. 有界等 ISR in-flight 归零；
     *   3. 释放向量；
     *   4. `ChipCmd=0`（先停 TX/RX）；
     *   5. 放弃在飞批次：清 handle、`++slot_generation[]`、
     *      **取走等待者并唤醒**；
     *   6. 零化 TxDescStartAddr / RxDescStartAddr / CounterAddr 并回读；
     *      回读不通过 → 把 TSAD 指到永久全零静态隔离区，再释放原环；
     *   7. 释放环内存；phase = quiesced。
     *
     * 被唤醒的 `tx_wait_on()` 只能知道“这批结束了”，拿不到成败；
     * 它醒来先看 `phase()`，发现已离开 `tx_ready` 就返回 `SRC_LOC()`，
     * 不把“被放弃”当“已完成”。
     */
    loc_code_t offline();

    // ── 数据面（本跳唯一目标）─────────────────────────────────────
    /**
     * 按 `desc_arr[0..descs_count-1]` 顺序把 N 帧倾倒到 TX 环，写
     * `TxPoll.NPQ` 门铃后立即返回；整批 handle 写入 `*out_wait_token`。
     *
     * handle 编码（与 e1000e 同构，便于共用 dump/CI 断言）：
     *   bit  0..15  批尾槽号
     *   bit 16..23  TX 队列号（v1 恒 0）
     *   bit 24..31  保留，写 0
     *   bit 32..63  per-slot generation（槽每完成一批 +1）
     *
     * generation 从 1 起：槽 0 + 队列 0 + gen 0 会编码成 0，与 `token_none`
     * 撞车。环重建不清 generation：跨周期的旧 handle 必须继续被识别为
     * “已完成”，否则会误等到新批次。
     *
     * 前置检查（全部在 TX_lock 内、先检查后写描述符，失败不留半批）：
     *   1. phase == tx_ready；
     *   2. `desc_arr/out_wait_token` 非空；
     *   3. `1 <= descs_count <= tx_desc_count - 1`；
     *   4. 每帧 `14 <= len <= max_frame_bytes`（默认 9014）；
     *   5. 可用槽数 ≥ descs_count。
     */
    loc_code_t send_frame_async(r8169_frame_descriptor_t* desc_arr,
                                uint16_t descs_count,
                                uint64_t* out_wait_token) override;

    /**
     * 回收：从 `next_to_clean` 起逐批看**批尾槽的 DescOwn**；批尾被硬件清零
     * 则整批释放、`++slot_generation[批尾]`、清 handle。返回本次回收槽数。
     *
     * 主调用者是 TX ISR；公开入口留给诊断/兜底。两个调用者走同一份
     * `tx_reclaim_core()`，语义一致。
     *
     * 唤醒纪律（锁序 `TX_lock > task_lock`）：
     *   · 锁内只判完成、释放槽、翻谓词、**取走**等待者；
     *   · 出锁后才 `bq_flush_pending()`；
     *   · 一次回收可能完成很多批，clamp 装满时先出锁冲刷再回来。
     */
    uint16_t tx_reclaim();

    /**
     * 等待该 handle 对应的批次完成。真阻塞（`block_if_equal_slot`），
     * 没有超时出口；硬件挂死时等待者会一直睡，可观测性交给 stats/CI。
     *
     * 返回 0：批次已完成（进入时已完成与睡下后被唤醒同义）。
     * 返回 `SRC_LOC()`：参数非法，或进入/醒来时 `phase() != tx_ready`
     * （后者说明是 `offline()` 放弃批次把你叫醒的，不是成功）。
     *
     * 纪律：**一批只允许一个等待者**；第二个等待者会在 trap 内 panic。
     */
    loc_code_t tx_wait_on(uint64_t wait_token) override;

    /// 轮询版等待（诊断 / kshell 冒烟用）：不睡，循环 `tx_reclaim_core()` 直到
    /// 谓词翻转或超时。返回 0 = 完成；`SRC_LOC()` = 参数非法、phase 不对，
    /// 或超时（`waited_ms` 给出实际等待时长，便于判读硬件是否根本没发完）。
    loc_code_t tx_wait_on_poll(uint64_t wait_token, uint32_t timeout_ms,
                               uint32_t* waited_ms);

    /// 当前可用槽数（已扣除留空那一个）。内部取 TX_lock，只给 status 用。
    uint16_t tx_free_slots() override;

    // ── RX（D0：纯轮询取证，不接中断、不建槽环）──────────────────
    //
    // 本轮只回答一个问题：**这颗 8168H 的 RX 环、长度口径（含 FCS）、
    // 过滤/放行位是不是真的照 Linux 的形状工作**。所以刻意：
    //   · 不 arm 任何 RX 中断（IntrMask 不加 RxOK/RxErr…）；
    //   · 不建 spdb 槽环、不做位图；
    //   · 由调用方在同一线程里 `rx_poll()`，取样只留前 8 帧。
    // D1 才把扫描搬进 ISR 并把帧拷进槽环（`Docs/r8169/rx_d2_draft.md` §9）。
    //
    // 环与缓冲的生命周期：`rx_setup()` 一次分配、整段持有；`rx_teardown()`
    // 释放。**不随单次窗口分配/释放**（与 TX 环同一口径）。

    /// 环深（硬件要求 256，Linux `NUM_RX_DESC`）。
    static constexpr uint16_t rx_desc_count = 256;

    /// 单描述符缓冲长度：Linux `R8169_RX_BUF_SIZE = SZ_16K - 1`。
    ///
    /// 为什么是 16383 而不是 16384：描述符 `opts1` 的长度字段是 **14 位**
    /// （`DESC_LEN_MASK = 0x3FFF`），16384 写不进去；Linux 的 `RxMaxSize`
    /// 才是 16384（`R8169_RX_BUF_SIZE + 1`，注释「Low hurts, disable the
    /// filtering」）。两者不要混。
    static constexpr uint32_t rx_buffer_bytes = 16383;
    static constexpr uint32_t rx_max_size_reg = rx_buffer_bytes + 1;

    /// D0 取样槽数（前 N 帧的 len/opts1/opts2/前 16 B）。
    static constexpr uint32_t rx_sample_capacity = 8;
    static constexpr uint32_t rx_sample_header_bytes = 16;

    enum class rx_state_t : uint8_t {
        off = 0,   ///< 环未建立（或已拆除）
        ready,     ///< 环已建立、CmdRxEnb=1
    };

    struct rx_stats_t {
        uint64_t frames;         ///< 处理过的完成描述符数（含被丢弃的）
        uint64_t bytes;          ///< 累计交付长度（**不含** FCS）
        uint64_t fragmented;     ///< FirstFrag/LastFrag 不齐（丢弃）
        uint64_t bad_frame;      ///< `RxRES` 汇总（CRC/RUNT/RWT/FAE，丢弃）
        uint64_t runt;           ///< `len_with_fcs < 64`
        uint64_t oversize;       ///< `len_with_fcs > rx_buffer_bytes`
        uint64_t len_saturated;  ///< `len_with_fcs == rx_buffer_bytes`：满格/被截
        uint32_t min_len;        ///< 见过的最小交付长度（`frames==0` 时无意义）
        uint32_t max_len;        ///< 见过的最大交付长度
        uint32_t err_bits_ored;  ///< 所有帧 opts1 高位状态位的并集（取证）
        // 分类桶：只数通过帧级校验的帧；VLAN 帧记 vlan_seen **并且**按
        // 内层 EtherType 再进一个桶（`CPlusCmd.RxVlan=0`，tag 留在帧内）。
        uint64_t cls_arp;
        uint64_t cls_ipv4;
        uint64_t cls_ipv6;
        uint64_t cls_spdb;
        uint64_t cls_other;
        uint64_t cls_vlan_seen;
        /// 通过帧级校验但不是 SpDB（ARP/IPv4/IPv6/other）：只计数、不入槽。
        /// **过渡字段**：D1 槽环专用；S0 落地后由下面的 `unhandled[]` 取代
        /// （恒等式 `frames == sink_delivered + Σunhandled + 各类丢弃`）。
        uint64_t cls_dropped;

        // ── 正式 RX（S0）：sink 分发计数 ─────────────────────────
        uint64_t sink_delivered;         ///< 成功交给某 sink 的帧数
        uint64_t sink_woke;              ///< sink 报告唤醒了消费者的次数
        uint64_t unhandled[r8169_rx::kRxClassCount]; ///< 无 sink 的类别计数
    };

    /// `DTCCR` tally 快照（一次 dump 的绝对值；delta 由调用方做差）。
    /// `valid == false` 时其余字段无意义（dump 超时 / 环未起）。
    struct rx_hw_counters_t {
        bool     valid;
        uint64_t rx_packets;    ///< RxOk：MAC 认下的好帧
        uint64_t rx_errors;     ///< RxEr：接收错误总数
        uint64_t rx_missed;     ///< MissPkt：RX FIFO 溢出丢包
        uint64_t align_errors;  ///< FAE：对齐错
        uint64_t rx_unicast;    ///< RxOkPhy
        uint64_t rx_broadcast;  ///< RxOkBrd
        uint64_t rx_multicast;  ///< RxOkMul
        uint64_t tx_errors;     ///< TxER（顺带：TX 侧唯一可对账的错因汇总）
        uint64_t tx_underrun;   ///< TxUndrn（顺带：jumbo 欠载判据）
    };

    /// `rx_setup()` 的回读证据。D0 的判据全在这里，不靠「配了就应该生效」。
    struct rx_report_t {
        uint32_t buffer_bytes;
        uint32_t rxconfig_before;    ///< 编程前（上游残留）
        uint32_t rxconfig_after;     ///< 置 accept 之后的回读
        uint32_t rxmaxsize_readback;
        uint32_t mar0;               ///< MAR0 回读
        uint32_t mar4;               ///< MAR0+4 回读
        uint16_t chipcmd_readback;   ///< 含 CmdRxEnb / RxBufEmpty
        uint16_t cpluscmd_before;
        uint16_t cpluscmd_after;     ///< RxVlan / RxChkSum 是否真的清掉
        uint32_t misc_before;        ///< MISC（rxdvgate 位）编程前
        uint32_t misc_after;
        uint64_t rdsa_readback;      ///< RxDescStartAddr 回读（== ring_pa）
        uint64_t ring_pa;
        uint64_t buf0_pa;
        uint64_t ring0_addr;         ///< 描述符 0 的 addr 字段（自证用）
        rx_hw_counters_t at_setup;
        rx_hw_counters_t at_teardown;
    };

    /// D0 取样：一帧的「所见」。`hdr` 是**交付内容**的前 16 B（从目的 MAC 起）。
    struct rx_sample_t {
        uint16_t len_with_fcs;
        uint16_t len_l2;
        uint32_t opts1;
        uint32_t opts2;
        uint8_t  hdr[rx_sample_header_bytes];
    };

    /**
     * 建 RX 环（`phase_` 必须是 `tx_ready`：正式路径由 `rx_start()` 在
     * online 置好阶段之后调用；RX 依赖 link up + TX 环已建）。
     *
     * 顺序照 Linux `rtl_hw_start()`：
     *   1. 分配环（256 × 16 B，页对齐）与 256 块 16 KiB 缓冲（**逐块**申请）；
     *   2. 填描述符（`DescOwn | eor? | 16383`，最后一格加 `RingEnd`）；
     *   3. `Cfg9346` 解锁 → `RxMaxSize = 16384`、`CPlusCmd &= ~(RxVlan|RxChkSum)`
     *      → 锁回；
     *   4. `RxDescStartAddrHigh/Low`（先 high 后 low）+ 回读；
     *   5. `ChipCmd |= CmdRxEnb`（**先使能**）；
     *   6. `RxConfig = RX128_INT_EN|RX_MULTI_EN|RX_DMA_BURST|RX_EARLY_OFF|accept`
     *      （**后配**），`MAR0..MAR0+28 = 0xFFFFFFFF`。
     *
     * 任一步失败：停 `CmdRxEnb`、零化 `RxDescStartAddr`、释放全部内存、
     * `rx_.state = off`，返回 `SRC_LOC()`；不留半套环。
     */
    loc_code_t rx_setup();

    /// 拆环（幂等）：先 dump tally（`CmdRxEnb=1` 时才 dump 得出来）→
    /// 停 `CmdRxEnb` → 等 10 ms（在飞 DMA 落地）→ 零化 `RxDescStartAddr`
    /// 并回读 → 释放缓冲与环 → `off`。
    loc_code_t rx_teardown();

    /**
     * 扫环（**调用线程**里跑，非交付式；RX4 之后仅供内核内诊断）：从 `next_to_clean` 起，遇到
     * `DescOwn=1` 即停（环按序完成）；每条做帧级校验 + 14 B 分类 +
     * 取样（前 `rx_sample_capacity` 帧）→ **整写 opts1/opts2 交还**。
     *
     * 返回本次处理的描述符数。`max_frames == 0` 表示一次最多扫完整环。
     */
    uint32_t rx_poll(uint32_t max_frames = 0);

    /**
     * 读 `DTCCR` tally 快照（非破坏性）。前置条件：`CmdRxEnb=1`。
     *
     * 协议（Linux `rtl8169_do_counters`）：
     *   CounterAddrHigh = pa>>32 → 读一个寄存器做 PCI commit →
     *   CounterAddrLow = pa_low → CounterAddrLow = pa_low | CounterDump →
     *   轮询 `CounterAddrLow & (Dump|Reset) == 0` → 读 64 B。
     * 失败返回 false（`out->valid=false`），不阻断调用方。
     */
    bool tally_dump(rx_hw_counters_t* out);

    /// 本次 `rx_setup()` 以来记录到的取样（`*count_out` ≤ `rx_sample_capacity`）。
    const rx_sample_t* rx_samples(uint32_t* count_out) const;

    // ══════════════════════════════════════════════════════════════
    // 正式 RX：EtherType 分类 → 外部 sink 回调（S0）
    // ══════════════════════════════════════════════════════════════
    //
    // 定位（2026-12-02 设计方口径，`Docs/r8169/rx_sink_draft.md`）：
    //   驱动只做「硬件环 → 帧级校验 → 14 B 头分类 → 投递」。协议缓冲、
    //   seq 对账、消费者阻塞全部属于注册进来的前端；驱动不认识任何
    //   协议载荷，也不持有协议缓冲。分类口径与 e1000e 逐项一致
    //   （`r8169_rx::rx_class_t`：arp / ipv4 / ipv6 / spdb / other，
    //   含一层 VLAN 内层 EtherType），目的是把 `spdb_rx` 收成设备无关。
    //
    // 回调上下文：**ISR（IF=0）**。禁止分配 / 阻塞 / 打印 / 睡眠；
    //   `f->data` 只在回调期间有效，要留存必须自己拷。
    //
    // 与 e1000e 的唯一结构差异：r8169 没有 `RDT`，投递完立刻
    //   `rx_rearm(idx)` 逐格交还描述符。所以「投递」与「交还硬件」天然
    //   解耦：sink 慢只会让**前端自己的环**满（前端计 dropped），不会
    //   卡住硬件环；反过来，前端也不能指望「回调返回后帧还在」。
    //
    // 分类/校验失败一律 **不进 sink**：`fragmented / bad_frame / runt /
    //   oversize` 只计数；`unhandled[class]` 只表示「帧好，但没人注册
    //   这一类的 sink」，不是错误。

    /**
     * 正式 RX 起环（S0）：`rx_setup()` → 最后把 `rx_intr_mask` OR 进
     * `intr_mask_armed_` 并写 `IntrMask`（`EN` 之后才开中断）。
     *
     * 前置：`phase() == tx_ready`（online 在置阶段之后调用）；已 ready 时
     * 幂等返回 0。失败走 `rx_teardown()` 回滚，`phase` 由调用方置 failed。
     */
    loc_code_t rx_start() override;

    /// `net::device` 入口：注册表是 v1 单设备文件内全局表，
    /// 与自由函数 `r8169_rx_sink_register` 共用同一张表。
    loc_code_t rx_sink_register(net::rx_class_t cls,
                                const net::rx_sink_ops* ops,
                                void* ctx) override;
    loc_code_t rx_sink_unregister(net::rx_class_t cls) override;

    /**
     * 正式 RX 停环（S0），与 `rx_start()` 严格反序：
     *   ① 停 `CmdRxEnb`（先断新 DMA）；
     *   ② `intr_mask_lock_` 内摘掉 `rx_intr_mask` 写回 `IntrMask`
     *      （ISR 出口用同一把锁，旧掩码不可能被写回来）；
     *   ③ 有界等 `isr_inflight_` 归零；
     *   ④ 10 ms 等在飞 DMA 落地；
     *   ⑤ 逐 sink `quiesce()`——**在拆环之前**叫醒消费者，否则它们会
     *      永远等一个不存在的环；
     *   ⑥ `rx_teardown()`（dump tally → 停接收 → 零化 RDSA → 释放内存）。
     *
     * 幂等；从未 start 时返回 0。调用方上下文：线程、允许睡眠。
     */
    loc_code_t rx_stop() override;

    /**
     * 扫环并**投递**（ISR 专用；`rx_poll()` 是同一份 `rx_scan()` 的
     * 非交付式入口）。对每个完成描述符：
     *   OWN 清 → 载荷屏障 → 长度/状态校验 → 去 FCS → 14 B 分类 →
     *   投递到已注册 sink（ISR 上下文）→ `rx_rearm()` 交还。
     *
     * `woke_out`：任一 sink 返回 `kRxSinkWoke` 时置 true；ISR 据此
     * 返回调度 token。
     *
     * 预算：一次扫到「队首 OWN=1」或整环为止。`RX128_INT_EN` 下
     * `RxOK` 不是一帧一中断，所以**扫到 0 条是正常现象**，不是错误。
     * 环深 256 是硬上界，ISR 内的最坏工作量有界。
     */
    uint32_t rx_drain(bool* woke_out = nullptr);

    bool rx_ready() const override { return rx_.state == rx_state_t::ready; }
    rx_state_t rx_state() const { return rx_.state; }
    const rx_stats_t& rx_stats() const { return rx_stats_; }
    const rx_report_t& rx_report() const { return rx_report_; }

    /// 注册/注销窗口：RX 未起（`state == off` 且未 arm）时才允许。
    /// 落在类里而不是散在调用方，是为了让「什么时候能注册」只有一个判据。
    bool rx_sink_window_open() const
    {
        return rx_.state == rx_state_t::off && !rx_.armed;
    }

    // ── D1：ISR 收帧 → 分类 → SpDB 槽环（**过渡脚手架，S0 后删除**）──
    //
    // 与 D0 的关系：**同一套环、同一套帧级校验**，只是把扫描从「调用线程
    // 轮询」搬进 ISR，并把通过校验的 0x88B5 帧拷进槽环（`rx_slot_ring_t`）。
    // `rx_poll()` 保留（非交付式扫描，供内核内诊断），三条路径共用
    // `rx_scan()`。
    //
    // 槽环是**实验脚手架**（设计方 2026-12-02 口径）：`rx_arm/rx_disarm`
    // 只由 `r8169 rx_d1/rx_d2` 作业调用。S0 起 RX 已由 `online()` 常开：
    //   · `rx_arm()` 在环已 ready 时**只挂槽环**，不重复建环/开中断；
    //   · `rx_disarm()` 只摘槽环，不拆 online 拥有的环（只补一次 tally
    //     快照，D1 报告的前后差才有值）；
    //   · 只有「online 没开 RX、由 rx_arm 自己起环」时才由 disarm 负责停。
    // 剩余 S0-c 跳把整段删除，槽环职责搬到 `src/net/spdb/`（`spdb_rx`）。

    /// 槽环上限（深度 / 步长）。深度按伪代码 1024，步长 16 KiB 足够装 9K。
    static constexpr uint32_t rx_slot_depth_max  = 1024;
    static constexpr uint32_t rx_slot_stride_max = rx_max_size_reg;

    /// 槽环计数快照（`rx_d1` 报告与 `rx_slot` 诊断共用）。
    struct rx_slot_stats_t {
        uint32_t depth;
        uint32_t stride;
        uint64_t head;          ///< 生产者（ISR）游标
        uint64_t tail;          ///< 消费者游标
        uint64_t enqueued;      ///< 成功进槽
        uint64_t consumed;      ///< 被消费者取走
        uint64_t dropped;       ///< 槽满丢最新
        uint64_t oversize;      ///< 帧长 > stride
        uint64_t wake_calls;    ///< ISR 取走等待者的次数（D2）
        uint64_t wake_safety;   ///< 安全网补唤醒次数（正常应为 0）
        bool     consumer_waiting;  ///< 当前有 task* 落在等待槽里
        bool     ready;
    };

    /**
     * arm：分配槽环 → `rx_setup()` 建硬件环 → **最后**把 RX 原因位 OR 进
     * `intr_mask_armed_`（`EN` 之后才开中断；早开只会收到上一任的残留）。
     *
     * 槽环逐槽申请（每槽 16 KiB 自身连续即可），失败整体回滚并返回
     * `SRC_LOC()` —— 不退化、不留半套。
     */
    loc_code_t rx_arm(uint32_t depth = rx_slot_depth_max,
                      uint32_t stride = rx_slot_stride_max);

    /// disarm：先摘 RX 中断（ISR 是唯一异步读者）→ 有界等 in-flight →
    /// `rx_teardown()`（内部先 dump tally 再停 `CmdRxEnb`）→ 释放槽环。幂等。
    loc_code_t rx_disarm();

    bool rx_armed() const { return rx_.armed; }

    /**
     * D2：在槽环上真阻塞，直到 `head != tail` 或被 disarm 唤醒（单消费者）。
     *
     * 返回 0 = 进函数时谓词已翻（没睡）；1 = 落槽后被唤醒。
     * 没有超时 —— `window_ms` 在 D2 退化成软 deadline（只在被唤醒后检查），
     * 所以 tester 必须 linger（见 `Docs/r8169/rx_d2_draft.md` §6）。
     */
    uint64_t rx_slot_wait();

    /// 取一槽（消费者线程）：最多拷 `cap` 字节，`*len_out` 是完整 L2 长度。
    /// 返回 false = 空环 / 槽环未 ready。
    bool rx_slot_take(uint8_t* dst, uint32_t cap, uint16_t* len_out);

    rx_slot_stats_t rx_slot_stats() const;

    // ── handle 编解码（dump/CI 断言要用，故公开）──────────────────
    static constexpr uint64_t handle_slot_mask = 0x000000000000FFFFull;
    static constexpr uint64_t handle_qid_mask  = 0x0000000000FF0000ull;
    static constexpr uint64_t handle_qid_shift = 16;
    static constexpr uint64_t handle_gen_shift = 32;

    static constexpr uint64_t make_handle(uint16_t slot, uint8_t qid, uint32_t gen)
    {
        return (uint64_t)slot
             | ((uint64_t)qid << handle_qid_shift)
             | ((uint64_t)gen << handle_gen_shift);
    }
    static constexpr uint16_t handle_slot(uint64_t h)
    { return (uint16_t)(h & handle_slot_mask); }
    static constexpr uint8_t handle_qid(uint64_t h)
    { return (uint8_t)((h & handle_qid_mask) >> handle_qid_shift); }
    static constexpr uint32_t handle_gen(uint64_t h)
    { return (uint32_t)(h >> handle_gen_shift); }

    // ── 观测 ─────────────────────────────────────────────────────
    phase_t phase() const { return phase_; }

    // ── net::device 身份 / 观测 ─────────────────────────────────
    const char* name() const override { return "r8169"; }
    /// 数据面全开（TX + 正式 RX）。S0-c 之前 `tx_ready` 只代表 TX 面，
    /// RX 需要显式 `rx_start()`；届时由 `rx_ready()` 补全判据。
    bool ready() const override
    {
        return phase_ == phase_t::tx_ready && rx_.state == rx_state_t::ready;
    }
    bool link_up() const override { return link_state_ == link_state_t::up; }
    uint32_t link_speed_mbps() const override { return link_speed_mbps_; }
    bool link_full_duplex() const override { return link_full_duplex_; }
    uint16_t vendor_id() const { return vendor_id_; }
    uint16_t device_id() const { return device_id_; }
    uint8_t  revision() const { return revision_; }
    uint32_t xid() const { return xid_; }
    r8169_abi::device::mac_version mac_version() const { return mac_version_; }
    const char* chip_name() const { return chip_name_; }
    const char* fw_name() const { return fw_name_; }

    /// 寄存器窗口（第一个可用内存 BAR）的位置与尺寸。
    uint8_t  bar_index() const { return bar_index_; }
    uint64_t bar_pa() const { return bar_pa_; }
    uint64_t bar_bytes() const { return bar_bytes_; }

    const stats_t& stats() const { return stats_; }
    link_state_t link_state() const { return link_state_; }

    /// 站 MAC（MAC0/MAC4）。`tx_setup()` 成功后读一次并缓存；
    /// 返回 false = 缓存尚无效（还没成功 online）。
    bool station_mac(uint8_t out[6]) const override;

    /// PHY 段日志落点。nullptr = 落 klog 持久环。
    void set_log_sink(const r8169_log_sink& sink) { log_sink_ = sink; }

    /// MSI-X 面观测（未建立时 vector=0xFF、cap=0、active=false）。
    bool    msix_active() const { return msix_active_; }
    uint8_t msix_vector() const { return msix_vector_; }
    uint8_t msix_cap_offset() const { return msix_cap_off_; }
    uint16_t msix_vectors() const { return msix_vectors_; }
    uint16_t msix_ctrl_at_probe() const { return msix_ctrl_at_probe_; }
    uint16_t intr_mask_armed() const { return intr_mask_armed_; }

    /// MSI-X 表现场快照（诊断用）：表项 0 的 addr/upper/data/control +
    /// 能力寄存器 Message Control。未建立 / 表未映射时 `table_mapped=false`。
    struct msix_snapshot_t {
        bool     table_mapped;
        uint64_t table_pa;
        uint32_t entry_addr;
        uint32_t entry_upper;
        uint32_t entry_data;
        uint32_t entry_control;
        uint16_t cap_ctrl;
        uint8_t  vector;
        uint32_t cpu_id;
        uint32_t apic_id;
    };
    bool msix_snapshot(msix_snapshot_t* out) const;

    // ── 寄存器现场（诊断用，只读）────────────────────────────────
    uint16_t hw_intr_status() const;   ///< IntrStatus 当前值（W1C，读不清）
    uint16_t hw_intr_mask() const;     ///< IntrMask 当前值
    /// `next_to_clean` 所属批次的**批尾**描述符 opts1（最高位 = DescOwn）。
    /// 环未建立返回 0；越界/无批次返回 0xFFFFFFFF。
    uint32_t tx_head_opts1();

    /**
     * 寄存器直读/直写（仅诊断与静默/回读使用；数据面走描述符）。
     * 未映射时返回 0xFFFFFFFF / 写入无效 —— 调用方必须先用 `phase()`
     * 保证已 locate。
     */
    uint32_t read_reg(uint32_t off) const;
    void     write_reg(uint32_t off, uint32_t value);
    uint8_t  read_reg8(uint32_t off) const;
    void     write_reg8(uint32_t off, uint8_t value);
    uint16_t read_reg16(uint32_t off) const;
    void     write_reg16(uint32_t off, uint16_t value);

    /// MMIO 写屏障：回读一个与写操作无关的寄存器把写压到设备。
    /// 所有“写完立刻回读校验”的路径在写与回读之间都要过它。
    void flush_mmio() const;

    /// 默认 MTU / 单帧最大 L2 长度（含 14 B 头、不含 FCS）。
    /// 与 IPC/协议前端的参数上界必须一致，故公开。
    static constexpr uint16_t default_mtu_bytes       = 9000;
    static constexpr uint16_t default_max_frame_bytes = default_mtu_bytes + 14;

private:
    // ── 环与槽位 ─────────────────────────────────────────────────
    static constexpr uint16_t tx_desc_count = 256;
    static constexpr uint16_t min_frame_bytes = 14;
    static constexpr uint16_t max_frame_bytes = default_max_frame_bytes;

    /// 环深必须是 2 的幂（`next_index` 用取模通用式，但位图容量按 256）。
    static_assert((tx_desc_count & (tx_desc_count - 1)) == 0,
                  "TX ring depth must be a power of two");
    static_assert((tx_desc_count + 63) / 64 == 4,
                  "flying_slots_raw_map[] length must match tx_desc_count");

    static constexpr uint64_t token_none = 0;
    static constexpr uint32_t slot_generation_init = 1;

    struct alignas(64) TX_complex_t {
        phyaddr_t                  ring_pa;  ///< 环物理基址（TSAD 写它）
        r8169_abi::desc::tx_desc*  ring;     ///< 环虚拟视图（PHYACC_VA）

        uint16_t next_to_use;    ///< 下一个可写槽（软件游标）
        uint16_t next_to_clean;  ///< 下一个待回收的**批首**槽

        bitmap_base flying_slots;
        uint64_t    flying_slots_raw_map[4];
        uint16_t    free_slots;  ///< 已扣除留空那一个的可用槽数

        /// 仅在批首槽上有意义：该批的最后一个槽号。
        uint16_t batch_last_slot[tx_desc_count];

        /// 仅在批尾槽上可能非 0：在飞批次 handle。
        uint64_t block_tokens[tx_desc_count];

        /// 每槽批次代数，只用于生成不重复 handle；环重建不清零。
        uint32_t slot_generation[tx_desc_count];

        spinlock_cpp_t TX_lock;

        /// 每槽一个单槽等待者（futex 语义：一槽最多一个人）。
        alignas(64) task* wait_slots[tx_desc_count];
    };

    // ── 阶段实现 ─────────────────────────────────────────────────
    /// 只读身份与 BAR 版面；不判家族门禁、不动 BusMaster。
    loc_code_t identify(pcie_type0::result* bars);

    /// absent → located：identity + 第一个可用内存 BAR 的 UC 映射。
    loc_code_t locate();

    /// → quiesced：中断关、停 TX/RX、内部复位、环寄存器零化并回读。
    /// @param polls_used 输出本次复位轮询次数（可为 nullptr）
    loc_code_t quiesce(uint32_t* polls_used);

    /// quiesced → phy_ready：固件格式校验 + 播放 + PHY 复位/通告/自协商/等链路。
    loc_code_t phy_bringup(const r8169_blob_desc* fw);

    /// → tx_ready：环内存 + TSAD + MTPS + ChipCmd.TE + TxConfig。
    loc_code_t tx_setup();
    void       tx_teardown();

    /// B2：Linux `rtl_hw_start_8168h_1` 的等价物（EPHY 表 / FIFO / pause
    /// 门限 / ERI / DLLPR / MAC OCP 尾段）。tx_setup 内调用。
    loc_code_t hw_start_8168h_1();

    /// B3：Linux `rtl_hw_init_8168g`（probe 期：停 TX/RX、清 NOW_IS_OOB、
    /// 0xe8de 两次握手 + 等 link-list share FIFO ready）。online() 调用。
    loc_code_t hw_init_8168g();

    /// Linux `pcie_set_readrq(4096)`：把 PCIe Device Control 的 MaxReadReq
    /// 抬到 4096 B。`rtl_jumbo_config()` 里**无条件**做这一步（readrq 默认
    /// 4096，只有 VER_17..26 的 jumbo 才降到 512），与 MTU 无关。失败不致命
    /// （性能提示，不是正确性前提），只记日志。online() 在 BusMaster 之后调用。
    void raise_max_read_req();

    /// → tx_ready 的最后一步：MSI-X only 的中断面。
    loc_code_t isr_setup();
    void       isr_teardown();

    /// ISR 本体（ISR 上下文）。返回 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE`
    /// 表示本次唤醒了至少一个等待者。
    uint64_t on_interrupt();

    /**
     * 回收核心：返回本次回收槽数；`woke_out` 报告是否取走了等待者。
     * 调用者不持 TX_lock（函数内部按 clamp 分段加锁/冲刷）。
     */
    uint16_t tx_reclaim_core(bool* woke_out);

    // ── PCI / BAR ────────────────────────────────────────────────
    /// 把 `bars.bars[idx]` 映射成 UC 窗口；成功时更新 bar_* 字段。
    loc_code_t map_mem_bar(const pcie_type0::result& bars, uint8_t idx,
                           vm_interval* mapped_out,
                           volatile uint8_t** regs_out);

    /// 能力链上找第一个指定 ID 的能力；返回 0 = 未找到。
    uint8_t find_capability(uint8_t cap_id) const;

    // ── 内部复位 / 静默 ──────────────────────────────────────────
    /// `ChipCmd = CmdReset` → 等自清（100 × 100 µs）；不重试。
    loc_code_t hw_reset(uint32_t* polls_used);

    /// 显式零化三个环基址寄存器并回读；不一致返回 SRC_LOC()。
    loc_code_t zero_ring_registers();

    // ── PHY / 固件 ───────────────────────────────────────────────
    bool phy_ocp_usable() const;
    bool gphy_ocp_read(uint32_t addr, uint16_t* out);
    bool gphy_ocp_write(uint32_t addr, uint16_t val);
    bool mac_ocp_read(uint32_t reg, uint16_t* out);
    bool mac_ocp_write(uint32_t reg, uint16_t val);
    /// Linux `r8168_mac_ocp_modify`：读-改-写（mask 清位、set 置位）。
    bool mac_ocp_modify(uint32_t reg, uint16_t mask, uint16_t set);

    /// Linux `phy_modify_paged`：页内 `reg` 读-改-写（`mask` 清位、`set` 置位）。
    bool gphy_modify_paged(uint32_t page, uint32_t reg, uint16_t mask,
                           uint16_t set);
    /// Linux `r8168g_phy_param`：页 0x0a43 的 0x13/0x14 间接窗口，对内部
    /// 参数 `parm` 读-改-写（固件用的是同一个窗口）。
    bool gphy_param(uint16_t parm, uint16_t mask, uint16_t set);

    // ── ERI（ExGMAC 扩展空间）/ EPHY 窗口（B 组配置对齐 Linux）────
    /// Linux `rtl_eri_write`：ERIDR=val → ERIAR=WRITE|mask|addr → 等 FLAG 清。
    bool eri_write(uint32_t addr, uint32_t mask, uint32_t val);
    /// Linux `rtl_eri_read`：ERIAR=READ|MASK_1111|addr → 等 FLAG 置 → 读 ERIDR。
    bool eri_read(uint32_t addr, uint32_t* out);
    /// Linux `rtl_w0w1_eri`：读-改-写（`set` 置位、`clear` 清位）。
    bool eri_modify(uint32_t addr, uint32_t set, uint32_t clear);

    /// Linux `rtl_ephy_read/write`（EPHYAR 窗口，MAC 侧内嵌 PHY）。
    bool ephy_read(uint32_t reg, uint16_t* out);
    bool ephy_write(uint32_t reg, uint16_t val);

    /// MII 寄存器（标准 0x00..0x1f，经 GPHY_OCP）。
    bool mii_read(uint32_t reg, uint16_t* out);
    bool mii_write(uint32_t reg, uint16_t val);

    /// 固件 blob 的格式校验 + opcode 播放（无文件系统依赖）。
    bool play_firmware(const r8169_blob_desc& fw);

    /// Linux `rtl8168h_2_get_adc_bias_ioffset`：经 MAC OCP 0xdd02/0xdd00
    /// 读回 ADC bias 标定值。返回 false = 通道读失败（调用方跳过写入）。
    bool adc_bias_ioffset(uint16_t* out);

    /// Linux `rtl8168h_2_hw_phy_config` 在固件播放之后的 9 条 PHY 补丁
    /// （CHIN EST / R-tune / 10M / ADC bias / rlen / PFM / 10M PLL / ALDPS /
    /// EEE）。顺序与参考驱动逐条对应，不合并。
    loc_code_t phy_config_8168h_tail();

    /// PHY 软复位 → 写通告 → 重启自协商 → 有界等链路。
    loc_code_t phy_reset_and_autoneg(uint32_t link_timeout_ms,
                                     uint32_t* waited_ms, bool* up);
    loc_code_t phy_wait_link(uint32_t timeout_ms, uint32_t* waited_ms, bool* up);
    /// 链路连续稳定窗口：link 必须连续 `settle_ms` 不翻转才算稳。
    /// v1 剪枝：**只有 `online()` 调用它**，把「物理链路稳定」收敛成
    /// online 的唯一出口条件；数据面不再判链路（见 tx_link_stability_draft.md）。
    loc_code_t phy_wait_link_stable(uint32_t settle_ms, uint32_t budget_ms,
                                    uint32_t* waited_ms);
    bool phy_read_status(bool* link, bool* aneg_done, uint16_t* bmsr_raw);
    void observe_link_state();

    // ── 小工具 ───────────────────────────────────────────────────
    static uint16_t next_index(uint16_t idx)
    {
        ++idx;
        return idx == tx_desc_count ? 0 : idx;
    }

    static uint16_t next_rx_index(uint16_t idx)
    {
        ++idx;
        return idx == rx_desc_count ? 0 : idx;
    }

    uint16_t free_slots_locked() const;
    bool slot_busy_locked(uint16_t idx) const { return TX.flying_slots[idx]; }

    /// PHY 段日志：有 sink 走 sink，否则落 klog；前缀 `[r8169] ` 在实现侧补。
    void log_line(uint8_t level, const char* fmt, ...)
        __attribute__((format(printf, 3, 4)));

    // ── 字段 ─────────────────────────────────────────────────────
    pcie_cfg::bdf_t bdf_;
    phase_t          phase_;
    uint16_t         vendor_id_;
    uint16_t         device_id_;
    uint8_t          revision_;

    // 芯片身份（locate() 从 TxConfig 读 XID 后填充）
    uint32_t                       xid_;
    r8169_abi::device::mac_version mac_version_;
    const char*                    chip_name_;
    const char*                    fw_name_;

    r8169_log_sink log_sink_;

    // 寄存器窗口（第一个可用内存 BAR；不假定 BAR0）
    uint8_t            bar_index_;
    uint64_t           bar_pa_;
    uint64_t           bar_bytes_;
    volatile uint8_t*  regs_;
    vm_interval        bar_map_;      ///< 已解析的映射区间（unmap 用）
    bool               bar_mapped_;
    pcie_type0::result bars_;         ///< MSI-X 表 BAR 选址要用

    // 接管时现场证据
    uint16_t chipcmd_at_probe_;
    uint16_t intrmask_at_probe_;
    uint16_t intrstatus_at_probe_;
    uint32_t txconfig_at_probe_;
    uint32_t tsad_at_probe_lo_;
    uint32_t tsad_at_probe_hi_;

    // 链路观测
    link_state_t link_state_;
    uint32_t     link_speed_mbps_;
    bool         link_full_duplex_;

    // 站 MAC 缓存（tx_setup 成功后填充）
    uint8_t mac_[6];
    bool    mac_valid_;

    // ── MSI-X 现场 ───────────────────────────────────────────────
    uint8_t          msix_cap_off_;
    uint16_t         msix_vectors_;
    uint16_t         msix_ctrl_at_probe_;
    uint8_t          msix_table_bir_;
    uint32_t         msix_table_offset_;
    uint64_t         msix_table_pa_;
    uint64_t         msix_table_bytes_;
    volatile void*   msix_table_va_;
    vm_interval      msix_table_map_;   ///< 表 BAR 的 UC 映射区间（unmap 用）
    bool             msix_table_mapped_;
    uint8_t          msix_vector_;
    uint32_t         msix_cpu_id_;
    uint32_t         msix_x2apic_id_;
    uint16_t         intr_mask_armed_;   ///< **唯一真值源**：ISR 出口只写它
    /// 保护 `intr_mask_armed_` 与「写 `IntrMask`」这一对动作。
    ///
    /// 为什么必须是一把锁：disarm 若先把 RX 位从掩码里摘掉，而飞行中的 ISR
    /// 出口随后把旧值写回去，环可能已经释放 → 下一帧 UAF。锁序：叶锁，
    /// 与 `TX_lock`、RX 槽环锁都不嵌套（ISR 先 drain 释放槽环锁，再取本锁）。
    spinlock_cpp_t   intr_mask_lock_;
    bool             msix_active_;
    volatile uint32_t isr_inflight_;

    TX_complex_t TX;
    stats_t      stats_;

    // ── RX（D0）────────────────────────────────────────────────────
    /// RX 环 + 缓冲池。环 4 KiB、缓冲 256 × 16 KiB（逐块申请）。
    ///
    /// `buf_pa[]` 留一份物理地址表，是为了 teardown 时能逐块 free；
    /// 描述符里的 `addr` 虽然硬件不覆写，但不能拿「设备内存里的值」
    /// 当释放依据（一旦被误写就 double free / 泄漏）。
    struct alignas(64) RX_complex_t {
        phyaddr_t                 ring_pa;
        r8169_abi::desc::rx_desc* ring;      ///< PHYACC_VA 视图
        phyaddr_t                 buf_pa[rx_desc_count];
        uint16_t                  next_to_clean;
        rx_state_t                state;

        /// tally dump 的 DMA 目标（一页里用前 64 B；64 B 对齐要求由页对齐覆盖）。
        phyaddr_t                 tally_pa;
        volatile uint8_t*         tally_va;

        bool                      armed;     ///< D1 过渡标志：RX 原因位已在 IntrMask
                                              ///< （S0 后由 `rx_start/stop` 直接维护
                                              ///< `intr_mask_armed_`，此标志删除）

        /// D1 过渡：本次 `rx_arm()` 是否**自己**启动了 RX。
        /// online 已经常开 RX 时为 false —— 此时 `rx_disarm()` 只摘槽环、
        /// 不 `rx_stop()`，否则会把 online 拥有的环一起拆掉。
        bool                      arm_started_rx;

        /// ── D1 槽环（CPU 内存，单生产者 ISR / 单消费者作业线程）──
        /// `meta[]` 与 `pa[]` 是定长成员：槽环深度上限 1024，不动态分配
        /// 元数据；只有缓冲区本身逐槽从 FPA 申请。
        uint32_t   slot_depth;
        uint32_t   slot_stride;
        uint16_t   slot_len[rx_slot_depth_max];
        phyaddr_t  slot_pa[rx_slot_depth_max];
        uint64_t   slot_head;
        uint64_t   slot_tail;
        uint64_t   slot_enqueued;
        uint64_t   slot_consumed;
        uint64_t   slot_dropped;
        uint64_t   slot_oversize;
        uint64_t   slot_wake_calls;
        uint64_t   slot_wake_safety;
        task*      slot_consumer;    ///< D2 单槽；D1 恒 nullptr
        bool       slot_ready;
    };

    /// RX 原因位（Linux `rtl_irq_mask` 的 RX 半边）。
    /// D0 不 arm；**正式 RX 的 `rx_start()`** 把它 OR 进 `intr_mask_armed_`
    /// （S0 之前的过渡实现是 D1 的 `rx_arm()`）。
    ///
    /// `RxOK` 在 `RX128_INT_EN` 下不是「一帧一次」，所以帧数只能数描述符；
    /// 中断次数只在「证明中断真的在走」时当证据。
    static constexpr uint16_t rx_intr_mask = static_cast<uint16_t>(
        r8169_abi::bits::RxOK | r8169_abi::bits::RxErr |
        r8169_abi::bits::RxOverflow | r8169_abi::bits::RxFIFOOver);

    RX_complex_t rx_;
    /// 保护槽内容 + 游标 + 计数 + consumer（`rx_.slot_*`）。
    /// ISR 侧 IF=0 直接取；消费者侧用关中断版 guard；叶锁，不与
    /// `TX_lock` / `intr_mask_lock_` 嵌套。
    spinlock_cpp_t rx_slot_lock_;
    rx_stats_t   rx_stats_;
    rx_report_t  rx_report_;

    rx_sample_t  rx_samples_[rx_sample_capacity];
    uint32_t     rx_sample_count_;

    /// 扫描主体（`rx_poll()` / `rx_drain()` 共用）。`deliver=true` 时
    /// 走正式 RX：帧级校验 → 分类 → 已注册 sink 投递（S0；过渡期
    /// `rx_arm()` 下仍把 0x88B5 拷进槽环）；`false` 时只分类计数（D0）。
    uint32_t rx_scan(uint32_t max_frames, bool deliver, bool* woke_out);

    /// 槽环入槽（ISR 上下文）。返回 true = 真的进槽。
    /// `woke_out`：本次入槽取走了等待者并 `bq_flush_pending` 时置 true。
    bool rx_slot_enqueue(const uint8_t* frame, uint16_t len,
                         bool* woke_out = nullptr);

    /// `rx_poll()` 内部：把 idx 槽的交付视图拷进取样（若还有空位）。
    void rx_take_sample(uint16_t idx, uint16_t len_with_fcs, uint16_t len_l2,
                        uint32_t opts1, uint32_t opts2);

    /// 交还一条描述符（整写 opts2/opts1，保留 eor）。
    void rx_rearm(uint16_t idx);
};
