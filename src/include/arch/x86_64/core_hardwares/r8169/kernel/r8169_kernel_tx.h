#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_tx.h — TX 通道（M2a：零拷贝 + 异步 + 逐 entry 等待队列）
 *
 * 设计正本：`Docs/r8169/rx_delivery_draft.md` §0.3 / §2.1。
 *
 * 形状（一句话）
 * ------------
 *   · 描述符环就是 `controller` 已经分配并编程好的那条（256 × 16 B = 4 KiB），
 *     kernel 层**不另分配环**，也不再需要 §0.2 的 16 KiB 专用帧池；
 *   · 每条描述符一个 `tx_entry{token, owner, waitq}`（静态 BSS）；
 *   · 提交是零拷贝：调用方给**线性缓冲的虚拟地址**，`kernel_va_to_phys_contiguous()`
 *     翻译后直接写进描述符；非连续/未映射 → 提交失败，**不拷贝、不兜底**；
 *   · 提交立即返回，调用方拿自己分配的 `tx_cookie` 去 `tx_wait()`；
 *   · 完成后由 ISR 无条件扫 `dirty..cur` 翻 token、写 cookie、逐 entry 唤醒。
 *
 * 两个谓词，别混
 * ------------
 *   · 等空槽：`entry[i].block_token == BUSY`，队列 = `entry[i].waitq`；
 *   · 等完成：`cookie->done == 0`，队列**还是** `entry[cookie->entry].waitq`。
 *   队列归 entry、谓词归 cookie —— 详见 §0.3 的实现约束。
 *
 * 生命周期
 * ------
 *   `tx_reset()`      —— `online()` 成功后调用：游标/统计归零，ready=1；
 *   `tx_teardown()`   —— `offline()` 拆环之前调用：ready=0，清 token。
 *   两个函数都**要求没有在飞提交**（kshell 单线程天然满足）。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "util/lock.h"
#include "util/locked_list.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

class task;

namespace r8169 {
namespace kernel {

/// 环容量。与 `controller::tx_ring_descriptors()` 必须一致（有 static_assert）。
constexpr uint32_t kTxDescCount = 256;

/**
 * 一帧一张的完成凭据。**调用方分配并保证活到帧完成**；驱动只写
 * `done/status/entry`，不回读。
 */
struct tx_cookie {
    volatile uint64_t done = 0;    ///< 0 = 在飞；1 = 完成（等待谓词字）
    volatile uint64_t status = 0;  ///< 完成码（v1 恒 0；错误在 ISR 计数里）
    uint32_t          entry = 0;   ///< 提交时由驱动回填（环下标）
};

/// 只读快照（命令层打印用；ISR 是唯一写者）。
struct tx_stats {
    uint64_t submitted = 0;
    uint64_t completed = 0;
    uint64_t full_waits = 0;    ///< 因目标 entry 仍是 BUSY 而阻塞的次数
    uint64_t not_contig = 0;    ///< VA→PA 非连续/未映射，提交被拒的次数
    uint64_t doorbells = 0;     ///< 提交侧门铃次数（单帧路径每帧一次；`--merge` 批量路径每批一次）
    uint64_t rekicks = 0;       ///< ISR 追加门铃次数（8168「门铃丢失」quirk 的补敲）
    uint64_t bad_len = 0;
    uint64_t cur_seq = 0;       ///< 已提交尾（单调序号）
    uint64_t dirty_seq = 0;     ///< MAC 已消费头（单调序号）
    uint64_t last_pa = 0;       ///< 最近一次提交的帧物理地址（查 >4G / DAC 用）
    uint32_t in_flight = 0;     ///< cur_seq - dirty_seq
    uint32_t ready = 0;
};

/// 提交前置检查（环已就绪、长度合法）。
loc_code_t tx_setup_check(platform& plat);

/**
 * bring-up 时显式构造 TX 环状态（board_create 调用一次）。
 *
 * `g_tx` 是 BSS 对象，每个 `tx_entry` 内嵌 `locked_list<task*> waitq`
 * （多态，f3885a9 起）。零初始化不写 vptr，必须先显式构造，否则第一个
 * 等待 TX 描述符的线程经 vptr=0 跳飞。构造会值初始化清零，等价于原先
 * 依赖的 BSS 全零语义。
 */
void tx_construct();

/// `online()` 成功后调用：清游标/统计，标记 ready。要求环已由共享核心编程。
void tx_reset();

/// `offline()` 拆环之前调用：ready=0，token 归 FREE。要求没有在飞提交。
void tx_teardown();

/**
 * 提交一帧（零拷贝，立即返回）。
 *
 * 约束（设计方裁定，见 §0.1 / §0.3）：
 *   · `frame` 必须是**线性、物理连续**的内核高半地址，长度 [60, 16384]；
 *     以太网最小帧 60 B 由调用方补齐，本函数不 pad；
 *   · 一帧一描述符，同时置 FirstFrag|LastFrag；
 *   · 环满时在目标 entry 的 waitq 上阻塞（`block_token == BUSY`），
 *     不在环级队列上等。
 *
 * @return 0 = 已交给 NIC；非 0 = SRC_LOC()，失败点已打日志。
 */
loc_code_t tx_submit(platform& plat, const void* frame, uint32_t len,
                     tx_cookie* cookie);

/// 批量提交的一条：帧地址 + 长度 + 完成凭据（cookie 由调用方分配并保证活到完成）。
struct tx_batch_item {
    const void* frame;
    uint32_t    len;
    tx_cookie*  cookie;
};

/**
 * 批量提交：一次占 n 张描述符，**整批只在最后敲一次门铃**。
 *
 * 为什么要有它（设计方 2026-11-10「合并流派」）：现在每帧一次 `TxPoll`，一个
 * 16 帧的 burst 就是 16 次 MMIO 写，正好落在 Linux 8168 quirk 说的
 * "TxPoll requests are lost when the Tx packets are too close"
 * （`r8169_main.c:4744`）里 —— 后面那些门铃敲在 MAC 还没消化上一次的时刻。
 * 合并成"整批一次"是把这段窗口从 16 次压到 1 次；**效果只认实机 A/B**
 * （`r8169 dump mem --merge`），不靠推理。
 *
 * 语义（与 `tx_submit` 逐条对齐，只差门铃次数）：
 *   · 每帧仍走零拷贝校验、一帧一描述符、环满时**在目标 entry 自己的队列上阻塞**
 *     （"内部消费不过来内部阻塞"，与单帧路径同一条等待谓词）；
 *   · 等槽位之前会先补敲一次门铃：批量路径下"已写好的描述符"可能还没被 MAC
 *     看见过，若卡在等一张永远轮不到的 entry 上，就没有任何完成事件能唤醒它 ——
 *     补敲是这条路上唯一的自愈手段（单帧路径不需要：它每帧都敲过）；
 *   · 整批成功 → 敲一次门铃；中途失败 → **已交出去的帧照样敲出去**（否则它们
 *     一直 OWN=1，没人等也没人收），`*posted` 写回真正交出的帧数，返回非 0。
 *     调用方**不要**再去 `tx_wait` 那些帧：那会把"提交失败"变成"无界等待"
 *     （`tx_wait` 没有超时）。
 *
 * @param posted 非空时写回成功交出的帧数（失败时 0 < *posted < n）。
 * @return 0 = n 帧全部交给 NIC；非 0 = 部分/全部失败，失败点已打日志。
 */
loc_code_t tx_submit_many(platform& plat, const tx_batch_item* items,
                          uint32_t n, uint32_t* posted);

/**
 * 等一帧完成（谓词 `cookie->done != 0`，队列归 `entry[cookie->entry]`）。
 * 无超时（草案 §1 的失败形态：交给 CI，不做静默降级）。
 *
 * @return 0 = 完成；非 0 = 参数/状态错误，或完成码非 0。
 */
loc_code_t tx_wait(platform& plat, tx_cookie* cookie);

/**
 * ISR 的 TX 段：**无条件**扫 `dirty..cur`，不依赖 `IntrStatus.TxOK` 置位。
 *
 * 为什么无条件：TxOK 是 W1C 单 bit，一次丢边沿就会有一批完成没人唤醒；
 * 而扫描本身只在 OWN 已清时前进，空环上是几条比较，代价可忽略。
 *
 * ISR 安全：不分配、不打日志、不碰画板；只碰静态环 + 控制器指针 +
 * 等待队列（锁内 pop、出锁 flush）。
 */
void tx_reap_isr();

/// 只读快照。
tx_stats tx_current();

/**
 * 当前还能提交多少帧：`环容量 - 在飞 - 1`（永远留一个空槽）。
 *
 * 与 e1000e 的 `tx_free_slots()` 同义。压测分块用它取现场值，而不是把
 * `kTxDescCount - 1` 写死当契约 —— 环容量若改，压测不用跟着改。
 */
uint16_t tx_free_slots();

bool tx_ready();

}  // namespace kernel
}  // namespace r8169
