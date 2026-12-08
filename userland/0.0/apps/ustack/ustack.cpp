/*
 * userland/0.0/apps/ustack/ustack.cpp —— 用户栈懒补页 / 零初始化验收
 *
 * 验收目标（配合内核侧「8 MiB 栈区间 + #PF 懒分配」改动）：
 *   1. 栈向下长：从当前栈帧附近（近似栈顶）向上位地址以下的多个页访问，
 *      必须能按需补出物理页，而不是落到未映射区间被 #PF 斩杀；
 *   2. 8 MiB 上限内可向下访问：三个测试页与栈顶的距离为 4 KiB / 1 MiB /
 *      4 MiB，全部落在 8 MiB 区间内；
 *   3. 零初始化：任何页首次读到的字节必须全 0（匿名页 + 内核补零）；
 *   4. 读回一致：写入与页偏移相关的 pattern 后逐字节读回必须一致
 *      （证明补出来的确实是这块 VA 对应的私有页，没有被别名 / 复用）。
 *
 * 说明：本程序只以「取到的局部变量地址向下取整」作为近似栈顶 top，
 * 不假设栈顶的具体 VA。真正被验收的是「区间内的懒补页 + 零初始化」，
 * 与 top 落在低半区的哪个位置无关。
 *
 * 退出码（reaper 记录 / 串口日志可见）：
 *   7 = 全部通过；3 = 首读非 0；4 = 读回不一致；
 *   1 = 近似栈顶不足以容纳 4 MiB 的测试深度（环境异常，非被测点）；
 *   2 = 测试页地址未按 4 KiB 对齐（同上，环境异常）。
 */

#include "user_runtime.h"

/* 失败码：1..9，且避开成功码 7。 */
enum : int
{
    EXIT_OK            = 7,
    EXIT_TOP_TOO_LOW   = 1,   /* top 不够深，无法安全测 4 MiB 偏移 */
    EXIT_UNALIGNED     = 2,   /* 近似栈顶未页对齐（理论不会发生） */
    EXIT_NOT_ZERO      = 3,   /* 首读非 0：懒补页没有零初始化 */
    EXIT_READBACK      = 4,   /* pattern 读回不一致 */
    EXIT_BSS_DIRTY     = 8,   /* .bss 匿名 proxy 非 0（顺带自检） */
};

/*
 * .bss 探针：本程序若没有可写段，ELF 里会生成一个 MemSiz==0 的空 RW
 * PT_LOAD，而加载器 / check_elf.sh 都拒绝空段（MemSiz 必须 > 0）。
 * 这块探针让 RW 段非空，同时顺带确认 .bss 匿名 proxy 读回为 0。
 */
static volatile unsigned char g_bss_probe[64];

namespace {

constexpr unsigned long k_page = 4096UL;

/* 三个测试页与近似栈顶的距离，均 < 8 MiB 栈区间。 */
constexpr unsigned long k_offsets[] = {
    4UL * 1024UL,             /* 4 KiB：紧贴当前页之下的一页 */
    1024UL * 1024UL,          /* 1 MiB */
    4UL * 1024UL * 1024UL,    /* 4 MiB */
};

/*
 * pattern 同时掺入字节下标和页种子，跨页错位 / 页被复用都能暴露。
 * seed 取「该页相对栈顶的页号」，与页偏移相关（任务要求的形态）。
 */
unsigned char pattern_byte(unsigned long i, unsigned long seed)
{
    return (unsigned char)((i * 13UL + seed) & 0xFFUL);
}

}  /* namespace */

extern "C" void user_main()
{
    /* 取一个会真正落地到内存的局部量，用它所在页的页基址近似栈顶。 */
    volatile unsigned char anchor = 0;
    unsigned long top = (unsigned long)&anchor & ~(k_page - 1UL);

    /* 让 anchor 真的被使用，避免「取地址」被优化成常量。 */
    anchor = (unsigned char)(anchor + 1);
    if (anchor != 1)
        user_exit(EXIT_TOP_TOO_LOW);   /* 环境异常兜底 */

    if (top < k_offsets[2] + k_page)
        user_exit(EXIT_TOP_TOO_LOW);
    if ((top & (k_page - 1UL)) != 0)
        user_exit(EXIT_UNALIGNED);

    /* .bss：加载后必须全 0（与栈验收无关，纯粹顺带自检）。 */
    for (unsigned long i = 0; i < sizeof(g_bss_probe); ++i)
        if (g_bss_probe[i] != 0)
            user_exit(EXIT_BSS_DIRTY);

    for (unsigned long off : k_offsets)
    {
        unsigned long seed = (off >> 12) * 7UL;
        /* volatile 保证每个字节访问都真发总线，不被优化掉。 */
        volatile unsigned char* page = (volatile unsigned char*)(top - off);

        /* a) 首次读：懒补出来的页必须全 0。 */
        for (unsigned long i = 0; i < k_page; ++i)
            if (page[i] != 0)
                user_exit(EXIT_NOT_ZERO);

        /* b) 写与页偏移相关的 pattern。 */
        for (unsigned long i = 0; i < k_page; ++i)
            page[i] = pattern_byte(i, seed);

        /* c) 逐字节读回，必须一致。 */
        for (unsigned long i = 0; i < k_page; ++i)
            if (page[i] != pattern_byte(i, seed))
                user_exit(EXIT_READBACK);
    }

    user_exit(EXIT_OK);
}
