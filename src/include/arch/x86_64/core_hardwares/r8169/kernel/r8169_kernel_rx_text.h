#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_rx_text.h — 订阅者的定长文本环（SPSC，无锁，有界）
 *
 * 设计（Docs/r8169/interrupt_test_draft.md §10.3）：
 *   · 生产者 = 该订阅者线程；消费者 = kshell 线程（sub stats / sub stop）；
 *   · 一条记录 = 已格式化好的一行 ASCII（行内不带时间戳补写）；
 *   · 环满丢**新**行并 `dropped++`，不覆盖未消费行；
 *   · `head/tail` acquire/release；不分配、不加锁、不格式化（格式化在调用方
 *     的栈缓冲里先做完）。
 *
 * 为什么不用 exec_log_slice：它是单线程 by construction 的命令输出容器，
 * ctor/reset 私有、逐条 operator new；订阅者跨线程写它违反它自己的契约。
 * 详见草案 §10.3。
 */
#include <stdint.h>

namespace r8169 {
namespace kernel {

constexpr uint32_t kRxLineBytes    = 256;   ///< 单行正文上限（含结尾 NUL 由 pop 补）
constexpr uint32_t kRxLineCapacity = 128;   ///< 每订阅者环深

struct rx_text_line {
    uint16_t len;
    char     text[kRxLineBytes];
};

struct rx_text_ring {
    volatile uint64_t head;      ///< 生产者：下一个写入槽
    volatile uint64_t tail;      ///< 消费者：下一个读取槽
    volatile uint64_t dropped;   ///< 环满丢新行的累计数
    rx_text_line      lines[kRxLineCapacity];
};

/// 生产一行；`len` 必须 ≤ kRxLineBytes。满则丢新行 + dropped++，返回 false。
inline bool rx_text_push(rx_text_ring& r, const char* text, uint32_t len)
{
    if (text == nullptr) return false;
    if (len > kRxLineBytes) len = kRxLineBytes;

    const uint64_t head = __atomic_load_n(&r.head, __ATOMIC_RELAXED);
    const uint64_t tail = __atomic_load_n(&r.tail, __ATOMIC_ACQUIRE);
    if (head - tail >= kRxLineCapacity) {
        __atomic_add_fetch(&r.dropped, 1ull, __ATOMIC_RELAXED);
        return false;
    }

    rx_text_line& slot = r.lines[head % kRxLineCapacity];
    slot.len = (uint16_t)len;
    for (uint32_t i = 0; i < len; ++i)
        slot.text[i] = text[i];

    __atomic_store_n(&r.head, head + 1, __ATOMIC_RELEASE);
    return true;
}

/// 消费一行：false = 暂时没有新行。 `out` 总会补结尾 NUL；`*len` 不含 NUL。
inline bool rx_text_pop(rx_text_ring& r, char* out, uint32_t cap, uint32_t* len)
{
    if (out == nullptr || cap == 0) return false;

    const uint64_t tail = __atomic_load_n(&r.tail, __ATOMIC_RELAXED);
    const uint64_t head = __atomic_load_n(&r.head, __ATOMIC_ACQUIRE);
    if (tail == head) return false;

    const rx_text_line& slot = r.lines[tail % kRxLineCapacity];
    uint32_t n = slot.len;
    if (n > kRxLineBytes) n = kRxLineBytes;
    if (n >= cap) n = cap - 1;
    for (uint32_t i = 0; i < n; ++i)
        out[i] = slot.text[i];
    out[n] = '\0';
    if (len != nullptr) *len = n;

    __atomic_store_n(&r.tail, tail + 1, __ATOMIC_RELEASE);
    return true;
}

}  // namespace kernel
}  // namespace r8169
