/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/uvfs_ns/main.cpp — 0.2.0.2 VFS 用户态自测（唯一程序）
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.0.2_usercall_draft.md §7 J2 / D-h。
 * 定位（D-h）：该版本 VFS 用户态面的**完整自测**，按 S1..S4 分段增量落地；
 * 本跳 J2 只实现 S1（单路径命名空间）。
 *
 * S1 步骤（任一步失败 → 一行 "UVFS_NS_FAIL <stage>" + exit(5)）：
 *   1. mkdir("/ns_a", 0755) == 0；
 *   2. rmdir("/ns_a")（绝对路径）== 0；
 *   3. mkdir("/ns_b", 0755) == 0 → chdir("/ns_b") == 0；
 *   4. 相对路径 mkdir("sub") == 0 → rmdir("sub") == 0 → chdir("/") == 0；
 *   5. openat(AT_FDCWD, "/ns_f", O_CREAT|O_RDWR|O_TRUNC, 0644) → fd >= 3；
 *      close(fd) == 0；
 *   6. unlink("/ns_f") == 0；
 *   7. 负项：openat(AT_FDCWD, "/ns_f", O_RDONLY, 0) 必须 < 0（-ENOENT）——
 *      证明 unlink 真的摘掉了名字，不是「返回 0 但什么都没做」。
 *   8. 打印 UVFS_NS_S1_OK；全部段完成后打印 UVFS_NS_ALL_OK，exit(0)。
 *
 * 无 libc / 无 STL；输出一律单次 user_write(1, ...)。
 * 说明：直接写字符串字面量（.rodata，程序加载时已驻留）——内核 user_mem
 * 只拷已驻留页，字面量不需要 pre_touch（与 uvfs 模板一致）。
 * 本段不把任何内核写回的缓冲交给内核，因此暂无需要 pre_touch 的缓冲。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"

namespace {

/* 单次写出；返回 false = short write（不重试，交给调用方判失败）。 */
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
    fail("UVFS_NS_FAIL " stage "\n", sizeof("UVFS_NS_FAIL " stage "\n") - 1)

#define OK_MARK(mark) (void)emit(mark "\n", sizeof(mark "\n") - 1)

constexpr unsigned long DIR_MODE = 0755;
constexpr unsigned long CREAT_FLAGS = O_CREAT | O_RDWR | O_TRUNC;
constexpr unsigned long CREAT_MODE  = 0644;

/* 给 RW LOAD 一份真实内容：纯 .rodata 程序会让 ld 保留一个
 * vaddr=0 / memsz=0 的空 PT_LOAD，userland/tools/check_elf.sh 会按
 * 「页对齐重叠」拒（uvfs 模板同样处理）。引用一次防被优化掉。 */
char g_prog_tag[] = "uvfs_ns";

}  /* namespace */

void user_main()
{
    OK_MARK("UVFS_NS_S1_BEGIN");
    if (g_prog_tag[0] != 'u')
        FAIL_STAGE("tag");

    /* 1. 绝对路径建目录 --------------------------------------------- */
    if (user_mkdir("/ns_a", DIR_MODE) != 0)
        FAIL_STAGE("mkdir_abs");

    /* 2. 绝对路径删目录 --------------------------------------------- */
    if (user_rmdir("/ns_a") != 0)
        FAIL_STAGE("rmdir_abs");

    /* 3. 建 + chdir，验证相对路径解析 ------------------------------- */
    if (user_mkdir("/ns_b", DIR_MODE) != 0)
        FAIL_STAGE("mkdir_ns_b");
    if (user_chdir("/ns_b") != 0)
        FAIL_STAGE("chdir_ns_b");

    /* 4. 相对路径建/删目录（base = cwd "/ns_b"）--------------------- */
    if (user_mkdir("sub", DIR_MODE) != 0)
        FAIL_STAGE("mkdir_rel");
    if (user_rmdir("sub") != 0)
        FAIL_STAGE("rmdir_rel");
    if (user_chdir("/") != 0)
        FAIL_STAGE("chdir_root");

    /* 5. open 建文件拿 fd ------------------------------------------- */
    const long fd = user_openat(AT_FDCWD, "/ns_f", CREAT_FLAGS, CREAT_MODE);
    if (fd < 3)
        FAIL_STAGE("open_create");
    if (user_close((int)fd) != 0)
        FAIL_STAGE("close");

    /* 6. 删文件 ----------------------------------------------------- */
    if (user_unlink("/ns_f") != 0)
        FAIL_STAGE("unlink");

    /* 7. 负项：名字已不存在，只读 open 必须失败 --------------------- */
    const long nfd = user_openat(AT_FDCWD, "/ns_f", O_RDONLY, 0);
    if (nfd >= 0) {
        (void)user_close((int)nfd);
        FAIL_STAGE("neg_open");
    }
    if (nfd != -ENOENT_V)   /* 期望精确是 -ENOENT（2），不是别的失败码 */
        FAIL_STAGE("neg_open_errno");

    /* 8. 本段收口 --------------------------------------------------- */
    OK_MARK("UVFS_NS_S1_OK");
    OK_MARK("UVFS_NS_ALL_OK");

    user_exit(0);
}
