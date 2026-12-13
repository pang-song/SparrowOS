/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/uvfs/main.cpp — 0.2.0.1 VFS 用户态闭环 · 程序 A
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.0.1_vfs_usercall.md §3 / §5。
 * 目标：证明 ring-3 程序真的能通过六个最小 syscall 摸到 kshell_view 的根
 * （空 tmpfs），并让文件在**进程退出后**仍然存活（由程序 B 跨进程读回）。
 *
 * 步骤（任一步失败 → 一行 UVFS_FAIL <stage> + exit(5)）：
 *   1. openat(AT_FDCWD, "/u.txt", O_RDWR|O_CREAT|O_TRUNC, 0644) → fd >= 3；
 *   2. write(fd, "hello", 5) == 5（short write 也算失败）；
 *   3. lseek(fd, 0, SEEK_SET) == 0；
 *   4. read(fd, buf, 5) == 5 且内容 "hello"；
 *   5. fstat(fd, &st) == 0 且 st.st_size == 5；
 *   6. close(fd) == 0；
 *   7. chdir("/") == 0 且 getcwd(buf,64) == 2、buf == "/"（初始 cwd）；
 *   8. 相对路径 openat("rel.txt", O_RDWR|O_CREAT|O_TRUNC) → 写 "cwd" → close；
 *   9. 打印 UVFS_OK；
 *  10. fd 证据（D-3）：fstat(1).st_size == 8（刚写的 "UVFS_OK\n"）、
 *      fstat(0).st_size == 0（空 stdin），再 exit(0)。
 *
 * 失败码：exit(3) = openat 拿不到 fd；exit(5) = 后续任一步断言失败。
 * 无 libc / 无 STL：输出一律单次 user_write(1, ...)。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"

namespace {

/* 一次 write 输出一段已知长度的文本；返回 false = short write（不重试，
 * 交给调用方按失败处理——console 环对小行不接受就是真出问题）。 */
bool emit(const char* s, unsigned long n)
{
    const long w = user_write(1, s, n);
    return w == (long)n;
}

/* stage 是不含换行的字面量（如 "write"），这里把前缀/后缀拼在编译期，
 * 保持「失败只打一行」且长度由 sizeof 精确算出。 */
[[noreturn]] void fail(const char* line, unsigned long n)
{
    (void)emit(line, n);
    user_exit(5);
}

#define FAIL_STAGE(stage) fail("UVFS_FAIL " stage "\n", sizeof("UVFS_FAIL " stage "\n") - 1)

constexpr unsigned long FLAGS = O_RDWR | O_CREAT | O_TRUNC;
constexpr unsigned long MODE  = 0644;

const char kPayload[] = "hello";
constexpr unsigned long kPayloadLen = sizeof(kPayload) - 1;  /* 5，不含 NUL */

/* 逐字节比较（本程序不用 libc 的 memcmp；runtime 里那份符号是给链接用的，
 * 声明没进 user_runtime.h，这里就地 5 字节循环最省事）。 */
bool same_bytes(const char* a, const char* b, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

/* 读回缓冲 / fstat 结果放文件作用域（.bss，加载器零填充）：
 *   · 程序只跑一次，没必要占 152 B 栈；
 *   · 让链接脚本的 RW LOAD 有真实内容——本程序的常量都在 .rodata，
 *     若 .data/.bss 全空，ld 会保留一个 vaddr=0 / memsz=0 的空
 *     PT_LOAD，userland/tools/check_elf.sh 会拒（其它程序都有静态
 *     数据，所以不会撞上这条）。
 * 注意：内核 write_span 只拷**已驻留**页，不代用户触发缺页
 * （user_mem.cpp 边界），所以把缓冲交给 read/fstat 前必须自己先写一次。 */
char          g_buf[8];
sparrow_stat  g_st;

/* 0.2.0.x D-1：getcwd 的输出缓冲（同样要先 pre_touch）。
 * 64 B 足够覆盖预期 "/" + NUL 的 2 字节。 */
char          g_cwdbuf[64];

/* 预驻留：内核对用户输出缓冲只做「已驻留页」拷贝，所以把 g_buf/g_st 交给
 * read/fstat 之前必须先自己写一下。用 volatile 写，保证不被优化掉。 */
void pre_touch(void* p) { *static_cast<volatile char*>(p) = 0; }

}  /* namespace */

void user_main()
{
    /* 1. openat ------------------------------------------------------ */
    const long fd = user_openat(AT_FDCWD, "/u.txt", FLAGS, MODE);
    if (fd < 3)
        FAIL_STAGE("open");

    /* 2. write ------------------------------------------------------- */
    if (user_write((int)fd, kPayload, kPayloadLen) != (long)kPayloadLen)
        FAIL_STAGE("write");

    /* 3. lseek ------------------------------------------------------- */
    if (user_lseek((int)fd, 0, SEEK_SET) != 0)
        FAIL_STAGE("lseek");

    /* 4. read back --------------------------------------------------- */
    pre_touch(g_buf);   /* 先写一字节：让 .bss 页驻留（内核只拷已驻留页） */
    pre_touch(&g_st);   /* fstat 的拷出目标同理 */
    if (user_read((int)fd, g_buf, kPayloadLen) != (long)kPayloadLen)
        FAIL_STAGE("read");
    if (!same_bytes(g_buf, kPayload, kPayloadLen))
        FAIL_STAGE("read_data");

    /* 5. fstat ------------------------------------------------------- */
    if (user_fstat((int)fd, &g_st) != 0)
        FAIL_STAGE("fstat");
    if (g_st.st_size != (int64_t)kPayloadLen)
        FAIL_STAGE("fstat_size");

    /* 6. close ------------------------------------------------------- */
    if (user_close((int)fd) != 0)
        FAIL_STAGE("close");

    /* 7. cwd：初始为 `/` --------------------------------------------- */
    if (user_chdir("/") != 0)
        FAIL_STAGE("chdir_root");
    pre_touch(g_cwdbuf);   /* 同 g_buf：内核只拷已驻留页 */
    const long cw = user_getcwd(g_cwdbuf, sizeof g_cwdbuf);
    if (cw != 2 || g_cwdbuf[0] != '/' || g_cwdbuf[1] != '\0')
        FAIL_STAGE("getcwd_root");

    /* 8. 相对路径：无前导 '/'，从 cwd (`/`) 解析 --------------------- */
    const long rfd = user_openat(AT_FDCWD, "rel.txt", FLAGS, MODE);
    if (rfd < 3)
        FAIL_STAGE("open_rel");
    const char kCwdPayload[] = "cwd";
    constexpr unsigned long kCwdPayloadLen = sizeof(kCwdPayload) - 1;  /* 3 */
    if (user_write((int)rfd, kCwdPayload, kCwdPayloadLen) != (long)kCwdPayloadLen)
        FAIL_STAGE("write_rel");
    if (user_close((int)rfd) != 0)
        FAIL_STAGE("close_rel");

    /* 9. 全过 -------------------------------------------------------- */
    (void)emit("UVFS_OK\n", sizeof("UVFS_OK\n") - 1);

    /* 10. fd 证据（0.2.0.x D-3）--------------------------------------
     * fd1 现在是普通 tmpfs 文件 `/stdout.txt`，刚写的 8 字节必须从 VFS 查得到
     * （证明 write 不再走 console 环）；fd0 = `/stdin.txt` 可查且为空。
     * 两条都先 pre_touch：内核 fstat 只写已驻留页。 */
    pre_touch(&g_st);
    if (user_fstat(1, &g_st) != 0 || g_st.st_size != 8)
        FAIL_STAGE("fdstat");
    pre_touch(&g_st);
    if (user_fstat(0, &g_st) != 0 || g_st.st_size != 0)
        FAIL_STAGE("fdstat");

    user_exit(0);
}
