/* userland/0.1/apps/ummap_kill/cases/mt_trunc.cpp
 * — 跨核 truncate 后旧 VA 访问：正确内核应 #PF 斩杀整组（vec=14 status=142）
 *
 * 流程（8 核 KVM 6 worker pin 核 0..5，同 AS）：
 *   1) /mt_k_trunc 4 页 pattern A，3 个 MAP_SHARED 映射（同 inode）；
 *   2) 6 线程各自在核 0..5 暖 TLB 读页 2 → 屏障；
 *   3) mutator（worker0，核 0）先 ftruncate(/mt_k_reuse,0) 清旧帧，
 *      ftruncate(/mt_k_trunc, 2*4K) 缩小 i_size，再向 /mt_k_reuse 写 32 页
 *      0x5A 迫使 FPA 复用被释放帧 → 屏障；
 *   4) worker0 退出（本核已被本地刷；不参与访问，保证判红只依赖远端核）；
 *      worker1..5 访问 3 个旧共享 VA 的页 2：
 *        · 正确内核：PTE/TLB 已跨核失效 → #PF（off>=i_size）→ fault 142；
 *        · 错误内核：远端旧 TLB 命中 → 访问返回 → 打印
 *          UMMAP_MT_FAIL trunc_stale 并 exit_group(5) 判红。
 *   启动先打印 UMMAP_MT_TRUNC_ARMED。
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
static unsigned char g_bpage[kPage];
static Barrier g_bar;
static long g_fd;
static long g_reuse_fd;
static u64 g_map[3];
static u64 g_child_tid[kWorkers];
static u64 g_stacks[kWorkers];

static constexpr u64 kPages = 4;
static constexpr u64 kLen = kPages * kPage;
static constexpr u64 kSeed = 0x51ull;
static constexpr u64 kV = 2;
static constexpr u64 kVOff = kV * kPage;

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

    for (int via = 0; via < 3; ++via)
        warm_page(reinterpret_cast<void*>(g_map[via] + kVOff));
    wait_barrier(k);

    if (k == 0) {
        if (user_ftruncate((int)g_reuse_fd, 0) != 0)
            fail_stage("reuse_trunc", k, -1);
        if (user_ftruncate((int)g_fd, 2 * kPage) != 0)
            fail_stage("trunc_op", k, -1);
        for (u64 p = 0; p < 32; ++p) {
            if (pwrite_exact((int)g_reuse_fd, g_bpage, kPage,
                             (long)(p * kPage)) != (long)kPage)
                fail_stage("reuse_write", k, -1);
        }
    }
    wait_barrier(k);

    /* mutator 核本地已刷新，不参与访问（错误内核判红只依赖远端陈旧 TLB）。 */
    if (k == 0) user_exit(0);

    for (int via = 0; via < 3; ++via) {
        const volatile unsigned char* p =
            reinterpret_cast<const volatile unsigned char*>(
                g_map[via] + kVOff);
        const unsigned char v = p[0];
        asm volatile("" ::: "memory");
        (void)v;
    }
    /* 没有 #PF 就说明旧 TLB 放行了：明确判红。 */
    fail_stage("trunc_stale", k, 0);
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

void ummap_kill_mt_trunc()
{
    g_bss[0] = 1;

    g_fd = user_openat(AT_FDCWD, "/mt_k_trunc",
                       O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd < 3) fail_stage("open", -1, g_fd);

    for (u64 p = 0; p < kPages; ++p) {
        fill_page_pat_a(g_page, kSeed, p * kPage);
        if (pwrite_exact((int)g_fd, g_page, kPage, (long)(p * kPage)) !=
            (long)kPage)
            fail_stage("file_init", -1, -1);
    }
    g_reuse_fd = user_openat(AT_FDCWD, "/mt_k_trunc_reuse",
                             O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_reuse_fd < 3) fail_stage("open_reuse", -1, g_reuse_fd);
    fill_page_const(g_bpage, 0x5A);

    for (int i = 0; i < 3; ++i) {
        const long r = user_mmap(nullptr, kLen,
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_SHARED, g_fd, 0);
        if (r <= 0 || ((u64)r & (kPage - 1)) != 0)
            fail_stage("mmap", -1, r);
        g_map[i] = (u64)r;
    }

    /* 主线程先触达三张共享映射的页 2：安装 PTE/驻留，避免 6 核首次缺页竞态。 */
    for (int i = 0; i < 3; ++i)
        warm_page(reinterpret_cast<void*>(g_map[i] + kVOff));

    {
        Out o;
        o.reset();
        o.str("UMMAP_MT_TRUNC_ARMED");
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
