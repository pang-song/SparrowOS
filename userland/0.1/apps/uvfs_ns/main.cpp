/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/uvfs_ns/main.cpp — 0.2.0.2 VFS 用户态自测（唯一程序）
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.0.2_usercall_draft.md §7 J2 / J3 / D-h。
 * 定位（D-h）：该版本 VFS 用户态面的**完整自测**，按 S1..S4 分段增量落地；
 * 当前 J3：S1（单路径命名空间）+ S2（双路径 rename/link/symlink/readlink）。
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
 *   8. 打印 UVFS_NS_S1_OK。
 *
 * S2 步骤（J3 双路径批）：
 *   1. 建 /s2_d1、/s2_d2；在 /s2_d1 建文件 f 写 payload；
 *   2. rename("/s2_d1/f", "/s2_d2/f") == 0 → 旧路径 open 必须 -ENOENT，
 *      新路径读回内容与写入一致（改名不是「复制 + 保留」）；
 *   3. link("/s2_d2/f", "/s2_d2/h") == 0 → 两个名字分别打开都读到同一内容
 *      （nlink 语义由内核侧保证，用户态只验双路径可达）；
 *   4. symlink("s2_d2/f", "/s2_l") == 0 → readlink("/s2_l", buf, n) 返回字节数
 *      与目标串完全一致、字节逐一相同；且紧邻目标之后的字节仍是预填哨兵
 *      （证明内核不追加 NUL，缓冲区尾不参与判定）；
 *   5. chdir("/s2_d2") 后 openat(AT_FDCWD, "../s2_d2/f", O_RDONLY) 成功 →
 *      close → chdir("/")（`..` 解析与相对路径基准）；
 *   6. 打印 UVFS_NS_S2_OK；
 *   7. 清理本段创建物（先删链接/文件，再删目录），避免影响 S3/S4。
 *   全部段完成后打印 UVFS_NS_ALL_OK，exit(0)。
 *
 * 无 libc / 无 STL；输出一律单次 user_write(1, ...)。
 *
 * ⚠ 交给内核的**任何**用户缓冲都必须先由用户态访问过（本文件统一用
 * `touch_str` / `kstr`，读回/写回缓冲用 `pre_touch`）：
 * 内核 `user_mem::read_span/write_span` 走页表 walk 且**不补页**，
 * 而用户 PT_LOAD 是懒映射 —— 只有 CPU 访问过的页才有 PTE。
 * 本程序的 `.text` 已超过一个代码页（第一页是代码，第二页是超出的字符串
 * 字面量），第二页没有任何指令在它上面执行，所以「字面量天然驻留」的旧假设
 * 在本程序里不成立：不 touch 就 -EFAULT。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"

namespace {

/* 单次写出；返回 false = short write（不重试，交给调用方判失败）。
 *
 * `touch_str` 不是可选的：原因见文件头 ⚠ 段。这里在**用户态**把要交给
 * 内核的字节逐字节读一遍（只读页只需 PTE_P + PTE_US），保证整段已驻留；
 * 代价是每条日志几十个字节的循环，可忽略。 */
void touch_str(const char* s, unsigned long n)
{
    const volatile char* v = s;
    for (unsigned long i = 0; i < n; ++i)
        (void)v[i];
}

/* 路径类用户串的驻地化：逐字节读到 NUL（路径都比一条日志短），
 * 让承载该串的懒映射页在**用户态**落地。返回同一指针，方便在调用点内联：
 * `user_mkdir(kstr("/ns_a"), 0755)`。 */
const char* kstr(const char* s)
{
    const volatile char* p = s;
    while (*p != '\0') ++p;
    return s;
}

bool emit(const char* s, unsigned long n)
{
    touch_str(s, n);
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

/* S2 的固定 payload：长度 14，写一次读回逐字节比。 */
const char kS2Payload[] = "s2-rename-link";
constexpr unsigned long kS2PayloadLen = sizeof(kS2Payload) - 1;

/* S2 的符号链接目标：相对串（基准是链接自身所在目录 `/`）。
 * 这里只要求 readlink 原样吐回这串字节，不要求目标可达。 */
const char kS2Target[] = "s2_d2/f";
constexpr unsigned long kS2TargetLen = sizeof(kS2Target) - 1;

/* 固定串的驻地化：长度已知，直接用 touch_str（见 kstr 的说明）。
 * 返回原指针，方便在调用点内联：`user_symlink(touch_target(), ...)`。 */
const char* touch_payload()
{
    touch_str(kS2Payload, kS2PayloadLen);
    return kS2Payload;
}
const char* touch_target()
{
    touch_str(kS2Target, kS2TargetLen);
    return kS2Target;
}

/* 逐字节比较（无 libc）。 */
bool same_bytes(const void* a, const void* b, unsigned long n)
{
    const char* x = static_cast<const char*>(a);
    const char* y = static_cast<const char*>(b);
    for (unsigned long i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

/* 预驻留：内核对用户输出缓冲只做「已驻留页」拷贝，所以把缓冲交给
 * read / readlink 之前必须先自己写一下。用 volatile 写，保证不被优化掉。 */
void pre_touch(void* p) { *static_cast<volatile char*>(p) = 0; }

/* 内核写回的缓冲（.bss，加载器零填充；先 pre_touch 保证驻留）：
 *   · g_s2buf  —— S2 读回 payload 的目标；
 *   · g_s2link —— readlink 的目标，先填哨兵字节，用于证明内核不追加 NUL。 */
char g_s2buf[64];
char g_s2link[64];

/* 以只读方式打开 path，读满 kS2PayloadLen 字节，逐字节对 payload，再 close。
 * 返回 true 表示「可打开 + 内容一致 + 关得掉」三件事同时成立。 */
bool read_back_matches(const char* path)
{
    const long fd = user_openat(AT_FDCWD, kstr(path), O_RDONLY, 0);
    if (fd < 3) return false;

    pre_touch(g_s2buf);
    const long got = user_read((int)fd, g_s2buf, kS2PayloadLen);
    const bool data_ok = (got == (long)kS2PayloadLen) &&
                         same_bytes(g_s2buf, kS2Payload, kS2PayloadLen);
    const bool close_ok = user_close((int)fd) == 0;
    return data_ok && close_ok;
}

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
    if (user_mkdir(kstr("/ns_a"), DIR_MODE) != 0)
        FAIL_STAGE("mkdir_abs");

    /* 2. 绝对路径删目录 --------------------------------------------- */
    if (user_rmdir(kstr("/ns_a")) != 0)
        FAIL_STAGE("rmdir_abs");

    /* 3. 建 + chdir，验证相对路径解析 ------------------------------- */
    if (user_mkdir(kstr("/ns_b"), DIR_MODE) != 0)
        FAIL_STAGE("mkdir_ns_b");
    if (user_chdir(kstr("/ns_b")) != 0)
        FAIL_STAGE("chdir_ns_b");

    /* 4. 相对路径建/删目录（base = cwd "/ns_b"）--------------------- */
    if (user_mkdir(kstr("sub"), DIR_MODE) != 0)
        FAIL_STAGE("mkdir_rel");
    if (user_rmdir(kstr("sub")) != 0)
        FAIL_STAGE("rmdir_rel");
    if (user_chdir(kstr("/")) != 0)
        FAIL_STAGE("chdir_root");

    /* 5. open 建文件拿 fd ------------------------------------------- */
    const long fd = user_openat(AT_FDCWD, kstr("/ns_f"), CREAT_FLAGS, CREAT_MODE);
    if (fd < 3)
        FAIL_STAGE("open_create");
    if (user_close((int)fd) != 0)
        FAIL_STAGE("close");

    /* 6. 删文件 ----------------------------------------------------- */
    if (user_unlink(kstr("/ns_f")) != 0)
        FAIL_STAGE("unlink");

    /* 7. 负项：名字已不存在，只读 open 必须失败 --------------------- */
    const long nfd = user_openat(AT_FDCWD, kstr("/ns_f"), O_RDONLY, 0);
    if (nfd >= 0) {
        (void)user_close((int)nfd);
        FAIL_STAGE("neg_open");
    }
    if (nfd != -ENOENT_V)   /* 期望精确是 -ENOENT（2），不是别的失败码 */
        FAIL_STAGE("neg_open_errno");

    /* 8. 本段收口 --------------------------------------------------- */
    OK_MARK("UVFS_NS_S1_OK");

    /* ══════════════ S2：双路径（rename/link/symlink/readlink）══════════ */
    OK_MARK("UVFS_NS_S2_BEGIN");

    /* 1. 两个目录；d1 下建文件并写入 payload ------------------------- */
    if (user_mkdir(kstr("/s2_d1"), DIR_MODE) != 0)
        FAIL_STAGE("s2_mkdir_d1");
    if (user_mkdir(kstr("/s2_d2"), DIR_MODE) != 0)
        FAIL_STAGE("s2_mkdir_d2");

    {
        const long fd = user_openat(AT_FDCWD, kstr("/s2_d1/f"), CREAT_FLAGS, CREAT_MODE);
        if (fd < 3)
            FAIL_STAGE("s2_create_f");
        if (user_write((int)fd, touch_payload(), kS2PayloadLen) != (long)kS2PayloadLen)
            FAIL_STAGE("s2_write_f");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("s2_close_f");
    }

    /* 2. 跨目录 rename：旧名字消失、新名字内容一致 ------------------- */
    if (user_rename(kstr("/s2_d1/f"), kstr("/s2_d2/f")) != 0)
        FAIL_STAGE("s2_rename");

    {
        const long ofd = user_openat(AT_FDCWD, kstr("/s2_d1/f"), O_RDONLY, 0);
        if (ofd >= 0) {
            (void)user_close((int)ofd);
            FAIL_STAGE("s2_rename_old_still_open");
        }
        if (ofd != -ENOENT_V)     /* 期望精确 -ENOENT，不是别的失败码 */
            FAIL_STAGE("s2_rename_old_errno");
    }
    if (!read_back_matches("/s2_d2/f"))
        FAIL_STAGE("s2_rename_new_content");

    /* 3. 硬链接：两个名字都可达且读到同一内容 ----------------------- */
    if (user_link(kstr("/s2_d2/f"), kstr("/s2_d2/h")) != 0)
        FAIL_STAGE("s2_link");
    if (!read_back_matches("/s2_d2/f"))
        FAIL_STAGE("s2_link_old_name");
    if (!read_back_matches("/s2_d2/h"))
        FAIL_STAGE("s2_link_new_name");

    /* 4. symlink + readlink：字节一致、不追加 NUL --------------------
     * 先把整块写回缓冲填哨兵 'Z'（顺带 pre_touch 让页驻留），readlink 只应
     * 覆盖前 kS2TargetLen 字节；紧跟其后的字节仍是 'Z' 就是「无 NUL 追加」
     * 的直接证据，也说明本段没有依赖缓冲区尾部。 */
    if (user_symlink(touch_target(), kstr("/s2_l")) != 0)
        FAIL_STAGE("s2_symlink");

    for (unsigned long i = 0; i < sizeof g_s2link; ++i)
        g_s2link[i] = 'Z';
    const long rl = user_readlink(kstr("/s2_l"), g_s2link, sizeof g_s2link);
    if (rl != (long)kS2TargetLen)
        FAIL_STAGE("s2_readlink_len");
    if (!same_bytes(g_s2link, kS2Target, kS2TargetLen))
        FAIL_STAGE("s2_readlink_bytes");
    if (g_s2link[kS2TargetLen] != 'Z')
        FAIL_STAGE("s2_readlink_appended_nul");

    /* 5. `..` 解析：cwd = /s2_d2 时 "../s2_d2/f" 必须命中 ------------ */
    if (user_chdir(kstr("/s2_d2")) != 0)
        FAIL_STAGE("s2_chdir_d2");
    {
        const long dfd = user_openat(AT_FDCWD, kstr("../s2_d2/f"), O_RDONLY, 0);
        if (dfd < 3)
            FAIL_STAGE("s2_dotdot_open");
        if (user_close((int)dfd) != 0)
            FAIL_STAGE("s2_dotdot_close");
    }
    if (user_chdir(kstr("/")) != 0)
        FAIL_STAGE("s2_chdir_root");

    /* 6. 本段收口 --------------------------------------------------- */
    OK_MARK("UVFS_NS_S2_OK");

    /* 7. 清理（先删链接/文件，再删目录）：不给 S3/S4 留残留物 ------- */
    if (user_unlink(kstr("/s2_l")) != 0)
        FAIL_STAGE("s2_cleanup_l");
    if (user_unlink(kstr("/s2_d2/h")) != 0)
        FAIL_STAGE("s2_cleanup_h");
    if (user_unlink(kstr("/s2_d2/f")) != 0)
        FAIL_STAGE("s2_cleanup_f");
    if (user_rmdir(kstr("/s2_d2")) != 0)
        FAIL_STAGE("s2_cleanup_d2");
    if (user_rmdir(kstr("/s2_d1")) != 0)
        FAIL_STAGE("s2_cleanup_d1");

    OK_MARK("UVFS_NS_ALL_OK");

    user_exit(0);
}
