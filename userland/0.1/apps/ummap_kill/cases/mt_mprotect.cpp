/* userland/0.1/apps/ummap_kill/cases/mt_mprotect.cpp
 * — 跨核 mprotect RW→R 后写只读页：正确内核应 #PF（PF-wronly, vec=14 status=142）
 *
 * 流程（8 核 KVM 6 worker pin 核 0..5，同 AS）：
 *   1) /mt_k_mprot 4 页 pattern A，MAP_SHARED RW 映射 SM；
 *   2) 6 线程各自在核 0..5 读 SM 暖 RW TLB → 屏障；
 *   3) mutator（worker0，核 0）mprotect(SM, 4*4K, PROT_READ) → 屏障；
 *   4) worker0 退出（本地核已刷新，不参与写，保证判红只依赖远端陈旧 TLB）；
 *      worker1..5 写 SM 页 0 各自独占字节：
 *        · 正确内核：远端 PTE R（P=1 写只读）→ #PF PF-wronly → fault 142；
 *        · 错误内核：远端旧 RW TLB 放行 → 写成功 → 打印
 *          UMMAP_MT_FAIL mprotect_stale 并 exit_group(5) 判红。
 *   启动先打印 UMMAP_MT_MPROTECT_ARMED。
 */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_cpu.h"
#include "user_futex.h"
#include "mmap_mt_test.h"

namespace {

using namespace mt_test;

volatile unsigned long g_bss[16];
static unsigned char g_page[kPage];
static Barrier g_bar;
static long g_fd;
static u64 g_map;
static u64 g_child_tid[kWorkers];
static u64 g_stacks[kWorkers];

static constexpr u64 kPages = 4;
static constexpr u64 kLen = kPages * kPage;
static constexpr u64 kSeed = 0x52ull;

[[noreturn]] static void fail_stage(const char* stage, int k, long rc)
{
    Out o;
    o.reset();
    o.str("UMMAP_MT_FAIL ");
    o.str(stage);
    o.str(" k=");
    o.sdec(k);
    if (rc != 0) { o.str(" rc="); o.sdec(rc); }
    o.end();
    user_exit_group(5);
}

static void wait_barrier(int k)
{
    if (!barrier_wait(&g_bar, kWorkers)) fail_stage("barrier", k, -1);
}

static void worker_body(int k)
{
    const unsigned cpu = user_cpu_id();
    if (cpu == (unsigned)-1 || (u64)cpu != (u64)k)
        fail_stage("pin", k, (long)cpu);

    volatile unsigned char* sm =
        reinterpret_cast<volatile unsigned char*>(g_map);
    const unsigned char warm = sm[0];
    asm volatile("" ::: "memory");
    (void)warm;
    wait_barrier(k);

    if (k == 0) {
        if (user_mprotect(reinterpret_cast<void*>(g_map), kLen,
                          UABI_PROT_READ) != 0)
            fail_stage("mprotect_ro", k, -1);
    }
    wait_barrier(k);

    if (k == 0) user_exit(0);

    const u64 off = 64ull + (u64)k;
    sm[off] = static_cast<unsigned char>(0x60u + (unsigned)k);
    asm volatile("" ::: "memory");
    const unsigned char got = sm[off];
    (void)got;
    /* 写没有触发 #PF = 旧 TLB 放行，判红。 */
    fail_stage("mprotect_stale", k, 0);
}

#define WORKER_ENTRY(k) \
    __attribute__((force_align_arg_pointer)) void w##k##_entry() { worker_body(k); }
WORKER_ENTRY(0)
WORKER_ENTRY(1)
WORKER_ENTRY(2)
WORKER_ENTRY(3)
WORKER_ENTRY(4)
WORKER_ENTRY(5)
#undef WORKER_ENTRY

void (*const kEntries[kWorkers])() = {
    w0_entry, w1_entry, w2_entry, w3_entry, w4_entry, w5_entry,
};

}  // namespace

void ummap_kill_mt_mprotect()
{
    g_bss[0] = 1;

    g_fd = user_openat(AT_FDCWD, "/mt_k_mprot",
                       O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd < 3) fail_stage("open", -1, g_fd);
    for (u64 p = 0; p < kPages; ++p) {
        fill_page_pat_a(g_page, kSeed, p * kPage);
        if (pwrite_exact((int)g_fd, g_page, kPage, (long)(p * kPage)) !=
            (long)kPage)
            fail_stage("file_init", -1, -1);
    }
    const long r = user_mmap(nullptr, kLen,
                             UABI_PROT_READ | UABI_PROT_WRITE,
                             UABI_MAP_SHARED, g_fd, 0);
    if (r <= 0 || ((u64)r & (kPage - 1)) != 0)
        fail_stage("mmap", -1, r);
    g_map = (u64)r;

    /* 主线程先读一页安装 PTE/驻留页，避免 workers 首次缺页并发竞态。 */
    warm_page(reinterpret_cast<void*>(g_map));

    {
        Out o;
        o.reset();
        o.str("UMMAP_MT_MPROTECT_ARMED");
        o.end();
    }

    for (int k = 0; k < kWorkers; ++k) {
        g_child_tid[k] = 1;
        const long tid = spawn_thread(kEntries[k], 1ull << k,
                                      &g_child_tid[k], &g_stacks[k]);
        if (tid <= 0) fail_stage("spawn", k, tid);
    }
    for (int k = 0; k < kWorkers; ++k) {
        if (!join_child(&g_child_tid[k])) fail_stage("join", k, -1);
    }
    /* 走到这里说明所有 worker 的 child_tid 都归零；若 worker 因预期 #PF
     * 触发组终止，本线程可能还没被中止而抢先醒来。绝不在此打印 FAIL：
     * 原地等待组终止落地（正常路径必然以 fault142 收场）。 */
    for (;;) asm volatile("pause" ::: "memory");
}
