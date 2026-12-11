#pragma once

// RAII 守卫（与 port.h 配对：port.h 只留裸原语，本头负责成对使用）。
//
// 为什么不提供「不带 irq 的 lock_guard」：那等于给「先 lock 再 cli」开口子，
// 违反宪法 §3.3（先关中断、再上锁）。所有 core 锁都必须经 irq_lock_guard
// 或 irq_trylock_guard 获取。
//
// 嵌套语义：
//   irq_save() 返回进入前的 IF 状态；内层 save 得到 IF=0，restore 回 IF=0，
//   最外层 restore 才把 IF 还原成初始值。irq_lock_guard 只是把 lock 夹在
//   这层 irq 临界区里，释放顺序固定为 unlock -> irq_restore。
//
// irq_trylock_guard：拿不到锁时立即 irq_restore()，不把「为了试锁」造成的
// 关中断状态泄漏到调用方；只有持锁时析构才 unlock + restore。

#include <stdint.h>

#include "memory/kemalloc/port.h"

namespace kemalloc {
namespace os {

class irq_guard {
public:
    irq_guard() : token_(irq_save()) {}
    ~irq_guard() { irq_restore(token_); }
    irq_guard(const irq_guard&) = delete;
    irq_guard& operator=(const irq_guard&) = delete;

private:
    uint64_t token_;
};

class irq_lock_guard {
public:
    explicit irq_lock_guard(lock_t& lock) : lock_(lock), token_(irq_save()) {
        lock_acquire(lock_);
    }
    ~irq_lock_guard() {
        lock_release(lock_);
        irq_restore(token_);
    }
    irq_lock_guard(const irq_lock_guard&) = delete;
    irq_lock_guard& operator=(const irq_lock_guard&) = delete;

private:
    lock_t& lock_;
    uint64_t token_;
};

class irq_trylock_guard {
public:
    explicit irq_trylock_guard(lock_t& lock)
        : lock_(&lock), token_(irq_save()), locked_(lock_try_acquire(lock)) {
        if (!locked_) {
            irq_restore(token_);  // 试锁失败：立刻把 IF 还回去
            token_ = 0;
        }
    }
    ~irq_trylock_guard() {
        if (locked_) {
            lock_release(*lock_);
            irq_restore(token_);
        }
    }
    bool locked() const { return locked_; }
    irq_trylock_guard(const irq_trylock_guard&) = delete;
    irq_trylock_guard& operator=(const irq_trylock_guard&) = delete;

private:
    lock_t* lock_;
    uint64_t token_;
    bool locked_;
};

}  // namespace os
}  // namespace kemalloc
