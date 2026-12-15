/*
 * userland/0.1/runtime/cpu_id.cpp —— 取当前逻辑 CPU 号（0.1 私有 runtime）
 *
 * 契约：Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §4.2。
 *   · 不新增 syscall / nr / class；
 *   · 首次调用探测 CPUID：RDPID → `rdpid`；否则 RDTSCP → `rdtscp` ECX；
 *     都无 → (unsigned)-1；
 *   · 能力结果缓存进普通静态整数（BSS 零初始化，不引入全局构造/TLS/锁），
 *     读写用原子 relaxed/acquire 保证多线程安全；
 *   · 内核把逻辑 CPU 号写入每核 IA32_TSC_AUX，核迁移后读到新核的值。
 */

#include "user_cpu.h"

namespace {

enum : unsigned {
    CPU_MODE_UNKNOWN = 0,
    CPU_MODE_RDPID   = 1,
    CPU_MODE_RDTSCP  = 2,
    CPU_MODE_NONE    = 3,
};

/* BSS 零初始化（= UNKNOWN）；无构造函数。 */
unsigned g_cpu_mode = CPU_MODE_UNKNOWN;

inline void cpuid_raw(uint32_t leaf, uint32_t sub,
                      uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d)
{
    uint32_t eax = leaf;
    uint32_t ebx = 0;
    uint32_t ecx = sub;
    uint32_t edx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    *a = eax;
    *b = ebx;
    *c = ecx;
    *d = edx;
}

unsigned detect_mode()
{
    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_raw(0, 0, &a, &b, &c, &d);
    const uint32_t max_basic = a;

    bool has_rdpid = false;
    if (max_basic >= 7u) {
        cpuid_raw(7, 0, &a, &b, &c, &d);
        has_rdpid = (c & (1u << 22)) != 0;
    }

    cpuid_raw(0x80000000u, 0, &a, &b, &c, &d);
    const uint32_t max_ext = a;
    bool has_rdtscp = false;
    if (max_ext >= 0x80000001u) {
        cpuid_raw(0x80000001u, 0, &a, &b, &c, &d);
        has_rdtscp = (d & (1u << 27)) != 0;
    }

    if (has_rdpid) return CPU_MODE_RDPID;
    if (has_rdtscp) return CPU_MODE_RDTSCP;
    return CPU_MODE_NONE;
}

}  // namespace

extern "C" unsigned user_cpu_id(void)
{
    unsigned mode = __atomic_load_n(&g_cpu_mode, __ATOMIC_ACQUIRE);
    if (mode == CPU_MODE_UNKNOWN) {
        mode = detect_mode();
        __atomic_store_n(&g_cpu_mode, mode, __ATOMIC_RELEASE);
    }

    if (mode == CPU_MODE_RDPID) {
        unsigned long v = 0;
        asm volatile("rdpid %0" : "=r"(v));
        return (unsigned)(uint32_t)v;
    }
    if (mode == CPU_MODE_RDTSCP) {
        uint32_t lo = 0, hi = 0, aux = 0;
        asm volatile("rdtscp"
                     : "=a"(lo), "=d"(hi), "=c"(aux)
                     :
                     : "memory");
        (void)lo;
        (void)hi;
        return (unsigned)aux;
    }
    return (unsigned)-1;
}
