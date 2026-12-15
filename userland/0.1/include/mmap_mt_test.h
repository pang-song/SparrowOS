#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/mmap_mt_test.h — 单进程多线程 mmap TLB 测试共用件
 *
 * 仅服务 userland/0.1/apps/{mmap_mt,ummap_mt_*_kill}：
 *   · 极简无 libc 输出（Out / write_all）；
 *   · futex sense barrier（同 AS 共享 BSS，6 worker 使用）；
 *   · clear_child_tid + futex join；
 *   · 64 KiB 匿名栈 + thread_spawn(cpu_mask)；
 *   · 确定性 file pattern A 与 pwrite/pread 精确循环。
 *
 * 不引入构造/静态初始化/TLS/浮点；所有全局状态由调用方程序自己持有。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_cpu.h"
#include "user_futex.h"

namespace mt_test {

using u64 = unsigned long;
using u32 = unsigned int;

inline constexpr u64 kPage = 4096;
inline constexpr int kWorkers = 6;
inline constexpr u64 kStackBytes = 64ull * 1024ull;

inline void write_all(int fd, const char* p, u64 n)
{
    u64 done = 0;
    while (done < n) {
        const long w = user_write(fd, p + done, n - done);
        if (w <= 0) return;
        done += (u64)w;
    }
}

struct Out {
    char b[360];
    u64 n;

    void reset() { n = 0; }
    void ch(char c) { if (n < sizeof(b)) b[n++] = c; }
    void str(const char* s) { while (*s != '\0') ch(*s++); }
    void udec(u64 v)
    {
        char t[24];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v != 0) { t[k++] = (char)('0' + (v % 10)); v /= 10; }
        while (k > 0) ch(t[--k]);
    }
    void sdec(long v)
    {
        if (v < 0) { ch('-'); udec((u64)(-(v + 1)) + 1ull); return; }
        udec((u64)v);
    }
    void hex(u64 v)
    {
        char t[16];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v != 0) { t[k++] = "0123456789abcdef"[v & 0xfull]; v >>= 4; }
        while (k > 0) ch(t[--k]);
    }
    void end()
    {
        ch('\n');
        write_all(1, b, n);
        reset();
    }
};

/* 非零确定性 pattern A：值域 1..255（stale 检查以 0 为期望时不会漏）。 */
inline unsigned char pat_a(u64 seed, u64 off)
{
    const u64 v = (off * 37ull + seed * 11ull + (off >> 8) * 5ull) % 255ull;
    return static_cast<unsigned char>(v + 1ull);
}

inline void fill_page_pat_a(unsigned char* dst, u64 seed, u64 base_off)
{
    for (u64 i = 0; i < kPage; ++i)
        dst[i] = pat_a(seed, base_off + i);
}

inline void fill_page_const(unsigned char* dst, unsigned char v)
{
    for (u64 i = 0; i < kPage; ++i) dst[i] = v;
}

inline long pwrite_exact(int fd, const void* buf, u64 n, long off)
{
    const unsigned char* p = static_cast<const unsigned char*>(buf);
    u64 done = 0;
    while (done < n) {
        const long w = user_pwrite(fd, p + done, n - done, off + (long)done);
        if (w <= 0) return w;
        done += (u64)w;
    }
    return (long)n;
}

inline long pread_exact(int fd, void* buf, u64 n, long off)
{
    unsigned char* p = static_cast<unsigned char*>(buf);
    u64 done = 0;
    while (done < n) {
        const long r = user_pread(fd, p + done, n - done, off + (long)done);
        if (r <= 0) return (r == 0) ? (long)done : r;
        done += (u64)r;
    }
    return (long)n;
}

inline long write_exact(int fd, const void* buf, u64 n)
{
    const unsigned char* p = static_cast<const unsigned char*>(buf);
    u64 done = 0;
    while (done < n) {
        const long w = user_write(fd, p + done, n - done);
        if (w <= 0) return w;
        done += (u64)w;
    }
    return (long)n;
}

/* 暖 TLB：每页只做多次 volatile 读 + 编译器内存屏障（防消除，不依赖优化级别）。 */
inline void warm_page(void* base)
{
    const volatile unsigned char* p =
        static_cast<const volatile unsigned char*>(base);
    volatile u32 sink = 0;
    sink += p[0];
    asm volatile("" ::: "memory");
    sink += p[1];
    asm volatile("" ::: "memory");
    sink += p[64];
    asm volatile("" ::: "memory");
    sink += p[512];
    asm volatile("" ::: "memory");
    sink += p[1024];
    asm volatile("" ::: "memory");
    sink += p[2048];
    asm volatile("" ::: "memory");
    sink += p[3072];
    asm volatile("" ::: "memory");
    sink += p[4095];
    asm volatile("" ::: "memory");
    (void)sink;
}

struct Barrier {
    alignas(8) u64 arrived;
    alignas(8) u64 gen;
};

/* futex sense barrier：n 个线程到达后放行；返回 false = futex 系统调用异常。 */
inline bool barrier_wait(Barrier* b, int n)
{
    const u64 gen = __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
    const u64 old = __atomic_fetch_add(&b->arrived, 1, __ATOMIC_ACQ_REL);
    if (old == (u64)(n - 1)) {
        __atomic_store_n(&b->arrived, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&b->gen, gen + 1, __ATOMIC_RELEASE);
        (void)user_futex_wake((u64)&b->gen, ~0ull);
        return true;
    }
    /* 带 5ms 超时的 futex wait：既遵守 sense barrier 语义，也给偶发丢唤醒
     * 一个兜底重检 gen 的出口（内核 futex 侧 timer_cancel_sync 失败已改为
     * 重试，不再遗留 queued timer_node）。超时取短（5 ms）而非长值：丢唤醒
     * 时只损失 5ms，200 轮 × 12 屏障仍能压在秒级。 */
    for (;;) {
        const u64 cur = __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
        if (cur != gen) return true;
        const long r = user_futex_wait((u64)&b->gen, gen, 5000ull);
        if (r == 0 || r == -EAGAIN_V || r == -ETIMEDOUT_V) continue;
        return false;
    }
}

/* clear_child_tid + futex join（5ms 超时重检 child_tid，最多约 300s）。 */
inline bool join_child(volatile u64* c)
{
    for (int tries = 0; tries < 60000; ++tries) {
        const u64 v = __atomic_load_n(c, __ATOMIC_ACQUIRE);
        if (v == 0) return true;
        const long r = user_futex_wait((u64)c, v, 5000ull);
        if (r == 0 || r == -EAGAIN_V || r == -ETIMEDOUT_V) continue;
        return false;
    }
    return false;
}

/* 独立 64 KiB 栈 + thread_spawn；成功返回 tid 并写 out_stack_base。 */
inline long spawn_thread(void (*entry)(), u64 cpu_mask, u64* clear_tid,
                         u64* out_stack_base)
{
    const long base = user_mmap(nullptr, kStackBytes,
                                UABI_PROT_READ | UABI_PROT_WRITE,
                                UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS,
                                -1, 0);
    if (base <= 0) return (base < 0) ? base : -ENOMEM_V;

    sparrow_thread_ctx ctx{};
    ctx.rip = (u64)entry;
    /* 内核用户线程入口契约要求 rsp 16 字节对齐（user_task_launch 校验）。
     * 入口函数另带 force_align_arg_pointer，避免把“call 后 rsp%16==8”
     * 的 SysV 假设带进 worker prologue（-mavx2 下 vmovdqa 会 #GP）。 */
    ctx.rsp = (u64)base + kStackBytes - 16;
    ctx.clear_child_tid = clear_tid ? (u64)clear_tid : 0;
    ctx.flags = 0;
    ctx.reserved = 0;
    ctx.cpu_mask = cpu_mask;

    const long tid = user_thread_spawn(&ctx, SPARROW_SPAWN_IMMEDIATE);
    if (tid <= 0) {
        (void)user_munmap((void*)base, kStackBytes);
        return tid;
    }
    if (out_stack_base != nullptr) *out_stack_base = (u64)base;
    return tid;
}

}  // namespace mt_test
