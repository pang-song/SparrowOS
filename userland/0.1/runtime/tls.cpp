/*
 * userland/0.1/runtime/tls.cpp —— 0.1 TLS Variant II 运行时 + errno + guard
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.2
 *           （2026-12-17 设计方拍板：主线程/worker 都早期 mmap；errno 走
 *           __errno_location() 宏；预留 __stack_chk_guard TLS 槽）。
 *
 * ── x86_64 TLS Variant II 布局（真实 GCC 16.2.1 / ld 2.47 校准）─────────
 *   静态 -no-pie 可执行体默认 Local-Exec，`__thread` 访问编译成
 *     mov %fs:0x0, ...      ; 链接期 R_X86_64_TPOFF32 填成负偏移
 *   链接脚本把 .tdata/.tbss 紧邻排好并给 __tdata_start/__tdata_end/
 *   __tbss_start/__tbss_end/__tls_align/__tls_size。真实样例（见
 *   link/user_std.ld 注释）：
 *     __tls_size = 0x101, __tls_align = 0x80
 *     align_up(__tls_size, __tls_align) = 0x180
 *     objdump: %fs:0xfffffffffffffe80  (= -0x180)
 *   结论：ld 认为 TP 指向 TLS 块末端（TCB），
 *     tpoff(sym) = sym_tls_offset - align_up(__tls_size, __tls_align)
 *   所以运行时把 TLS 模板放在块首、TP 放在
 *     block_base + align_up(__tls_size, __tls_align)，
 *   并保证 block_base 对齐到 __tls_align；TP 之后是 TCB（self + reserved）。
 *   .tdata 复制到块首（其 TLS 偏移为 0）；整块先清零所以 .tbss 与对齐洞
 *   均为 0。
 *
 * ── errno / 线程析构 / 栈保护槽 ───────────────────────────────────────
 *   · g_errno_value 在 .tbss（每线程初始 0）；__errno_location 返回其地址；
 *   · __stack_chk_guard 在 .tdata（每线程初始为常量、可写；本轮保持
 *     -fno-stack-protector）；
 *   · __cxa_thread_atexit 把析构项登记到当前线程 TLS 表（固定 16 项），
 *     user_tls_run_dtors() 逆序执行；u_exit 对主线程自动调用，worker 由
 *     调用方/W6 trampoline 退出前调用。
 */

#include "user_tls_runtime.h"
#include "user_tls.h"
#include "user_string.h"

using u64 = unsigned long;

/* 链接脚本定义的绝对/地址符号：取「地址值」即数值（ABS 符号亦同）。 */
extern "C" char __tdata_start[];
extern "C" char __tdata_end[];
extern "C" char __tbss_start[];
extern "C" char __tbss_end[];
extern "C" char __tls_align[];
extern "C" char __tls_size[];

namespace {

/* 每线程独立的 int（.tbss 零初始化）。 */
__thread int g_errno_value;

/* 预留栈保护槽：初值非 0 且每线程一份 .tdata 副本，后续可写。 */
extern "C" __thread unsigned long __stack_chk_guard =
    0x00000aff0badc0deUL;

/* thread_local 非平凡析构登记表（放 TLS，因此天然每线程一份且初始 0）。 */
struct TlsDtorEntry {
    void (*fn)(void*);
    void* obj;
    void* dso;
};

constexpr unsigned long kMaxTlsDtors = 16;
__thread TlsDtorEntry g_tls_dtors[kMaxTlsDtors];
__thread unsigned long g_tls_dtor_count;

struct TlsTcb {
    u64 self;
    u64 reserved;
};
static_assert(sizeof(TlsTcb) == USER_TLS_TCB_SIZE, "TCB size contract");

u64 align_up_u64(u64 v, u64 a)
{
    if (a == 0) return v;
    const u64 r = v % a;
    return r == 0 ? v : v + (a - r);
}

u64 tls_align_value()
{
    u64 a = (u64)__tls_align;
    if (a < 8) a = 8;
    return a;
}

u64 tls_image_size()
{
    /* __tls_size = __tbss_end - __tdata_start（链接脚本赋值）。 */
    return (u64)__tls_size;
}

u64 tls_aligned_image_size()
{
    return align_up_u64(tls_image_size(), tls_align_value());
}

template <u64 N>
[[noreturn]] void tls_fail_main(const char (&msg)[N])
{
    u64 off = 0;
    while (off < N - 1) {
        const long r = user_write(2, msg + off, (N - 1) - off);
        if (r <= 0) break;
        off += (u64)r;
    }
    user_exit(127);
    __builtin_unreachable();
}

}  // namespace

/* ── 公开 helper ─────────────────────────────────────────────────────── */

extern "C" u64 user_tls_block_align(void)
{
    return tls_align_value();
}

extern "C" u64 user_tls_block_required(void)
{
    return tls_aligned_image_size() + USER_TLS_TCB_SIZE;
}

extern "C" u64 user_tls_init_block(void* base, u64 size)
{
    if (base == nullptr) return 0;

    const u64 align = tls_align_value();
    const u64 base_addr = (u64)base;
    if ((base_addr % align) != 0) return 0;

    const u64 aligned = tls_aligned_image_size();
    if (aligned + USER_TLS_TCB_SIZE < aligned) return 0; /* 溢出防呆 */
    if (size < aligned + USER_TLS_TCB_SIZE) return 0;

    /* 整块清零：同时覆盖 .tbss、.tdata/.tbss 间对齐洞与 TCB。 */
    memset(base, 0, (unsigned long)(aligned + USER_TLS_TCB_SIZE));

    const u64 tdata_len =
        (u64)__tdata_end - (u64)__tdata_start;
    if (tdata_len != 0)
        memcpy(base, (const void*)__tdata_start, (unsigned long)tdata_len);

    const u64 tp = base_addr + aligned;
    TlsTcb* tcb = (TlsTcb*)tp;
    tcb->self = tp;
    tcb->reserved = 0;
    return tp;
}

extern "C" void user_tls_init_main(void)
{
    const u64 required = user_tls_block_required();
    const u64 page = UABI_PAGE_SIZE;
    const u64 map_len = align_up_u64(required, page);

    const long base = user_mmap(nullptr, (unsigned long)map_len,
                                UABI_PROT_READ | UABI_PROT_WRITE,
                                UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base <= 0)
        tls_fail_main("[tls] main: mmap failed\n");

    const u64 tp = user_tls_init_block((void*)base, map_len);
    if (tp == 0)
        tls_fail_main("[tls] main: init block failed\n");

    if (user_arch_prctl(USER_ARCH_SET_FS, tp) != 0)
        tls_fail_main("[tls] main: ARCH_SET_FS failed\n");
}

/* ── errno ───────────────────────────────────────────────────────────── */

extern "C" int* __errno_location(void)
{
    return &g_errno_value;
}

/* ── thread_local 析构（__cxa_thread_atexit）────────────────────────── */

extern "C" int __cxa_thread_atexit(void (*fn)(void*), void* obj, void* dso)
{
    if (fn == nullptr) return -1;
    if (g_tls_dtor_count >= kMaxTlsDtors) return -1;
    const u64 idx = g_tls_dtor_count++;
    g_tls_dtors[idx].fn = fn;
    g_tls_dtors[idx].obj = obj;
    g_tls_dtors[idx].dso = dso;
    return 0;
}

extern "C" void user_tls_run_dtors(void)
{
    while (g_tls_dtor_count > 0) {
        const u64 idx = --g_tls_dtor_count;
        TlsDtorEntry e = g_tls_dtors[idx];
        g_tls_dtors[idx].fn = nullptr;
        g_tls_dtors[idx].obj = nullptr;
        g_tls_dtors[idx].dso = nullptr;
        if (e.fn != nullptr)
            e.fn(e.obj);
    }
}
