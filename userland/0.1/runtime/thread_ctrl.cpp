/*
 * userland/0.1/runtime/thread_ctrl.cpp —— W6 u_thread 封装实现
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.3。
 *
 * 形态：
 *   · 每次 u_thread_create 从静态控制槽表（64 槽，BSS，零全局构造）取一槽；
 *     clear_child_tid 指向槽内 alignas(8) 的 cleared 字（初始 1，线程退出
 *     时内核写 0 + futex_wake），因此 detach 后调用方丢弃 u_thread 对象不会
 *     留下悬垂指针；
 *   · 栈与 TLS 块各自匿名 mmap，TLS 块经 user_tls_init_block 初始化后把 TP
 *     填进 sparrow_thread_ctx.fs_base；内核装载 FS base，trampoline 无需再
 *     调 arch_prctl；
 *   · trampoline 汇编把入口栈 16 字节对齐后 call C 入口（保证 SysV 栈对齐，
 *     -mavx2 下不会因对齐指令 #GP），C 入口调用 entry(arg) →
 *     user_tls_run_dtors() → user_exit(0)（线程级 exit(60)，不是 exit_group）；
 *   · join：clear_child_tid + futex 无限等待（无忙转），收到后 munmap 栈/TLS
 *     并归还控制槽；detach：槽标记 detached，交给 sweep 回收（后续任意
 *     u_thread_* API 调用触发；容量/延迟语义见 user_thread.h 头注）；
 *   · 控制槽表的并发访问用静态 futex mutex 保护（零初始化）。
 */

#include "user_thread.h"
#include "user_tls_runtime.h"
#include "user_futex.h"
#include "user_errno.h"
#include "user_string.h"

using u64 = unsigned long;

namespace {

constexpr u64 kDefaultStack = 8ull * 1024ull * 1024ull;   /* 8 MiB */
constexpr u64 kDefaultGs = 64ull * 1024ull;               /* 64 KiB */
constexpr u64 kMinStack = 4ull * 1024ull;                 /* 1 页 */
constexpr unsigned long kSlotCount = 64;

constexpr unsigned long kThreadMagic = 0x55544852UL; /* "UTHR" */
constexpr unsigned long kThJoinable = 1;
constexpr unsigned long kThDetached = 2;
constexpr unsigned long kThJoining  = 3;
constexpr unsigned long kThJoined   = 4;

constexpr unsigned long kSlotFree = 0;
constexpr unsigned long kSlotJoinable = 1;
constexpr unsigned long kSlotDetached = 2;

}  // namespace

struct alignas(64) u_thread_slot {
    alignas(8) u64 cleared;        /* 1 运行中；内核退出写 0 + futex_wake */
    unsigned long state;
    void (*entry)(void*);
    void* arg;
    u64 stack_base;
    u64 stack_size;
    u64 tls_base;
    u64 tls_size;
    u64 tid;
};

namespace {

u_thread_slot g_slots[kSlotCount];
alignas(8) u64 g_slot_lock;

u64 align_up_u64(u64 v, u64 a)
{
    const u64 r = v % a;
    return r == 0 ? v : v + (a - r);
}

/* 内部 futex 互斥（零初始化；与 user_sync 同一协议，避免 runtime 循环依赖）。 */
void slot_lock()
{
    u64 c = 0;
    if (__atomic_compare_exchange_n(&g_slot_lock, &c, 1, false,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    if (c != 2)
        c = __atomic_exchange_n(&g_slot_lock, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        const long r = user_futex_wait((u64)&g_slot_lock, 2, 0);
        (void)r;
        c = __atomic_exchange_n(&g_slot_lock, 2, __ATOMIC_ACQUIRE);
    }
}

void slot_unlock()
{
    if (__atomic_exchange_n(&g_slot_lock, 0, __ATOMIC_RELEASE) == 2)
        (void)user_futex_wake((u64)&g_slot_lock, 1);
}

void sweep_detached_locked()
{
    for (unsigned long i = 0; i < kSlotCount; ++i) {
        u_thread_slot& s = g_slots[i];
        if (s.state != kSlotDetached) continue;
        if (__atomic_load_n(&s.cleared, __ATOMIC_ACQUIRE) != 0) continue;
        const u64 sb = s.stack_base;
        const u64 ss = s.stack_size;
        const u64 tb = s.tls_base;
        const u64 ts = s.tls_size;
        if (sb != 0 && ss != 0) (void)user_munmap((void*)sb, (unsigned long)ss);
        if (tb != 0 && ts != 0) (void)user_munmap((void*)tb, (unsigned long)ts);
        __builtin_memset(&s, 0, sizeof s);
    }
}

u_thread_slot* alloc_slot_locked()
{
    sweep_detached_locked();
    for (unsigned long i = 0; i < kSlotCount; ++i) {
        if (g_slots[i].state == kSlotFree) {
            __builtin_memset(&g_slots[i], 0, sizeof g_slots[i]);
            g_slots[i].state = kSlotJoinable;
            __atomic_store_n(&g_slots[i].cleared, 1, __ATOMIC_RELEASE);
            return &g_slots[i];
        }
    }
    return nullptr;
}

}  // namespace

extern "C" void u_thread_trampoline_asm();
extern "C" [[noreturn]] void u_thread_trampoline_c(u_thread_slot* s);

asm(
    ".section .text.u_thread_entry,\"ax\",@progbits\n"
    ".globl u_thread_trampoline_asm\n"
    ".type  u_thread_trampoline_asm,@function\n"
    "u_thread_trampoline_asm:\n"
    "    andq $-16, %rsp\n"
    "    call u_thread_trampoline_c\n"
    "    ud2\n"
    ".size u_thread_trampoline_asm, . - u_thread_trampoline_asm\n"
    ".text\n");

extern "C" [[noreturn]] void u_thread_trampoline_c(u_thread_slot* s)
{
    void (*entry)(void*) = s->entry;
    void* arg = s->arg;
    entry(arg);
    user_tls_run_dtors();
    user_exit(0);
}

extern "C" long u_thread_create(u_thread* th, void (*entry)(void*), void* arg,
                                unsigned long stack_size, unsigned long gs_size,
                                unsigned long cpu_mask)
{
    if (th == nullptr || entry == nullptr) return -EINVAL;

    if (stack_size == 0) stack_size = kDefaultStack;
    if (gs_size == 0) gs_size = kDefaultGs;
    if (stack_size < kMinStack) return -EINVAL;
    if (gs_size < user_tls_block_required()) return -EINVAL;

    const u64 page = UABI_PAGE_SIZE;
    const u64 stack_map = align_up_u64((u64)stack_size, page);
    const u64 tls_map = align_up_u64((u64)gs_size, page);

    __builtin_memset(th, 0, sizeof *th);

    slot_lock();
    u_thread_slot* s = alloc_slot_locked();
    slot_unlock();
    if (s == nullptr) return -ENOMEM;

    const long stk = user_mmap(nullptr, (unsigned long)stack_map,
                               UABI_PROT_READ | UABI_PROT_WRITE,
                               UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (stk <= 0) {
        slot_lock();
        __builtin_memset(s, 0, sizeof *s);
        slot_unlock();
        return stk < 0 ? stk : -ENOMEM;
    }

    const long tls = user_mmap(nullptr, (unsigned long)tls_map,
                               UABI_PROT_READ | UABI_PROT_WRITE,
                               UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (tls <= 0) {
        (void)user_munmap((void*)stk, (unsigned long)stack_map);
        slot_lock();
        __builtin_memset(s, 0, sizeof *s);
        slot_unlock();
        return tls < 0 ? tls : -ENOMEM;
    }

    const u64 tp = user_tls_init_block((void*)tls, (unsigned long)tls_map);
    if (tp == 0) {
        (void)user_munmap((void*)tls, (unsigned long)tls_map);
        (void)user_munmap((void*)stk, (unsigned long)stack_map);
        slot_lock();
        __builtin_memset(s, 0, sizeof *s);
        slot_unlock();
        return -EINVAL;
    }

    s->entry = entry;
    s->arg = arg;
    s->stack_base = (u64)stk;
    s->stack_size = stack_map;
    s->tls_base = (u64)tls;
    s->tls_size = tls_map;

    sparrow_thread_ctx ctx{};
    ctx.rip = (u64)&u_thread_trampoline_asm;
    ctx.rsp = ((u64)stk + stack_map) & ~(u64)0xf;
    ctx.fs_base = tp;
    ctx.clear_child_tid = (u64)&s->cleared;
    ctx.rdi = (u64)s;
    ctx.flags = SPARROW_SPAWN_IMMEDIATE;
    ctx.reserved = 0;
    ctx.cpu_mask = cpu_mask;

    const long tid = user_thread_spawn(&ctx, 0);
    if (tid <= 0) {
        (void)user_munmap((void*)tls, (unsigned long)tls_map);
        (void)user_munmap((void*)stk, (unsigned long)stack_map);
        slot_lock();
        __builtin_memset(s, 0, sizeof *s);
        slot_unlock();
        return tid < 0 ? tid : -EINVAL;
    }

    s->tid = (u64)tid;
    th->magic = kThreadMagic;
    th->tid = tid;
    th->state = kThJoinable;
    th->slot = s;
    th->stack_base = (u64)stk;
    th->stack_size = stack_map;
    th->tls_base = (u64)tls;
    th->tls_size = tls_map;
    return tid;
}

extern "C" int u_thread_join(u_thread* th)
{
    if (th == nullptr || th->magic != kThreadMagic) return -EINVAL;

    unsigned long expect = kThJoinable;
    if (!__atomic_compare_exchange_n(&th->state, &expect, kThJoining, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return -EINVAL;

    u_thread_slot* s = th->slot;
    if (s == nullptr) {
        __atomic_store_n(&th->state, kThJoinable, __ATOMIC_RELEASE);
        return -EINVAL;
    }

    for (;;) {
        const u64 v = __atomic_load_n(&s->cleared, __ATOMIC_ACQUIRE);
        if (v == 0) break;
        const long r = user_futex_wait((u64)&s->cleared, v, 0);
        if (r == 0 || r == -EAGAIN || r == -EINTR) continue;
        __atomic_store_n(&th->state, kThJoinable, __ATOMIC_RELEASE);
        return (int)r;
    }

    int rc = 0;
    const u64 sb = s->stack_base;
    const u64 ss = s->stack_size;
    const u64 tb = s->tls_base;
    const u64 ts = s->tls_size;
    if (tb != 0 && ts != 0) {
        const long r = user_munmap((void*)tb, (unsigned long)ts);
        if (r < 0) rc = (int)r;
    }
    if (sb != 0 && ss != 0) {
        const long r = user_munmap((void*)sb, (unsigned long)ss);
        if (r < 0 && rc == 0) rc = (int)r;
    }

    slot_lock();
    __builtin_memset(s, 0, sizeof *s);
    slot_unlock();

    th->slot = nullptr;
    th->stack_base = 0;
    th->stack_size = 0;
    th->tls_base = 0;
    th->tls_size = 0;
    th->tid = 0;
    __atomic_store_n(&th->state, kThJoined, __ATOMIC_RELEASE);
    return rc;
}

extern "C" int u_thread_detach(u_thread* th)
{
    if (th == nullptr || th->magic != kThreadMagic) return -EINVAL;

    unsigned long expect = kThJoinable;
    if (!__atomic_compare_exchange_n(&th->state, &expect, kThDetached, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return -EINVAL;

    u_thread_slot* s = th->slot;
    if (s == nullptr) return -EINVAL;

    slot_lock();
    if (s->state == kSlotJoinable)
        s->state = kSlotDetached;
    sweep_detached_locked();
    slot_unlock();

    th->slot = nullptr;
    th->stack_base = 0;
    th->stack_size = 0;
    th->tls_base = 0;
    th->tls_size = 0;
    th->tid = 0;
    return 0;
}
