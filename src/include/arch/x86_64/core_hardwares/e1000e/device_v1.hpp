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
 *     **不建** RX 环、不装中断（`IMC=~0` 恒关，纯轮询）、不碰电源管理、
 *     不写任何复位位。所以本跳结束时的 `tx_ready` **不等于**全量 online。
 *   · 真机 I219（`8086:550b` 等 PCH 家族）**门禁拒绝**：TX-only 半上线会把
 *     设备留在「TCTL 开了、PHY/NVM 没初始化」的状态，宁可显式失败。允许
 *     名单 = 82574 / 82574LA / 82583V（Linux 同一份 `e1000_82574` 代码路径，
 *     QEMU 模型就是 82574L）。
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
 *   2. 不置 `IDE`，`TIDV/TADV` 保持 0：DD 在帧发完立刻写回，轮询看到的延迟
 *      只剩 poll 周期。`IDE` 延迟的是**写回本身**，不只是中断。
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
#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"        // 寄存器偏移
#include "arch/x86_64/core_hardwares/e1000e/desc.hpp"       // desc::tx / txd_cmd / txd_stat
#include "arch/x86_64/core_hardwares/e1000e/device.hpp"     // device::id / mac_type
#include "lib/bitmap.h"                                     // bitmap_base
#include "memory/memory_base.h"                             // phyaddr_t
#include "util/lock.h"                                      // spinlock_cpp_t

class task;   // wait_slots[]：单槽等待者（Scheduler/kthread_abi.h block_if_equal_slot）

/**
 * 一帧的物理视图。**缓冲归调用方**：驱动不复制、不分配、不回收帧内存，
 * 只把 `frame_base` 写进描述符。调用方必须保证这段物理内存在帧完成前
 * 不被释放/复用（这是零拷贝的代价，也是 `block_token` 存在的理由）。
 */
struct mac_frame_descriptors_t {
    phyaddr_t frame_base;   ///< 从 14 B 以太头开始的**物理**地址
    uint16_t  len;          ///< 含 14 B 头、**不含** FCS（FCS 由硬件按 IFCS 追加）
};
class e1000e_device_v1_t {
public:
    /// 本跳能到达终点的阶段（全量 online 的 9 态在后续跳补齐）。
    enum class phase_t : uint8_t {
        absent = 0,   ///< 未定位；只有构造后的初值
        located,      ///< 配置空间身份 + BAR0 已映射，尚未碰设备状态机
        quiesced,     ///< IMC=~0、TCTL/RCTL.EN=0、环寄存器已零化并回读
        tx_ready,     ///< TX 环已编程、TCTL.EN=1：`send_frame_async` 可用
        failed,       ///< 任意一步失败；offline() 可回到 quiesced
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
        uint64_t rejected_bad_len;  ///< len < 14 或 > 1514
        uint64_t rejected_bad_arg;  ///< desc_arr / out_wait_token 为空
        uint64_t bad_status_slots;  ///< 完成时见到 EC/LC/TU 的槽数（不致命，只记账）
        uint64_t tx_stuck_polls;    ///< 队头批次连续 N 轮未完成的自增计数
        uint64_t last_completed_handle;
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
     * 定位 → 静默 → TX 环就绪。失败返回 `SRC_LOC()`，并把 `phase()` 置
     * `failed`（已分配的资源在返回前释放，不留给下一次 probe 猜）。
     *
     * 静默序列（跨二进制残留纪律，见 e1000e_kernel_lifecycle_scope_draft §3.1）：
     *   `IMC=~0` → 读 `ICR` 清 → `TCTL.EN=0` / `RCTL.EN=0` → 零化 10 个环
     *   寄存器并回读 → 记录 `CTRL_EXT.IAME`（上游若开了它，读 ICR 会顺带
     *   屏蔽全部中断，将来 arm 时必须成对补写 IMS）。
     */
    loc_code_t probe();

    /**
     * 停 TX → 有界等待在飞批次 → 零化环寄存器并回读 → **回读通过后**才释放
     * 环内存 → phase=quiesced（保留 BAR 映射）。
     *
     * 回读不通过时**绝不 free**：DMA 仍可能写这块内存。本跳的兜底是
     * 「隔离区」——把环寄存器指到一段永久全零的静态区（按最大合法环长预留），
     * 再释放原环；下一次 probe 会重新分配。
     *
     * 在飞批次的处置（有界等待仍没完成的）：按「放弃」处理——
     * 清 handle、`++slot_generation[]`、唤醒该槽等待者。被唤醒的等待者只能
     * 知道「这批结束了」，**拿不到「发成功了还是被丢弃了」**（v1 没有 per-batch
     * 状态位）。所以纪律是：**offline 期间不做跨线程等待**，由调用方保证
     * 没有别人正卡在 `tx_wait_on()` 上（kshell 单线程天然满足）。这一条
     * 将来要补 per-batch 结果时再改，不要靠猜。
     */
    loc_code_t offline();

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
     *   3. `1 <= descs_count <= tx_desc_count - 1`；
     *   4. 每帧 `14 <= len <= 1514`（v1 不接 MTU 配置、不做 jumbo）；
     *   5. 可用槽数（已扣掉留空的那一个）≥ descs_count。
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
     * 唤醒纪律：`TX_lock` 内只翻谓词（`block_tokens[批尾]` 置 0）与取走
     * `wait_slots[]`，出锁后才 `bq_flush_pending`（锁序 TX_lock > task_lock）。
     * 一次回收可能完成多批，唤醒指针先收集到栈上小数组，**全部出锁后**统一
     * 冲刷；数组满时中途冲刷一次（此时已完成批的谓词都已翻，重入安全）。
     * 本跳由 kshell/轮询线程调用；将来 arm 中断时由 ISR 调同一个函数。
     */
    uint16_t tx_reclaim();

    /**
     * 等待该 handle 对应的批次完成。
     *
     * **本跳（第一跳）是轮询版**：不挂 `wait_slots[]`、不进 `block` 系列，
     * 内部循环 `tx_reclaim()` + 50 µs 忙等，总上界 2 s。谓词与将来的阻塞版
     * 完全一致（`block_tokens[批尾] == 我的 handle`），换成阻塞时只替换循环
     * 体，不改 handle 语义。三种结果必须分清：
     *
     *   · 返回 0 —— 该批次已完成。**槽已空闲**（谓词不相等，立即返回）与
     *     「等到本批完成」同属成功，调用方不需要区分；
     *   · 返回 0 —— handle 是更早的批次（generation 不同）而槽已复用：
     *     你的批次早就完成了，立即返回（这正是 generation 的好处）；
     *   · 返回 `SRC_LOC()` —— 参数非法（槽号越界 / 队列号不属于本对象 /
     *     generation 为 0）或本对象 phase < tx_ready；轮询版还会在 2 s 内
     *     没等到时返回它。**不要**把它当「未完成」重试。
     *
     * 纪律（换成阻塞版时必须遵守）：**一批只允许一个等待者**。单槽 futex
     * 的语义是「一槽最多一个人」，第二个等待者落进去会在 trap 内 panic
     * （记账错误，不是可恢复错误）。
     *
     * 谓词与锁（阻塞版形状）：`block_if_equal_slot(&TX_lock, &wait_slots[槽],
     * &block_tokens[槽], handle, wait_io)`；唤醒侧在 `tx_reclaim()` 里翻谓词，
     * 出锁后再 flush。handle 里带队列号但**不带设备实例号**：v1 单设备没有
     * 实际风险，但把它传给另一颗设备的同名对象不会被发现——调用方自己保证
     * 来源正确。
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

private:
    // ── 环与槽位 ─────────────────────────────────────────────────
    static constexpr uint16_t tx_desc_count = 256;

    /// 一帧的合法长度（含 14 B 头，不含 FCS）。v1 不读 MTU，固定 1500。
    static constexpr uint16_t mtu_bytes       = 1500;
    static constexpr uint16_t min_frame_bytes = 14;
    static constexpr uint16_t max_frame_bytes = mtu_bytes + 14;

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

    // ── 阶段实现（本跳只需这三段）────────────────────────────────
    loc_code_t locate();    ///< absent → located：身份校验 + BAR0 UC 映射
    loc_code_t quiesce();   ///< → quiesced：停 TX/RX、清 ICR、零化环寄存器并回读
    /**
     * → tx_ready。环内存要求（硬件约束，写错的表现是「DMA 正常但包全丢」）：
     *   · 环基址 16 B 对齐（本跳按页对齐分配，天然满足）；
     *   · `TDLEN = 256 × 16 = 4096`，必须是 128 的倍数；
     *   · 先写 TDBAL/TDBAH/TDLEN，再写 TDH=0/TDT=0，最后开 `TCTL.EN`；
     *   · `TIPG` 用 82574 的默认 (IPGT=8, IPGR1=8, IPGR2=6)；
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

    /// 82574 / 82574LA / 82583V 才放行（第一跳门禁，见文件头）。
    static bool family_allowed(uint16_t device_id);

    /// 环内下标前进一格（256 是 2 的幂，但仍然写成通用式，方便改深度）。
    static uint16_t next_index(uint16_t idx)
    {
        ++idx;
        return idx == tx_desc_count ? 0 : idx;
    }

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

    // BAR0（本跳只认第一个内存 BAR；e1000e 的寄存器窗口就是它）
    uint64_t           bar_pa_;
    uint64_t           bar_bytes_;
    volatile uint8_t*  regs_;

    // 接管时的现场证据（静默序列要能自证「我关掉了什么」）
    uint32_t ctrl_ext_at_probe_;  ///< 含 IAME/EIAME：上游是否开了自动屏蔽
    uint32_t icr_at_probe_;       ///< 接管时残留的原因位
    uint32_t tctl_at_probe_;      ///< 上游留下的 TCTL（EN 是否已开）
    uint32_t rctl_at_probe_;      ///< 上游留下的 RCTL

    uint8_t      tx_queue_id_;   ///< 本对象使用的 TX 队列（v1 恒 0；82574 有 0/1）
    TX_complex_t TX;
    stats_t      stats_;
};
