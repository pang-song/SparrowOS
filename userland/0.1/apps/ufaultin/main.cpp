/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/ufaultin/main.cpp — user_mem 同步补页验收
 *
 * 契约：Docs/SparrowOS_user_call/user_mem_faultin_draft.md（2026-12-14 P1）。
 * 目标：证明内核 copy 路径在 PTE 缺失时同步补页，用户态不再需要
 *       uabi_touch_cstr / pre_touch；同时证明坏指针只返回 -EFAULT 不 PANIC。
 *
 * 用例（任一失败 → "UFAULTIN_FAIL <stage>" + exit(5)）：
 *   a) mmap 一块匿名 RW 内存后**不 touch**，直接 read(fd, 该内存, n)
 *      成功且内容正确（内核 write_span 把目标页补上）；
 *   b) 路径串落在懒映射页：由 vfs_smoke（uvfs/uvfs_check 两进程）覆盖，
 *      本程序不重复构造第二页字面量；
 *   c) 真正未映射指针传给 read / openat → -EFAULT，不 PANIC；
 *   d) 对 PROT_READ 只读映射调用 write(fd, 该地址, n) → -EFAULT，不 PANIC；
 *   e) getcwd 到未 touch 的 mmap 缓冲成功（内核 write_span 补页）。
 *
 * 全过打印 UFAULTIN_PASS 并 exit(0)。
 * 无 libc / 无 STL；输出一律单次 user_write(1, ...)。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"

namespace {

bool emit(const char* s, unsigned long n)
{
    return user_write(1, s, n) == (long)n;
}

[[noreturn]] void fail(const char* line, unsigned long n)
{
    (void)emit(line, n);
    user_exit(5);
}

#define FAIL_STAGE(stage) \
    fail("UFAULTIN_FAIL " stage "\n", sizeof("UFAULTIN_FAIL " stage "\n") - 1)

bool same_bytes(const void* a, const void* b, unsigned long n)
{
    const char* x = static_cast<const char*>(a);
    const char* y = static_cast<const char*>(b);
    for (unsigned long i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

/* mmap 一块匿名内存；失败返回 nullptr（调用方按 stage 报错）。 */
void* map_anon(unsigned long len, unsigned long prot)
{
    const long r = user_mmap(nullptr, len, prot,
                             UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    return (r > 0) ? reinterpret_cast<void*>(r) : nullptr;
}

constexpr unsigned long kPage = 4096;

/* 真正未映射的 VA：在用户半区高位（低于 USER_VA_ARENA_TOP=0x800000000000），
 * 正常情况下 VMA 分配器不会走到这里。 */
void* const kUnmapped = reinterpret_cast<void*>(0x0000700000000000ull);

const char kPayload[] = "FAULTIN";
constexpr unsigned long kPayloadLen = sizeof(kPayload) - 1;

constexpr unsigned long CREAT_FLAGS = O_CREAT | O_RDWR | O_TRUNC;
constexpr unsigned long CREAT_MODE  = 0644;

/* 给 RW LOAD 一份真实内容：本程序常量都在 .rodata，若 .data/.bss 全空，
 * ld 会保留一个 vaddr=0 / memsz=0 的空 PT_LOAD，check_elf.sh 会拒。
 * 引用一次防被优化掉（与 uvfs_ns / uvfs 模板一致）。 */
char g_prog_tag[] = "ufaultin";

}  /* namespace */

void user_main()
{
    if (g_prog_tag[0] != 'u')
        FAIL_STAGE("tag");
    /* 建一个带内容的文件（源缓冲是 .rodata 字面量；内核 read_span 同样会
     * 在需要时补页——这本身就是一次懒映射源缓冲的实测）。 */
    const long wfd = user_openat(AT_FDCWD, "/uf_in", CREAT_FLAGS, CREAT_MODE);
    if (wfd < 3)
        FAIL_STAGE("open_write");
    if (user_write((int)wfd, kPayload, kPayloadLen) != (long)kPayloadLen)
        FAIL_STAGE("write_seed");
    if (user_close((int)wfd) != 0)
        FAIL_STAGE("close_seed");

    /* ── a) 未 touch 的匿名 RW 目标直接 read ─────────────────────── */
    {
        char* dst = static_cast<char*>(map_anon(kPage, UABI_PROT_READ | UABI_PROT_WRITE));
        if (dst == nullptr)
            FAIL_STAGE("a_mmap");
        /* 故意不写 dst[0]：页此刻没有任何 PTE。 */

        const long fd = user_openat(AT_FDCWD, "/uf_in", O_RDONLY, 0);
        if (fd < 3)
            FAIL_STAGE("a_open");
        const long got = user_read((int)fd, dst, kPayloadLen);
        if (got != (long)kPayloadLen)
            FAIL_STAGE("a_read");
        if (!same_bytes(dst, kPayload, kPayloadLen))
            FAIL_STAGE("a_data");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("a_close");
        if (user_munmap(dst, kPage) != 0)
            FAIL_STAGE("a_munmap");
    }

    /* ── c) 真正未映射指针：read / openat 都必须是 -EFAULT ────────── */
    {
        const long fd = user_openat(AT_FDCWD, "/uf_in", O_RDONLY, 0);
        if (fd < 3)
            FAIL_STAGE("c_open");
        const long r = user_read((int)fd, kUnmapped, 4);
        if (r != -EFAULT_V)
            FAIL_STAGE("c_read_errno");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("c_close");

        const long o = user_openat(AT_FDCWD, static_cast<const char*>(kUnmapped),
                                   O_RDONLY, 0);
        if (o != -EFAULT_V)
            FAIL_STAGE("c_openat_errno");
    }

    /* ── d) 只读映射作为**写目标**：-EFAULT，不补页、不 PANIC ────────
     * 注意方向：write(fd, ro, n) 的 ro 是**源**（只读页合法），不会 EFAULT；
     * 真正「往只读映射里写」是 read(fd, ro, n)，内核 write_span 目标页
     * 不可写 → -EFAULT。这里测后者。 */
    {
        char* ro = static_cast<char*>(map_anon(kPage, UABI_PROT_READ));
        if (ro == nullptr)
            FAIL_STAGE("d_mmap");

        const long fd = user_openat(AT_FDCWD, "/uf_in", O_RDONLY, 0);
        if (fd < 3)
            FAIL_STAGE("d_open");
        const long r = user_read((int)fd, ro, 4);
        if (r != -EFAULT_V)
            FAIL_STAGE("d_write_errno");
        if (user_close((int)fd) != 0)
            FAIL_STAGE("d_close");
        if (user_munmap(ro, kPage) != 0)
            FAIL_STAGE("d_munmap");
    }

    /* ── e) getcwd 到未 touch 的 mmap 缓冲 ───────────────────────── */
    {
        char* cwd = static_cast<char*>(map_anon(kPage, UABI_PROT_READ | UABI_PROT_WRITE));
        if (cwd == nullptr)
            FAIL_STAGE("e_mmap");
        const long n = user_getcwd(cwd, kPage);
        if (n != 2)
            FAIL_STAGE("e_getcwd_len");
        if (cwd[0] != '/' || cwd[1] != '\0')
            FAIL_STAGE("e_getcwd_data");
        if (user_munmap(cwd, kPage) != 0)
            FAIL_STAGE("e_munmap");
    }

    (void)emit("UFAULTIN_PASS\n", sizeof("UFAULTIN_PASS\n") - 1);
    user_exit(0);
}
