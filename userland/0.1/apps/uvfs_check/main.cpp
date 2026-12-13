/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/uvfs_check/main.cpp — 0.2.0.1 VFS 用户态闭环 · 程序 B
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.0.1_vfs_usercall.md §5。
 * 目标：**另一个进程**只读打开 /u.txt，读回程序 A 写下的 "hello"。
 * 这是「kshell_view 的根跨进程存活」的唯一硬证据——若进程释放时把
 * view / inode 一起带走，这里必然 open ENOENT 或读到空。
 *
 * 步骤（任一步失败 → 一行 UVFS_PERSIST_BAD <stage> + exit(5)）：
 *   1. openat(AT_FDCWD, "/u.txt", O_RDONLY, 0) → fd >= 3；
 *   2. read(fd, buf, 5) == 5 且内容 "hello"；
 *   3. fstat(fd, &st) == 0 且 st.st_size == 5；
 *   4. close(fd) == 0；
 *   5. 相对路径 openat("rel.txt") 读回 "cwd"（初始 cwd `/`）并 close；
 *   6. 打印 UVFS_PERSIST_OK + exit(0)。
 *
 * 无 libc / 无 STL：输出一律单次 user_write(1, ...)。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"

namespace {

bool emit(const char* s, unsigned long n)
{
    const long w = user_write(1, s, n);
    return w == (long)n;
}

[[noreturn]] void fail(const char* line, unsigned long n)
{
    (void)emit(line, n);
    user_exit(5);
}

#define FAIL_STAGE(stage) \
    fail("UVFS_PERSIST_BAD " stage "\n", sizeof("UVFS_PERSIST_BAD " stage "\n") - 1)

const char kExpected[] = "hello";
constexpr unsigned long kExpectedLen = sizeof(kExpected) - 1;  /* 5，不含 NUL */

/* 逐字节比较（同程序 A：不引 libc memcmp 的声明）。 */
bool same_bytes(const char* a, const char* b, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

/* 文件作用域缓冲（.bss，理由同程序 A：RW LOAD 不能为空，且读前要先
 * 自己把页写活——内核 write_span 不代触发缺页）。 */
char         g_buf[8];
sparrow_stat g_st;

/* 0.2.0.x D-1：相对路径读回的缓冲（同样要先 pre_touch）。 */
char         g_relbuf[8];

/* 预驻留：内核对用户输出缓冲只做「已驻留页」拷贝（user_mem 边界），
 * 交给 read/fstat 前先自己写一下；volatile 写保证不被优化掉。 */
void pre_touch(void* p) { *static_cast<volatile char*>(p) = 0; }

}  /* namespace */

void user_main()
{
    /* 1. openat（只读，不 O_CREAT：文件必须由程序 A 留下）----------- */
    const long fd = user_openat(AT_FDCWD, "/u.txt", O_RDONLY, 0);
    if (fd < 3)
        FAIL_STAGE("open");

    /* 2. read back --------------------------------------------------- */
    pre_touch(g_buf);    /* 先写一字节：让 .bss 页驻留 */
    pre_touch(&g_st);    /* fstat 的拷出目标同理 */
    if (user_read((int)fd, g_buf, kExpectedLen) != (long)kExpectedLen)
        FAIL_STAGE("read");
    if (!same_bytes(g_buf, kExpected, kExpectedLen))
        FAIL_STAGE("data");

    /* 3. fstat ------------------------------------------------------- */
    if (user_fstat((int)fd, &g_st) != 0)
        FAIL_STAGE("fstat");
    if (g_st.st_size != (int64_t)kExpectedLen)
        FAIL_STAGE("size");

    /* 4. close ------------------------------------------------------- */
    if (user_close((int)fd) != 0)
        FAIL_STAGE("close");

    /* 5. 相对路径（cwd 初始 `/`）：读回程序 A 留下的 rel.txt --------- */
    const long rfd = user_openat(AT_FDCWD, "rel.txt", O_RDONLY, 0);
    if (rfd < 3)
        FAIL_STAGE("open_rel");
    pre_touch(g_relbuf);
    const char kCwdPayload[] = "cwd";
    constexpr unsigned long kCwdPayloadLen = sizeof(kCwdPayload) - 1;  /* 3 */
    if (user_read((int)rfd, g_relbuf, kCwdPayloadLen) != (long)kCwdPayloadLen)
        FAIL_STAGE("read_rel");
    if (!same_bytes(g_relbuf, kCwdPayload, kCwdPayloadLen))
        FAIL_STAGE("data_rel");
    if (user_close((int)rfd) != 0)
        FAIL_STAGE("close_rel");

    /* 6. 全过：16 字符 + '\n' = 17 ---------------------------------- */
    (void)emit("UVFS_PERSIST_OK\n", sizeof("UVFS_PERSIST_OK\n") - 1);
    user_exit(0);
}
