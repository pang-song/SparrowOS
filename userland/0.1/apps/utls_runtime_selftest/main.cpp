/*
 * userland/0.1/apps/utls_runtime_selftest/main.cpp —— W5 TLS + errno 自检
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.2。
 * 覆盖点：
 *   1. errno：初始 0、可写、__errno_location() 宏；strtol/strtoul/strtoull
 *      溢出置 ERANGE 且保留夹边界；常用 errno 名常量不写 _V；
 *   2. thread_local：跨 TU 的 .tdata 复制、.tbss 清零、带构造/析构的
 *      thread_local（__tls_init / __cxa_thread_atexit / user_tls_run_dtors）；
 *   3. 主线程 + 每轮 3 个裸 user_thread_spawn worker（helper 初始化 64 KiB
 *      TLS 块，ctx.fs_base = TP）：同时读写 thread_local / errno /
 *      __stack_chk_guard 互不串味，跨 nanosleep 保持；
 *   4. TCB self 指针、块尺寸/对齐 helper；两轮 worker 结束后 munmap 0 回收。
 *
 * 判绿：exit=0 且串口出现 UTLS_RUNTIME_SELFTEST_OK（在 .fini_array 里
 * 校验主线程 thread_local 析构计数后打印）；失败打印 FAIL 并 exit(1)。
 */

#include "user_runtime.h"
#include "user_tls.h"
#include "user_tls_runtime.h"
#include "user_errno.h"
#include "user_string.h"
#include "user_printf.h"
#include "user_thread.h"
#include "user_futex.h"
#include "tls_vars.h"

using u64 = unsigned long;
using i64 = long;

namespace {

constexpr u64 kTdataInitial = 0x1122334455667788UL;
constexpr u64 kGuardInitial = 0x00000aff0badc0deUL;
constexpr u64 kTlsBlockSize = 64 * 1024;   /* W6 gs_size 默认值 */
constexpr u64 kStackSize    = 64 * 1024;
constexpr int kWorkers      = 3;
constexpr int kRounds       = 2;
constexpr u64 kTotalThreads = 1 + (u64)kWorkers * kRounds;

thread_local int g_main_only_tdata = 0x5a5a;
thread_local int g_main_only_tbss;

struct WorkerCtx {
    u64 index;
    u64 tls_base;
    u64 tls_size;
    u64 stack_base;
    u64 stack_size;
    u64 tp;
    u64 main_errno_addr;
    u64 main_tdata_addr;
    u64 main_guard_addr;
    volatile u64 clear_tid;
    volatile u64 ok;
    volatile u64 err;
};

WorkerCtx g_ctx[kWorkers];
volatile unsigned long g_workers_ready;
volatile unsigned long g_workers_done;
volatile int g_go;
volatile int g_ok_to_print;

[[noreturn]] void fail_now(int code, const char* msg, u64 detail = 0)
{
    ueprintf("[utls_runtime_selftest] FAIL code=%d %s detail=%lu\n",
             code, msg, detail);
    user_exit_group(1);
}

#define CHECK(cond, code, msg) \
    do { if (!(cond)) fail_now((code), (msg)); } while (0)

#define CHECK_D(cond, code, msg, detail) \
    do { if (!(cond)) fail_now((code), (msg), (u64)(detail)); } while (0)

u64 worker_checks(WorkerCtx* w)
{
    /* 0 = ok；非 0 为失败码。先验证初始状态（不能被主线程污染）。 */
    if (__errno_location() == (int*)w->main_errno_addr) return 10;
    if (errno != 0) return 11;
    if ((u64)&g_tl_tdata == w->main_tdata_addr) return 12;
    if ((u64)&__stack_chk_guard == w->main_guard_addr) return 14;
    if (g_tl_tdata != kTdataInitial) return 15;
    if (g_tl_tbss != 0) return 16;
    for (int i = 0; i < 4; ++i)
        if (g_tl_tbss_arr[i] != 0) return 17;
    if (__stack_chk_guard != kGuardInitial) return 18;
    if (g_tl_obj.v != 42) return 19;

    /* strtol 溢出写的是本线程 errno。 */
    {
        char* end = nullptr;
        i64 v = strtol("999999999999999999999999999999", &end, 10);
        if (v != 0x7fffffffffffffffL || errno != ERANGE) return 20;
    }

    const u64 seed = w->index + 1;
    const u64 my_tdata = kTdataInitial ^ (seed * 0x0111011101110111UL);
    const u64 my_guard = kGuardInitial ^ (seed * 0x9e3779b97f4a7c15UL);
    const int my_errno = (int)(1000 + seed);

    errno = my_errno;
    g_tl_tdata = my_tdata;
    g_tl_tbss = 0xaa00UL + seed;
    for (int i = 0; i < 4; ++i)
        g_tl_tbss_arr[i] = seed * 100UL + (u64)i;
    g_tl_obj.v = 100 + (int)seed;
    __stack_chk_guard = my_guard;

    __atomic_fetch_add(&g_workers_ready, 1, __ATOMIC_RELEASE);

    /* 等主线程把并发窗口拉开（最多约 3 s，避免主线程失败时永久挂住）。 */
    int waited = 0;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) {
        if (++waited > 3000) break;
        if (user_nanosleep(1000000UL) != 0) break;
    }

    /* 跨 nanosleep 多次检查自己的 TLS/errno/guard 未被串味。 */
    for (int r = 0; r < 3; ++r) {
        if (user_nanosleep(2000000UL) != 0) return 30;
        if (errno != my_errno) return 31;
        if (g_tl_tdata != my_tdata) return 32;
        if (g_tl_tbss != 0xaa00UL + seed) return 33;
        for (int i = 0; i < 4; ++i)
            if (g_tl_tbss_arr[i] != seed * 100UL + (u64)i) return 34;
        if (g_tl_obj.v != 100 + (int)seed) return 35;
        if (__stack_chk_guard != my_guard) return 36;
    }

    /* 线程局部析构（LIFO；本线程仅 g_tl_obj 一项）。 */
    user_tls_run_dtors();
    return 0;
}

extern "C" void worker_trampoline();
extern "C" [[noreturn]] void worker_entry(WorkerCtx* w);

}  // namespace

asm(
    ".section .text.thread_entry,\"ax\",@progbits\n"
    ".globl worker_trampoline\n"
    ".type  worker_trampoline,@function\n"
    "worker_trampoline:\n"
    "    andq $-16, %rsp\n"
    "    call worker_entry\n"
    "    ud2\n"
    ".size worker_trampoline, . - worker_trampoline\n"
    ".text\n");

extern "C" [[noreturn]] void worker_entry(WorkerCtx* w)
{
    const u64 err = worker_checks(w);
    w->err = err;
    w->ok = (err == 0) ? 1 : 0;
    __atomic_fetch_add(&g_workers_done, 1, __ATOMIC_RELEASE);
    user_exit(0);
}

namespace {

bool join_child(volatile u64* c)
{
    for (int tries = 0; tries < 100; ++tries) {
        const u64 v = __atomic_load_n(c, __ATOMIC_ACQUIRE);
        if (v == 0) return true;
        const long r = user_futex_wait((u64)c, v, 100000);
        if (r == 0 || r == -EAGAIN_V) continue;
        if (r == -ETIMEDOUT_V) {
            if (__atomic_load_n(c, __ATOMIC_ACQUIRE) == 0) return true;
            continue;
        }
        return false;
    }
    return false;
}

void check_main_state(u64 tdata, u64 guard, int err_val, int obj_v)
{
    CHECK(errno == err_val, 50, "main errno changed");
    CHECK(g_tl_tdata == tdata, 51, "main tdata changed");
    CHECK(g_tl_tbss == 0xabc, 52, "main tbss changed");
    for (int i = 0; i < 4; ++i)
        CHECK(g_tl_tbss_arr[i] == 0x1000UL + (u64)i, 53,
              "main tbss_arr changed");
    CHECK(g_tl_obj.v == obj_v, 54, "main tl obj changed");
    CHECK(__stack_chk_guard == guard, 55, "main stack_chk_guard changed");
    CHECK(g_main_only_tdata == 0x77 && g_main_only_tbss == 99, 56,
          "main app-TU tls changed");
}

}  // namespace

extern "C" void user_main()
{
    /* ── 1. errno 基本契约与常量名 ─────────────────────────────────── */
    int* ep = __errno_location();
    CHECK(ep != nullptr, 1, "errno_location null");
    CHECK(&errno == ep, 2, "errno macro not __errno_location");
    CHECK(errno == 0, 3, "errno initial != 0");
    errno = EINVAL;
    CHECK(errno == EINVAL && *ep == (int)EINVAL_V, 4, "errno not writable");
    errno = 0;
    CHECK(ERANGE == (int)ERANGE_V && EFAULT == (int)EFAULT_V &&
              EBADF == (int)EBADF_V && EAGAIN == (int)EAGAIN_V &&
              ENOMEM == (int)ENOMEM_V && ENOSYS == (int)ENOSYS_V &&
              ETIMEDOUT == (int)ETIMEDOUT_V,
          5, "errno constant names mismatch");

    {
        char* end = nullptr;
        errno = 0;
        i64 sv = strtol("999999999999999999999999999999", &end, 10);
        CHECK(sv == 0x7fffffffffffffffL, 6, "strtol clamp");
        CHECK(errno == ERANGE, 7, "strtol overflow errno");
        errno = 0;
        u64 uv = strtoul("999999999999999999999999999999", &end, 10);
        CHECK(uv == ~0UL, 8, "strtoul clamp");
        CHECK(errno == ERANGE, 9, "strtoul overflow errno");
        errno = 0;
        unsigned long long ullv =
            strtoull("999999999999999999999999999999", &end, 10);
        CHECK(ullv == ~0ULL, 10, "strtoull clamp");
        CHECK(errno == ERANGE, 11, "strtoull overflow errno");
        errno = 0;
        CHECK(strtol("  -42x", &end, 10) == -42 && errno == 0,
              12, "strtol valid touched errno");
        CHECK(strtol("-9223372036854775808", nullptr, 10) ==
                  (-0x7fffffffffffffffL - 1),
              13, "strtol LONG_MIN");
    }

    /* ── 2. 主线程 TLS 模板初始值 / guard / TCB ────────────────────── */
    CHECK(g_tl_tdata == kTdataInitial, 14, "main tdata initial");
    CHECK(g_tl_tbss == 0, 15, "main tbss initial");
    for (int i = 0; i < 4; ++i)
        CHECK(g_tl_tbss_arr[i] == 0, 16, "main tbss_arr initial");
    CHECK(g_main_only_tdata == 0x5a5a && g_main_only_tbss == 0, 17,
          "app-TU tls initial");
    CHECK(__stack_chk_guard == kGuardInitial, 18, "main guard initial");
    CHECK(g_tl_obj.v == 42 && g_tl_ctor_count == 1, 19, "main tl obj ctor");

    u64 main_tp = 0;
    CHECK(user_arch_prctl(USER_ARCH_GET_FS, (u64)&main_tp) == 0 &&
              main_tp != 0,
          20, "main FS base");
    CHECK(((u64*)main_tp)[0] == main_tp, 21, "main TCB self");

    const u64 align = user_tls_block_align();
    const u64 required = user_tls_block_required();
    CHECK(align >= 8 && (align & (align - 1)) == 0 &&
              align <= UABI_PAGE_SIZE,
          22, "tls align helper");
    CHECK_D(required > 0 && required <= kTlsBlockSize, 23,
            "tls required helper", required);

    /* 主线程写入自己的值，后续与 worker 并发保持。 */
    const int main_errno = 444;
    const u64 main_tdata = 0xa1b2c3d4e5f60718UL;
    const u64 main_guard = kGuardInitial ^ 0x00ff00ff00ff00ffUL;
    errno = main_errno;
    g_tl_tdata = main_tdata;
    g_tl_tbss = 0xabc;
    for (int i = 0; i < 4; ++i)
        g_tl_tbss_arr[i] = 0x1000UL + (u64)i;
    g_tl_obj.v = 500;
    __stack_chk_guard = main_guard;
    g_main_only_tdata = 0x77;
    g_main_only_tbss = 99;
    check_main_state(main_tdata, main_guard, main_errno, 500);

    /* ── 3. 多轮：每轮 3 个裸 worker + 主线程并发 ─────────────────── */
    for (int round = 0; round < kRounds; ++round) {
        __atomic_store_n(&g_workers_ready, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_workers_done, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_go, 0, __ATOMIC_RELEASE);

        for (int i = 0; i < kWorkers; ++i) {
            const long stk = user_mmap(nullptr, kStackSize,
                                       UABI_PROT_READ | UABI_PROT_WRITE,
                                       UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS,
                                       -1, 0);
            CHECK_D(stk > 0, 30, "worker stack mmap", (u64)i);
            const long tls = user_mmap(nullptr, kTlsBlockSize,
                                       UABI_PROT_READ | UABI_PROT_WRITE,
                                       UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS,
                                       -1, 0);
            CHECK_D(tls > 0, 31, "worker tls mmap", (u64)i);

            /* 先把块涂脏，验证 helper 真的清零 .tbss/对齐洞。 */
            memset((void*)tls, 0xa5, kTlsBlockSize);
            const u64 tpw =
                user_tls_init_block((void*)tls, kTlsBlockSize);
            CHECK_D(tpw != 0, 32, "tls init block", (u64)i);
            CHECK_D(tpw > (u64)tls &&
                        tpw + USER_TLS_TCB_SIZE <= (u64)tls + kTlsBlockSize,
                    33, "tls tp range", tpw);
            CHECK_D(((u64*)tpw)[0] == tpw, 34, "worker TCB self", tpw);
            CHECK_D(((u64*)tpw)[1] == 0, 35, "worker TCB reserved", tpw);

            WorkerCtx& w = g_ctx[i];
            w.index = (u64)i;
            w.tls_base = (u64)tls;
            w.tls_size = kTlsBlockSize;
            w.stack_base = (u64)stk;
            w.stack_size = kStackSize;
            w.tp = tpw;
            w.main_errno_addr = (u64)__errno_location();
            w.main_tdata_addr = (u64)&g_tl_tdata;
            w.main_guard_addr = (u64)&__stack_chk_guard;
            w.clear_tid = 1;
            w.ok = 0;
            w.err = 0xffff;

            sparrow_thread_ctx ctx{};
            ctx.rip = (u64)&worker_trampoline;
            ctx.rsp = ((u64)stk + kStackSize) & ~(u64)0xf;
            ctx.fs_base = tpw;
            ctx.rdi = (u64)&w;
            ctx.clear_child_tid = (u64)&w.clear_tid;
            ctx.flags = 0;
            ctx.reserved = 0;
            ctx.cpu_mask = 0;
            const long tid = user_thread_spawn(&ctx, SPARROW_SPAWN_IMMEDIATE);
            CHECK_D(tid > 0, 36, "thread spawn", (u64)(-tid));
        }

        int waited = 0;
        while (__atomic_load_n(&g_workers_ready, __ATOMIC_ACQUIRE) <
               (unsigned long)kWorkers) {
            CHECK_D(++waited <= 3000, 37, "workers ready timeout",
                    __atomic_load_n(&g_workers_ready, __ATOMIC_ACQUIRE));
            (void)user_nanosleep(1000000UL);
        }

        /* 并发窗口内主线程跨多次 nanosleep 自检，不被 worker 串味。 */
        for (int k = 0; k < 4; ++k) {
            CHECK(user_nanosleep(5000000UL) == 0, 38, "main nanosleep");
            check_main_state(main_tdata, main_guard, main_errno, 500);
        }

        __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);

        for (int i = 0; i < kWorkers; ++i) {
            WorkerCtx& w = g_ctx[i];
            CHECK_D(join_child(&w.clear_tid), 39, "join timeout", (u64)i);
            CHECK_D(w.ok == 1, 40, "worker check failed", w.err);
            CHECK_D(user_munmap((void*)w.tls_base, w.tls_size) == 0,
                    41, "tls munmap", (u64)i);
            CHECK_D(user_munmap((void*)w.stack_base, w.stack_size) == 0,
                    42, "stack munmap", (u64)i);
        }
        CHECK_D(__atomic_load_n(&g_workers_done, __ATOMIC_ACQUIRE) ==
                    (unsigned long)kWorkers,
                43, "workers done count",
                __atomic_load_n(&g_workers_done, __ATOMIC_ACQUIRE));

        const u64 threads_now = 1 + (u64)(round + 1) * kWorkers;
        CHECK_D(g_tl_ctor_count == threads_now, 44, "tl ctor count",
                g_tl_ctor_count);
        CHECK_D(g_tl_dtor_count == (u64)(round + 1) * kWorkers, 45,
                "worker tl dtor count", g_tl_dtor_count);
        check_main_state(main_tdata, main_guard, main_errno, 500);
    }

    /* 主线程析构在 u_exit 里跑；fini 校验最终 ctor/dtor = 7/7 后打 marker。 */
    g_ok_to_print = 1;
}

__attribute__((destructor)) void utls_selftest_fini()
{
    if (!g_ok_to_print) {
        ueprintf("[utls_runtime_selftest] FAIL code=60 fini without success\n");
        user_exit(1);
    }
    if (g_tl_ctor_count != kTotalThreads ||
        g_tl_dtor_count != kTotalThreads) {
        ueprintf("[utls_runtime_selftest] FAIL code=61 ctor=%lu dtor=%lu\n",
                 g_tl_ctor_count, g_tl_dtor_count);
        user_exit(1);
    }
    uprintf("[utls_runtime_selftest] UTLS_RUNTIME_SELFTEST_OK ctor=%lu dtor=%lu\n",
            g_tl_ctor_count, g_tl_dtor_count);
}
