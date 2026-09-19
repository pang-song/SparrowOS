// ════════════════════════════════════════════════════════════════
// exec_log_slice.cpp — kshell_v2「命令执行期业务日志切片」承载器实现
//
// 见 include/util/exec_log_slice.h 的设计说明。本 TU 只做三件事：
//   · 生命周期（ctor/dtor/reset）：管理单链节点的分配 / 释放；
//   · 追加（print）：vprintkv2 格式化 → 一次 operator new 造节点 → 尾插；
//   · 读取（head/count，在头里内联）：供所有者遍历 / 提交持久层。
//
// 依赖刻意收窄（freestanding 风味，host 亦可编译）：
//   · klog::vprintkv2 / klog::LOG_LINE_MAX（唯一格式化核心，与内核共用）
//   · now_ts_us()（extern "C"，谁接入谁提供：内核接 ktime，host 接单调钟）
//   · ::operator new / ::operator delete（内核 out_surfaces.cpp / init_heap_v3.cpp 提供）
// 无锁、无 STL、无 I/O。
// ════════════════════════════════════════════════════════════════
#include "util/exec_log_slice.h"
#include "util/vprintkv2.h"   // klog::vprintkv2 / klog::LOG_LINE_MAX

#include <new>                // ::operator new / ::operator delete
#include <cstdarg>

namespace
{
// 手写字节拷贝：freestanding（不引 glibc memcpy），与环模块同款。
inline void slice_copy(void* dst, const void* src, uint64_t n)
{
    uint8_t*       d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (uint64_t i = 0; i < n; ++i) d[i] = s[i];
}
}  // namespace

// ——— 生命周期 ———
exec_log_slice::exec_log_slice()
    : head_(nullptr), tail_(nullptr), count_(0), seq_base_(0)
{
}

exec_log_slice::~exec_log_slice()
{
    node* p = head_;
    while (p)
    {
        node* nxt = p->next;
        ::operator delete(p);   // 头体同块，一次 delete 即释放整条记录
        p = nxt;
    }
    head_ = tail_ = nullptr;
    count_ = 0;
}

// ——— reset：清空链表 + 重置 seq 基准（每条命令执行前由所有者调用）———
void exec_log_slice::reset(uint64_t base_record_count)
{
    node* p = head_;
    while (p)
    {
        node* nxt = p->next;
        ::operator delete(p);
        p = nxt;
    }
    head_        = nullptr;
    tail_        = nullptr;
    count_       = 0;
    seq_base_    = base_record_count;
}

// ——— print：追加一条业务日志记录 ———
// 流程：vprintkv2 → 栈上 buf → 按实际长度一次 operator new 造节点 → 尾插。
// 单条超 LOG_LINE_MAX 时 vprintkv2 截断（返回 bit63）；此处与 printk 同款，
// 在行尾补 "...[truncated]" 标记 —— 避免"看着完整、其实被截"的静默失真。
void exec_log_slice::print(klog::level_t level, const char* fmt, ...)
{
    if (!fmt) return;

    char buf[klog::LOG_LINE_MAX];

    va_list ap;
    va_start(ap, fmt);
    uint64_t r = klog::vprintkv2(fmt, ap, buf, klog::LOG_LINE_MAX);
    va_end(ap);

    uint32_t n   = (uint32_t)(r & 0xFFFFFFFFu);   // 实写字节（不含结尾 NUL）
    bool     ovf = (r >> 63) & 1u;                 // 截断标志

    uint32_t stored = n;
    if (ovf)
    {
        static const char MK[] = "...[truncated]";
        const uint32_t mk = (uint32_t)(sizeof(MK) - 1);
        if (klog::LOG_LINE_MAX > mk + 1)
        {
            stored = klog::LOG_LINE_MAX - 1 - mk;
            for (uint32_t i = 0; i < mk; ++i) buf[stored + i] = MK[i];
            stored += mk;
            buf[stored] = '\0';
        }
    }

    // 一次分配：头 + body 同块（FAM，见头文件说明）
    node* nd = static_cast<node*>(::operator new(sizeof(node) + stored));
    nd->next       = nullptr;
    nd->ts_us      = now_ts_us();
    nd->record_seq = (uint32_t)(seq_base_ + count_ + 1);   // 与持久层 record_add 同口径
    nd->len        = (uint16_t)stored;
    nd->level      = (uint8_t)level;
    nd->_rsv       = 0;
    if (stored > 0) slice_copy(nd->body, buf, stored);

    if (tail_) tail_->next = nd;
    else       head_       = nd;
    tail_ = nd;
    ++count_;
}

// ——— 读侧：整片只读遍历（供输出前端 / 持久层提交）———
size_t exec_log_slice::record_count() const
{
    return count_;
}

void exec_log_slice::for_each(void (*visit)(const exec_log_record* rec, void* ud),
                             void* ud) const
{
    if (!visit) return;
    exec_log_record view;
    for (const node* p = head_; p; p = p->next)
    {
        view.seq   = p->record_seq;
        view.ts_us = p->ts_us;
        view.len   = p->len;
        view.level = p->level;
        view.body  = p->body;
        visit(&view, ud);
    }
}
