/*
 * userland/0.1/apps/utls_sel/utls_sel.cpp —— 0.1 TLS 选择子实验主程序
 *
 * 目的（Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §4.2 / §10）：
 *   在**同一个用户程序**里验证 FS/GS 两条链路：
 *     1. arch_prctl(ARCH_SET_FS) 写 IA32_FS_BASE 后，%fs:0 能读回魔数；
 *     2. arch_prctl(ARCH_GET_FS) 读回等于写入值（MSR 通路自证）；
 *     3. GS 同法，但内核态走 IA32_KERNEL_GS_BASE（swapgs 的另一半）；
 *     4. 跨 4 轮 nanosleep（每次切出/切入、可能换核）后：
 *        %fs:0 / %gs:0 魔数不变、GET_* 仍是原值、两个选择子也没变。
 *
 * 选择子本身不在程序里设置（段选择子是 per-CPU、boot 期装载，见
 * src/include/arch/x86_64/abi/tls_experiment.h）；程序只**读出来自报**：
 *   · `mov %fs, ax` / `mov %gs, ax` 是 CPL3 合法指令；
 *   · 结果编进退出码 —— 同一份二进制可以在 A/B/C 三种 boot 变体下跑，
 *     由串口里的 exit 值反推「这次到底装的哪个选择子」。
 *
 * 退出码（uexec 日志按十进制打印）：
 *   1 = SET_FS 返回非 0
 *   2 = SET_FS 后 %fs:0 != 魔数
 *   3 = GET_FS 返回非 0 或值不等
 *   4 = SET_GS 返回非 0
 *   5 = SET_GS 后 %gs:0 != 魔数
 *   6 = GET_GS 返回非 0 或值不等
 *   7 = nanosleep 返回非 0
 *   8 = 跨越睡眠后 %fs:0 / %gs:0 魔数被破坏（切换未保存恢复）
 *   9 = 跨越睡眠后 GET_* 值变了，或选择子变了
 *  10 = GET_* 对空指针没有返回 -EFAULT（安全拷贝没挡住 ring0 #PF）
 *   0x80 | fs_idx | (gs_idx << 4) = 全部通过；idx = (选择子 >> 3) & 7
 *        （0x80=A:0x00；0x84=B:0x23；0x82=C:0x10；前提 GS 选择子为 0）
 */

#include "user_tls.h"

namespace {

using u64 = unsigned long;
using u16 = unsigned short;

struct tls_block {
    volatile u64 magic;
    volatile u64 self;
    volatile u64 pad[6];
};

/* 魔数：任一 bit 被写坏都可判。 */
constexpr u64 kMagic = 0x5A17E55A17E55A17ull;

/* .bss 里两块独立数据：SET_FS/SET_GS 的 base 指向它们。 */
tls_block g_fs_block;
tls_block g_gs_block;

/* 防止 -O2 下把读回值折掉（默认 -O0，但别留隐患）。 */
volatile u64 g_sink;

constexpr int EXIT_SET_FS     = 1;
constexpr int EXIT_FS_READ    = 2;
constexpr int EXIT_FS_GET     = 3;
constexpr int EXIT_SET_GS     = 4;
constexpr int EXIT_GS_READ    = 5;
constexpr int EXIT_GS_GET     = 6;
constexpr int EXIT_SLEEP      = 7;
constexpr int EXIT_AFTER_MAGIC = 8;
constexpr int EXIT_AFTER_STATE = 9;
constexpr int EXIT_EPTR       = 10;

inline u16 read_fs_selector()
{
    u16 s;
    asm volatile("mov %%fs, %0" : "=rm"(s));
    return s;
}

inline u16 read_gs_selector()
{
    u16 s;
    asm volatile("mov %%gs, %0" : "=rm"(s));
    return s;
}

inline u64 read_fs_magic()
{
    u64 v;
    asm volatile("movq %%fs:0, %0" : "=r"(v) : : "memory");
    return v;
}

inline u64 read_gs_magic()
{
    u64 v;
    asm volatile("movq %%gs:0, %0" : "=r"(v) : : "memory");
    return v;
}

}  // namespace

int main(int, char**)
{
    const u16 fs_sel0 = read_fs_selector();
    const u16 gs_sel0 = read_gs_selector();

    /* 触碰两块数据页：user_mem 的第一版只写已驻留页（见 user_mem.h 边界）。 */
    g_fs_block.magic = kMagic;
    g_fs_block.self  = (u64)&g_fs_block;
    g_gs_block.magic = kMagic;
    g_gs_block.self  = (u64)&g_gs_block;

    /* ── FS：SET → %fs:0 → GET ─────────────────────────────────────── */
    if (user_arch_prctl(USER_ARCH_SET_FS, (u64)&g_fs_block) != 0)
        user_exit(EXIT_SET_FS);

    if (read_fs_magic() != kMagic)
        user_exit(EXIT_FS_READ);

    u64 got_fs = 0;
    if (user_arch_prctl(USER_ARCH_GET_FS, (u64)&got_fs) != 0)
        user_exit(EXIT_FS_GET);
    if (got_fs != (u64)&g_fs_block)
        user_exit(EXIT_FS_GET);
    g_sink = got_fs;

    /* ── GS：SET → %gs:0 → GET（内核态走 KERNEL_GS_BASE）───────────── */
    if (user_arch_prctl(USER_ARCH_SET_GS, (u64)&g_gs_block) != 0)
        user_exit(EXIT_SET_GS);

    if (read_gs_magic() != kMagic)
        user_exit(EXIT_GS_READ);

    u64 got_gs = 0;
    if (user_arch_prctl(USER_ARCH_GET_GS, (u64)&got_gs) != 0)
        user_exit(EXIT_GS_GET);
    if (got_gs != (u64)&g_gs_block)
        user_exit(EXIT_GS_GET);
    g_sink = got_gs;

    /* ── 跨睡眠：切出（switch_out 读活值）→ 可能换核 → 切入恢复 ────── */
    for (int i = 0; i < 4; ++i) {
        if (user_nanosleep(5ull * 1000ull * 1000ull) != 0)
            user_exit(EXIT_SLEEP);
    }

    if (read_fs_magic() != kMagic || read_gs_magic() != kMagic)
        user_exit(EXIT_AFTER_MAGIC);

    u64 got_fs2 = 0;
    u64 got_gs2 = 0;
    if (user_arch_prctl(USER_ARCH_GET_FS, (u64)&got_fs2) != 0 ||
        user_arch_prctl(USER_ARCH_GET_GS, (u64)&got_gs2) != 0)
        user_exit(EXIT_AFTER_STATE);
    if (got_fs2 != (u64)&g_fs_block || got_gs2 != (u64)&g_gs_block)
        user_exit(EXIT_AFTER_STATE);

    /* 选择子是 per-CPU、boot 期定的，睡眠/换核都不该改变它。 */
    const u16 fs_sel1 = read_fs_selector();
    const u16 gs_sel1 = read_gs_selector();
    if (fs_sel1 != fs_sel0 || gs_sel1 != gs_sel0)
        user_exit(EXIT_AFTER_STATE);

    /* R5 自检：GET_* 的用户指针为空 / 未映射时必须返回 -EFAULT，而不是让
     * 内核在 ring0 触发 #PF（那会 panic 整机）。这里用 0 号 VA（不在
     * 用户 VA 分配窗内）。 */
    if (user_arch_prctl(USER_ARCH_GET_FS, 0) != -EFAULT_V)
        user_exit(EXIT_EPTR);

    /* 全部通过：把**启动期装的选择子**编进退出码（自报，供串口判读）。 */
    const int fs_idx = (fs_sel0 >> 3) & 0x7;
    const int gs_idx = (gs_sel0 >> 3) & 0x7;
    user_exit(0x80 | fs_idx | (gs_idx << 4));
}
