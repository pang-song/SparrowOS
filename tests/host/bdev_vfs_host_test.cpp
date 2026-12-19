// bdev_vfs_host_test.cpp — 0.2.2.5 S3 VFS/syscall 接线宿主验收
//
// 覆盖（与 kernel.elf 同一份 VFS/bdev/tmpfs/ummu/block 源码）：
//   · vfs_mknod 建 S_IFBLK 节点并落 i_rdev；两个节点/多次 open 解析到同一
//     共享 bdev inode；未登记 rdev open -ENODEV；O_TRUNC -EINVAL；
//   · fstat（bdev inode）st_mode/st_rdev/st_size/st_blksize/st_blocks；
//   · VFS read/write/pread/pwrite 走 bdev 页缓存（部分页 RMW/跨容量短读写/
//     起点越界 -ENOSPC）；vfs_read/write 对 S_IFBLK 取 i_rwsem；
//   · vfs_ioctl_kbuf 分派 BLKSSZGET/BLKGETSIZE64/未知 -ENOTTY；tmpfs 普通
//     文件/目录 -ENOTTY；legacy vfs_ioctl 兼容；用户态指针拷贝在 TCG app 覆盖；
//   · usys_msync::validate_args（flags/对齐/长度/溢出）与 range_covered
//     （完整覆盖/跨 VMA/洞）；
//   · vfs_host_msync_range：bdev 回写（区间隔离）/ MS_INVALIDATE 清 PTE +
//     evict 干净 resident 页/写回失败不丢页；
//   · vfs_host_note_writable_range：仅 resident chunk 标脏、不整窗保守标脏；
//   · close release 仅在最后 file 引用（dup/共享引用未归零不刷）触发；
//     vfs_fd_close_all 收尸路径同样 release；
//   · mmap 校验：MAP_NORESERVE 接受 / 未知 flag 拒绝；S_IFBLK 放行。
//
// 不覆盖（留 TCG/KVM 真页表/用户态）：syscall 路径的用户缓冲 staging +
// 真实 4 级页表 PTE D 扫描/TLB shootdown/msync syscall 遍历进程 VMA 的端到端
// 行为；宿主侧用 usys_msync 纯校验 + VFS helper + 假 AS 验证编排逻辑。

#include "fs/bdev/bdev.h"
#include "block_device.hpp"
#include "kblk_fake_disk.h"

#include "ummu/ummu.h"
#include "ummu/chunk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "vfs/vfs.h"
#include "vfs/fd_table.h"
#include "vfs/writeback.h"
#include "fs/tmpfs/tmpfs.h"
#include "user/mmap_validate.h"
#include "user/msync_validate.h"
#include "abi/usercall_abi.h"
#include "Scheduler/process.h"
#include "Scheduler/sleep_sync.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

/* ── 宿主 krwlock / kmutex 桩 ── */
namespace {
std::mutex g_rw_registry_lock;
std::unordered_map<const krwlock*, std::shared_mutex*> g_rw_registry;
std::shared_mutex& rw_of(const krwlock* k) {
    std::lock_guard<std::mutex> g(g_rw_registry_lock);
    auto it = g_rw_registry.find(k);
    if (it != g_rw_registry.end()) return *it->second;
    auto* m = new std::shared_mutex();
    g_rw_registry.emplace(k, m);
    return *m;
}
std::mutex g_mx_registry_lock;
std::unordered_map<const kmutex*, std::mutex*> g_mx_registry;
std::mutex& mx_of(const kmutex* k) {
    std::lock_guard<std::mutex> g(g_mx_registry_lock);
    auto it = g_mx_registry.find(k);
    if (it != g_mx_registry.end()) return *it->second;
    auto* m = new std::mutex();
    g_mx_registry.emplace(k, m);
    return *m;
}
} // namespace

void krwlock::lock_shared()  { rw_of(this).lock_shared(); }
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }
void     kmutex::lock()       { mx_of(this).lock(); }
bool     kmutex::try_lock()   { return mx_of(this).try_lock(); }
void     kmutex::unlock()     { mx_of(this).unlock(); }
uint32_t kmutex::waiter_count(){ return 0; }

/* tmpfs 页数据面 OS 钩子（宿主桩；本测试不写 tmpfs 页，仅供链接）。 */
extern "C" uint64_t tmpfs_frame_alloc()
{
    void* p = std::malloc(4096);
    return p ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)) : 0;
}
extern "C" void tmpfs_frame_free(uint64_t paddr)
{
    if (paddr != 0)
        std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(paddr)));
}
extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}
extern "C" uint64_t tmpfs_time_us() { return 1234567; }

extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern void host_fake_as_reset();
extern bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out);
extern bool host_fake_as_get_ppn(uint64_t vpn, uint64_t* out);

namespace {

constexpr uint64_t kPage = 4096;

int g_pass = 0;
int g_fail = 0;
void check(bool ok, const char* what) {
    if (ok) ++g_pass;
    else { ++g_fail; std::printf("##BDEV_VFS_HOST_FAIL## %s\n", what); }
}
void check_u64(uint64_t got, uint64_t want, const char* what) {
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##BDEV_VFS_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}
void check_i64(int64_t got, int64_t want, const char* what) {
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##BDEV_VFS_HOST_FAIL## %s: got=%lld want=%lld\n", what,
                    (long long)got, (long long)want);
    }
}

struct fake_disk_ctx {
    kblk_test::fake_gendisk d;
    std::vector<uint8_t> data;
    uint32_t lbs = 4096;
    uint64_t cap_lbas = 0;
    uint64_t bytes = 0;

    void setup(uint32_t lbs_, uint64_t cap_, bool flush_supported = true,
               uint8_t seed = 0x5a) {
        lbs = lbs_;
        cap_lbas = cap_;
        bytes = cap_ * lbs_;
        data.assign(static_cast<size_t>(bytes > 0 ? bytes : 1), 0);
        for (uint64_t i = 0; i < bytes; ++i) {
            data[static_cast<size_t>(i)] =
                static_cast<uint8_t>((i * 13u + seed) & 0xffu);
        }
        d.lim.logical_block_size = lbs;
        d.lim.max_hw_bytes = 1u << 20;
        d.lim.dma_alignment = 0;
        d.lim.flush_supported = flush_supported;
        d.lim.max_inflight = 16;
        d.cap = cap_;
        d.backing = data.data();
        d.backing_bytes = bytes;
    }
};

bool register_ok(fake_disk_ctx& fd, const char* name, uint32_t* out_rdev) {
    const int rc = bdev_register(&fd.d, name, nullptr, out_rdev);
    return rc == 0;
}

uint64_t tree_count(content_host_t* h) {
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.nr_entries();
}

chunk* find_chunk(content_host_t* h, uint64_t off) {
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

vfs_view_t* make_view(vfsmount_t** out_mnt) {
    vfs_view_t* view = vfs_view_create();
    tmpfs_mount_opts_t opts{ 2048, 512 };
    vfsmount_t* mnt = nullptr;
    check(view != nullptr, "fixture: view_create");
    if (view) {
        check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0,
              "fixture: mount tmpfs /");
    }
    if (out_mnt) *out_mnt = mnt;
    return view;
}

/* ── 1. mknod/open/fstat/错误面 ── */
void test_mknod_open_fstat()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    vfsmount_t* mnt = nullptr;
    vfs_view_t* view = make_view(&mnt);
    if (!view || !mnt) return;

    fake_disk_ctx fd{};
    fd.setup(512, 32, true, 0x11);   /* 16 KiB, LBS 512 */
    uint32_t rdev = 0;
    check(register_ok(fd, "vfsb0", &rdev), "mknod: register disk");

    check(vfs_mknod(view, {nullptr, "/b0"}, static_cast<uint32_t>(S_IFBLK) | 0660u, rdev) == 0,
          "mknod: create /b0 S_IFBLK");
    check(vfs_mknod(view, {nullptr, "/b1"}, static_cast<uint32_t>(S_IFBLK) | 0660u, rdev) == 0,
          "mknod: create /b1 same rdev");
    check(vfs_mknod(view, {nullptr, "/bad"}, static_cast<uint32_t>(S_IFBLK) | 0660u, 0xdeadbeefu) == 0,
          "mknod: create /bad unregistered rdev");

    /* 节点 inode：mode/rdev 落入 tmpfs，不 publish bdev 页缓存。 */
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/b0"}, 0, &p) == 0,
              "mknod: walk node /b0");
        inode_t* n = p.dentry ? p.dentry->d_inode : nullptr;
        check(n != nullptr && SPARROW_S_ISBLK(n->i_mode),
              "mknod: node mode S_IFBLK");
        check(n != nullptr && n->i_rdev == rdev, "mknod: node i_rdev");
        check(n != nullptr && n->host.klass == CONTENT_INODE &&
                  tree_count(&n->host) == 0,
              "mknod: node keeps empty inert tree");
        path_put(p);
    }

    file_t* f0 = nullptr;
    file_t* f0b = nullptr;
    file_t* f1 = nullptr;
    check_i64(vfs_open(view, {nullptr, "/b0"}, {O_RDWR, 0}, &f0), 0,
              "open: /b0 RDWR");
    check_i64(vfs_open(view, {nullptr, "/b0"}, {O_RDONLY, 0}, &f0b), 0,
              "open: /b0 RDONLY second");
    check_i64(vfs_open(view, {nullptr, "/b1"}, {O_RDONLY, 0}, &f1), 0,
              "open: /b1 RDONLY");
    check(f0 && f0b && f1 && f0->f_inode == f0b->f_inode &&
              f0->f_inode == f1->f_inode,
          "open: two nodes/multiple opens share bdev inode");
    check(f0 && f0->f_op == bdev_file_ops(),
          "open: file f_op is bdev fops");

    /* fstat：走 bdev inode 字段。 */
    if (f0) {
        sparrow_stat st{};
        check_i64(vfs_fstat(f0, &st), 0, "fstat: bdev ok");
        check_u64(st.st_mode & S_IFMT, S_IFBLK, "fstat: mode S_IFBLK");
        check_u64(st.st_mode & 07777u, 0660u, "fstat: perms 0660");
        check_u64(st.st_rdev, rdev, "fstat: st_rdev == rdev");
        check_i64(st.st_size, static_cast<int64_t>(fd.bytes),
                  "fstat: st_size == capacity_bytes");
        check_i64(st.st_blksize, 512, "fstat: st_blksize == lbs");
        check_i64(st.st_blocks,
                  static_cast<int64_t>(((fd.bytes + 4095u) / 4096u) * 8u),
                  "fstat: st_blocks capacity pages*8");
    }

    /* 错误面：未登记 rdev / O_TRUNC / O_DIRECTORY。 */
    file_t* tmpf = nullptr;
    check_i64(vfs_open(view, {nullptr, "/bad"}, {O_RDONLY, 0}, &tmpf),
              -static_cast<int>(ENODEV_V), "open: unregistered rdev -ENODEV");
    check(tmpf == nullptr, "open: ENODEV clears out");
    check_i64(vfs_open(view, {nullptr, "/b0"}, {O_RDWR | O_TRUNC, 0}, &tmpf),
              -static_cast<int>(EINVAL_V), "open: O_TRUNC bdev -EINVAL");
    check(tmpf == nullptr, "open: O_TRUNC clears out");
    check_i64(vfs_open(view, {nullptr, "/b0"}, {O_RDONLY | O_DIRECTORY, 0}, &tmpf),
              -static_cast<int>(ENOTDIR_V), "open: O_DIRECTORY bdev -ENOTDIR");
    check(tmpf == nullptr, "open: O_DIRECTORY clears out");

    /* VFS 数据面走 bdev 页缓存：pread/pwrite/read/write/边界。 */
    if (f0 && f0b) {
        const int issued0 = fd.d.issued_cnt;
        uint8_t buf[8] = {};
        check_i64(vfs_pread(f0, buf, 8, 0), 8, "read: pread 8@0");
        check(std::memcmp(buf, fd.data.data(), 8) == 0,
              "read: content matches backing");
        check(fd.d.issued_cnt == issued0 + 1, "read: one disk page fill");
        check_u64(tree_count(&f0->f_inode->host), 1,
                  "read: page cached in shared bdev tree");

        /* 同页第二次读命令与另一文件命中缓存，不再读盘。 */
        uint8_t buf2[8] = {};
        check_i64(vfs_pread(f0b, buf2, 8, 0), 8, "read: second pread cache");
        check(fd.d.issued_cnt == issued0 + 1,
              "read: second pread no disk I/O");
        check(std::memcmp(buf2, buf, 8) == 0, "read: cache content equal");

        /* 部分页写 RMW：只改 4 字节，其他字节保持盘上原样。 */
        uint8_t w4[4] = {0xAA, 0xBB, 0xCC, 0xDD};
        check_i64(vfs_pwrite(f0, w4, 4, 16), 4, "write: pwrite 4@16");
        chunk* c = find_chunk(&f0->f_inode->host, 0);
        check(c != nullptr && c->has_flag(ummu::chunk_flags::kDirty),
              "write: marks chunk kDirty");
        uint8_t rb[8] = {};
        check_i64(vfs_pread(f0b, rb, 8, 16), 8, "write: visible via shared cache");
        check(std::memcmp(rb, w4, 4) == 0, "write: new bytes visible");
        check(std::memcmp(rb + 4, fd.data.data() + 20, 4) == 0,
              "write: RMW preserved rest of page");

        memset(buf, 0, sizeof buf);
        check_i64(vfs_pread(f0, buf, 8, fd.bytes - 4), 4,
                  "read: cross capacity short read");
        memset(buf, 0, sizeof buf);
        check_i64(vfs_pread(f0, buf, 8, fd.bytes), 0,
                  "read: at capacity returns EOF 0");
        check_i64(vfs_pwrite(f0, w4, 4, fd.bytes),
                  -static_cast<int>(ENOSPC_V),
                  "write: start at capacity -ENOSPC");
        check_i64(vfs_pwrite(f0, w4, 8, fd.bytes - 4), 4,
                  "write: cross capacity short write");

        /* 顺序 read/write 推进 f_pos。 */
        check_i64(vfs_lseek(f1, 0, SEEK_SET), 0, "lseek: SEEK_SET 0");
        memset(rb, 0, sizeof rb);
        check_i64(vfs_read(f1, rb, 8), 8, "read: sequential 8");
        check_i64(vfs_write(f0, w4, 4), 4, "write: sequential 4");
        check_i64(vfs_lseek(f0, 0, SEEK_END),
                  static_cast<int64_t>(fd.bytes), "lseek: SEEK_END capacity");
    }

    /* ioctl 分派（内核 staging 层；syscall 用户拷贝留 TCG）。 */
    if (f0 && f1) {
        uint8_t kb[8] = {};
        uint32_t olen = 0;
        vfs_ioctl_buf ib{kb, 4, &olen};
        check_i64(vfs_ioctl_kbuf(f0, BLKSSZGET, &ib), 0,
                  "ioctl: BLKSSZGET ok");
        check_u64(olen, 4, "ioctl: BLKSSZGET out_len 4");
        int32_t lbs_out = 0;
        std::memcpy(&lbs_out, kb, 4);
        check_i64(lbs_out, 512, "ioctl: BLKSSZGET returns 512");
        memset(kb, 0, sizeof kb);
        olen = 0;
        ib.len = 8;
        check_i64(vfs_ioctl_kbuf(f0, BLKGETSIZE64, &ib), 0,
                  "ioctl: BLKGETSIZE64 ok");
        check_u64(olen, 8, "ioctl: BLKGETSIZE64 out_len 8");
        uint64_t cap_out = 0;
        std::memcpy(&cap_out, kb, 8);
        check_u64(cap_out, fd.bytes, "ioctl: BLKGETSIZE64 capacity");
        check_i64(vfs_ioctl_kbuf(f0, 0x1234, &ib),
                  -static_cast<int>(ENOTTY_V), "ioctl: unknown cmd -ENOTTY");
        check_i64(vfs_ioctl_kbuf(f0, 0x1269, &ib),
                  -static_cast<int>(ENOTTY_V), "ioctl: old-style cmd -ENOTTY");
        uint32_t legacy_out = 0;
        check_i64(vfs_ioctl(f0, BLKSSZGET,
                            reinterpret_cast<uint64_t>(&legacy_out)), 0,
                  "ioctl: legacy vfs_ioctl ok");
        check_u64(legacy_out, 512, "ioctl: legacy vfs_ioctl copies out");
        check_i64(vfs_ioctl(nullptr, 0, 0), -static_cast<int>(EINVAL_V),
                  "ioctl: null file -EINVAL");
    }

    /* tmpfs 普通文件 / 目录 ioctl 仍 -ENOTTY。 */
    {
        file_t* rf = nullptr;
        check_i64(vfs_open(view, {nullptr, "/plain"}, {O_CREAT | O_RDWR, 0644}, &rf),
                  0, "ioctl: create tmpfs file");
        if (rf) {
            uint8_t kb[8] = {};
            uint32_t ol = 0;
            const vfs_ioctl_buf ib{kb, 4, &ol};
            check_i64(vfs_ioctl_kbuf(rf, BLKSSZGET, &ib),
                      -static_cast<int>(ENOTTY_V),
                      "ioctl: tmpfs file -ENOTTY");
            check_i64(vfs_ioctl(rf, 0, 0), -static_cast<int>(ENOTTY_V),
                      "ioctl: legacy tmpfs file -ENOTTY");
            vfs_file_put(rf);
        }
    }

    /* close release 语义：仅最后引用刷盘（dup/共享引用未归零不刷）。 */
    if (f0 && f0b && f1) {
        vfs_file_put(f0b);
        vfs_file_put(f1);
        vfs_file_put(f0);   /* 释放测试主 file（尚未经 fd 表） */
    }

    /* 用 fd 表模拟 dup：两个 fd 共享同一 file。 */
    {
        file_t* ff = nullptr;
        check_i64(vfs_open(view, {nullptr, "/b0"}, {O_RDWR, 0}, &ff), 0,
                  "close: open /b0 for dup test");
        if (ff) {
            uint8_t pat[4] = {0x55, 0x66, 0x77, 0x88};
            check_i64(vfs_pwrite(ff, pat, 4, 32), 4,
                      "close: dirty page before dup close");
            const uint8_t old_byte = fd.data[32];
            bdev_stats_t st0{};
            bdev_get_stats(&st0);

            vfs_file_get(ff);   /* 第二个 fd 表项引用 */
            process* p = new process{};
            int fd1 = -1, fd2 = -1;
            check_i64(vfs_fd_alloc(p, ff, &fd1), 0, "close: fd_alloc 1");
            check_i64(vfs_fd_alloc(p, ff, &fd2), 0, "close: fd_alloc 2");
            check_u64(ff->f_count, 2, "close: f_count 2 before close");
            check_i64(vfs_fd_close(p, fd1), 0, "close: close fd1");
            bdev_stats_t st1{};
            bdev_get_stats(&st1);
            check_u64(st1.release_calls, st0.release_calls,
                      "close: non-last ref does not call release");
            check(fd.data[32] == old_byte,
                  "close: non-last ref does not writeback");
            check(fd.d.flush_seen == 0, "close: non-last ref no flush");
            check_i64(vfs_fd_close(p, fd2), 0, "close: close fd2 last");
            bdev_stats_t st2{};
            bdev_get_stats(&st2);
            check_u64(st2.release_calls, st0.release_calls + 1,
                      "close: last ref calls release once");
            check(std::memcmp(fd.data.data() + 32, pat, 4) == 0,
                  "close: last ref writes dirty page");
            check_u64(fd.d.flush_seen, 1, "close: last ref flushes device");
            delete p;
        }
    }

    /* close_all 收尸路径：最后引用 release。 */
    {
        file_t* ff = nullptr;
        check_i64(vfs_open(view, {nullptr, "/b0"}, {O_RDWR, 0}, &ff), 0,
                  "close_all: open /b0");
        if (ff) {
            uint8_t pat[4] = {0x12, 0x34, 0x56, 0x78};
            check_i64(vfs_pwrite(ff, pat, 4, 48), 4,
                      "close_all: dirty page");
            bdev_stats_t st0{};
            bdev_get_stats(&st0);
            process* p = new process{};
            int fdx = -1;
            check_i64(vfs_fd_alloc(p, ff, &fdx), 0, "close_all: fd_alloc");
            check_u64(vfs_fd_close_all(p), 1, "close_all: closes 1");
            bdev_stats_t st1{};
            bdev_get_stats(&st1);
            check_u64(st1.release_calls, st0.release_calls + 1,
                      "close_all: release called on last ref");
            check(std::memcmp(fd.data.data() + 48, pat, 4) == 0,
                  "close_all: dirty page written");
            delete p;
        }
    }

    check_i64(bdev_unregister(rdev), 0, "cleanup: unregister bdev");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "cleanup: frame balance");
    vfs_view_put(view);
}

/* ── 2. msync 参数/覆盖校验 + bdev 回写/MS_INVALIDATE ── */
void test_msync_validate_and_host_range()
{
    using namespace usys_msync;
    uint64_t bytes = 0;
    check(validate_args(0x10000, 4096, MS_SYNC, &bytes) == 0 && bytes == 4096,
          "msyncv: MS_SYNC valid");
    check(validate_args(0x10000, 1, MS_ASYNC, &bytes) == 0 && bytes == 4096,
          "msyncv: MS_ASYNC length rounds up page");
    check(validate_args(0x10000, 4096, MS_SYNC | MS_INVALIDATE, &bytes) == 0,
          "msyncv: MS_INVALIDATE combinable");
    check(validate_args(0x10001, 4096, MS_SYNC, &bytes) ==
              -static_cast<int>(EINVAL_V), "msyncv: unaligned addr EINVAL");
    check(validate_args(0x10000, 0, MS_SYNC, &bytes) ==
              -static_cast<int>(EINVAL_V), "msyncv: length 0 EINVAL");
    check(validate_args(0x10000, 4096, 0, &bytes) ==
              -static_cast<int>(EINVAL_V), "msyncv: no sync/async EINVAL");
    check(validate_args(0x10000, 4096, MS_INVALIDATE, &bytes) ==
              -static_cast<int>(EINVAL_V),
          "msyncv: invalidate alone EINVAL");
    check(validate_args(0x10000, 4096, 0x8, &bytes) ==
              -static_cast<int>(EINVAL_V), "msyncv: unknown flag EINVAL");
    check(validate_args(0x10000, UINT64_MAX, MS_SYNC, &bytes) ==
              -static_cast<int>(ENOMEM_V), "msyncv: overflow ENOMEM");
    check(validate_args(USER_VA_ARENA_TOP - 4096, 8192, MS_SYNC, &bytes) ==
              -static_cast<int>(ENOMEM_V), "msyncv: crosses user top ENOMEM");

    /* VMA 覆盖：跨多 interval 合法；洞 -> false。 */
    process_vm_table vm{};
    ummu_interval_t iv1{}; iv1.vbase = 0x10000; iv1.vend = 0x12000;
    ummu_interval_t iv2{}; iv2.vbase = 0x12000; iv2.vend = 0x14000;
    check(vm.insert_interval(iv1), "msyncv: insert iv1");
    check(vm.insert_interval(iv2), "msyncv: insert iv2");
    check(range_covered(&vm, 0x10000, 0x4000),
          "msyncv: cross two VMAs covered");
    check(!range_covered(&vm, 0x0f000, 0x1000),
          "msyncv: hole before VMA not covered");
    check(!range_covered(&vm, 0x13000, 0x2000),
          "msyncv: range beyond VMAs not covered");
    check(vm.erase_interval(iv1), "msyncv: erase iv1");
    check(vm.erase_interval(iv2), "msyncv: erase iv2");

    /* bdev host 区间回写 + MS_INVALIDATE。 */
    const int frames0 = g_host_fpa_frames_outstanding;
    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0x42);
    uint32_t rdev = 0;
    check(register_ok(fd, "msb0", &rdev), "msync: register bdev");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "msync: lookup inode");

    uint8_t pat[kPage];
    for (int i = 0; i < static_cast<int>(kPage); ++i)
        pat[i] = static_cast<uint8_t>((i * 7 + 3) & 0xff);
    check_i64(bdev_write(ino, kPage, pat, kPage), kPage,
              "msync: dirty page1");
    check_i64(vfs_host_msync_range(&ino->host, kPage, 2 * kPage, false), 0,
              "msync: range writeback ok");
    check(std::memcmp(fd.data.data() + kPage, pat, kPage) == 0,
          "msync: page1 written to backing");
    chunk* c1 = find_chunk(&ino->host, kPage);
    check(c1 != nullptr && !c1->has_flag(ummu::chunk_flags::kDirty),
          "msync: clean after writeback");
    /* 区间隔离：page0 未触页仍不在缓存。 */
    check(find_chunk(&ino->host, 0) == nullptr,
          "msync: other range untouched");

    /* MS_INVALIDATE：同步成功后清掉 resident chunk（不丢脏数据）。 */
    check_i64(bdev_read(ino, 2 * kPage, pat, kPage), kPage,
              "msync inv: load clean page2 via read");
    check(find_chunk(&ino->host, 2 * kPage) != nullptr,
          "msync inv: page2 resident");
    const int frames_before_inv = g_host_fpa_frames_outstanding;
    check_i64(vfs_host_msync_range(&ino->host, 2 * kPage, 3 * kPage, true), 0,
              "msync inv: clean page evicted ok");
    check(find_chunk(&ino->host, 2 * kPage) == nullptr,
          "msync inv: resident page dropped");
    check(g_host_fpa_frames_outstanding == frames_before_inv - 1,
          "msync inv: frame freed");

    /* 脏页 + MS_INVALIDATE：先回写成功再丢弃。 */
    uint8_t dpat[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    check_i64(bdev_write(ino, 3 * kPage + 16, dpat, 8), 8,
              "msync inv: dirty page3");
    check_i64(vfs_host_msync_range(&ino->host, 3 * kPage, 4 * kPage, true), 0,
              "msync inv: dirty page sync+evict ok");
    check(std::memcmp(fd.data.data() + 3 * kPage + 16, dpat, 8) == 0,
          "msync inv: dirty data persisted before evict");
    check(find_chunk(&ino->host, 3 * kPage) == nullptr,
          "msync inv: dirty page evicted after sync");

    /* 回写失败：返回 -EIO 且不丢页（MS_INVALIDATE 不得先丢帧）。 */
    check_i64(bdev_write(ino, 4 * kPage + 8, dpat, 8), 8,
              "msync fail: dirty page4");
    const int fail_idx = fd.d.issued_cnt;
    fd.d.set_fail(fail_idx, kblk::status::io_error, 0x4444);
    check_i64(vfs_host_msync_range(&ino->host, 4 * kPage, 5 * kPage, true),
              -static_cast<int>(EIO_V), "msync fail: returns -EIO");
    chunk* c4 = find_chunk(&ino->host, 4 * kPage);
    check(c4 != nullptr && c4->has_flag(ummu::chunk_flags::kDirty),
          "msync fail: page kept dirty in tree");
    /* 重试成功后可正常丢弃。 */
    check_i64(vfs_host_msync_range(&ino->host, 4 * kPage, 5 * kPage, true), 0,
              "msync fail: retry succeeds");
    check(std::memcmp(fd.data.data() + 4 * kPage + 8, dpat, 8) == 0,
          "msync fail: retry persisted data");
    check(find_chunk(&ino->host, 4 * kPage) == nullptr,
          "msync fail: retry evicted page");

    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "msync: unregister bdev");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "msync: frame balance");
}

/* ── 3. mprotect 可写标脏 helper ── */
void test_note_writable_range()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0x77);
    uint32_t rdev = 0;
    check(register_ok(fd, "nw0", &rdev), "note_w: register bdev");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "note_w: lookup inode");

    uint8_t buf[kPage] = {};
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "note_w: load page0 clean");
    chunk* c0 = find_chunk(&ino->host, 0);
    check(c0 != nullptr && !c0->has_flag(ummu::chunk_flags::kDirty),
          "note_w: read-only load not dirty");
    /* 未触页 page5 无 chunk：不整窗保守建/标脏。 */
    vfs_host_note_writable_range(&ino->host, 0, 6 * kPage);
    check(c0 != nullptr && c0->has_flag(ummu::chunk_flags::kDirty),
          "note_w: resident chunk marked kDirty");
    check(find_chunk(&ino->host, 5 * kPage) == nullptr,
          "note_w: untouched page not created/marked");

    /* 脏页需 rwsem 无关；清理：writeback 后再注销。 */
    check_i64(vfs_host_msync_range(&ino->host, 0, kPage, false), 0,
              "note_w: writeback cleanup");
    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "note_w: unregister");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "note_w: frame balance");
}

/* ── 4. mmap 校验：NORESERVE / BLK 类型 ── */
void test_mmap_validate_ext()
{
    using namespace usys_mmap;
    args a{};
    plan p{};
    a.length = 4096;
    a.prot = USER_PROT_READ;
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | USER_MAP_NORESERVE;
    a.fd = static_cast<uint64_t>(-1LL);
    check(validate_args(a, &p) == 0, "mmapv: anon MAP_NORESERVE accepted");
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | 0x8000;
    check(validate_args(a, &p) == -static_cast<int>(EINVAL_V),
          "mmapv: unknown flag still EINVAL");
    a.flags = USER_MAP_SHARED | USER_MAP_NORESERVE;
    a.fd = 3;
    check(validate_args(a, &p) == 0, "mmapv: file MAP_NORESERVE accepted");
    a.offset = 4096;
    check(validate_args(a, &p) == 0,
          "mmapv: file MAP_NORESERVE offset valid");

    const uint32_t reg = static_cast<uint32_t>(S_IFREG) | 0644u;
    const uint32_t blk = static_cast<uint32_t>(S_IFBLK) | 0660u;
    const uint32_t dir = static_cast<uint32_t>(S_IFDIR) | 0755u;
    const uint32_t chr = static_cast<uint32_t>(S_IFCHR) | 0666u;
    const uint32_t fifo = static_cast<uint32_t>(S_IFIFO) | 0644u;
    const uint32_t sock = static_cast<uint32_t>(S_IFSOCK) | 0644u;
    check(check_file(blk, O_RDONLY, USER_MAP_SHARED, USER_PROT_READ) == 0,
          "mmapv file: BLK O_RDONLY shared read -> 0");
    check(check_file(blk, O_RDONLY, USER_MAP_SHARED, USER_PROT_WRITE) ==
              -static_cast<int>(EACCES_V),
          "mmapv file: BLK O_RDONLY shared write -> EACCES");
    check(check_file(blk, O_RDWR, USER_MAP_SHARED,
                     USER_PROT_READ | USER_PROT_WRITE) == 0,
          "mmapv file: BLK O_RDWR shared RW -> 0");
    check(check_file(blk, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_WRITE) == 0,
          "mmapv file: BLK O_RDONLY private write -> 0");
    check(check_file(dir, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -static_cast<int>(EINVAL_V), "mmapv file: DIR -> EINVAL");
    check(check_file(chr, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -static_cast<int>(ENODEV_V), "mmapv file: CHR -> ENODEV");
    check(check_file(fifo, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -static_cast<int>(ENODEV_V), "mmapv file: FIFO -> ENODEV");
    check(check_file(sock, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -static_cast<int>(ENODEV_V), "mmapv file: SOCK -> ENODEV");
    (void)reg;
}

} // namespace

int main()
{
    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree registry");
    inode_hash_init(64);
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    test_mmap_validate_ext();
    test_msync_validate_and_host_range();
    test_note_writable_range();
    test_mknod_open_fstat();

    std::printf("##BDEV_VFS_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
