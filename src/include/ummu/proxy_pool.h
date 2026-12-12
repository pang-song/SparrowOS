#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * ummu/proxy_pool.h — proxy 全局固定槽池
 *
 * 为什么不是逐个 new：
 *   · proxy 被共享性高（同 inode/文件段跨进程复用），需要稳定地址与全局计数；
 *   · kswapd 需要「集中遍历所有活 proxy」——全局 used-list 比扫散堆更直接；
 *   · 固定上限 + 位图/空闲链，避免运行时 realloc 搬移把绑定指针弄悬空。
 *
 * 组成：
 *   · slots[]      固定 CAPACITY，FPA exact 一次性分配 + 映射，逐槽 placement new；
 *   · free list    O(1) 取槽（LIFO 复用）；
 *   · live bitmap  占用统计 / 双分配自检；
 *   · used list    全局遍历（kswapd 快照）；
 *   · generation   槽复用时 +1；快照带 (slot,gen) 防 ABA。
 *
 * 容量先固定上限（不按 RAM 比例，proxy 数量随映射/段数走，不是页数）。
 * hash / inode 归属暂不做（设计方：hash 不忙做、inode 先不鸟）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#ifndef KERNEL_MODE
#include <new>       /* 宿主：placement new；内核由 kpoolmemmgr.h（经 Ktemplats.h）提供 */
#endif

#include <lib/Ktemplats.h>
#include <util/lock.h>

#include "ummu/proxy.h"

inline constexpr uint32_t UMMU_PROXY_POOL_CAPACITY = 1u << 14;   /* 16384 槽 */

enum proxy_slot_state_t : uint8_t {
    PROXY_SLOT_FREE = 0,
    PROXY_SLOT_LIVE = 1,
};

struct proxy_slot_t {
    mem_access_proxy_t proxy;
    uint32_t generation = 0;      /* 槽复用代际 */
    uint8_t  state = PROXY_SLOT_FREE;
    uint8_t  _pad[3] = {};
    /* 槽池内部的 used/free 链用显式指针：proxy_slot_t 内嵌含虚函数的
     * mem_access_proxy_t，是非 standard-layout，不能对 by_used/by_free 用 offsetof。
     * 通用 ListIntrusive 仍用于 standard-layout 的 proxy_node_t。 */
    proxy_slot_t* next_used = nullptr;
    proxy_slot_t* prev_used = nullptr;
    proxy_slot_t* next_free = nullptr;
    proxy_slot_t* prev_free = nullptr;
};

struct proxy_snapshot_entry_t {
    uint32_t slot_index;
    uint32_t generation;
};

class proxy_pool_t {
public:
    static constexpr uint32_t CAPACITY = UMMU_PROXY_POOL_CAPACITY;

    /* backing 由 FPA allocate_exact_pages + 内核 VA 映射提供，指向
     * CAPACITY 个槽的**生内存**（未构造）。本函数逐槽 placement new 并挂 free 链。
     * 一次性调用；返回 false = 参数非法或已初始化。 */
    bool init(proxy_slot_t* backing);

    /* 取一个槽并初始化 proxy（refcount=1）。池空返回 nullptr。 */
    mem_access_proxy_t* alloc(uint64_t flags, uint64_t window_size,
                              Inode_t* inode, uint64_t in_inode_base);

    /* 回收槽。要求：refcount==0、rmap 空、pages 已由调用方 clear()（否则返回 false，
     * 不静默吞）。成功则 generation++，槽回 free 链。 */
    bool free(mem_access_proxy_t* p);

    /* 全局遍历快照：锁内拷 (slot, gen)，锁外逐个 lookup_ref。
     * out 容量应 >= live_count()；返回实际拷贝数（<= max）。 */
    uint32_t snapshot_used(proxy_snapshot_entry_t* out, uint32_t max);

    /* 快照项复活：锁内校验 state/generation 并 refcount++。
     * false = 槽已释放或被复用；调用方丢弃该快照项。 */
    bool lookup_ref(uint32_t slot_index, uint32_t generation, mem_access_proxy_t** out);

    /* 增加一个引用（池锁保护）。false = 槽不在 LIVE 状态 / refcount 已溢出。
     * 绑定引用与创建引用都走这里，保证 refcount 的增减永远在同一把池锁下。 */
    bool ref(mem_access_proxy_t* p);
    bool unref(mem_access_proxy_t* p);

    uint32_t live_count();
    uint32_t capacity() const { return CAPACITY; }

private:
    proxy_slot_t*     slots_ = nullptr;
    proxy_slot_t*     used_head_ = nullptr;
    proxy_slot_t*     used_tail_ = nullptr;
    proxy_slot_t*     free_head_ = nullptr;
    proxy_slot_t*     free_tail_ = nullptr;
    spinlock_cpp_t    lock_;
    uint32_t          live_count_ = 0;
    uint64_t          live_bitmap_[CAPACITY / 64] = {};

    static bool bit_test(const uint64_t* bm, uint32_t i) { return (bm[i >> 6] >> (i & 63)) & 1ull; }
    static void bit_set (uint64_t* bm, uint32_t i) { bm[i >> 6] |=  (1ull << (i & 63)); }
    static void bit_clr (uint64_t* bm, uint32_t i) { bm[i >> 6] &= ~(1ull << (i & 63)); }

    /* 槽池内部显式双向链（尾插；free_pop 走尾 = LIFO 复用）。 */
    void free_push(proxy_slot_t* s) {
        s->prev_free = free_tail_;
        s->next_free = nullptr;
        if (free_tail_) free_tail_->next_free = s; else free_head_ = s;
        free_tail_ = s;
    }
    proxy_slot_t* free_pop() {
        proxy_slot_t* s = free_tail_;
        if (!s) return nullptr;
        free_tail_ = s->prev_free;
        if (free_tail_) free_tail_->next_free = nullptr; else free_head_ = nullptr;
        s->prev_free = nullptr;
        s->next_free = nullptr;
        return s;
    }
    void used_push(proxy_slot_t* s) {
        s->prev_used = used_tail_;
        s->next_used = nullptr;
        if (used_tail_) used_tail_->next_used = s; else used_head_ = s;
        used_tail_ = s;
    }
    void used_erase(proxy_slot_t* s) {
        if (s->prev_used) s->prev_used->next_used = s->next_used; else used_head_ = s->next_used;
        if (s->next_used) s->next_used->prev_used = s->prev_used; else used_tail_ = s->prev_used;
        s->prev_used = nullptr;
        s->next_used = nullptr;
    }
};

inline bool proxy_pool_t::init(proxy_slot_t* backing)
{
    if (!backing || slots_) return false;
    slots_ = backing;
    for (uint32_t i = 0; i < CAPACITY; ++i) {
        new (&slots_[i]) proxy_slot_t{};      /* 原始内存 → 真对象（宪法 §3.4） */
        slots_[i].proxy.slot_index = UMMU_PROXY_SLOT_NONE;
        /* H1-b：host 恒持树反指（槽地址固定，alloc 时仍会重设，双保险）。 */
        slots_[i].proxy.host.tree  = &slots_[i].proxy.tree;
        slots_[i].proxy.host.proxy = &slots_[i].proxy;
        slots_[i].proxy.tree.host  = &slots_[i].proxy.host;
        slots_[i].generation = 0;
        slots_[i].state = PROXY_SLOT_FREE;
        free_push(&slots_[i]);
    }
    __builtin_memset(live_bitmap_, 0, sizeof live_bitmap_);
    live_count_ = 0;
    return true;
}

inline mem_access_proxy_t* proxy_pool_t::alloc(uint64_t flags, uint64_t window_size,
                                               Inode_t* inode, uint64_t in_inode_base)
{
    spinlock_interrupt_about_guard g(lock_);
    if (!slots_) return nullptr;
    proxy_slot_t* s = free_pop();   /* LIFO：刚释放的槽优先复用（缓存友好） */
    if (!s) return nullptr;

    const uint32_t idx = static_cast<uint32_t>(s - slots_);
    if (bit_test(live_bitmap_, idx)) return nullptr;   /* 池账本自洽自检 */

    mem_access_proxy_t& p = s->proxy;
    /* 槽在 init 时已构造；这里只做数值复位，不 memset / 不重构造。 */
    p.flags = flags;
    p.host.refcount = 1;
    p.host.window_size = window_size;
    p.source_inode = inode;
    p.in_inode_base = in_inode_base;
    p.slot_index = idx;
    /* 槽复用必须清背衬字段：上一任可能是 blob / 文件尾私有页。 */
    p.blob_pbase = 0;
    p.copy_pbase = 0;
    p.copy_bytes = 0;
    /* H1-b：host 的树反指 / klass / ops 每次取槽都复位（ops 由 create 填）。 */
    p.host.tree  = &p.tree;
    p.host.proxy = &p;
    p.tree.host  = &p.host;
    p.host.klass = 0;
    p.host.ops   = nullptr;
    p.tree.pages.clear(); /* 应为空；双保险（clear 遍历空根，零分配） */
    p.host.rmap.clear();

    s->state = PROXY_SLOT_LIVE;
    bit_set(live_bitmap_, idx);
    used_push(s);
    ++live_count_;
    return &p;
}

inline bool proxy_pool_t::free(mem_access_proxy_t* p)
{
    spinlock_interrupt_about_guard g(lock_);
    if (!slots_ || !p) return false;
    if (p->slot_index == UMMU_PROXY_SLOT_NONE || p->slot_index >= CAPACITY) return false;
    proxy_slot_t& s = slots_[p->slot_index];
    if (s.state != PROXY_SLOT_LIVE || &s.proxy != p) return false;
    if (p->host.refcount != 0) return false;
    if (!p->host.rmap.empty()) return false;
    if (!p->tree.pages.empty()) return false;   /* 调用方必须先 tree.pages.clear() */

    used_erase(&s);
    s.state = PROXY_SLOT_FREE;
    ++s.generation;
    bit_clr(live_bitmap_, p->slot_index);
    --live_count_;
    p->slot_index = UMMU_PROXY_SLOT_NONE;
    free_push(&s);
    return true;
}

inline uint32_t proxy_pool_t::snapshot_used(proxy_snapshot_entry_t* out, uint32_t max)
{
    spinlock_interrupt_about_guard g(lock_);
    uint32_t n = 0;
    for (proxy_slot_t* s = used_head_; s && n < max; s = s->next_used) {
        out[n].slot_index = s->proxy.slot_index;
        out[n].generation = s->generation;
        ++n;
    }
    return n;
}

inline bool proxy_pool_t::lookup_ref(uint32_t slot_index, uint32_t generation,
                                     mem_access_proxy_t** out)
{
    spinlock_interrupt_about_guard g(lock_);
    if (!slots_ || slot_index >= CAPACITY) return false;
    proxy_slot_t& s = slots_[slot_index];
    if (s.state != PROXY_SLOT_LIVE || s.generation != generation) return false;
    ++s.proxy.host.refcount;
    *out = &s.proxy;
    return true;
}

inline bool proxy_pool_t::ref(mem_access_proxy_t* p)
{
    spinlock_interrupt_about_guard g(lock_);
    if (!slots_ || !p) return false;
    if (p->slot_index == UMMU_PROXY_SLOT_NONE || p->slot_index >= CAPACITY) return false;
    proxy_slot_t& s = slots_[p->slot_index];
    if (s.state != PROXY_SLOT_LIVE || &s.proxy != p) return false;
    if (p->host.refcount == UINT64_MAX) return false;
    ++p->host.refcount;
    return true;
}

inline bool proxy_pool_t::unref(mem_access_proxy_t* p)
{
    spinlock_interrupt_about_guard g(lock_);
    if (!p || p->host.refcount == 0) return false;
    --p->host.refcount;
    return true;
}

inline uint32_t proxy_pool_t::live_count()
{
    spinlock_interrupt_about_guard g(lock_);
    return live_count_;
}
