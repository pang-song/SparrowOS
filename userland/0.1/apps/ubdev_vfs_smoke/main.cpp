/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/ubdev_vfs_smoke/main.cpp — 0.2.2.5 S3 syscall 接线冒烟
 *
 * 覆盖可脱离真实盘（S4 /dev 节点夹具尚未接线）验证的用户态面：
 *   1. mknod(133)：建 S_IFBLK 节点 + newfstatat 核对 st_mode/st_rdev；
 *      dev > 32-bit -> -EINVAL；
 *   2. open 未登记 rdev 的块节点 -> -ENODEV；O_DIRECTORY -> -ENOTDIR；
 *   3. ioctl(16)：普通 tmpfs 文件 BLKSSZGET -> -ENOTTY；坏 fd -> -EBADF；
 *   4. msync(26)：anon / tmpfs MAP_SHARED / MAP_PRIVATE 映射 no-op 成功；
 *      MS_SYNC / MS_ASYNC / MS_SYNC|MS_INVALIDATE 合法；非法参数 -EINVAL；
 *      完全未映射区间 -ENOMEM；长度溢出 -ENOMEM；
 *   5. mmap + MAP_NORESERVE 接受并可读写；未知 flag 仍 -EINVAL；
 *   6. mprotect 普通映射 RW→R→RW 成功；
 *   7. 块设备 ftruncate/fallocate 拒绝无法在无真实盘时触达（S4 覆盖）。
 * 全过输出固定 marker `UBDEV_VFS_SMOKE_OK` 并 exit(0)；任一步失败输出
 * `UBDEV_VFS_FAIL <stage>` 并 exit(5)。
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
    fail("UBDEV_VFS_FAIL " stage "\n", sizeof("UBDEV_VFS_FAIL " stage "\n") - 1)

bool same_bytes(const void* a, const void* b, unsigned long n)
{
    const char* x = static_cast<const char*>(a);
    const char* y = static_cast<const char*>(b);
    for (unsigned long i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

sparrow_stat g_st;
unsigned char g_ioctl_out[8];
char g_buf[16];

/* 未登记的块设备 rdev：用非 BDEV_MAJOR(259) 的 major 258，保证无论启动期
 * S4 /dev 夹具分配了哪些 minor（nvme0n1=0、分区=1…）都解析为 -ENODEV。 */
constexpr uint32_t kBlkRdev = 258u << 8;
const char kIoPath[] = "/ubdev_ioctl_f";

bool page_touch(void* p)
{
    if (p == nullptr) return false;
    volatile unsigned char* b = static_cast<volatile unsigned char*>(p);
    b[0] = 0x5a;
    return b[0] == 0x5a;
}

} /* namespace */

int main(int, char**)
{
    /* 1. mknod S_IFBLK + stat --------------------------------------- */
    if (user_mknod("/ubdev_bad", S_IFBLK | 0600u, 0xdeadbeefu) != 0)
        FAIL_STAGE("mknod_bad");
    if (user_mknod("/ubdev_ok", S_IFBLK | 0600u, kBlkRdev) != 0)
        FAIL_STAGE("mknod_ok");
    if (user_mknod("/ubdev_hi", S_IFBLK | 0600u, 0x100000000ull) != -EINVAL_V)
        FAIL_STAGE("mknod_dev_high");
    if (user_newfstatat(AT_FDCWD, "/ubdev_ok", &g_st, 0) != 0)
        FAIL_STAGE("stat_node");
    if (!SPARROW_S_ISBLK(g_st.st_mode) ||
        g_st.st_rdev != (uint64_t)kBlkRdev)
        FAIL_STAGE("stat_node_fields");

    /* 2. open 未登记设备 / O_DIRECTORY ------------------------------- */
    if (user_openat(AT_FDCWD, "/ubdev_ok", O_RDONLY, 0) != -ENODEV_V)
        FAIL_STAGE("open_unreg");
    if (user_openat(AT_FDCWD, "/ubdev_ok", O_RDONLY | O_DIRECTORY, 0) !=
        -ENOTDIR_V)
        FAIL_STAGE("open_dir_bdev");

    /* 3. ioctl 普通文件 -ENOTTY / 坏 fd -EBADF ---------------------- */
    const long iof = user_openat(AT_FDCWD, kIoPath,
                                 O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (iof < 3) FAIL_STAGE("open_ioctl_file");
    if (user_ioctl((int)iof, BLKSSZGET, (unsigned long)g_ioctl_out) !=
        -ENOTTY_V)
        FAIL_STAGE("ioctl_tmpfs");
    if (user_ioctl((int)iof, 0x1234u, (unsigned long)g_ioctl_out) !=
        -ENOTTY_V)
        FAIL_STAGE("ioctl_unknown");
    if (user_ioctl(99, BLKSSZGET, (unsigned long)g_ioctl_out) != -EBADF_V)
        FAIL_STAGE("ioctl_badfd");
    if (user_close((int)iof) != 0) FAIL_STAGE("close_ioctl_file");

    /* 4. msync：anon / tmpfs shared / private no-op + 非法参数 ------ */
    const long anon = user_mmap(nullptr, SPARROW_PAGE_SIZE,
                                USER_PROT_READ | USER_PROT_WRITE,
                                USER_MAP_PRIVATE | USER_MAP_ANONYMOUS, -1, 0);
    if (anon < 0) FAIL_STAGE("mmap_anon");
    if (!page_touch(reinterpret_cast<void*>(anon)))
        FAIL_STAGE("touch_anon");
    if (user_msync(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE,
                   MS_SYNC) != 0)
        FAIL_STAGE("msync_anon_sync");
    if (user_msync(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE,
                   MS_ASYNC) != 0)
        FAIL_STAGE("msync_anon_async");
    if (user_msync(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE,
                   MS_SYNC | MS_INVALIDATE) != 0)
        FAIL_STAGE("msync_anon_inv");

    const long tf = user_openat(AT_FDCWD, "/ubdev_map_f",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (tf < 3) FAIL_STAGE("open_map_file");
    if (user_write((int)tf, "0123456789abcdef", 16) != 16)
        FAIL_STAGE("write_map_file");
    const long sh = user_mmap(nullptr, SPARROW_PAGE_SIZE,
                              USER_PROT_READ | USER_PROT_WRITE,
                              USER_MAP_SHARED, (int)tf, 0);
    if (sh < 0) FAIL_STAGE("mmap_tmpfs_shared");
    if (!page_touch(reinterpret_cast<void*>(sh)))
        FAIL_STAGE("touch_tmpfs_shared");
    if (user_msync(reinterpret_cast<void*>(sh), SPARROW_PAGE_SIZE,
                   MS_SYNC) != 0)
        FAIL_STAGE("msync_tmpfs_shared");
    const long pr = user_mmap(nullptr, SPARROW_PAGE_SIZE,
                              USER_PROT_READ, USER_MAP_PRIVATE, (int)tf, 0);
    if (pr < 0) FAIL_STAGE("mmap_tmpfs_private");
    if (user_msync(reinterpret_cast<void*>(pr), SPARROW_PAGE_SIZE,
                   MS_ASYNC) != 0)
        FAIL_STAGE("msync_tmpfs_private");
    if (user_close((int)tf) != 0) FAIL_STAGE("close_map_file");

    if (user_msync(reinterpret_cast<void*>(anon + 1), SPARROW_PAGE_SIZE,
                   MS_SYNC) != -EINVAL_V)
        FAIL_STAGE("msync_unaligned");
    if (user_msync(reinterpret_cast<void*>(anon), 0, MS_SYNC) != -EINVAL_V)
        FAIL_STAGE("msync_len0");
    if (user_msync(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE, 0) !=
        -EINVAL_V)
        FAIL_STAGE("msync_noflags");
    if (user_msync(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE,
                   MS_INVALIDATE) != -EINVAL_V)
        FAIL_STAGE("msync_inv_alone");
    if (user_msync(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE, 8) !=
        -EINVAL_V)
        FAIL_STAGE("msync_badflag");
    if (user_msync(reinterpret_cast<void*>(0x400000000000ull),
                   SPARROW_PAGE_SIZE, MS_SYNC) != -ENOMEM_V)
        FAIL_STAGE("msync_unmapped");
    if (user_msync(reinterpret_cast<void*>(anon), ~0ull, MS_SYNC) !=
        -ENOMEM_V)
        FAIL_STAGE("msync_overflow");

    /* 5. MAP_NORESERVE 接受 / 未知 flag 拒绝 ------------------------- */
    const long nr = user_mmap(nullptr, SPARROW_PAGE_SIZE,
                              USER_PROT_READ | USER_PROT_WRITE,
                              USER_MAP_PRIVATE | USER_MAP_ANONYMOUS |
                                  USER_MAP_NORESERVE,
                              -1, 0);
    if (nr < 0) FAIL_STAGE("mmap_noreserve");
    if (!page_touch(reinterpret_cast<void*>(nr)))
        FAIL_STAGE("touch_noreserve");
    if (user_mmap(nullptr, SPARROW_PAGE_SIZE, USER_PROT_READ,
                  USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | 0x8000ull,
                  -1, 0) != -EINVAL_V)
        FAIL_STAGE("mmap_badflag");

    /* 6. mprotect 普通映射 RW→R→RW ---------------------------------- */
    if (user_mprotect(reinterpret_cast<void*>(nr), SPARROW_PAGE_SIZE,
                      USER_PROT_READ) != 0)
        FAIL_STAGE("mprotect_ro");
    if (user_mprotect(reinterpret_cast<void*>(nr), SPARROW_PAGE_SIZE,
                      USER_PROT_READ | USER_PROT_WRITE) != 0)
        FAIL_STAGE("mprotect_rw");
    if (!page_touch(reinterpret_cast<void*>(nr)))
        FAIL_STAGE("touch_after_mprotect");

    if (user_munmap(reinterpret_cast<void*>(anon), SPARROW_PAGE_SIZE) != 0)
        FAIL_STAGE("munmap_anon");
    if (user_munmap(reinterpret_cast<void*>(sh), SPARROW_PAGE_SIZE) != 0)
        FAIL_STAGE("munmap_sh");
    if (user_munmap(reinterpret_cast<void*>(pr), SPARROW_PAGE_SIZE) != 0)
        FAIL_STAGE("munmap_pr");
    if (user_munmap(reinterpret_cast<void*>(nr), SPARROW_PAGE_SIZE) != 0)
        FAIL_STAGE("munmap_nr");

    (void)g_buf;
    (void)same_bytes;
    (void)emit("UBDEV_VFS_SMOKE_OK\n", sizeof("UBDEV_VFS_SMOKE_OK\n") - 1);
    user_exit(0);
}
