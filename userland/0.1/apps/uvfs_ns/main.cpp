/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/uvfs_ns/main.cpp — 0.2.0.2 VFS 用户态自测（唯一程序）
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.0.2_usercall_draft.md §7 J2 / J3 / J4 / D-h。
 * 定位（D-h）：该版本 VFS 用户态面的**完整自测**，按 S1..S4 分段增量落地；
 * 当前 J4：S1（单路径命名空间）+ S2（双路径 rename/link/symlink/readlink）
 * + S3（只读与信息：getdents64 / statfs / newfstatat / fsync）。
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
 * S3 步骤（J4 只读与信息批）：
 *   1. 建 /s3、写 /s3/f（fsync 该 fd == 0）；
 *   2. statfs("/")：f_bsize>0、f_files>0、f_ffree<=f_files；建 /s3/g 后再
 *      statfs，f_ffree 严格减少（对账不是常量）；
 *   3. /s3 目录 fd 用小缓冲（64 B）循环 getdents64：至少两次非零返回
 *      （cookie 续读），总条目恰为 3（. / .. / f），名字逐一核对；
 *   4. newfstatat 路径版 st_size == 写入长度；fd + AT_EMPTY_PATH 同 size；
 *      cwd 空 path + AT_EMPTY_PATH 是目录；空 path 不带 flag → -ENOENT；
 *      AT_REMOVEDIR → -EINVAL；
 *   5. 打印 UVFS_NS_S3_OK；清理 /s3 内所有项与目录。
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

/* S3 的固定 payload：长度 13，写一次后 newfstatat 对账 st_size。 */
const char kS3Payload[] = "s3-dents-stat";
constexpr unsigned long kS3PayloadLen = sizeof(kS3Payload) - 1;

/* getdents64 的小缓冲：故意只够 1~2 条 linux_dirent64（24 B/条），
 * 逼内核按 f_pos cookie 续读，从而验证「多次调用才读到 EOF」。 */
char g_s3dir[64];

/* 内核写回的结构体（.bss，零填充；交给内核前先 pre_touch）。 */
sparrow_stat   g_s3st;
sparrow_statfs g_s3fs1;
sparrow_statfs g_s3fs2;

/* S4 的读写缓冲与 fstat 结构体（同样 .bss，先 pre_touch 再交给内核）。 */
char         g_s4buf[64];
sparrow_stat g_s4st;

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
const char* touch_s3payload()
{
    touch_str(kS3Payload, kS3PayloadLen);
    return kS3Payload;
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

    /* ══════════════ S3：只读与信息（getdents/statfs/newfstatat/fsync）══════════════ */
    OK_MARK("UVFS_NS_S3_BEGIN");

    /* 1. 建 /s3 与 /s3/f，写入固定 payload 并对该 fd fsync --------------- */
    if (user_mkdir(kstr("/s3"), DIR_MODE) != 0)
        FAIL_STAGE("s3_mkdir");
    {
        const long fd = user_openat(AT_FDCWD, kstr("/s3/f"), CREAT_FLAGS, CREAT_MODE);
        if (fd < 3)
            FAIL_STAGE("s3_create_f");
        if (user_write((int)fd, touch_s3payload(), kS3PayloadLen) !=
            (long)kS3PayloadLen)
            FAIL_STAGE("s3_write_f");
        if (user_fsync((int)fd) != 0)
            FAIL_STAGE("s3_fsync");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("s3_close_f");
    }

    /* 2. statfs("/")：基本字段合法；建 /s3/g 后 f_ffree 必须严格下降 ----
     * 先取一次基线（此时 /s3 与 /s3/f 已在），建 g 后再取一次对账。 */
    pre_touch(&g_s3fs1);
    if (user_statfs(kstr("/"), &g_s3fs1) != 0)
        FAIL_STAGE("s3_statfs1");
    if (g_s3fs1.f_bsize <= 0)
        FAIL_STAGE("s3_statfs_bsize");
    if (g_s3fs1.f_files == 0)
        FAIL_STAGE("s3_statfs_files");
    if (g_s3fs1.f_ffree > g_s3fs1.f_files)
        FAIL_STAGE("s3_statfs_ffree_gt_files");

    /* 3. getdents64 小缓冲循环续读到 EOF ------------------------------
     * 64 B 缓冲在两条 24 B 条目后放不下第三条，内核短返；靠 f_pos cookie
     * 下一次续读。目录里只有 . / .. / f，总条目必须正好 3。 */
    {
        const long dfd = user_openat(AT_FDCWD, kstr("/s3"),
                                     O_RDONLY | O_DIRECTORY, 0);
        if (dfd < 3)
            FAIL_STAGE("s3_open_dir");

        constexpr unsigned long kDirHdr =
            __builtin_offsetof(sparrow_linux_dirent64, d_name);  /* 19 */

        pre_touch(g_s3dir);
        unsigned long calls = 0;
        unsigned long entries = 0;
        bool saw_dot = false, saw_dotdot = false, saw_f = false;

        for (;;) {
            const long n = user_getdents64((int)dfd, g_s3dir, sizeof g_s3dir);
            if (n < 0)
                FAIL_STAGE("s3_getdents");
            if (n == 0)
                break;                       /* EOF */
            ++calls;

            unsigned long off = 0;
            while (off + kDirHdr <= (unsigned long)n) {
                const sparrow_linux_dirent64* de =
                    reinterpret_cast<const sparrow_linux_dirent64*>(g_s3dir + off);
                const unsigned long reclen = de->d_reclen;
                if (reclen < kDirHdr || off + reclen > (unsigned long)n)
                    FAIL_STAGE("s3_dirent_reclen");

                ++entries;
                const char* nm = g_s3dir + off + kDirHdr;
                if (nm[0] == '.' && nm[1] == '\0')
                    saw_dot = true;
                else if (nm[0] == '.' && nm[1] == '.' && nm[2] == '\0')
                    saw_dotdot = true;
                else if (nm[0] == 'f' && nm[1] == '\0')
                    saw_f = true;
                else
                    FAIL_STAGE("s3_dirent_unexpected");

                off += reclen;
            }
            if (off != (unsigned long)n)
                FAIL_STAGE("s3_dirent_layout");
        }
        if (user_close((int)dfd) != 0)
            FAIL_STAGE("s3_close_dir");

        if (!saw_dot || !saw_dotdot || !saw_f)
            FAIL_STAGE("s3_dirent_missing");
        if (entries != 3)
            FAIL_STAGE("s3_dirent_count");
        if (calls < 2)                       /* cookie 续读至少发生一次 */
            FAIL_STAGE("s3_getdents_cookie");
    }

    /* 4. 建 /s3/g → f_ffree 严格减少（证明对账不是常量）---------------- */
    {
        const long g = user_openat(AT_FDCWD, kstr("/s3/g"), CREAT_FLAGS, CREAT_MODE);
        if (g < 3)
            FAIL_STAGE("s3_create_g");
        if (user_close((int)g) != 0)
            FAIL_STAGE("s3_close_g");
    }
    pre_touch(&g_s3fs2);
    if (user_statfs(kstr("/"), &g_s3fs2) != 0)
        FAIL_STAGE("s3_statfs2");
    if (!(g_s3fs2.f_ffree < g_s3fs1.f_ffree))
        FAIL_STAGE("s3_statfs_ffree_delta");

    /* 5. newfstatat：路径版 / fd(AT_EMPTY_PATH) / cwd / 负项 / 坏 flags --- */
    pre_touch(&g_s3st);
    if (user_newfstatat(AT_FDCWD, kstr("/s3/f"), &g_s3st, 0) != 0)
        FAIL_STAGE("s3_stat_path");
    if (g_s3st.st_size != (long)kS3PayloadLen)
        FAIL_STAGE("s3_stat_path_size");

    {
        const long ffd = user_openat(AT_FDCWD, kstr("/s3/f"), O_RDONLY, 0);
        if (ffd < 3)
            FAIL_STAGE("s3_open_f");
        pre_touch(&g_s3st);
        if (user_newfstatat((int)ffd, kstr(""), &g_s3st, AT_EMPTY_PATH) != 0)
            FAIL_STAGE("s3_stat_fd_empty_path");
        if (g_s3st.st_size != (long)kS3PayloadLen)
            FAIL_STAGE("s3_stat_fd_size");
        if (user_close((int)ffd) != 0)
            FAIL_STAGE("s3_close_f_fd");
    }

    /* cwd = /s3 时 AT_FDCWD + 空 path + AT_EMPTY_PATH 就是 stat 当前目录。 */
    if (user_chdir(kstr("/s3")) != 0)
        FAIL_STAGE("s3_chdir");
    pre_touch(&g_s3st);
    if (user_newfstatat(AT_FDCWD, kstr(""), &g_s3st, AT_EMPTY_PATH) != 0)
        FAIL_STAGE("s3_stat_cwd");
    if (!SPARROW_S_ISDIR(g_s3st.st_mode))
        FAIL_STAGE("s3_stat_cwd_notdir");

    /* 空 path 不带 AT_EMPTY_PATH → 精确 -ENOENT。 */
    {
        const long e = user_newfstatat(AT_FDCWD, kstr(""), &g_s3st, 0);
        if (e != -ENOENT_V)
            FAIL_STAGE("s3_stat_empty_noflag");
    }

    /* 白名单外 flags（AT_REMOVEDIR）→ 精确 -EINVAL，不静默吞。 */
    {
        const long r = user_newfstatat(AT_FDCWD, kstr("/s3/f"), &g_s3st,
                                       AT_REMOVEDIR);
        if (r != -EINVAL_V)
            FAIL_STAGE("s3_stat_removedir");
    }

    if (user_chdir(kstr("/")) != 0)
        FAIL_STAGE("s3_chdir_root");

    /* 6. 本段收口 + 清理（先删文件，再删目录）------------------------- */
    OK_MARK("UVFS_NS_S3_OK");

    if (user_unlink(kstr("/s3/g")) != 0)
        FAIL_STAGE("s3_cleanup_g");
    if (user_unlink(kstr("/s3/f")) != 0)
        FAIL_STAGE("s3_cleanup_f");
    if (user_rmdir(kstr("/s3")) != 0)
        FAIL_STAGE("s3_cleanup_dir");

    /* ══════════════ S4：尺寸与偏移（truncate/ftruncate/fallocate/pread/pwrite）══════════════ */
    OK_MARK("UVFS_NS_S4_BEGIN");

    static const char kS4Payload[] = "ABCDEFGH";
    constexpr unsigned long kS4PayloadLen = sizeof(kS4Payload) - 1;

    /* 1. 建文件写 8 字节，path truncate 到 4：读回 4 字节、再读 EOF ------- */
    if (user_mkdir(kstr("/s4"), DIR_MODE) != 0)
        FAIL_STAGE("s4_mkdir");
    {
        const long fd = user_openat(AT_FDCWD, kstr("/s4/f"), CREAT_FLAGS, CREAT_MODE);
        if (fd < 3)
            FAIL_STAGE("s4_create_f");
        touch_str(kS4Payload, kS4PayloadLen);
        if (user_write((int)fd, kS4Payload, kS4PayloadLen) != (long)kS4PayloadLen)
            FAIL_STAGE("s4_write_f");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("s4_close_f_after_write");
    }

    if (user_truncate(kstr("/s4/f"), 4) != 0)
        FAIL_STAGE("s4_truncate");

    {
        const long fd = user_openat(AT_FDCWD, kstr("/s4/f"), O_RDONLY, 0);
        if (fd < 3)
            FAIL_STAGE("s4_open_f_ro");
        pre_touch(g_s4buf);
        const long got = user_read((int)fd, g_s4buf, kS4PayloadLen);
        if (got != 4)
            FAIL_STAGE("s4_truncate_read_len");
        if (!same_bytes(g_s4buf, kS4Payload, 4))
            FAIL_STAGE("s4_truncate_read_bytes");
        pre_touch(g_s4buf);
        if (user_read((int)fd, g_s4buf, kS4PayloadLen) != 0)
            FAIL_STAGE("s4_truncate_eof");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("s4_close_f_ro");
    }

    /* 2. ftruncate 增长到 16：offset 4..15 全 0（增长留洞）、size 16 ------ */
    {
        const long fd = user_openat(AT_FDCWD, kstr("/s4/f"), O_RDWR, 0);
        if (fd < 3)
            FAIL_STAGE("s4_open_f_rw");

        if (user_ftruncate((int)fd, 16) != 0)
            FAIL_STAGE("s4_ftruncate");
        if (user_lseek((int)fd, 4, SEEK_SET) != 4)
            FAIL_STAGE("s4_lseek_4");

        pre_touch(g_s4buf);
        const long got = user_read((int)fd, g_s4buf, 12);
        if (got != 12)
            FAIL_STAGE("s4_grow_hole_len");
        for (unsigned long i = 0; i < 12; ++i) {
            if (g_s4buf[i] != 0)
                FAIL_STAGE("s4_grow_hole_zero");
        }

        pre_touch(&g_s4st);
        if (user_fstat((int)fd, &g_s4st) != 0)
            FAIL_STAGE("s4_fstat_grown");
        if (g_s4st.st_size != 16)
            FAIL_STAGE("s4_grown_size");

        /* 3. fallocate 打洞 [0,4)：pread 读全 0、size 仍 16 ----------------- */
        if (user_fallocate((int)fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                           0, 4) != 0)
            FAIL_STAGE("s4_fallocate_punch");

        pre_touch(g_s4buf);
        if (user_pread((int)fd, g_s4buf, 4, 0) != 4)
            FAIL_STAGE("s4_punch_pread_len");
        for (unsigned long i = 0; i < 4; ++i) {
            if (g_s4buf[i] != 0)
                FAIL_STAGE("s4_punch_zero");
        }

        pre_touch(&g_s4st);
        if (user_fstat((int)fd, &g_s4st) != 0)
            FAIL_STAGE("s4_fstat_punched");
        if (g_s4st.st_size != 16)
            FAIL_STAGE("s4_punch_keep_size");

        if (user_close((int)fd) != 0)
            FAIL_STAGE("s4_close_f_rw");
    }

    /* 4. D-g 专项：pwrite 忽略 O_APPEND、只看 offset；write 仍走 append --- */
    {
        const long fd = user_openat(AT_FDCWD, kstr("/s4/app"),
                                    O_CREAT | O_RDWR | O_APPEND, CREAT_MODE);
        if (fd < 3)
            FAIL_STAGE("s4_open_app");

        touch_str("AB", 2);
        if (user_write((int)fd, "AB", 2) != 2)
            FAIL_STAGE("s4_app_write_ab");

        const long end0 = user_lseek((int)fd, 0, SEEK_END);
        if (end0 != 2)
            FAIL_STAGE("s4_app_initial_size");

        /* pwrite 到 offset 0：不得追加（size 不变）、不得推进 f_pos。 */
        touch_str("X", 1);
        if (user_pwrite((int)fd, "X", 1, 0) != 1)
            FAIL_STAGE("s4_pwrite_x");

        if (user_lseek((int)fd, 0, SEEK_END) != end0)
            FAIL_STAGE("s4_pwrite_changed_size");

        pre_touch(g_s4buf);
        if (user_pread((int)fd, g_s4buf, 1, 0) != 1)
            FAIL_STAGE("s4_pwrite_readback_len");
        if (g_s4buf[0] != 'X')
            FAIL_STAGE("s4_pwrite_byte_at_0");

        /* 同 fd 再 write：O_APPEND 从 i_size 起写（offset 2 = 'Y'，size 3）。 */
        touch_str("Y", 1);
        if (user_write((int)fd, "Y", 1) != 1)
            FAIL_STAGE("s4_append_write_y");

        if (user_lseek((int)fd, 0, SEEK_END) != 3)
            FAIL_STAGE("s4_append_size");

        pre_touch(g_s4buf);
        if (user_pread((int)fd, g_s4buf, 1, 2) != 1)
            FAIL_STAGE("s4_append_readback_len");
        if (g_s4buf[0] != 'Y')
            FAIL_STAGE("s4_append_byte_at_2");

        /* pread 不推进 f_pos：前后 SEEK_CUR 相同，且 offset=1 读到 'B'
         * （与 lseek(1)+read 同一字节，两条路径互不污染）。 */
        const long cur0 = user_lseek((int)fd, 0, SEEK_CUR);
        if (cur0 < 0)
            FAIL_STAGE("s4_seek_cur0");

        pre_touch(g_s4buf);
        if (user_pread((int)fd, g_s4buf, 1, 1) != 1)
            FAIL_STAGE("s4_pread_off1_len");
        if (g_s4buf[0] != 'B')
            FAIL_STAGE("s4_pread_off1_byte");

        const long cur1 = user_lseek((int)fd, 0, SEEK_CUR);
        if (cur1 != cur0)
            FAIL_STAGE("s4_pread_moved_pos");

        if (user_lseek((int)fd, 1, SEEK_SET) != 1)
            FAIL_STAGE("s4_lseek_1");
        pre_touch(g_s4buf);
        if (user_read((int)fd, g_s4buf, 1) != 1)
            FAIL_STAGE("s4_lseek_read_len");
        if (g_s4buf[0] != 'B')
            FAIL_STAGE("s4_lseek_read_byte");

        if (user_close((int)fd) != 0)
            FAIL_STAGE("s4_close_app");
    }

    /* 5. 本段收口 + 清理（先删文件，再删目录）------------------------- */
    OK_MARK("UVFS_NS_S4_OK");

    if (user_unlink(kstr("/s4/f")) != 0)
        FAIL_STAGE("s4_cleanup_f");
    if (user_unlink(kstr("/s4/app")) != 0)
        FAIL_STAGE("s4_cleanup_app");
    if (user_rmdir(kstr("/s4")) != 0)
        FAIL_STAGE("s4_cleanup_dir");

    OK_MARK("UVFS_NS_ALL_OK");

    user_exit(0);
}
