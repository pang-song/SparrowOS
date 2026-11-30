#pragma once
/**
 * device_v1.hpp — kernel.elf 独占的 e1000e 设备对象（v1：第一跳，只到 TX 可用）
 *
 * 定位
 * ----
 *   本头**故意**与 kernel 世界耦合：直接用 `pcie_cfg`（ECAM）、`phyaddr_t`
 *   （PHYACC 窗口）、`spinlock_cpp_t`、`bitmap_base`、调度器的单槽阻塞原语。
 *   硬件契约（寄存器偏移 / 位 / 描述符布局）一律从同目录的 `csr/desc/device` 契约头取，
 *   本头不重复定义任何数值。
 *
 * 第一跳的目标与边界（2026-11-25 设计方口径）
 * ------------------------------------------
 *   · 目标：**在 QEMU 的 82574L 上跑通 `send_frame_async`** —— locâte → 静默
 *     → 分配/编程 TX 环 → `TCTL.EN=1` → 提交一批帧 → 看到 DD 回收。
 *   · 到此为止：**不做** NVM 校验、**不做** PHY 初始化、**不读** MAC 地址、
 *     **不建** RX 环、不碰电源管理、不写任何复位位。
 *
 * 第二跳（2026-11-26 设计方口径）：TX 中断面 + 真阻塞等待
 * ------------------------------------------------------
 *   · `probe()` 现在还会建立 **MSI（单向量，非 MSI-X）** 并把 `IMS.TXDW`
 *     放开；`tx_wait_on()` 不再轮询，而是走 `block_if_equal_slot` 真睡，
 *     由 ISR 里的 `tx_reclaim()` 翻谓词 + `bq_flush_pending` 唤醒。
 *   · 本跳只启用 `TXDW` 一个原因。其余位即使被硬件置起也**不投递**；
 *     ICR 里读到的未启用位只计数，并 `IMC` 摘掉（mask-on-fault），避免
 *     「读到了但没人处理」变成静默丢事件。
 *   · **没有超时出口**：`block_if_equal_slot` 只有「被唤醒」一条路。硬件
 *     不发中断时等待者会一直睡，可观测性交给 ISR 计数与 CI；将来需要时
 *     另立「硬件专属超时巡逻线程」，不在本跳偷偷加轮询。
 *   · MSI-X 若被固件/init.elf 残留置了 Enable，本跳**防御性清零并记录**
 *     （MSI-X Enable=1 时硬件不会走 MSI），否则 MSI 永远等不到消息。
 *   · 仍然不做 RX / PHY / NVM / MAC；`tx_ready` 只代表「TX 环 + TX 中断」
 *     可用，不是全量 online。
 *   · 真机 I219（`8086:550b` 等 PCH 家族）**写段门禁拒绝**：TX-only 半上线会把
 *     设备留在「TCTL 开了、PHY/NVM 没初始化」的状态，宁可显式失败。允许
 *     名单 = 82574 / 82574LA / 82583V（Linux 同一份 `e1000_82574` 代码路径，
 *     QEMU 模型就是 82574L）。
 *   · 第三跳（H0 只读取证，2026-11-26）：门禁从 `locate()` 后移到 `probe()`
 *     的写段入口 —— I219 可以 `locate()` 拿到 BAR 映射并只读诊断（`e1000e
 *     phy` / `e1000e regs`），但 `probe()` 在 `quiesce()` 写硬件之前拒绝它。
 *     只读挂载（`attach_readonly` / `detach_readonly`）保存 Command 原值、
 *     只置 MEM、读完卸载并恢复；PHY 访问只有 MDIC 读（addr=1）。
 *   · 第四跳（H1 复用过桥，2026-11-26）：PHY 拆成 `e1000e_phy::family_ops`
 *     profile（见 `phy_access.hpp`），`probe()` 在 quiesce 与 tx_setup 之间
 *     插入 PHY 段（prepare/reset/ID/power-up/copper_setup/link 观测），
 *     成功后阶段是 `phy_ready`。家族判断只在 `profile_for()` 一处；
 *     共用层（本文件）不出现 `if (pch)`。82574 profile 先落地，H2 只加
 *     PCH profile。link 状态**只观测**，不是 online 的成败条件。
 *
 * 批次语义（为什么「一批一个 RS」）
 * --------------------------------
 *   `send_frame_async` 一次提交 N 帧，每帧**一个**描述符（不做帧内分段、
 *   不做 TSO）。每帧置 `EOP | IFCS`，**只有整批最后一帧置 `RS`**。
 *   因此：
 *     · 硬件只对「带 RS 的那个描述符」写回 DD —— 中间帧的描述符**永远不会**
 *       被写回。回收必须按「批」而不是按「槽」推进，见 `tx_reclaim()`；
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
 * 生命周期（本跳只有这四态）
 * -------------------------
 *   absent ──probe──> located ──probe──> quiesced ──probe──> tx_ready
 *                          ^                                  │
 *                          └──────── off 线后重来 ← offline ───┘
 *   任意一步失败 → failed（`offline()` 仍可把 failed 拉回 quiesced）。
 *   `offline()` 保留 BAR 映射与 phase >= quiesced 的硬件静默态；不 detach。
 *   `probe()` 在 quiesced / tx_ready 上可重入式重跑（先 offline 再 probe 是
 *   推荐用法；直接 probe 会先做一次静默）。
 *
 * 对象存放
 * --------
 *   `bitmap_base` 持有指向自身成员的指针 → **禁止拷贝/移动**。调用方必须把
 *   实例放在静态存储上并 `new (ptr) e1000e_device_v1_t(bdf)`（禁止全局 C++
 *   构造函数；`-Werror=class-memaccess` 也不允许 memset 代替构造）。
 */
#include <stdint.h>

#include "abi/src_loc.h"                                   // loc_code_t / SRC_LOC()
#include "arch/x86_64/PCIe/pcie_config.h"                  // pcie_cfg::bdf_t
#include "arch/x86_64/PCIe/pcie_type0_bars.h"              // pcie_type0::result（identify 输出）
#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // 寄存器偏移
#include "arch/x86_64/core_hardwares/e1000e/desc.hpp"       // desc::tx / txd_cmd / txd_stat
#include "arch/x86_64/core_hardwares/e1000e/device.hpp"     // device::id / mac_type
#include "arch/x86_64/core_hardwares/e1000e/phy_access.hpp" // family_profile / phy_ctx
#include "lib/bitmap.h"                                     // bitmap_base
#include "memory/memory_base.h"                             // phyaddr_t
#include "util/lock.h"                                      // spinlock_cpp_t

class task;   // wait_slots[]：单槽等待者（Scheduler/kthread_abi.h block_if_equal_slot）
struct interrupt_token_t;

class e1000e_device_v1_t;
/// ISR 入口：`interrupt_token_t.func` 直接取它的地址；token_private 存 this。
uint64_t e1000e_v1_tx_isr(interrupt_token_t* token);

/**
 * 一帧的物理视图。**缓冲归调用方**：驱动不复制、不分配、不回收帧内存，
 * 只把 `frame_base` 写进描述符。调用方必须保证这段物理内存在帧完成前
 * 不被释放/复用（这是零拷贝的代价，也是 `block_token` 存在的理由）。
 */
struct mac_frame_descriptors_t {
    phyaddr_t frame_base;   ///< 从 14 B 以太头开始的**物理**地址
    uint16_t  len;          ///< 含 14 B 头、**不含** FCS（FCS 由硬件按 IFCS 追加）
};

/**
 * PHY 段日志落点（H1）。为什么需要它：
 *   · 运行时 `klog::printk` 只落**持久环**，不直接上串口——TCG 没有日志卷时
 *     串口看不到；而 online 的 PHY 步骤恰恰是 CI 要检查的证据；
 *   · kshell 命令有 `exec_log_slice`（命令输出切片，逐行上串口），但它属于
 *     上层，device 对象不该反向依赖它。
 * 于是这里只放一个「变参打印」的函数指针：kshell 传切片后端，其它调用方
 * 不设（= 落 `klog::printk` 持久环）。格式串在 device 侧统一补 `[e1000e] `。
 */
struct e1000e_log_sink {
    void (*print)(void* ud, uint8_t level, const char* fmt, ...);
    void* ud;
};

class e1000e_device_v1_t {
    friend uint64_t e1000e_v1_tx_isr(interrupt_token_t* token);

public:
    /// 本跳能到达终点的阶段（全量 online 的 9 态在后续跳补齐）。
    enum class phase_t : uint8_t {
        absent = 0,   ///< 未定位；只有构造后的初值
        located,      ///< 配置空间身份 + BAR0 已映射，尚未碰设备状态机
        quiesced,     ///< IMC=~0、TCTL/RCTL.EN=0、环寄存器已零化并回读
        phy_ready,    ///< H1：PHY 已 prepare/reset/上电/自协商（link 只观测）
        tx_ready,     ///< TX 环已编程、TCTL.EN=1：`send_frame_async` 可用
        failed,       ///< 任意一步失败；offline() 可回到 quiesced
    };

    /// 链路观测结果（H1 只记录，**不是** online 的成败条件）。
    enum class link_state_t : uint8_t {
        unknown = 0,
        down,
        up,
    };

    /// 计数与证据。`stats()` 只读快照，kshell 打印用；所有写者都在 TX_lock 内。
    struct stats_t {
        uint64_t batches_submitted;
        uint64_t frames_submitted;
        uint64_t batches_completed;
        uint64_t frames_completed;
        uint64_t doorbells;         ///< TDT 写次数（一批一次）
        uint64_t reclaimed_slots;   ///< 回收的槽数累计
        uint64_t rejected_not_ready;///< phase != tx_ready 的提交
        uint64_t rejected_no_room;  ///< 留一空槽后仍放不下
        uint64_t rejected_bad_len;  ///< len < 14 或 > max_frame_bytes（默认 9014）
        uint64_t rejected_bad_arg;  ///< desc_arr / out_wait_token 为空
        uint64_t bad_status_slots;  ///< 完成时见到 EC/LC/TU 的槽数（不致命，只记账）
        uint64_t tx_stuck_polls;    ///< 队头批次连续 N 轮未完成的自增计数
        uint64_t last_completed_handle;
        // ── 第二跳：TX 中断面 / 阻塞等待 ──────────────────────────
        uint64_t tx_irqs;           ///< ISR 里命中 ICR.TXDW 的次数
        uint64_t rx_irqs;           ///< ISR 里命中已 arm 的 RXT0/RXDMT0 的次数（D1）
        uint64_t isr_entries;       ///< ISR 进入次数（含空 ICR）
        uint64_t isr_spurious;      ///< 进入但 ICR==0（假中断/共享向量）
        uint64_t isr_unhandled;     ///< ICR 里出现未启用原因的次数（已 mask-on-fault）
        uint64_t wait_calls;        ///< tx_wait_on 调用次数
        uint64_t wait_blocks;       ///< 真的落槽睡下去的次数
        uint64_t wait_wakeups;      ///< 由 ISR/offline 唤醒返回的次数
        uint64_t wait_races;        ///< 进 tx_wait_on 时谓词已翻、直接返回的次数
        uint64_t wait_spurious;     ///< 醒来但谓词仍相等的次数（正常恒 0）
        uint64_t wait_aborted;      ///< 醒来发现 phase 已离开 tx_ready（offline 放弃）
        uint64_t teardown_isr_busy; ///< teardown 时 ISR 仍在飞、跳过环释放的次数
    };

    /**
     * `e1000e phy` 的只读取证快照（H0：只读诊断，不改变设备持久状态）。
     *
     * 分两段来源，**PHY 读失败也要保留 MAC 侧**（H2 才知道从哪一步开始）：
     *   · MAC 侧（BAR0 直读）：FWSM / EXTCNF_CTRL / CTRL / CTRL_EXT / STATUS /
     *     KMRNCTRLSTA / RAR0 / PBA；
     *   · PHY 侧（MDIC addr=1）：PHY ID（PHYSID1/2）、BMCR、BMSR。
     *
     * `id_ok` 是 MDIC 传输判据（READY=1 && ERROR=0 && 回读 reg 字段 == 请求）
     * 在两次 ID 读上的合取；`mdic_*` 三项是该合取的分解，供日志逐项打印。
     */
    struct phy_report_t {
        bool     id_ok;           ///< PHY ID 读成功（两半都满足 READY/ERROR/echo）
        uint32_t phy_id;          ///< PHYSID1 << 16 | PHYSID2（失败时可能是垃圾）
        uint32_t expect_id;       ///< 家族 profile 的期望 PHY ID（0x015400A0 表尾缺省）
        bool     mdic_ready;
        bool     mdic_error;
        bool     mdic_echo_ok;
        uint16_t bmcr;
        uint16_t bmsr;
        uint32_t ctrl;
        uint32_t ctrl_ext;
        uint32_t status;
        uint32_t fwsm;
        uint32_t extcnf_ctrl;
        uint32_t extcnf_size;     ///< H2e：扩展配置区长度（决定 sw_lcd 是否有活）
        uint32_t fextnvm;         ///< H2e：bit27 = SW_CONFIG_ICH8M（LCD/OEM 是否需 SW 补）
        uint32_t phy_ctrl;        ///< H2e：GBE_DISABLE / D0A_LPLU（oem_bits 的输入）
        uint32_t kmrnctrlsta;
        uint32_t pba;
        uint8_t  rar[6];          ///< RAR0（RAL0/RAH0），线上 src 的权威来源
    };

    // ── 构造（BDF 由调用方注入；本跳不做内部枚举）────────────────
    /**
     * 构造函数只做「零状态 + 绑定 bdf + `flying_slots.enable(raw_map, 256)`」。
     *
     * 为什么必须显式 enable：`bitmap_base` **没有构造函数**（`bitmap`/`bitcount`
     * 是裸成员），不 enable 就是一个野指针；而 `TX_complex_t` 因为含
     * `spinlock_cpp_t` 又不是 POD，不能靠 memset。这是本头里唯一「清零 ≠ 构造」
     * 的落点，改动时不要顺手把它换成 `__builtin_memset`。
     *
     * 构造**不碰硬件**；`probe()` 才触碰设备。
     */
    explicit e1000e_device_v1_t(const pcie_cfg::bdf_t& bdf);

    e1000e_device_v1_t(const e1000e_device_v1_t&) = delete;
    e1000e_device_v1_t& operator=(const e1000e_device_v1_t&) = delete;

    // ── 生命周期 ─────────────────────────────────────────────────
    /**
     * 定位 → 静默 → TX 环就绪 → **建立 MSI 并放开 TXDW**。失败返回
     * `SRC_LOC()`，并把 `phase()` 置 `failed`（已分配的资源在返回前释放，
     * 不留给下一次 probe 猜）。
     *
     * 静默序列（跨二进制残留纪律，见 e1000e_kernel_lifecycle_scope_draft §3.1）：
     *   `IMC=~0` → 读 `ICR` 清 → `TCTL.EN=0` / `RCTL.EN=0` → 零化 10 个环
     *   寄存器并回读 → 记录 `CTRL_EXT.IAME`（上游若开了它，读 ICR 会顺带
     *   屏蔽全部中断，所以 ISR 每次退出都重写 `IMS`，见 `on_interrupt()`）。
     *
     * 中断面（第二跳）：
     *   1. 能力链找 MSI（0x05）与 MSI-X（0x11）；MSI 必须存在，否则失败；
     *   2. MSI-X 若 Enable=1 → 防御性清零并记录（否则 MSI 不会投递）；
     *   3. `out_interrupt_vec_alloc()` 在当前 CPU 申请向量；
     *   4. 按 x2APIC ID 编程 Message Address/Data，保持 Enable=0；
     *   5. `IMC=~0` → 读 ICR 清残留 → `IMS = TXDW` → 最后置 MSI Enable；
     *   6. 回读 Message Control 与 IMS，确认 `ENABLE=1` 且 `TXDW` 已置。
     */
    loc_code_t probe();

    /**
     * 停中断 → 停 TX → 有界等待在飞批次 → 零化环寄存器并回读 → **回读通过后**
     * 才释放环内存 → phase=quiesced（保留 BAR 映射）。
     *
     * 中断面的拆除顺序（与建立反序，任何一步失败都不提前 free 环）：
     *   1. `IMC=~0`（先断投递）；
     *   2. 配置空间 MSI Enable=0；
     *   3. 有界等 ISR in-flight 计数归零（防止释放向量/销毁对象时 ISR 还在跑）；
     *   4. `out_interrupt_vec_free()`；
     *   5. 放弃在飞批次：清 handle、`++slot_generation[]`、**取走等待者并唤醒**。
     *
     * 回读不通过时**绝不 free**：DMA 仍可能写这块内存。本跳的兜底是
     * 「隔离区」——把环寄存器指到一段永久全零的静态区（按最大合法环长预留），
     * 再释放原环；下一次 probe 会重新分配。
     *
     * 在飞批次的处置（有界等待仍没完成的）：按「放弃」处理。被唤醒的等待者
     * 只能知道「这批结束了」，**拿不到「发成功了还是被丢弃了」**（v1 没有
     * per-batch 状态位）；`tx_wait_on()` 醒来后先看 `phase()`，发现已离开
     * `tx_ready` 就返回 `SRC_LOC()` 而不是假装成功。纪律仍是：**offline 期间
     * 不做跨线程等待**（kshell 单线程天然满足）。
     *
     * `phase == located` 的对象从未被接管（典型：I219 在 probe 门禁处被拒，
     * 或只跑过 `e1000e phy` 的只读挂载）→ 直接返回 0，**不写任何 MAC 寄存器**，
     * 保留 BAR 映射。
     */
    loc_code_t offline();

    /**
     * 只读取证（H0）：把 PHY ID / FWSM / EXTCNF_CTRL / CTRL / CTRL_EXT /
     * STATUS / KMRNCTRLSTA / RAR0 / PBA 一次性读进 `*out`。
     *
     * 映射来源二选一：
     *   · `regs_ != nullptr`（对象已 locate）：直接用既有 UC 窗口，**不动**
     *     Command；
     *   · `regs_ == nullptr`：走 `attach_readonly()` 临时挂载 —— 保存 Command
     *     原值 → 只置 MEM（不置 BusMaster）→ BAR 探测/映射 → 读 → 卸映射 →
     *     恢复 Command。任何失败路径都会恢复（`detach_readonly()`）。
     *
     * 只写 MDIC 命令寄存器（读 PHY 事务的组成部分），不改 PHY、不碰
     * TCTL/RCTL/环寄存器。返回 0 仅当 PHY ID 读通过；MAC 侧读数在失败时
     * 仍然有效。
     */
    loc_code_t read_phy_report(phy_report_t* out);

    /**
     * H1：单条 PHY 分页读 / 写（`e1000e phyrd/phywr` 的底座）。
     *
     * 走本对象的 family profile（`profile_->ops->read_reg/write_reg`），
     * **不**另开直通后门：页选择 / 等待 / 超时都由家族实现负责。
     * 没有 profile（I219，H2 才有）或没有已映射窗口时：
     *   · profile 为空 → `SRC_LOC()`（调用方打印「no family profile」）；
     *   · `regs_ == nullptr` → 与 `read_phy_report` 相同的临时只读挂载
     *     （只置 Command.MEM，访问完恢复原值）。
     */
    loc_code_t phy_read(uint32_t page, uint32_t reg, uint16_t* out);
    loc_code_t phy_write(uint32_t page, uint32_t reg, uint16_t value);

    /**
     * NVM 字读（R0.5，只读）。`word_off` / `count` 是 NVM **字**。
     *
     * 落点理由：PCH 的 PHY 平台配置在 NVM 扩展配置区，每次 PHY 复位后必须由
     * SW 读出来重新写回（`e1000_sw_lcd_config_ich8lan()`）。这里只提供
     * 「读得对」的最小能力，回灌在 R0.6。
     *
     * 走本对象的 family profile（`profile_->ops->nvm_read`）。没有 profile
     * （82574，本轮未实现 EERD 路径）→ `SRC_LOC()`；`regs_ == nullptr` →
     * 与 `phy_read` 相同的临时只读挂载（只置 Command.MEM，读完恢复）。
     */
    loc_code_t nvm_read(uint16_t word_off, uint16_t count, uint16_t* out);

    /// 是否有家族 profile（= 是否被家族门禁放行）。I219 在 H1 为 false。
    bool has_family_profile() const { return profile_ != nullptr; }

    /// 家族是否提供 NVM 读（R0.5）。82574 家族的 `nvm_read` 是 `nullptr`
    /// （那一代走 EERD，本轮不实现），命令面据此给出准确报错而不是
    /// 「读失败」——两者含义不同：前者是「没有这条路」，后者是「硬件没应答」。
    bool has_nvm_reader() const
    {
        return profile_ != nullptr && profile_->ops != nullptr &&
               profile_->ops->nvm_read != nullptr;
    }

    /// PHY 段日志落点（H1）：nullptr = 落 klog 持久环；kshell 传命令输出切片。
    void set_log_sink(const e1000e_log_sink& sink) { log_sink_ = sink; }

    /**
     * H4 巨帧 PHY workaround 的开关，**默认关**（2026-11-29 实机定案）。
     *
     * 实机 A/B（`kshell_log_99WMX97NEJR7HQS5D93R`，同一次启动内两窗）：
     *   · 开（`769.16` bit13 清 / `769.23` bits11:5=0x37 / `776.20` /
     *     `776.23` / KMRN `CTRL`+`HD_CTRL`）→ `frames=0`、`gprc=0`、
     *     `crcerrs=62`、`rlec=41`，且**每帧比线上短 2 字节**、CRC 全错；
     *   · 关 → `frames>0`，样本 `len=60/1514`、`status=0x00000003`
     *     （无 CE）、内容逐字节正确。
     * 把这一块从 autoneg 之前挪到 link up 之后（A 段）**不改变**上述结果，
     * 所以是这一组写本身有害，不是时机。
     *
     * 语义上这也与 Linux 的默认一致：`e1000_lv_jumbo_workaround_ich8lan()`
     * 只在 `mtu > 1500` 时走 enable 分支；同一台机器上 Linux 是 MTU 1500
     * （走 disable 分支，等价于「不动这些寄存器」）且收包干净。本驱动的
     * MTU 默认 9000 是策略，不该因此把 RX 弄坏 —— 在找出 enable 分支里到底
     * 哪一条写有害之前，先保持与固件复位默认值一致（实测它们就等于
     * disable 分支的结果：769.23=0x8000、769.16 bit13=1、776.20=0xC021）。
     *
     * `e1000e online jumbo` 可显式打开，留给后续逐条 bisect。
     */
    void set_jumbo_phy(bool enable)
    {
        jumbo_phy_mask_ = enable ? kJumboMaskMacOnly : 0u;
    }
    bool jumbo_phy_enabled() const { return jumbo_phy_mask_ != 0; }

    /// 逐组开关（D0b1 bisect）：bit0 KMRN CTRL / bit1 769.23 /
    /// bit2 769.16 / bit3 776.20+776.23。0 = 整块不跑（默认）。
    void set_jumbo_phy_mask(uint32_t mask) { jumbo_phy_mask_ = mask; }
    uint32_t jumbo_phy_mask() const { return jumbo_phy_mask_; }
    /// MAC 侧那一条（`FFLT_DBG`）—— 本机唯一还没被证否的部分，也是
    /// `e1000e online jumbo` 默认打开的集合。
    static constexpr uint32_t kJumboMaskMacOnly = 1u << 4;
    static constexpr uint32_t kJumboMaskAll     = 0x1Fu;


    // ── 数据面（本跳唯一目标）─────────────────────────────────────
    /**
     * 按 `desc_arr[0..descs_count-1]` 的顺序把 N 帧从前到后倾倒到 TX 环，
     * 写完 TDT 门铃后**立即返回**；整批的 handle 写入 `*out_wait_token`。
     *
     * handle 编码（明文 u64，调用方可打印/转发，但**不要当鉴权凭证**）：
     *
     *   bit  0..15  批尾槽号（= 唯一带 RS 的那个槽，0..255）
     *   bit 16..23  TX 队列号（82574 = 0/1；v1 只用 queue 0，恒 0）
     *   bit 24..31  保留，写 0
     *   bit 32..63  per-slot generation（槽每完成一批 +1，见 TX_complex_t）
     *
     * 为什么需要 generation：槽号会被复用，只带槽号的 handle 无法区分
     * 「我这批」和「同一个槽上后来的那批」。回收时 `++slot_generation[槽]`，
     * 于是 handle 天然是**批次身份**而不是槽位身份；`tx_wait_on()` 的谓词
     * 就是「槽里的 handle 还等于我手上这个」，等价比较一次搞定 ABA。
     * 初值从 1 起（不是 0），保证任何合法 handle 都 ≠ `token_none`。
     * 环重建（offline → probe）**不清** generation：跨周期的旧 handle 必须
     * 继续被识别为「已完成」，否则会误等到新批次。
     *
     * 前置检查（全部在 TX_lock 内、且**先检查后写描述符**，失败不留半批）：
     *   1. phase == tx_ready；
     *   2. `desc_arr != nullptr` 且 `out_wait_token != nullptr`（**不接受空**：
     *      提交就必须拿 handle；不想等的人拿到后不去 `tx_wait_on` 即可）；
     *   3. `descs_count != 0` 且 `descs_count <= tx_desc_count - 1`；
     *   4. 每帧 `14 <= len <= max_frame_bytes`（H4 起默认 MTU 9000 → 9014）；
     *   5. 可用槽数（`TX.free_slots`，已扣掉留空的那一个）≥ descs_count
     *      —— 这一条是真正的准入判据；第 3 条的上界只是同一个恒等式的
     *      显式写法（`free_slots` 上限就是 `tx_desc_count - 1`），保留它是
     *      为了让 `descs_count == 0` 有一个明确的分类（否则 0 会通过
     *      「free_slots >= 0」而进入描述符循环，写一个空批的 handle）。
     * 任一不满足 → 返回 `SRC_LOC()`，环与位图保持不变、`*out_wait_token`
     * 不被写（调用方应先当它无效）。
     *
     * 描述符写法：每帧 `EOP|IFCS`，末帧再加 `RS`；`IDE` 永不置；
     * `TIDV/TADV` 保持 0。`TCTL.PSP` 在 TX 初始化时已置，短帧由硬件补齐。
     */
    loc_code_t send_frame_async(mac_frame_descriptors_t* desc_arr,
                                uint16_t descs_count,
                                uint64_t* out_wait_token);

    /**
     * 回收：从 `next_to_clean` 起逐**批**判 DD（只看批尾槽），完成则整批
     * 释放槽位、`++slot_generation[批尾]`、清 handle。返回本次回收的槽数。
     *
     * 为什么按批：中间帧的描述符不带 RS，**永远不会有 DD**。按槽判会永久卡住。
     *
     * 调用者：**主路径是 TX ISR**（`ICR.TXDW`）；保留公开入口是给诊断/轮询
     * 兜底用。两个调用者走同一份 `reclaim_core()`，语义完全一致。
     *
     * 唤醒纪律（锁序 `TX_lock > task_lock`）：
     *   · `TX_lock` 内只做「判 DD → 释放槽 → 翻谓词 → **取走** `wait_slots[批尾]`」，
     *     把 task* 收进栈上 clamp；
     *   · **出锁后**才 `bq_flush_pending()`（内部会拿 task_lock → sched_lock）；
     *   · 一次回收可能完成多批，clamp（64 格）装满时先出锁冲刷、再回来继续。
     *     已翻的谓词是重入安全的，不存在「冲刷期间新完成的批被漏掉」。
     *
     * 注意：`tx_reclaim()` 从 ISR 调用时，`bq_flush_pending()` 会在中断上下文
     * 里做状态迁移 + 跨核入队；这是 NVMe 完成路径已验证的形状，不是新发明。
     */
    uint16_t tx_reclaim();

    /**
     * 等待该 handle 对应的批次完成。**本跳是真阻塞**（调用号 9
     * `block_if_equal_slot`），不再轮询、**没有超时出口**。
     *
     * 三种结果必须分清：
     *
     *   · 返回 0 —— 该批次已完成。进入时谓词已翻（ISR 已经回收过）与
     *     「睡下后被 ISR 唤醒」同属成功，调用方不需要区分；
     *   · 返回 `SRC_LOC()` —— 参数非法（槽号越界 / 队列号不属于本对象 /
     *     generation 为 0），或进入/醒来时 `phase() != tx_ready`。
     *     **特别地：醒来后发现 phase 已离开 tx_ready，说明是 `offline()`
     *     放弃批次把你叫醒的**——本批没有完成，不要当成功。
     *
     * 谓词与锁：`block_if_equal_slot(&TX.TX_lock, &wait_slots[槽],
     * &block_tokens[槽], handle, wait_io)`。唤醒侧在 `tx_reclaim()` /
     * `offline()` 里翻谓词 + 取槽，出锁后再 flush。
     *
     * 纪律：**一批只允许一个等待者**。单槽 futex 的语义是「一槽最多一个人」，
     * 第二个等待者落进去会在 trap 内 panic（记账错误，不是可恢复错误）。
     *
     * 为什么没有超时：本跳的取舍是「先证明中断真的能唤醒」。硬件挂死时
     * 等待者会永久睡下去，可观测性由 `stats().tx_irqs / wait_blocks /
     * wait_wakeups` 与 CI 提供；将来若需要超时，另立硬件专属的巡逻唤醒
     * 线程，**不要**把这个函数改回轮询（否则「中断是否真的工作」又变成
     * 不可判定的）。
     *
     * handle 里带队列号但**不带设备实例号**：v1 单设备没有实际风险，但把它
     * 传给另一颗设备的同名对象不会被发现——调用方自己保证来源正确。
     */
    loc_code_t tx_wait_on(uint64_t wait_token);
    /// 当前可用槽数（已扣除留空那一个）。内部取 TX_lock，只给 status 用。
    uint16_t tx_free_slots();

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
    static constexpr uint16_t handle_slot(uint64_t h) { return (uint16_t)(h & handle_slot_mask); }
    static constexpr uint8_t  handle_qid(uint64_t h)  { return (uint8_t)((h & handle_qid_mask) >> handle_qid_shift); }
    static constexpr uint32_t handle_gen(uint64_t h)  { return (uint32_t)(h >> handle_gen_shift); }

    // ── 观测 ─────────────────────────────────────────────────────
    phase_t phase() const { return phase_; }
    uint16_t device_id() const { return device_id_; }
    uint16_t vendor_id() const { return vendor_id_; }
    e1000e_abi::device::mac_type mac_type() const { return mac_type_; }
    const stats_t& stats() const { return stats_; }

    // ── H1：PHY / 链路观测 ───────────────────────────────────────
    link_state_t link_state() const { return link_state_; }
    uint32_t     link_speed() const { return link_speed_; }  ///< Mbit/s；0 = 未知
    bool         link_full_duplex() const { return link_fd_; }
    uint32_t     phy_id() const { return phy_id_; }
    /**
     * H3：站 MAC（RAR0）缓存。`tx_setup()` 成功后读 RAL0/RAH0 一次并缓存，
     * hello 每轮组帧直接取，不再逐轮 MMIO。
     * 返回 false = 缓存尚无效（还没成功 probe/tx_setup）。
     * `out` 必须是 6 字节；失败时不写。
     */
    bool station_mac(uint8_t out[6]) const;

    /// MSI 面观测（未建立时 vector=0xFF、cap=0、active=false）。
    bool     msi_active() const { return msi_enabled_; }
    uint8_t  msi_vector() const { return msi_vector_; }
    uint8_t  msi_cap_offset() const { return msi_cap_off_; }
    bool     msix_disabled_at_probe() const { return msix_enable_cleared_; }
    uint32_t msi_ims_armed() const { return ims_armed_; }
    uint16_t msix_ctrl_at_probe() const { return msix_ctrl_at_probe_; }
    uint32_t ims_at_probe() const { return ims_at_probe_; }

    /**
     * 寄存器直读/直写（仅诊断与静默/回读使用；数据面走描述符）。
     * 未映射时返回 0xFFFFFFFF / 写入无效 —— 调用方必须先用 `phase()`
     * 保证已 locate，否则这就是一条「静默什么都没做」的路径。
     */
    uint32_t read_reg(uint32_t off) const;
    void     write_reg(uint32_t off, uint32_t value);

    /**
     * MMIO 写屏障：回读一个与写操作无关的寄存器（`STATUS`）把写压到设备。
     * 所有「写完立刻回读校验」的路径在写与回读之间都要过它，否则可能读到
     * 自己写的影子值。
     */
    void flush_mmio() const;

    /// H4：默认 MTU / 单帧最大 L2 长度（含 14 B 头、不含 FCS）。
    ///
    /// 放在 public，是因为 `e1000e tx/txhold/burst` 的命令参数上界必须与
    /// 驱动准入判据一致；两处各写一份数字迟早漂移。依据是 Linux
    /// `e1000_pch_mtp_info.max_hw_frame_size = 9022`
    /// （MTU 9000 + VLAN_ETH_HLEN 18 + FCS 4），所以 9014 是硬上界。
    static constexpr uint16_t default_mtu_bytes       = 9000;
    static constexpr uint16_t default_max_frame_bytes = default_mtu_bytes + 14;

    // ── RX（R0：纯轮询取证）────────────────────────────────────────
    //
    // R0 的目的只有一个：**证明 `RCTL.BSEX=1 + SZ_16384` 在这块 I219 上真能
    // 把整帧收进单个描述符**。`SZ_16384` 是 Linux 从不实际走到的编码
    // （`rx_buffer_len` 只到 4096），属纸面能力（草案 §9.1）。
    //
    // 因此 R0 **刻意最裸**：不开中断、不建槽环、不解析 EtherType，
    // 只把描述符的 length/status/前 16 B 交出去给 kshell 打印。
    // 中断面与槽环从 R2 起接入，届时 `rx_service()` 被 ISR 调用。
    static constexpr uint16_t rx_desc_count = 256;

    /// 默认单描述符缓冲大小 = `RCTL.BSEX=1 + SZ_16384`。一帧一描述符。
    static constexpr uint32_t rx_default_buffer_bytes = 16384;

    /// D0 允许的缓冲尺寸（= RCTL 的合法编码集合，`csr_bits.hpp:141-149`）。
    ///
    /// 为什么要这个旋钮：单看「9K 帧没收到」分不清是 `BSIZE` 没生效、
    /// 还是 PCH 巨帧 workaround 没做。同一条 9014 B 流上对比
    /// 16384 vs 4096 就能判定 —— 16384 出 1 条 `length=9014, EOP=1`，
    /// 4096 出 3 条 `4096/4096/822`（前两条 `EOP=0`）。**尺寸编码被硬件
    /// 认下**这件事，只能靠这个 A/B 证，不能靠回读 RCTL 的位。
    static constexpr uint32_t rx_buffer_bytes_min = 1024;
    static constexpr uint32_t rx_buffer_bytes_max = 16384;

    /// R0 的取样容量：只留前 N 条完成的描述符给 kshell 逐条打印（有界输出）。
    ///
    /// 8 → 4（D0b1）：每样本现在打 6 行（1 头 + 4 行 hdr + 1 行 tail），
    /// 8 个样本就把作业日志的静态环挤爆了 —— 实机上 `rx: done ... frames=`
    /// 那一行被挤掉，判据反而丢了。4 个样本足够。
    static constexpr uint32_t rx_sample_capacity = 4;

    enum class rx_state_t : uint8_t {
        off = 0,   ///< 环未建立（或已拆除）：RCTL.EN=0
        ready,     ///< 环已建立、RCTL.EN=1，可由 `rx_service()` 排空
    };

    /// RX 侧计数。与 `stats_t`（TX）分开：两者的写者/生命周期不同，
    /// 混在一张表里会让 `status` 的字段顺序随功能漂移。
    struct rx_stats_t {
        uint64_t polls;          ///< `rx_service()` 调用次数（含空轮）
        uint64_t frames;         ///< 完成并被交还的描述符数
        uint64_t bytes;          ///< 累计 L2 长度（不含 FCS）
        uint64_t non_eop;        ///< `EOP=0`：只可能是配置错或帧 > 16 K
        uint64_t bad_frame;      ///< `CE/SE/SEQ/CXE/RXE`（坏帧照常交还）
        uint64_t runt;           ///< `length < 60`
        uint64_t oversize;       ///< `length > default_max_frame_bytes`（D1 帧级丢弃）
        uint64_t len_saturated;  ///< `length == 本环缓冲尺寸`：满格/被截断
        uint32_t min_len;        ///< 见过的最小 length（`frames==0` 时无意义）
        uint32_t max_len;        ///< 见过的最大 length
        // ── D1 分类计数（R2b）────────────────────────────────────
        // 只数「通过帧级校验」的帧（EOP、无 frame error、60..kMaxL2）。
        // VLAN 帧计入 vlan_seen **并且**按内层 EtherType 再进一个桶。
        uint64_t cls_arp;
        uint64_t cls_ipv4;
        uint64_t cls_ipv6;
        uint64_t cls_spdb;
        uint64_t cls_other;
        uint64_t cls_vlan_seen;
        // ── 正式 RX：sink 分发计数 ───────────────────────────────
        uint64_t sink_delivered;        ///< 成功交给某 sink 的帧数
        uint64_t sink_woke;             ///< sink 报告唤醒了消费者的次数
        uint64_t unhandled[5];          ///< 无 sink 的类别计数（other 也在内）
    };

    /// R0 的单帧取样（只拷头 16 B：判「数据是不是这一帧」够用）。
    struct rx_sample_t {
        uint16_t desc_idx;
        uint16_t length;
        uint32_t status_error;
        /// 帧前 64 B（长度不足 64 时余下为 0）。
        ///
        /// 16 B 只能在 D0 早期判「有没有帧」；D0b1 要判的是**字节对不对**，
        /// 16 B 刚好只到 EtherType，看不到 payload 里的 `payload_len` / `seq`
        /// 这些能自证的字段。62 B 的广播帧整帧都能装进 64 B。
        uint8_t  hdr[64];
        /// 帧尾 16 B（`length <= 64` 时与 hdr 重叠，打印时标出来）。
        ///
        /// 用来回答「少的字节在头还是在尾」：D0b1 实机发现每帧比线上短 2 B，
        /// 只看头部无法判断是尾部被截还是中间被插入/吞掉。
        uint8_t  tail[16];
    };

    /// 硬件统计快照（`R/clr` 寄存器只能靠前后两读做差，不能写清）。
    struct rx_hw_stats_t {
        uint32_t gprc;      ///< 好帧接收计数（MAC 侧到底收了多少）
        uint32_t mpc;       ///< missed packets（RX FIFO 溢出）
        uint32_t rnbc;      ///< rx no buffers（描述符环耗尽）
        uint32_t crcerrs;   ///< CRC 错误
        uint32_t ruc;       ///< undersize
        uint32_t roc;       ///< oversize
        uint32_t fcruc;     ///< 不支持的流控帧
        // D0b1 补齐（2026-11-29）：RX 全坏时，只看 crcerrs 分不清「符号错」
        // 与「长度错」，这两类分别指向 PHY 模拟通路与 PHY→MAC 字节对齐。
        uint32_t algnerrc;  ///< alignment error（符号/对齐错，PHY 侧）
        uint32_t rlec;      ///< receive length error（长度错，含 preamble 少剥/多剥）
        uint32_t rxerrc;    ///< 接收错误总数（含上面几项的总口径）
        uint32_t cexterr;   ///< carrier extension error（半双工/速率不匹配的旁证）
    };

    /// `rx_setup()` 的回读证据 —— D0 的判据全在这里，不靠「应该生效了」。
    struct rx_report_t {
        uint32_t buffer_bytes;     ///< 本次环的单描述符缓冲大小
        uint32_t rctl_before;      ///< 编程前（上游残留值）
        uint32_t rctl_configured;  ///< 本驱动写入的配置（未含 EN）
        uint32_t rctl_after;       ///< 置 EN 后的回读
        uint32_t rdlen_readback;   ///< 必须等于 ring_bytes
        uint32_t rdh_at_setup;
        uint32_t rdt_at_setup;
        uint32_t rfctl_after;      ///< EXTEN 是否站住
        uint32_t pba;              ///< RX FIFO 分配（巨帧判读用）
        /// D0b1 自证：描述符里写的第一个 buffer 地址 vs 我们实际分配的 buf_pa。
        /// 两者必须相等；不等就说明「硬件把帧写进了别的地方」
        /// （实机第二窗口读到金丝雀 0xA5 时靠这两格定位）。
        uint64_t buf_pa_at_setup;
        uint64_t ring0_buf_addr;
        rx_hw_stats_t at_setup;    ///< 建环时的硬件计数快照
        rx_hw_stats_t at_teardown; ///< 拆环时的快照（delta 由 kshell 算）
    };

    // ── 正式 RX：EtherType 分类 → 外部 sink 回调 ───────────────────
    //
    // 驱动只做「帧级校验 + 14 B 头分类 + 投递」，不认识任何协议载荷。
    // 协议缓冲（如 SpDB 槽环）、seq 对账、消费者等待都属于 sink 自己。
    //
    // 回调上下文：**ISR（IF=0）**。禁止分配 / 阻塞 / 打印 / 睡眠；
    // `f->data` 只在回调期间有效，要留存必须自己拷。
    enum class rx_class_t : uint8_t {
        arp = 0,
        ipv4,
        ipv6,
        spdb,
        other,
        count,      ///< = other + 1，仅用于数组尺寸
    };

    struct rx_frame_view_t {
        const uint8_t* data;      ///< 14 B 以太头起；回调返回后失效
        uint16_t len;             ///< 不含 FCS
        uint16_t ethertype;       ///< VLAN 已剥到内层
        uint16_t vlan_tci;        ///< 有标签时有效
        uint8_t  flags;           ///< bit0 = 有 VLAN
    };

    /// `deliver` 返回值：本次投递真的取走并唤醒了前端等待者。
    static constexpr uint32_t kRxSinkWoke = 1u << 0;

    struct rx_sink_ops {
        /// 投递一帧（ISR 上下文）。返回 `kRxSinkWoke` 表示唤醒了消费者。
        uint32_t (*deliver)(void* ctx, const rx_frame_view_t* f);
        /// `rx_stop()` 时调用：叫醒本前端所有等待者（可为 nullptr）。
        void (*quiesce)(void* ctx);
    };

    /**
     * 注册某类 EtherType 的 sink。**只允许在 RX 停止时调用**。
     * 同一类别重复注册相同 (ops, ctx) 幂等成功；不同则失败。
     * 未注册的类别只计 `unhandled[]`，帧照常交还。
     *
     * 注册表是 v1 单设备的全局表（驱动只有一个 e1000e 实例）；
     * 放在自由函数里，避免协议前端反向依赖设备对象实例。
     */
    // 注册/注销是 v1 单设备的自由函数，见文件末尾。


    // ── D1：SpDB 槽环（CPU 内存，非 DMA）────────────────────────────
    //
    // 拷贝模型（D1 draft §0.1）：每个 RX 描述符的缓冲地址**值**恒定，但
    // 描述符里的 `buffer_addr` 字段会被硬件写回覆盖，`rx_drain` 交还前
    // 必须重填。ISR 把 SpDB 帧从 RX 缓冲**拷进**这里，然后立刻交还描述符。
    // 因此槽满只丢 SpDB 槽，不影响 RDT 前进（交还与丢弃解耦）。
    //
    // 生产者 = ISR（`rx_drain`），消费者 = rx_d1 作业线程；SPSC。
    // 两套数组分开：`meta[]`（长度）+ `buf[]`（depth × stride）。
    static constexpr uint32_t rx_slot_depth  = 1024;
    static constexpr uint32_t rx_slot_stride = 16384;   // 每槽 16 KiB

    struct rx_slot_meta_t {
        uint16_t len;
        uint16_t pad;
    };

    struct rx_slot_ring_t {
        rx_slot_meta_t* meta;
        uint8_t*        buf;
        phyaddr_t       buf_pa;     ///< 只为自证/日志，不用于 DMA
        uint32_t        depth;
        uint32_t        stride;
        uint64_t        head;       ///< 生产者（ISR）写；消费者只读
        uint64_t        tail;       ///< 消费者写；生产者只读
        uint64_t        enqueued;   ///< 成功进槽的帧数
        uint64_t        consumed;   ///< 消费者取走的槽数
        uint64_t        dropped;    ///< 槽满：丢最新
        uint64_t        oversize_for_slot; ///< len > stride，放不进槽
        uint64_t        wait_calls; ///< D2：rx_slot_wait 真正落槽的次数
        uint64_t        wait_wakes; ///< D2：从 block 返回的次数
        uint64_t        wake_calls; ///< D2：ISR 取走等待者的次数
        uint64_t        wake_safety;///< D2：安全网补唤醒的次数（应为 0 或极少）
        /**
         * D2 单消费者等待槽（`block_if_equal_slot` 的 task**）。
         * D1 恒 nullptr（睡眠轮询，不注册）；D2 由 `rx_slot_wait()` 落槽，
         * ISR 在 **同一把 `lock`** 下取走并置空，出锁后 `bq_flush_pending`。
         * 单消费者 = 只有一个 task* 槽；第二个等待者落进来会触发 trap 内 panic。
         */
        task*           consumer;
        spinlock_cpp_t  lock;       ///< 叶锁：槽内容 + head/tail + 计数 + consumer
    };

    /// 消费者单次取槽的视图：只拷最少需要的头部字节（D1 只判 SpDB 头 + seq）。
    struct rx_slot_view_t {
        uint16_t len;
        uint8_t  hdr[32];           ///< 帧前 32 B（足够覆盖 14 + 12 + 4）
    };

    /// 一趟 arm 的输入（命令层只做范围校验，硬件/内存检查在这里）。
    struct rx_arm_params_t {
        uint32_t buf_bytes;         ///< RX 描述符缓冲（1024..16384）
        uint32_t limit;             ///< 期望帧数 1..64M
        uint16_t expected_len;      ///< 期望 L2 长度 60..9014
    };

    /**
     * D1 arm：建 RX 环（`rx_setup`）→ 分配槽环/位图 → 最后把 RX 原因位 OR
     * 进 `ims_armed_` 并写 IMS。任一步失败都按测试失败上报，不退化成小环。
     *
     * 归属：**D1/D2 实验期临时逻辑**，`online` 不调用；收编后再转正。
     * 调用方必须是作业线程（允许分配内存与睡眠）。
     */
    loc_code_t rx_arm(const rx_arm_params_t& p);

    /**
     * D1 disarm：停 RCTL.EN → 锁内清 RX 掩码并 IMC → 有界等 in-flight ISR
     * → 10 ms 等在飞 DMA → 摘槽环指针 → `rx_teardown()` → 释放槽环/位图。
     * 幂等；未 arm 时返回 0。
     */
    loc_code_t rx_disarm();

    /// 消费者取下一槽；false = 空。锁内只拷 ≤32 B，不拷整帧。
    bool rx_slot_take(rx_slot_view_t* out);

    /**
     * D2：消费者在槽环上阻塞，直到 `head != tail` 或被 ISR 唤醒。
     *
     * 单消费者契约：本对象只有一个 `consumer` 槽；只有同一个作业线程允许
     * 调用本函数。谓词是 `head == tail`（空环），由 `rx_slots_.lock` 保护，
     * `block_if_equal_slot` 在锁内完成「判谓词 → 落槽」。
     *
     * **没有超时出口**（设计方 2026-11-30 拍板：D2 只靠 ISR 唤醒）。
     * 对端少发 / 停发时本函数会永久阻塞，作业保持 pending，只能靠外部
     * 复位收场；`window_ms` 只在每次被唤醒后检查一次（软 deadline）。
     */
    void rx_slot_wait();

    /// 位图置位：0 = 新到达，1 = 重复，-1 = seq 越界（不索引位图）。
    int rx_bitmap_mark(uint32_t seq);
    uint32_t rx_received() const { return rx_received_; }
    uint32_t rx_duplicate() const { return rx_duplicate_; }
    uint32_t rx_limit() const { return rx_limit_; }
    uint32_t rx_bitmap_bytes() const { return rx_bitmap_bytes_; }
    const uint8_t* rx_bitmap() const { return rx_bitmap_; }
    const rx_slot_ring_t& rx_slots() const { return rx_slots_; }

    /**
     * 把 MAC 地址写进 RAR0（`e1000e_init_rx_addrs()` 的 RAR[0] 那一格）。
     *
     * 存在的理由只有一个：**MAC 侧复位会清掉地址过滤表**。我们在此前不复位
     * MAC，RAR0 一直是固件留下的值；一旦 `pch_reset()` 改成与 Linux 相同的
     * 全芯片复位（`CTRL.RST | CTRL.PHY_RST`，MAC 与 PHY 同一拍），RAR0 就
     * 会被清零 —— 那时单播全丢（广播靠 `RCTL.BAM` 还能收）。
     *
     * 来源：有 NVM 读（PCH / SPT+）就从 NVM 字 0..2 取，校验合法才写；
     * 没有 NVM 读（82574 本轮未实现 EERD）就保留 MAC 里现有的 RAR0 不动。
     * 校验不通过（全 0 / 全 FF / 组播位）**不写**，只告警：把非法地址写进
     * 过滤表等于主动关掉单播，比保留固件值更糟。
     *
     * 非致命：失败只返 SRC_LOC() 给调用方记 WARNING，不阻断 online。
     */
    loc_code_t rx_addrs_setup();

    /**
     * 建 RX 环（`phase_` 必须是 `tx_ready`）。
     *
     * `buf_bytes` 必须是 `rx_buffer_bytes_min..max` 里的合法编码
     * （1024 / 2048 / 4096 / 8192 / 16384），否则直接失败：尺寸是 D0 的
     * 自变量，不允许「就近取整」。
     *
     * 顺序（与 `tx_setup()` 同构，缺一不可）：
     *   1. 分配描述符环（256 × 16 = 4 KiB）与缓冲（256 × buf_bytes）；
     *   2. 填每条描述符的 `buffer_addr`（地址值恒定；每次硬件写回后由
     *      `rx_drain` 重填，否则硬件会拿 wb 字段当地址）；
     *   3. `RCTL` 读-改-写落配置（**不含 EN**）→ `RFCTL.EXTEN` →
     *      `RDTR/RADV = 0`、`RXCSUM = 0`；
     *   4. `RDBAL/RDBAH/RDLEN/RDH=0/RDT=255`；
     *   5. 单独置 `RCTL.EN`，回读校验 `EN / BSEX / BSIZE / SECRC / RDLEN`。
     *
     * 任一步失败：停 EN、零化环寄存器、释放两块内存、`rx_state_t::off`，
     * 返回 `SRC_LOC()`；**不允许**留下「半边建立」的环给下一次猜。
     */
    loc_code_t rx_setup(uint32_t buf_bytes = rx_default_buffer_bytes,
                        bool capture_bad_packets = false);

    /**
     * `rx_setup(..., capture_bad_packets=true)` —— **D0b1 取证专用**。
     *
     * 语义：清 `RCTL.SECRC`、置 `RCTL.SBP`，让 CRC 坏 / 长度坏 / runt 的帧
     * 照样进描述符环。这样 `rx_sample[]`（length + status + 前 16 B）才能
     * 把「坏在哪」变成可读的字节，而不是只有一个 `crcerrs` 计数。
     *
     * 它不是产品路径：产品路径 SECRC=1 + SBP=0，且**不依赖硬件丢坏帧**。
     * `SECRC` 只剥 FCS；坏帧（CE/SE/SEQ/CXE/RXE）由 `rx_drain` 的
     * `kRxFrameErrMask` 检查在入槽前丢弃，只记 `bad_frame`。所以这里是
     * 显式参数而不是隐藏开关，调用点（`e1000e rxbad`）也写明用途。
     */
    /// 拆 RX 环（幂等）：停 EN → 等 10 ms（在飞 DMA 落地）→ 零化环寄存器并
    /// 回读 → 失引后释放缓冲/环 → `off`。`offline()` 会调用。
    loc_code_t rx_teardown();

    /**
     * 排空 RX 环，最多 `max_frames` 条（0 表示按环深为上限）。
     *
     * 每条：`DD` 就绪 → 编译器屏障 → 读 `length/status_error` → 记账/取样 →
     * 清 `DD` → 游标前进。`RDT` **每轮写一次**（不是每帧一次）：MMIO 写在全速
     * 小帧下是主要开销，而环里还有 255 个空位兜着。
     *
     * 返回本次交还的描述符数。非 ISR 上下文（R0 是测试线程轮询）。
     */
    uint32_t rx_service(uint32_t max_frames);

    /**
     * 扫环主体（R2b 从 `rx_service()` 拆出）。ISR 与轮询入口共用同一份：
     * 扫 DD → 帧级校验 → 14 B 分类计数 → 清 DD → 推 `RDT`。
     *
     * 调用上下文由调用方保证：D0 是作业线程；R2c 起是 ISR（IF=0）。
     * 槽环发布（拷贝）也在 R2c 接进本函数，两跳之间它只做计数。
     *
     * `woke_out`（D2）：若本次 drain 从槽环取走了一个阻塞的消费者并成功
     * `bq_flush_pending`，置 true；ISR 据此返回调度 token。
     */
    uint32_t rx_drain(uint32_t max_frames, bool* woke_out = nullptr);

    bool rx_ready() const { return rx_.state == rx_state_t::ready; }
    rx_state_t rx_state() const { return rx_.state; }
    const rx_stats_t& rx_stats() const { return rx_stats_; }
    const rx_report_t& rx_report() const { return rx_report_; }
    const rx_sample_t* rx_samples() const { return rx_samples_; }
    uint32_t rx_sample_count() const { return rx_sample_count_; }

private:
    // ── 环与槽位 ─────────────────────────────────────────────────
    static constexpr uint16_t tx_desc_count = 256;

    /// 一帧的合法长度（含 14 B 头，不含 FCS）。
    /// H4：默认 MTU = 9000（9K 巨帧），值来自 public 的
    /// `default_mtu_bytes` / `default_max_frame_bytes`。驱动是 TX-only：
    /// 这里只放开发送长度上界，RX 侧 LPE/缓冲尺寸不涉及。巨帧在 PCH 上
    /// 还需要 PHY 的 Tx FIFO 指针间隙 workaround，见 `family_ops::jumbo`。
    static constexpr uint16_t mtu_bytes       = default_mtu_bytes;
    static constexpr uint16_t min_frame_bytes = 14;
    static constexpr uint16_t max_frame_bytes = default_max_frame_bytes;

    /// 环深必须是硬件要求的 8 的倍数；bitmap 容量必须刚好覆盖 256 位。
    static_assert(tx_desc_count % e1000e_abi::desc::REQ_TX_DESCRIPTOR_MULTIPLE == 0,
                  "TX ring depth must be a multiple of 8");
    static_assert((tx_desc_count + 63) / 64 == 4,
                  "flying_slots_raw_map[] length must match tx_desc_count");

    /**
     * 「本槽没有在飞批次 / 没有等待值」的哨兵。
     * `block_if_equal_slot` 的谓词是等值比较，所以合法 handle 必须永不为 0：
     * 靠 `slot_generation[]` 从 1 起递增保证（见 `send_frame_async` 的编码说明）。
     */
    static constexpr uint64_t token_none = 0;

    /// generation 初值。**不能是 0**：槽 0 + 队列 0 + gen 0 会编码成 0，
    /// 与 `token_none` 撞车。
    static constexpr uint32_t slot_generation_init = 1;

    /**
     * TX 提交面。`alignas(64)` 让锁、位图、批尾表各自独占 cache line。
     *
     * `flying_slots` 与 `[next_to_clean, next_to_use)` 是同一件事的两种表示：
     * 位图是权威占用表（O(1) 判某槽是否在飞、给 `tx_batch_done` 扫描用），
     * 游标对是推进顺序。debug 构建下二者不一致即记账错误。
     */
    struct alignas(64) TX_complex_t {
        phyaddr_t      ring_pa;      ///< 环的物理基址（TDBAL/TDBAH 写它）
        e1000e_abi::desc::tx* ring;  ///< 环的虚拟视图（PHYACC_VA(ring_pa)）

        uint16_t next_to_use;    ///< 下一个可写槽（= 即将写的 TDT 值）
        uint16_t next_to_clean;  ///< 下一个待回收的**批首**槽（= TDH 快照）

        bitmap_base flying_slots;
        uint64_t    flying_slots_raw_map[4];
        uint16_t    free_slots;  ///< 已扣除留空那一个的可用槽数

        /**
         * 每槽一个批尾标记，仅在**批首**槽上被读取：
         *   `batch_last_slot[i]` = 第 i 槽所开批次的最后一个槽号。
         * 因为中间帧没有 RS、永远不会有 DD，回收必须一次看完整批。
         * 非批首槽的该项无意义（写入时置 0）。
         */
        uint16_t batch_last_slot[tx_desc_count];

        /**
         * 每槽一个「在飞批次 handle」：只有「批尾槽」可能非 0，其余槽恒
         * `token_none`。`tx_wait_on()` 的谓词就是「这里还等于我手上这个」，
         * 回收时清零即唤醒。存的是**完整 handle**（含 generation），所以
         * 槽被复用后新批次的值必然不同，ABA 由等值比较直接消掉。
         */
        uint64_t block_tokens[tx_desc_count];

        /**
         * 每槽的批次代数：一批完成（回收）即 +1，初始 `slot_generation_init`。
         * 只用于给新 handle 生成「不重复的值」，本身不参与谓词比较。
         * 环重建不清零（理由见 `send_frame_async` 的编码说明）。
         */
        uint32_t slot_generation[tx_desc_count];

        spinlock_cpp_t TX_lock;  // 保护位图 / 游标 / token / 批尾表

        /// 每槽一个单槽等待者（futex 语义：一槽最多一个人，多出来的
        /// 等待者是记账错误，`block_if_equal_slot` 会在 trap 内 panic）。
        alignas(64) task* wait_slots[tx_desc_count];
    };

    /**
     * RX 环（R0：单生产/单消费都不存在——只有测试线程自己轮询）。
     *
     * 与 TX 的关键差别：**没有 handle / 没有等待者 / 没有位图**。
     * 描述符按顺序完成、按顺序交还，`next_to_clean` 就是唯一的游标；
     * `buffer_addr` 的**值**恒定，但描述符字段每次硬件写回后都要重填
     * （ISR 拷贝模型不改变这一点；草案 §2.1 已修正）。
     */
    struct alignas(64) RX_complex_t {
        phyaddr_t                  ring_pa;  ///< 描述符环物理基址（RDBAL/RDBAH）
        e1000e_abi::desc::rx_extended* ring; ///< 环视图（PHYACC_VA(ring_pa)）

        phyaddr_t buf_pa;   ///< 缓冲区物理基址（描述符 buffer_addr 的基）
        uint8_t*  buf_va;   ///< 缓冲区视图

        uint32_t buf_bytes;      ///< 本环每条描述符的缓冲大小（stride）

        uint16_t next_to_clean;  ///< 下一条待查看的描述符
        rx_state_t state;
    };

    // ── 阶段实现（本跳只需这三段）────────────────────────────────
    /**
     * identify() — 只读身份与 BAR 版面：vendor/device/revision、ECAM 页、
     * `pcie_type0::probe` 的 BAR 表。**不判家族、不动 Command、不映射**。
     * `probe()` 内部会临时关 IO/MEM/BusMaster 再恢复原值（探测契约）。
     */
    loc_code_t identify(pcie_type0::result* bars);

    /**
     * absent → located：identify + 家族分类（仅写 `mac_type_`）+ Command
     * `MEM` + 第一个内存 BAR 的 UC 映射。**不再在这里拒绝 I219**：
     * 门禁已后移到 `probe()` 的写段入口（H0 D1），否则连只读都做不了。
     * BusMaster 也不在这里开：只有 `probe()` 门禁通过后才置 `MEM|BM`，
     * 被拒的 I219 不会留下 DMA 使能。
     */
    loc_code_t locate();    ///< absent → located：身份校验 + BAR0 UC 映射
    loc_code_t quiesce();   ///< → quiesced：停 TX/RX、清 ICR、零化环寄存器并回读
    /**
     * → tx_ready。环内存要求（硬件约束，写错的表现是「DMA 正常但包全丢」）：
     *   · 环基址 16 B 对齐（本跳按页对齐分配，天然满足）；
     *   · `TDLEN = 256 × 16 = 4096`，必须是 128 的倍数；
     *   · 先写 TDBAL/TDBAH/TDLEN，再写 TDH=0/TDT=0，最后开 `TCTL.EN`；
     *   · `TIPG` 由家族 `ops->tx_tipg_init` 决定（H3）：82574 写 82543 缺省
     *     (IPGT=8, IPGR1=8, IPGR2=6)；PCH 为 `nullptr`，`IPGT` 交给 link-up
     *     路径按速率读-改-写，`IPGR1/IPGR2` 保留 NVM 缺省；
     *   · `TCTL` 走 Linux `e1000_configure_tx` 的原样节奏（**读-改-写，不覆盖**）：
     *       tctl = read;  tctl &= ~CT;
     *       tctl |= PSP | RTLC | (COLLISION_THRESHOLD << CT_SHIFT);
     *       write(tctl);  tctl = read;  write(tctl | EN);
     *     第二次写是「先落配置、再单独置 EN」，不要合成一次写；
     *     不置 `COLD`（Linux 保留原值）、不置 `MULR`（多队列才需要）。
     * 分配失败 / 回读不一致 → 释放后返回 `SRC_LOC()`，phase 不变（仍 quiesced）。
     */
    loc_code_t tx_setup();
    void       tx_teardown();///< tx_ready → quiesced 的内存侧（环释放、位图失能）

    // ── 中断面（第二跳）──────────────────────────────────────────
    /**
     * 建立 MSI（单向量）并放开 `IMS.TXDW`。
     *
     * 调用时机：`tx_setup()` 成功之后、`phase_ = tx_ready` 之前。失败时自己
     * 回滚（已申请的向量释放、MSI Enable 清零），调用方负责再拆 TX。
     *
     * 为什么先 `IMS` 后 Enable：`IMS` 只置位、不产生消息；先把「哪些原因
     * 允许投递」定好，最后才开总闸，避免出现「总闸已开、原因掩码还是上一任
     * 的」窗口。配置空间写 Address/Data 时 Enable 必须为 0。
     */
    loc_code_t isr_setup();

    /**
     * 拆除中断面（幂等）：`IMC=~0` → 清 MSI Enable → 有界等 ISR in-flight
     * 归零 → 释放向量。**不碰** TX 环/等待者——那些归 `tx_teardown()`。
     */
    void isr_teardown();

    /// ISR 本体（ISR 上下文）。返回 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE` 表示
    /// 本次唤醒了至少一个等待者，让 demux 做一次调度判定。
    uint64_t on_interrupt();

    /**
     * 回收核心：返回本次回收槽数；`woke_out` 报告是否取走了等待者。
     * 调用者不持 TX_lock（函数内部按 clamp 分段加锁/冲刷）。
     */
    uint16_t reclaim_core(bool* woke_out);

    /// 能力链上找第一个指定 ID 的能力；返回 0 = 未找到。
    uint8_t find_capability(uint8_t cap_id) const;

    /// 82574 / 82574LA / 82583V 才放行（写段门禁，见 probe()）。
    /// **H1：唯一家族判断点**。家族 profile 表在 `family_*.cpp`，
    /// 这里只负责依次询问（H2 增加 `family_pch_lookup`，共用层不动）。
    /// 返回 nullptr = 不认识的家族（probe 停在 located，不写硬件）。
    static const e1000e_phy::family_profile* profile_for(uint16_t device_id);

    /// device id → mac_type；不认识返回 false。
    /// **只用于 `status` 显示**（I219 在 H1 不进写路径），不参与门禁。
    static bool mac_type_for(uint16_t device_id, e1000e_abi::device::mac_type* out);

    /**
     * H1 PHY 段（quiesced → phy_ready）：prepare → reset → PHY ID 比对 →
     * power-up → copper_setup → link 观测。每一步失败立即返回 `SRC_LOC()`
     * （由 probe 置 `failed`），并在返回前打一行 `[e1000e] phy: ...`。
     * link 只记录，不作为成败。
     */
    loc_code_t phy_bringup();

    /// 链路观测：有界稳定等待（100 ms 间隔 / 8 s 上限）BMSR 连读两次取
    /// LSTATUS，并读 STATUS 的 LU/SPEED/FD；每次 up 且 (speed,fd) 变化时调
    /// `ops->link_up`，同一 (speed,fd) 连续 3 次视为 stable。超时只记
    /// down/unstable，不作为 online 的成败条件。
    void observe_link(e1000e_phy::phy_ctx& ctx);

    /// PHY 段日志（`[e1000e] ` 前缀在调用点写死，便于 grep）：有 sink 走 sink
    /// （kshell 命令输出 = 串口），否则落 `klog::printk` 持久环。
    void log_line(uint8_t level, const char* fmt, ...)
        __attribute__((format(printf, 3, 4)));

    /**
     * 把 `bars.first_mem` 那个内存 BAR 映射成 UC 窗口（vpn 由分配器选）。
     * 成功时更新 `bar_pa_` / `bar_bytes_`，并把**已解析**的 vm_interval
     * （vpn = vbase >> 12）交给调用方，供 unmap 使用。
     */
    loc_code_t map_first_mem_bar(const pcie_type0::result& bars,
                                 vm_interval* mapped_out,
                                 volatile uint8_t** regs_out);

    /**
     * 只读临时挂载：保存 Command → 只置 MEM（不置 BM）→ identify（BAR 探测）
     * → UC 映射。失败时调用方仍必须 `detach_readonly()`（恢复 Command）。
     */
    loc_code_t attach_readonly();

    /// 卸只读映射并恢复 Command 原值；幂等，失败路径也必须调用。
    void detach_readonly();

    /// 环内下标前进一格（256 是 2 的幂，但仍然写成通用式，方便改深度）。
    static uint16_t next_index(uint16_t idx)
    {
        ++idx;
        return idx == tx_desc_count ? 0 : idx;
    }

    /// RX 环的下标前进（深度与 TX 独立，不要复用 `next_index`）。
    static uint16_t next_rx_index(uint16_t idx)
    {
        ++idx;
        return idx == rx_desc_count ? 0 : idx;
    }

    /// 读一组 `R/clr` 硬件计数（只读快照，不做清零）。
    rx_hw_stats_t read_rx_hw_stats() const;

    /// 可用槽数（含留空规则）：调用方必须已在 TX_lock 内。
    uint16_t free_slots_locked() const;

    /// 单个槽是否在飞。调用方必须已在 TX_lock 内。
    bool slot_busy_locked(uint16_t idx) const { return TX.flying_slots[idx]; }

    // ── 字段 ─────────────────────────────────────────────────────
    pcie_cfg::bdf_t  bdf_;
    phase_t          phase_;
    uint16_t         vendor_id_;
    uint16_t         device_id_;
    uint8_t          revision_;
    e1000e_abi::device::mac_type mac_type_;
    /// H1：家族 profile（nullptr = I219 / 未知 ID；probe 门禁看它）。
    const e1000e_phy::family_profile* profile_;
    /// H1：PHY 段日志落点（nullptr 的 print = 落 klog 持久环）。
    e1000e_log_sink log_sink_;

    // ── H1：PHY / 链路观测（只记录，不影响 online 成败）──────────
    uint32_t     phy_id_;       ///< 最近一次读到的 PHY ID（0 = 未读/失败）
    link_state_t link_state_;
    uint32_t     link_speed_;   ///< STATUS.SPEED 解码后的 Mbit/s；0 = 未知
    bool         link_fd_;      ///< STATUS.FD
    uint8_t      mac_[6];       ///< H3：RAR0 缓存（tx_setup 成功后填充）
    bool         mac_valid_;    ///< mac_ 是否有效

    // BAR0（本跳只认第一个内存 BAR；e1000e 的寄存器窗口就是它）
    uint64_t           bar_pa_;
    uint64_t           bar_bytes_;
    volatile uint8_t*  regs_;

    // ── 只读临时挂载现场（H0：attach_readonly / detach_readonly）──────
    bool     ro_attached_;   ///< 当前 regs_ 是 attach_readonly 的临时映射
    bool     ro_cmd_valid_;  ///< ro_cmd_saved_ 有效（detach 必须恢复 Command）
    uint16_t ro_cmd_saved_;  ///< 挂载前的 Command 原值
    vaddr_t  ro_vbase_;      ///< 临时映射的 VA 基址（unmap 用）
    uint64_t ro_ppn_;        ///< 临时映射的物理页号
    uint64_t ro_npages_;     ///< 临时映射的页数

    // 接管时的现场证据（静默序列要能自证「我关掉了什么」）
    uint32_t ctrl_ext_at_probe_;  ///< 含 IAME/EIAME：上游是否开了自动屏蔽
    uint32_t icr_at_probe_;       ///< 接管时残留的原因位
    uint32_t tctl_at_probe_;      ///< 上游留下的 TCTL（EN 是否已开）
    uint32_t rctl_at_probe_;      ///< 上游留下的 RCTL

    uint8_t      tx_queue_id_;   ///< 本对象使用的 TX 队列（v1 恒 0；82574 有 0/1）

    // ── 中断面现场（第二跳：MSI 单向量）──────────────────────────
    uint8_t  msi_cap_off_;        ///< MSI 能力偏移；0 = 不存在
    uint8_t  msi_vector_;         ///< 已申请向量号；0xFF = 未申请
    uint32_t msi_cpu_id_;         ///< out_interrupt_vec_alloc 的 processor_id
    uint32_t msi_x2apic_id_;      ///< Message Address 里的目标 x2APIC ID
    uint16_t msi_ctrl_at_probe_;  ///< 接管时 MSI Message Control 快照
    uint16_t msix_ctrl_at_probe_; ///< 接管时 MSI-X Message Control（0 = 无能力）
    uint32_t ims_at_probe_;       ///< 接管时 IMS 快照（上游放开了什么）
    uint32_t ims_armed_;          ///< 本对象放开的 IMS 位（本跳 = TXDW）
    bool     msi_enabled_;        ///< 配置空间 MSI Enable 是否由我们置起
    bool     msix_enable_cleared_;///< 是否防御性清掉了残留的 MSI-X Enable
    /// ISR 进出计数：offline 释放向量/对象销毁前要等它归零，防止在飞 ISR
    /// 读已释放的环。ISR 与线程侧都用 __atomic 操作，不做普通读写。
    volatile uint32_t isr_inflight_;

    TX_complex_t TX;
    stats_t      stats_;

    // ── RX（R0：纯轮询取证 / D1：ISR + 槽环）────────────────────────
    RX_complex_t   rx_;
    rx_stats_t     rx_stats_;
    rx_report_t    rx_report_;

    // ── D1 槽环 / 位图 / 掩码锁（临时归属，见 public 注释）──────────
    rx_slot_ring_t rx_slots_;
    phyaddr_t      rx_slots_meta_pa_;    ///< meta 数组物理基址（释放用）
    uint64_t       rx_slots_meta_bytes_;
    uint64_t       rx_slots_buf_bytes_;
    phyaddr_t      rx_bitmap_pa_;
    uint8_t*       rx_bitmap_;        ///< ceil(limit/8)，arm 时分配、disarm 释放
    uint32_t       rx_bitmap_bytes_;
    uint32_t       rx_limit_;         ///< 本轮期望帧数（0 = 未 arm）
    uint32_t       rx_received_;      ///< popcount 的增量维护（消费者单写者）
    uint32_t       rx_duplicate_;     ///< 重复 seq 计数
    /// 保护 `ims_armed_` 与 IMS 写：ISR 出口 / arm / disarm 共用。
    /// **D1/D2 临时**；收编 online 后转正。叶锁，不与 TX_lock / 槽环锁嵌套。
    spinlock_cpp_t rx_mask_lock_;
    rx_sample_t    rx_samples_[rx_sample_capacity];
    /// 见 `set_jumbo_phy()` / `set_jumbo_phy_mask()`：只在本次 online 的
    /// `phy_bringup()` 里生效。默认 0 = 整块不跑 —— H4 enable 分支在本机
    /// 硅片上会把 RX 弄坏（实机 A/B 证据）。
    uint32_t       jumbo_phy_mask_ = 0;
    uint32_t       rx_sample_count_;   ///< 已填的取样条数（≤ 容量）
};

/**
 * v1 单设备的 RX sink 注册表（自由函数，见 rx_sink_register 的注释）。
 * 注册/注销只允许在 RX 停止时调用；未注册类别只计 unhandled。
 */
loc_code_t e1000e_rx_sink_register(e1000e_device_v1_t::rx_class_t cls,
                                   const e1000e_device_v1_t::rx_sink_ops* ops,
                                   void* ctx);
loc_code_t e1000e_rx_sink_unregister(e1000e_device_v1_t::rx_class_t cls);
