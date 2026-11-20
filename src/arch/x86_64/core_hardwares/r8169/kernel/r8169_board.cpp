/**
 * r8169_board.cpp — 共享画板（堆对象 + 静态指针）
 *
 * 设计取舍见头文件。这里只强调三处实现细节：
 *
 *   1. **`new r8169_board()` 的括号不能省**：值初始化才会把状态字与日志环
 *      清零（`spinlock_cpp_t` 有自己的构造函数，照常跑）。写 `new r8169_board`
 *      拿到的是不确定内容 —— 那正是"跨轮残留"要消灭的东西。
 *   2. **`destroy()` 里先判空再 delete，再置 nullptr**：`delete nullptr` 是
 *      合法的，但"free 完不置空"会留下一个看起来能用的野指针，比崩溃更难查。
 *   3. **日志环满时丢新行**：环是"最近 N 行"的观测窗，覆盖旧行会让已发布的
 *      时间线出现空洞；丢新行 + 计数则明确表达"这一段没记全"。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_board.h"

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "memory/kpoolmemmgr.h"

namespace r8169 {
namespace kernel {

namespace {

r8169_board* g_board = nullptr;

}  // namespace

bool board_create()
{
    if (g_board != nullptr)
        return false;

    r8169_board* b = new r8169_board();   // 值初始化：状态字与环清零
    if (b == nullptr)
        return false;

    /* BSS 的 TX 环 / RX 门铃只是「全零」，不是「已构造」：内嵌的
     * locked_list<task*> 是多态类型，vptr 必须显式构造（Ktemplats.h
     * 「构造纪律」）。这里是唯一的 bring-up 入口，且在 worker/ISR 起跑前，
     * 重建也不会踩到等待者。
     *
     * ⚠️ 顺序契约：本函数必须在 `online()` **之前**调用。
     * `tx_construct()` 重建 g_tx 就把 `ready` 归零（构造即初值），而
     * `ready=1` 的发布点是 `online()` 末尾的 `tx_reset()`。先 online 再建板
     * = 把 ready 抹掉，表现为 `dump mem` / `tx ping` 一律
     * "TX channel not ready"（2026-11-20 实机事故：0a6da37 引入本函数后，
     * full 路径仍是 online→board，整条 TX 实验链静默失效 3 天）。 */
    tx_construct();
    rx_doorbell_construct();

    l2_init(b->l2);   // capture.seq = ~0 等“空”语义不能靠零初始化

    g_board = b;
    return true;
}

void board_destroy()
{
    if (g_board == nullptr)
        return;

    r8169_board* b = g_board;
    g_board = nullptr;      // 先摘指针：删除过程中任何遍历都看不到半死的对象
    delete b;
}

r8169_board* board() { return g_board; }

void board_log_at(uint64_t ktime_us, const char* text, uint32_t len)
{
    r8169_board* b = g_board;
    if (b == nullptr || text == nullptr)
        return;
    if (len > kBoardLineBytes)
        len = kBoardLineBytes;

    spinlock_interrupt_about_guard g(b->log_lock);

    const uint64_t head = b->log_head;
    const uint64_t tail = b->log_tail;
    if (head - tail >= kBoardLogCapacity) {
        b->log_dropped = b->log_dropped + 1;   // 满了：丢新行并记账
        return;
    }

    board_line& slot = b->lines[head % kBoardLogCapacity];
    slot.ktime_us = ktime_us;
    slot.len = (uint16_t)len;
    for (uint32_t i = 0; i < len; ++i)
        slot.text[i] = text[i];

    __atomic_store_n(&b->log_head, head + 1, __ATOMIC_RELEASE);
}

board_heap_usage heap_usage()
{
    const kpool_usage_t u = kpoolmemmgr_t::get_usage();
    board_heap_usage out{};
    out.used_bytes = u.used_bytes;
    out.stat_alloc = u.stat_alloc;
    out.stat_free = u.stat_free;
    return out;
}

bool board_pop(board_line* out)
{
    r8169_board* b = g_board;
    if (b == nullptr || out == nullptr)
        return false;

    const uint64_t tail = __atomic_load_n(&b->log_tail, __ATOMIC_ACQUIRE);
    const uint64_t head = __atomic_load_n(&b->log_head, __ATOMIC_ACQUIRE);
    if (tail == head)
        return false;

    const board_line& slot = b->lines[tail % kBoardLogCapacity];
    out->ktime_us = slot.ktime_us;
    out->len = slot.len;
    const uint32_t n = (slot.len <= kBoardLineBytes) ? slot.len : kBoardLineBytes;
    for (uint32_t i = 0; i < n; ++i)
        out->text[i] = slot.text[i];
    if (n < kBoardLineBytes)
        out->text[n] = '\0';

    __atomic_store_n(&b->log_tail, tail + 1, __ATOMIC_RELEASE);
    return true;
}

}  // namespace kernel
}  // namespace r8169
