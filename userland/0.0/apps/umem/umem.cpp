/*
 * userland/0.0/apps/umem/umem.cpp —— 0.0.2 内存管理单进程存活验收
 *
 * 覆盖（配合内核侧 mprotect / 部分 munmap / brk 方案 B「binding 子窗口」）：
 *   1. mmap 64 KiB 匿名 RW：只 touch 第 0/5/10/15 页，首读必须为 0，
 *      写 pattern 后读回一致（懒分配 + 零初始化 + 私有可写）；
 *   2. mprotect(R)：中间 3 页（第 7/8/9 页）降成只读 → 读内容不变；
 *      mprotect(RW) 恢复 → 可写、读回一致；
 *   2b. mprotect 跨 VMA：步骤 2 已把中间 interval 切出来，再对
 *      [第 6 页, 第 11 页)（5 页，横跨左 interval 尾 + 中 interval + 右
 *      interval 头）整体 mprotect(R) → 内容不变 → 恢复 RW → 写读回；
 *   3. mprotect(RWX)：第 4 页写机器码 `B8 07 00 00 00 C3`
 *      （mov eax,7; ret），函数指针调用必须返回 7；随后恢复 RW；
 *   4. 部分 munmap：另映射 4 页，munmap 第 1 页，第 0/2/3 页仍可读写
 *      （绝不访问第 1 页，否则会被 #PF 斩杀）；
 *   4b. 范围含空洞的 mprotect 必须失败：对 [第 0 页, 2 页) 调
 *      mprotect(RW)（含已 munmap 的第 1 页）→ 期望 -ENOMEM；且该失败
 *      不得破坏第 0/2/3 页的内容；
 *   4c. 文件背衬（blob）mprotect 纳入（0.2.2 D8）：对 .text 所在页调
 *      mprotect(R|X) 保持可执行 → 期望 0；
 *   5. brk：查询 → 跨页增长 → 页内精确增长 → 缩回 → 缩到底 → 再增长
 *      1 页，新页首读必须为 0；
 *   6. 用户栈：从当前帧向下 64 KiB 逐页写/读。
 *
 * 成功 user_exit(7)。失败码 1..13，避开 7（见下表）：
 *   1 = mmap / munmap / mprotect / brk 返回负（-errno）
 *   2 = 首次读到的匿名页非 0
 *   3 = 写 pattern 后读回不一致（含 mprotect 只读期内容变化）
 *   4 = brk 返回值与请求的 break 不一致
 *   5 = RWX 页上的机器码返回值不是 7
 *   6 = 取到的地址未页对齐 / 栈深不足（环境异常，非被测点）
 *   8 = 栈向下 64 KiB 读写失败
 *  10 = 跨 VMA 的 mprotect（[第 6 页,第 11 页) 5 页）返回负值
 *  11 = 跨 VMA mprotect 期间 / 之后内容发生变化
 *  12 = 含空洞范围的 mprotect 返回 >= 0（应失败于 -ENOMEM）
 *  13 = 文件背衬（.text 页）mprotect 未返回 0（0.2.2 D8 起应放行）
 *   7 = 全部通过
 *
 * 纪律：freestanding、无 libc/STL/TLS/FPU；不调用 memcpy/memset（手写循环）；
 * 所有内存访问走 volatile，保证真的落到总线、不被 -O2 折叠掉。
 */

#include "user_runtime.h"

namespace {

constexpr unsigned long k_page = 4096UL;
constexpr unsigned long k_region_pages = 16UL;      /* 64 KiB 主区域 */
constexpr unsigned long k_stack_depth = 64UL * 1024UL;  /* 向下 64 KiB */

/* 失败码（与文件头表一一对应）。 */
enum : int
{
    EXIT_SYSCALL  = 1,
    EXIT_NOT_ZERO = 2,
    EXIT_READBACK = 3,
    EXIT_BRK      = 4,
    EXIT_EXEC     = 5,
    EXIT_ALIGN    = 6,
    EXIT_STACK    = 8,
    EXIT_SPAN     = 10,   /* 跨 VMA mprotect 返回负 */
    EXIT_SPAN_CHANGED = 11,  /* 跨 VMA mprotect 前后内容变化 */
    EXIT_HOLE_PROT    = 12,  /* 含空洞的 mprotect 没被拒绝 */
    EXIT_FILE_PROT    = 13,  /* 文件背衬 mprotect 没被拒绝 */
    EXIT_OK       = 7,
};

/* pattern 掺入字节下标与页种子：跨页错位 / 页被复用都会暴露。 */
unsigned char pattern_byte(unsigned long i, unsigned long seed)
{
    return (unsigned char)((i * 13UL + seed) & 0xFFUL);
}

/* 首读必须全 0（匿名页 + 内核补零）。 */
bool page_is_zero(const volatile unsigned char* p)
{
    for (unsigned long i = 0; i < k_page; ++i)
        if (p[i] != 0)
            return false;
    return true;
}

/* 写 pattern → 逐字节读回。 */
bool page_fill_verify(volatile unsigned char* p, unsigned long seed)
{
    for (unsigned long i = 0; i < k_page; ++i)
        p[i] = pattern_byte(i, seed);
    for (unsigned long i = 0; i < k_page; ++i)
        if (p[i] != pattern_byte(i, seed))
            return false;
    return true;
}

/* 只读期只核对内容是否原样保留。 */
bool page_matches(const volatile unsigned char* p, unsigned long seed)
{
    for (unsigned long i = 0; i < k_page; ++i)
        if (p[i] != pattern_byte(i, seed))
            return false;
    return true;
}

}  /* namespace */

/*
 * 非空 .bss：check_elf.sh 拒绝 MemSiz == 0 的 RW PT_LOAD，而本程序其余
 * 可写数据都在 mmap 区里。顺带确认 .bss 匿名页首读为 0。
 */
static volatile unsigned long g_bss_probe[2];

extern "C" void user_main()
{
    constexpr unsigned long k_rw   = UABI_PROT_READ | UABI_PROT_WRITE;
    constexpr unsigned long k_rwx  = UABI_PROT_READ | UABI_PROT_WRITE |
                                     UABI_PROT_EXEC;
    constexpr unsigned long k_anon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;

    for (unsigned long i = 0; i < 2; ++i)
        if (g_bss_probe[i] != 0)
            user_exit(EXIT_NOT_ZERO);

    /* ---------------- 1. 64 KiB 主区域：只 touch 0/5/10/15 页 --------- */
    long map1 = user_mmap(nullptr, k_region_pages * k_page, k_rw, k_anon, -1, 0);
    if (map1 < 0)
        user_exit(EXIT_SYSCALL);

    unsigned char* region = (unsigned char*)map1;
    if (((unsigned long)region & (k_page - 1UL)) != 0)
        user_exit(EXIT_ALIGN);

    const unsigned long k_touched[] = { 0, 5, 10, 15 };
    for (unsigned long pg : k_touched)
    {
        volatile unsigned char* p = region + pg * k_page;
        if (!page_is_zero(p))
            user_exit(EXIT_NOT_ZERO);
        if (!page_fill_verify(p, pg * 7UL))
            user_exit(EXIT_READBACK);
    }

    /* ---------------- 2. 中间 3 页：R → 读 → RW → 写 --------------- */
    /* 先正常写入落页（避免把「R 下的懒分配」混进 mprotect 的验收面），
     * 再降权；只读期只读不写。 */
    for (unsigned long pg = 7; pg <= 9; ++pg)
        if (!page_fill_verify(region + pg * k_page, pg * 11UL))
            user_exit(EXIT_READBACK);

    for (unsigned long pg = 7; pg <= 9; ++pg)
        if (user_mprotect(region + pg * k_page, k_page, UABI_PROT_READ) != 0)
            user_exit(EXIT_SYSCALL);

    for (unsigned long pg = 7; pg <= 9; ++pg)
        if (!page_matches(region + pg * k_page, pg * 11UL))
            user_exit(EXIT_READBACK);

    for (unsigned long pg = 7; pg <= 9; ++pg)
        if (user_mprotect(region + pg * k_page, k_page, k_rw) != 0)
            user_exit(EXIT_SYSCALL);

    for (unsigned long pg = 7; pg <= 9; ++pg)
        if (!page_fill_verify(region + pg * k_page, pg * 13UL))
            user_exit(EXIT_READBACK);

    /* ------------- 2b. 跨 VMA 的 mprotect：第 6..10 页（5 页） -------- */
    /* 步骤 2 已把第 7/8/9 页所在 interval 单独切出来，所以 [第 6 页,
     * 第 11 页) 会横跨「左 interval 尾部 + 中间 interval + 右 interval
     * 头部」三个 VMA。整体一次 mprotect(R)，内容必须原样保留。 */
    /* 先给这 5 页统一写入已知 pattern（第 6 页此前未 touch）。 */
    for (unsigned long pg = 6; pg <= 10; ++pg)
        if (!page_fill_verify(region + pg * k_page, pg * 19UL))
            user_exit(EXIT_READBACK);

    if (user_mprotect(region + 6UL * k_page, 5UL * k_page,
                      UABI_PROT_READ) != 0)
        user_exit(EXIT_SPAN);

    for (unsigned long pg = 6; pg <= 10; ++pg)
        if (!page_matches(region + pg * k_page, pg * 19UL))
            user_exit(EXIT_SPAN_CHANGED);

    if (user_mprotect(region + 6UL * k_page, 5UL * k_page, k_rw) != 0)
        user_exit(EXIT_SPAN);

    for (unsigned long pg = 6; pg <= 10; ++pg)
        if (!page_fill_verify(region + pg * k_page, pg * 23UL))
            user_exit(EXIT_SPAN_CHANGED);

    /* ---------------- 3. RWX 页：执行 anon 页里的机器码 --------------- */
    /* 必须是 anon mmap 出来的页（内核 0.0.2 拒绝给 file-backed PT_LOAD 加 X）。 */
    volatile unsigned char* code_page = region + 4UL * k_page;
    if (user_mprotect(const_cast<unsigned char*>(code_page), k_page, k_rwx) != 0)
        user_exit(EXIT_SYSCALL);

    code_page[0] = 0xB8;   /* mov eax, imm32 */
    code_page[1] = 0x07;   /* 7 */
    code_page[2] = 0x00;
    code_page[3] = 0x00;
    code_page[4] = 0x00;
    code_page[5] = 0xC3;   /* ret */

    /* 读回 6 个字节，防止编译器把页内容当常量省掉写入。 */
    static const unsigned char k_code[6] = { 0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3 };
    for (unsigned long i = 0; i < 6; ++i)
        if (code_page[i] != k_code[i])
            user_exit(EXIT_READBACK);

    using code_fn = int (*)();
    code_fn fn = reinterpret_cast<code_fn>(
        const_cast<unsigned char*>(code_page));
    if (fn() != 7)
        user_exit(EXIT_EXEC);

    if (user_mprotect(const_cast<unsigned char*>(code_page), k_page, k_rw) != 0)
        user_exit(EXIT_SYSCALL);
    if (!page_fill_verify(code_page, 4UL * 17UL))
        user_exit(EXIT_READBACK);

    /* ---------------- 4. 部分 munmap：挖掉第 1 页 -------------------- */
    long map2 = user_mmap(nullptr, 4UL * k_page, k_rw, k_anon, -1, 0);
    if (map2 < 0)
        user_exit(EXIT_SYSCALL);

    unsigned char* r2 = (unsigned char*)map2;
    if (user_munmap(r2 + k_page, k_page) != 0)
        user_exit(EXIT_SYSCALL);

    /* 第 0/2/3 页仍在，照常读写；第 1 页是空洞，一行都不碰。
     * 不用 range-for 套 braced-init-list：那会隐式要 std::initializer_list，
     * 而 freestanding 用户态没有标准库头。 */
    const unsigned long k_rest[] = { 0UL, 2UL, 3UL };
    for (unsigned long pg : k_rest)
        if (!page_fill_verify(r2 + pg * k_page, 100UL + pg * 7UL))
            user_exit(EXIT_READBACK);
    for (unsigned long pg : k_rest)
        if (!page_matches(r2 + pg * k_page, 100UL + pg * 7UL))
            user_exit(EXIT_READBACK);

    /* ---------- 4b. 范围含空洞的 mprotect：必须失败于 -ENOMEM ---------- */
    /* [第 0 页, 第 2 页) 里第 1 页已被 munmap，mprotect 不允许「半截生效」，
     * 期望整段失败（-ENOMEM）。这里只发 mprotect，绝不访问空洞页。 */
    if (user_mprotect(r2, 2UL * k_page, k_rw) >= 0)
        user_exit(EXIT_HOLE_PROT);

    /* 失败不得带副作用：第 0/2/3 页内容必须原样。 */
    for (unsigned long pg : k_rest)
        if (!page_matches(r2 + pg * k_page, 100UL + pg * 7UL))
            user_exit(EXIT_READBACK);

    /* ---------- 4c. 文件背衬（blob）页 mprotect：0.2.2 起纳入 ---------- */
    /* .text 是 initramfs blob 背衬（inode host）。0.2.2 D8/LF-14 起 mprotect
     * 对文件背衬放行；这里以「保持 RX」的权限调用，必须返回 0（不把当前
     * 执行页降成仅 R，否则下一条取指会被 #PF 杀）。 */
    unsigned long text_page = (unsigned long)&user_main & ~(k_page - 1UL);
    if (user_mprotect((void*)text_page, k_page,
                      UABI_PROT_READ | UABI_PROT_EXEC) != 0)
        user_exit(EXIT_FILE_PROT);

    /* ---------------- 5. brk：查询 / 增长 / 精确 / 缩回 / 再增长 ------ */
    long cur = (long)user_brk(nullptr);
    if (cur <= 0)
        user_exit(EXIT_SYSCALL);
    if (((unsigned long)cur & (k_page - 1UL)) != 0)
        user_exit(EXIT_ALIGN);

    /* 5a. 跨页增长两页，首读两页都必须为 0。 */
    long want = cur + 2L * (long)k_page;
    long got = (long)user_brk((void*)want);
    if (got < 0)
        user_exit(EXIT_SYSCALL);
    if (got != want)
        user_exit(EXIT_BRK);

    for (unsigned long pg = 0; pg < 2; ++pg)
        if (!page_is_zero((volatile unsigned char*)(want - (long)k_page * (long)(pg + 1))))
            user_exit(EXIT_NOT_ZERO);

    for (unsigned long pg = 0; pg < 2; ++pg)
        if (!page_fill_verify((volatile unsigned char*)(cur + (long)pg * (long)k_page),
                              200UL + pg * 7UL))
            user_exit(EXIT_READBACK);

    /* 5b. 页内精确增长：只把 break 抬 100 字节，返回值必须是精确地址。 */
    long in_page = want + 100L;
    got = (long)user_brk((void*)in_page);
    if (got < 0)
        user_exit(EXIT_SYSCALL);
    if (got != in_page)
        user_exit(EXIT_BRK);

    /* 新露出的 [want, want+100) 属同一私有页，写读回验证。 */
    for (long off = 0; off < 100; ++off)
        ((volatile unsigned char*)want)[off] = (unsigned char)(off & 0x7F);
    for (long off = 0; off < 100; ++off)
        if (((volatile unsigned char*)want)[off] != (unsigned char)(off & 0x7F))
            user_exit(EXIT_READBACK);

    /* 5c. 缩回到 cur+4096，再缩回 cur。 */
    got = (long)user_brk((void*)(cur + (long)k_page));
    if (got < 0)
        user_exit(EXIT_SYSCALL);
    if (got != cur + (long)k_page)
        user_exit(EXIT_BRK);

    got = (long)user_brk((void*)cur);
    if (got < 0)
        user_exit(EXIT_SYSCALL);
    if (got != cur)
        user_exit(EXIT_BRK);

    /* 5d. 再从 cur 增长 1 页：新页首读仍必须为 0（缩回时页已被回收）。 */
    got = (long)user_brk((void*)(cur + (long)k_page));
    if (got < 0)
        user_exit(EXIT_SYSCALL);
    if (got != cur + (long)k_page)
        user_exit(EXIT_BRK);
    if (!page_is_zero((volatile unsigned char*)cur))
        user_exit(EXIT_NOT_ZERO);
    if (!page_fill_verify((volatile unsigned char*)cur, 300UL))
        user_exit(EXIT_READBACK);

    /* ---------------- 6. 用户栈：向下 64 KiB 写/读 ------------------- */
    volatile unsigned char anchor = 0;
    anchor = (unsigned char)(anchor + 1);
    if (anchor != 1)
        user_exit(EXIT_ALIGN);   /* 环境异常兜底：局部量没真正落栈 */

    unsigned long top = (unsigned long)&anchor & ~(k_page - 1UL);
    if (top < k_stack_depth + k_page)
        user_exit(EXIT_ALIGN);

    for (unsigned long depth = k_page; depth <= k_stack_depth; depth += k_page)
    {
        volatile unsigned char* p = (volatile unsigned char*)(top - depth);
        unsigned char lo = (unsigned char)(depth / k_page);
        unsigned char hi = (unsigned char)(lo + 0xA5);
        p[0] = lo;
        p[k_page - 1] = hi;
        if (p[0] != lo || p[k_page - 1] != hi)
            user_exit(EXIT_STACK);
    }

    user_exit(EXIT_OK);
}
