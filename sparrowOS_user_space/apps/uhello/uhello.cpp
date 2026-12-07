/*
 * sparrowOS_user_space/apps/uhello/uhello.cpp —— v0.0.0 验收程序
 *
 * 覆盖 Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md §6：
 *   1. mmap(3*4K, RW, PRIVATE|ANONYMOUS, -1, 0)，返回页对齐、非负；
 *   2. 前 3 页读出全 0（匿名内存零初始化）；
 *   3. 写 pattern，读回逐字节一致；
 *   4. munmap(同范围) == 0；
 *   5. exit(7)。
 *
 * 同时顺手验收 ELF 加载契约里的两件事：
 *   - .init_array 由程序自己的 _start 遍历执行（构造器置 g_init_ran）；
 *   - .bss 是匿名 proxy，加载后必须全 0（g_bss_probe 静置不使用）。
 *
 * 退出码约定（reaper 记录 / 串口日志可见）：
 *   7 = 全部通过；1..9 = 各自失败点。
 */

#include "user_runtime.h"

/* 失败码：只给 1..9，别和成功码 7 撞。 */
enum : int
{
    EXIT_OK             = 7,
    EXIT_MMAP_FAIL      = 1,
    EXIT_MMAP_UNALIGNED = 2,
    EXIT_NOT_ZERO       = 3,
    EXIT_READBACK       = 4,
    EXIT_MUNMAP_FAIL    = 5,
    EXIT_INIT_ARRAY     = 6,   /* 无构造器场景下不会用到，保留编号 */
    EXIT_BSS_DIRTY      = 8,
    EXIT_WRITE_FAIL     = 9,
};

/* .bss 探针：加载器必须给匿名 proxy 零页，这里读到的任何非 0 都是 bug。 */
static unsigned long g_bss_probe[64];

/* 全局构造器：验证 _start 真的跑了 .init_array（加载器不代跑）。 */
static int g_init_ran;

namespace {
struct InitProbe
{
    InitProbe() { g_init_ran = 0x5A5A; }
};
}  /* namespace */

static InitProbe g_init_probe;

/* ------------------------------------------------------------------ */

static bool bss_is_zero()
{
    for (unsigned long& v : g_bss_probe)
        if (v != 0)
            return false;
    return true;
}

static bool region_is_zero(const unsigned char* p, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        if (p[i] != 0)
            return false;
    return true;
}

/* pattern 依赖字节下标，且每页首字节带页号，跨页错位能立刻暴露。 */
static unsigned char pattern_byte(unsigned long i)
{
    return (unsigned char)((i * 37u + 11u) ^ (i >> 12));
}

static bool write_pattern(unsigned char* p, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        p[i] = pattern_byte(i);
    return true;
}

static bool readback_ok(const unsigned char* p, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        if (p[i] != pattern_byte(i))
            return false;
    return true;
}

/* ------------------------------------------------------------------ */

extern "C" void user_main()
{
    const unsigned long len = 3UL * UABI_PAGE_SIZE;

    /* 0) .init_array 与 .bss：加载器的两项契约 */
    if (g_init_ran != 0x5A5A)
        user_exit(EXIT_INIT_ARRAY);
    if (!bss_is_zero())
        user_exit(EXIT_BSS_DIRTY);

    /* 1) mmap：addr 只作提示（v0.0.0 忽略非 MAP_FIXED 的提示），传 0。 */
    long r = user_mmap(nullptr, len, UABI_PROT_READ | UABI_PROT_WRITE,
                       UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (r < 0)
        user_exit(EXIT_MMAP_FAIL);                       /* -errno */
    if (((unsigned long)r & (UABI_PAGE_SIZE - 1)) != 0)
        user_exit(EXIT_MMAP_UNALIGNED);

    unsigned char* p = (unsigned char*)r;

    /* 2) 零初始化：未写过的 3 页必须全是 0 */
    if (!region_is_zero(p, len))
        user_exit(EXIT_NOT_ZERO);

    /* 3) 写 pattern 再读回 */
    write_pattern(p, len);
    if (!readback_ok(p, len))
        user_exit(EXIT_READBACK);

    /* 3b) munmap 之前再确认一次写进去的内容没被内核/页表吃掉 */
    if (!readback_ok(p, len))
        user_exit(EXIT_WRITE_FAIL);

    /* 4) munmap 整段（v0.0.0 只接受某次 mmap 的完整范围） */
    if (user_munmap(p, len) != 0)
        user_exit(EXIT_MUNMAP_FAIL);

    /* 5) 退出码 7：reaper 通过 priv_ctx.rdi 看到。 */
    user_exit(EXIT_OK);
}
