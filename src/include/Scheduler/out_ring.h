#pragma once
#include <stdint.h>

#include "memory/memory_base.h"   // phyaddr_t
#include "util/lock.h"            // spinlock_cpp_t
#include "lib/Ktemplats.h"        // Ktemplats::list_doubly（locked_list 的容器）
#include "util/locked_list.h"     // Ktemplats::locked_list（环满写者等待队列）

struct task;                      // 只存 task*（等待队列节点），此处无需完整定义

/* ────────────────────────────────────────────────────────────────────────
 * Scheduler/out_ring.h — per-process 用户输出环（0.1，双环 stdout/stderr）
 *
 * 定位：`Docs/SparrowOS_user_call/console_ring_0_1_draft.md` §3/§5 的数据结构。
 *       **本里程碑落数据结构 + 预分配 + PCB 槽位**；write syscall 与消费者
 *       （uexec）已在 M2 落地，M3.2 起环满写者经 `waiters` 阻塞、drain 唤醒。
 *
 * 单进程前提：0.1 的用户进程只由 kshell `uexec` 创建和观察，所以环直接挂在
 * PCB 上（`process::out[2]`），没有全局注册表、没有侵入式链、没有兜底 pump。
 *
 * 布局（每条环）：
 *   · `out_ring` 对象（descs[] + 头）——FPA exact 2 页（8192 B），placement new；
 *   · 数据块 256 × 8192 = 2 MiB 连续物理块（FPA exact），`PHYACC_VA` 直接访问；
 *     第 i 槽数据 = data + i*OUT_DESC_DATA_MAX。
 *   两笔都按 `page_state_t::kernel_pinned` 记账，不进进程 anon 账本。
 *
 * 构造纪律：`spinlock_cpp_t` 成员使 `out_ring` 非平凡——原始页上必须
 *   `new (p) out_ring()`，不得 memset 后当已构造对象使用（宪法 §3.4.1）。
 * ──────────────────────────────────────────────────────────────────────── */

constexpr uint32_t OUT_DESC_DATA_MAX = 8192;   // 单条 desc 数据上限（固定）
constexpr uint32_t OUT_RING_DEPTH    = 256;    // 每条环的 desc 数

// fd 1 / 2 → 环下标（out[fd - 1]）
constexpr uint32_t OUT_FD_STDOUT = 1;
constexpr uint32_t OUT_FD_STDERR = 2;
constexpr uint32_t OUT_RING_COUNT = 2;

struct process;

struct out_desc {
    uint64_t seq;       // per-ring 单调递增，+1/条；回绕不处理（评测量级到不了）
    uint64_t t_us;      // ktime::get_microsecond_stamp()，µs
    uint32_t len;       // 本条实际字节数（≤ OUT_DESC_DATA_MAX）
    uint16_t fd;        // 1 或 2（冗余记录，便于消费者打印）
    uint16_t flags;     // bit0 = 被截断（0.1 不用，留位）；bit1 = 进程退出前最后一条
};

struct out_ring {
    out_desc descs[OUT_RING_DEPTH];    // 256 × sizeof(out_desc)
    uint8_t* data = nullptr;           // 预分配 OUT_RING_DEPTH × OUT_DESC_DATA_MAX，连续
                                       // 第 i 槽数据 = data + i*OUT_DESC_DATA_MAX

    uint32_t head = 0;                 // 生产者下一个可写槽（单调计数，非取模）
    uint32_t tail = 0;                 // 消费者下一个可读槽（单调计数，非取模）
    uint64_t seq_next = 0;             // 下一条 desc 的 seq
    uint64_t space_gen = 0;            // 空间代际：消费者每让出一个槽 +1，作环满唤醒 token

    spinlock_cpp_t lock;               // 保护 head/tail/descs/数据/space_gen；IF=0 临界区

    /* 环满时阻塞的生产者（class 1 SHADOW 里的 write）。
     * 判谓词（space_gen）与入队由 block_if_equal 在 waiters.lock 内原子完成；
     * 消费者 tail++ / space_gen++ 后「锁内 bq_pop_all → 出锁 bq_flush_pending」。
     * 锁序：waiters.lock > task_lock；消费者绝不与 ring.lock 嵌套持有。 */
    Ktemplats::locked_list<task*> waiters;

    uint16_t fd = 0;                   // 本环对应的 fd（1=stdout / 2=stderr），desc.fd 来源
                                       // （draft §3 未列此字段；desc 需要 fd，环自记一份）

    // ── 观测 ──
    uint64_t stat_writes = 0;          // write 次数（按 desc 计）
    uint64_t stat_bytes = 0;           // 接受的字节数
    uint64_t stat_blocks = 0;          // 因环满阻塞的次数
    uint64_t stat_dropped = 0;         // 硬丢弃字节数（0.1 不使用，留字段）

    uint64_t created_us = 0;           // 环创建时刻（ktime µs）

    // ── 释放凭据：destroy 只认这几笔，不重算 ──
    phyaddr_t self_pbase = 0;          // out_ring 对象本身的 FPA 物理基址
    uint64_t  self_bytes = 0;          // 对象分配的 exact 字节数（页对齐）
    uint64_t  data_pbase = 0;          // 数据块的 FPA 物理基址
    uint64_t  data_bytes = 0;          // 数据块字节数（= OUT_RING_DEPTH*OUT_DESC_DATA_MAX）
};

/* ── 生命周期 ──
 * 创建：两条环（fd1/fd2）都建好；任何失败先回滚已建的那条，再返回失败 KURD。
 *       成功时 p->out[0]/p->out[1] 均非空。
 * 销毁：幂等，safe on null；先析构对象，再按 exact 归还数据块、对象页。
 * 写入：内部取 r->lock；环满（head - tail == OUT_RING_DEPTH）返回 0（调用方决定）；
 *       单次最多吞 OUT_DESC_DATA_MAX 字节，返回实际接受的字节数。 */
KURD_t out_ring_init_all(process* p);
void   out_ring_destroy_all(process* p);
uint32_t out_ring_write(out_ring* r, const uint8_t* ksrc, uint32_t len);

/* ── 低层「槽直写」（调用方必须已持 r->lock）──
 * 给 write syscall 用：先把用户字节直接读进槽，再提交 desc，避免内核暂存
 * 缓冲的二次拷贝。环满时 out_ring_free_slot 返回 nullptr，由调用方决定
 * short write / 阻塞等待（M3.2：环满且尚无写入则 block_if_equal + 重试）。
 * out_ring_commit_slot 只填元数据、推进 head、记统计。 */
uint8_t* out_ring_free_slot(out_ring* r);
void     out_ring_commit_slot(out_ring* r, uint32_t len);
