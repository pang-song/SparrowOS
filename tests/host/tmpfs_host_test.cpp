// tmpfs_host_test.cpp — tmpfs（0.2.0 / M2-1）宿主验收
//
// 被测：../fs/tmpfs/{super,inode,dir}.cpp + ../include/fs/tmpfs/*.h
//       + ../vfs/{object,dcache,inode_hash,view,mount}.cpp（同一份源码）。
//
// 覆盖（对应 WBS M2-1 的验收口径）：
//   1) mount 参数必须显式：nullptr / max_pages==0 / max_inodes==0 → -EINVAL；
//   2) 根挂载成功：view->root == mount、magic / s_max_name_len / s_fs_info 计数；
//   3) 根 inode：ino=1、DIR|0755、nlink=2、kind==dir、身份表命中；
//   4) 目录真相：两次 add 的 d_off 从 3 起、nr_entries / i_size、by_off 顺序；
//   5) find 命中/未命中、重复 add → -EEXIST、名字超 255B → -ENAMETOOLONG；
//   6) del：计数回落、目标 inode 引用回落；
//   7) umount 后两张全局表归零（dcache / inode_hash 都不留本 sb 的条目）；
//   8) view 释放。
//
// 失败打 `##TMPFS_UNIT_FAIL## <label>`；全过打 `##TMPFS_UNIT_PASS##` 并退出 0。
#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_dir.h"
#include "fs/tmpfs/tmpfs_pages.h"
#include "vfs/vfs.h"
#include "vfs/private_file.h"
#include "vfs/namespace.h"
#include "vfs/readdir.h"
#include "vfs/cwd.h"
#include "memory/FreePagesAllocator.h"
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"
#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "abi/usercall_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

/* WP 9C-V：观测未锁 walker 是否确实取得 s_vfs_lock(shared) 的宿主计数
 * （仅测试桩里累加，不参与语义）。 */
static std::atomic<uint64_t> g_krw_shared_acqs{0};

/* ── M2-3b：krwlock 的宿主实现 ──
 * open.cpp 要取 `sb->s_vfs_lock` 与 `ino->i_rwsem`（krwlock），而宿主编译
 * 不链 scheduler/sleep_sync.cpp（它依赖 task/wait_queue/panic 世界）。
 * 这里按「宿主桩」惯例给 krwlock 的四个入口配 std::shared_mutex 语义：
 * krwlock 对象本身不带状态（成员都是按值的小字段），所以用 `this` 作键的
 * 旁表存锁体；对象销毁时旁表条目留着（测试进程生命周期内总量有界）。
 * 与 rfs_lock_host.cpp 的定位一致：宿主单测跑的就是真实读写锁语义。 */
namespace {

std::mutex g_rw_registry_lock;
std::unordered_map<const krwlock*, std::shared_mutex*> g_rw_registry;

std::shared_mutex& rw_of(const krwlock* k)
{
    std::lock_guard<std::mutex> g(g_rw_registry_lock);
    auto it = g_rw_registry.find(k);
    if (it != g_rw_registry.end()) return *it->second;
    auto* m = new std::shared_mutex();
    g_rw_registry.emplace(k, m);
    return *m;
}

} // namespace

void krwlock::lock_shared()
{
    rw_of(this).lock_shared();
    g_krw_shared_acqs.fetch_add(1, std::memory_order_relaxed);
}
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }

/* ── M2-2b：页数据面的 4 个 OS 钩子（宿主桩）──
 * pages.cpp 只依赖这 4 个符号；宿主不链 pages_kernel.cpp。
 * 帧 = malloc(4096)，paddr 就是指针值；g_frames_outstanding 用于泄漏断言。 */
static int g_frames_outstanding = 0;
static int g_tmpfs_frame_free_calls = 0;

extern "C" uint64_t tmpfs_frame_alloc()
{
    void* p = std::malloc(4096);
    if (!p) return 0;
    ++g_frames_outstanding;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}

extern "C" void tmpfs_frame_free(uint64_t paddr)
{
    if (paddr == 0) return;
    std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(paddr)));
    --g_frames_outstanding;
    ++g_tmpfs_frame_free_calls;
}

extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}

extern "C" uint64_t tmpfs_time_us()
{
    return 1234567;   /* 固定时基：1.234567 s，便于断言秒字段 == 1 */
}

/* 0.2.3 阶段 4：本测试不链 swap.cpp；提供弱桥接的强定义观测 SWAPPED 还槽。 */
static int g_p4_slot_release_calls = 0;
static uint8_t g_p4_slot_release_area = 0xFF;
static uint8_t g_p4_slot_release_order = 0xFF;
static uint64_t g_p4_slot_release_slot = 0;
static int g_p4_slot_release_fail_rc = 0;

extern "C" int swap_engine_release_slot_for_area(uint8_t area_id, uint8_t order,
                                                 uint64_t base_slot)
{
    ++g_p4_slot_release_calls;
    g_p4_slot_release_area = area_id;
    g_p4_slot_release_order = order;
    g_p4_slot_release_slot = base_slot;
    if (g_p4_slot_release_fail_rc != 0) return g_p4_slot_release_fail_rc;
    return 0;
}

/* host_inode_stubs.cpp 提供的假 AddressSpace / 调用计数（0.2.2 第一阶段）。 */
extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern uint64_t host_fake_as_pte_count();
extern uint64_t g_host_fake_as_disable_calls;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern uint64_t g_host_fake_as_enable_pages;
extern uint64_t g_host_fake_as_protect_calls;
extern uint64_t g_host_fake_as_protect_pages;
extern bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out);
extern void (*g_host_fake_as_disable_hook)(uint64_t vpn, uint64_t npages);

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##TMPFS_UNIT_FAIL## %s\n", what);
    }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##TMPFS_UNIT_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

static int e(int64_t v) { return -static_cast<int>(v); }

static ummu_interval_t* create_interval(uint64_t vbase, uint64_t npages,
                                        pgaccess prot)
{
    ummu_interval_t* iv = nullptr;
    if (ummu_interval_create(vbase, npages, prot, &iv) != 0) return nullptr;
    return iv;
}

static ummu_interval_t* split_interval(ummu_interval_t* iv, uint64_t x)
{
    ummu_interval_t* right = nullptr;
    if (ummu_interval_split(iv, x, &right) != 0) return nullptr;
    return right;
}

static content_host_t* pf_create(inode_t* src, uint64_t so, uint64_t fb,
                                 uint64_t wb, private_file_mode_t mode,
                                 int* out_rc)
{
    content_host_t* h = nullptr;
    const int rc = vfs_private_file_create(src, {so, fb, wb}, mode, &h);
    if (out_rc) *out_rc = rc;
    return h;
}

static chunk* host_load(content_host_t* h, uint64_t off, int* out_rc)
{
    chunk* c = nullptr;
    const int rc = h->ops->chunk_load_or_found(h, off, &c);
    if (out_rc) *out_rc = rc;
    return c;
}

/* ══════════════════════════════════════════════════════════════════════════
 * M2-3a：路径解析（vfs_path_walk / vfs_path_parent）宿主验收
 *
 * 用真实 tmpfs 后端：mount → vfs_path_parent 拆父/名 → 后端 mkdir/create 造
 * /a、/a/b、/a/f → 名字载体 d_add 进 dcache（模拟 VFS create 的「后端先、
 * 缓存后」顺序）→ 逐条打状态机 → 删干净 → umount，两表归零。
 * ══════════════════════════════════════════════════════════════════════════ */

static int walk_mknode(vfs_view_t* view, const char* path, bool dir,
                       inode_t** out_inode)
{
    if (out_inode) *out_inode = nullptr;

    vfs_parent_result par{};
    int ret = vfs_path_parent(view, {nullptr, path}, &par);
    if (ret != 0) return ret;

    dentry_t* d = vfs_dentry_alloc(par.parent.dentry->d_sb, par.parent.dentry,
                                   par.name, par.name_len);
    if (!d) {
        path_put(par.parent);
        return e(ENOMEM_V);
    }

    const inode_ops* iop = tmpfs_inode_ops();
    inode_t* ino = nullptr;
    ret = dir ? iop->mkdir(par.parent.dentry->d_inode, d, 0755, &ino)
              : iop->create(par.parent.dentry->d_inode, d, 0644, &ino);
    if (ret == 0) {
        d_add(d, ino);        /* 正项：inode 所有权转交 dentry */
        dput(d);              /* 归零 → 进 LRU；缓存继续持有对象 */
        *out_inode = ino;     /* 后端返回的那一个引用交给调用者 */
    } else {
        dput(d);
    }
    path_put(par.parent);
    return ret;
}

static void test_path_walk()
{
    const int E_INVAL     = e(EINVAL_V);
    const int E_NOENT     = e(ENOENT_V);
    const int E_NOTDIR    = e(ENOTDIR_V);
    const int E_NTOOLONG  = e(ENAMETOOLONG_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "walk: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "walk: mount /");
    if (!mnt) {
        vfs_view_put(view);
        return;
    }

    superblock_t* sb     = mnt->mnt_sb;
    dentry_t*     root_d = sb->s_root;
    inode_t*      root   = root_d->d_inode;
    const inode_ops* iop = tmpfs_inode_ops();

    // ── 建树：/a、/a/b、/a/f ──
    inode_t* a = nullptr;
    inode_t* b = nullptr;
    inode_t* f = nullptr;
    check(walk_mknode(view, "/a", true, &a) == 0, "walk: mkdir /a");
    check(walk_mknode(view, "/a/b", true, &b) == 0, "walk: mkdir /a/b");
    check(walk_mknode(view, "/a/f", false, &f) == 0, "walk: create /a/f");
    if (!a || !b || !f) {
        std::printf("##TMPFS_UNIT_FAIL## walk: tree build failed\n");
        vfs_view_put(view);
        return;
    }
    check_u64(a->i_ino, 2, "walk: a i_ino == 2");
    check_u64(b->i_ino, 3, "walk: b i_ino == 3");
    check_u64(f->i_ino, 4, "walk: f i_ino == 4");

    path_t base{ mnt, root_d };   /* 相对路径的起点：view 根（不持引用） */

    // ── 2. "/"：mnt + mnt_root ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/"}, 0, &p) == 0, "walk: / -> 0");
        check(p.mnt == mnt, "walk: / mnt == view->root");
        check(p.dentry == root_d, "walk: / dentry == mnt_root");
        path_put(p);
    }

    // ── 3. 绝对 "/a/b" ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/b"}, 0, &p) == 0, "walk: /a/b -> 0");
        check(p.dentry != nullptr && p.dentry->d_inode != nullptr,
              "walk: /a/b positive");
        check(p.dentry && p.dentry->d_inode && p.dentry->d_inode->i_ino == 3,
              "walk: /a/b i_ino == mkdir b");
        path_put(p);
    }

    // ── 4. 相对 "a/f"（base = 根）──
    {
        path_t p{};
        check(vfs_path_walk(view, {&base, "a/f"}, 0, &p) == 0, "walk: rel a/f -> 0");
        check(p.dentry && p.dentry->d_inode == f, "walk: rel a/f hits file f");
        check(p.mnt == mnt, "walk: rel a/f keeps mount");
        path_put(p);
    }

    // ── 5. "." / ".." ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/./../a/b"}, 0, &p) == 0,
              "walk: /a/./../a/b -> 0");
        check(p.dentry && p.dentry->d_inode == b, "walk: dot/dotdot normalized to b");
        path_put(p);

        check(vfs_path_walk(view, {nullptr, "/.."}, 0, &p) == 0, "walk: /.. -> 0");
        check(p.dentry == root_d, "walk: /.. stays at view root");
        path_put(p);

        check(vfs_path_walk(view, {&base, "a/.."}, 0, &p) == 0, "walk: rel a/.. -> 0");
        check(p.dentry == root_d, "walk: rel a/.. back to root");
        path_put(p);
    }

    // ── 6. 连续斜杠折叠 ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "//a///b"}, 0, &p) == 0,
              "walk: //a///b -> 0");
        check(p.dentry && p.dentry->d_inode == b, "walk: //a///b hits b");
        path_put(p);
    }

    // ── 7. 尾斜杠：目录 OK；文件 -ENOTDIR ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/"}, 0, &p) == 0, "walk: /a/ -> 0");
        check(p.dentry && p.dentry->d_inode == a, "walk: /a/ hits dir a");
        path_put(p);

        check(vfs_path_walk(view, {nullptr, "/a/f/"}, 0, &p) == E_NOTDIR,
              "walk: /a/f/ -> -ENOTDIR");
    }

    // ── 8. 负项：ALLOW_NEGATIVE 返回负项；不带标志 -ENOENT ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/nope"}, VFS_WALK_ALLOW_NEGATIVE, &p)
                  == 0,
              "walk: ALLOW_NEGATIVE /a/nope -> 0");
        check(p.dentry != nullptr && p.dentry->d_inode == nullptr,
              "walk: /a/nope is negative (no inode)");
        check(p.dentry && (p.dentry->d_flags & DCACHE_NEGATIVE) != 0,
              "walk: /a/nope carries DCACHE_NEGATIVE");
        path_put(p);

        check(vfs_path_walk(view, {nullptr, "/a/nope"}, 0, &p) == E_NOENT,
              "walk: negative without flag -> -ENOENT");
    }

    // ── 9. VFS_WALK_DIRECTORY：文件 -> -ENOTDIR ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/f"}, VFS_WALK_DIRECTORY, &p)
                  == E_NOTDIR,
              "walk: DIRECTORY /a/f -> -ENOTDIR");
    }

    // ── 补充：中间段非目录 / 中间段不存在 ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/f/x"}, 0, &p) == E_NOTDIR,
              "walk: /a/f/x -> -ENOTDIR (f is REG)");
        check(vfs_path_walk(view, {nullptr, "/nope/x"}, 0, &p) == E_NOENT,
              "walk: /nope/x -> -ENOENT");
    }

    // ── 10. vfs_path_parent：父目录 + 名字分离 ──
    {
        vfs_parent_result pp{};

        check(vfs_path_parent(view, {nullptr, "/a/new"}, &pp) == 0,
              "parent: /a/new -> 0");
        check(pp.parent.dentry && pp.parent.dentry->d_inode == a,
              "parent: /a/new parent is /a");
        check(pp.name != nullptr && pp.name_len == 3 &&
                  pp.name[0] == 'n' && pp.name[1] == 'e' &&
                  pp.name[2] == 'w',
              "parent: /a/new name == \"new\"/3");
        path_put(pp.parent);

        check(vfs_path_parent(view, {&base, "new"}, &pp) == 0,
              "parent: rel new -> 0");
        check(pp.parent.dentry == root_d, "parent: rel new parent is root");
        check(pp.name && pp.name_len == 3, "parent: rel new name length 3");
        path_put(pp.parent);

        check(vfs_path_parent(view, {nullptr, "/"}, &pp) == E_INVAL,
              "parent: / -> -EINVAL");
        check(vfs_path_parent(view, {nullptr, "new/"}, &pp) == E_INVAL,
              "parent: trailing slash -> -EINVAL");
        check(vfs_path_parent(view, {nullptr, ""}, &pp) == E_INVAL,
              "parent: empty path -> -EINVAL");
    }

    // ── 11. 名字 256B（> tmpfs 255）──
    {
        char long_path[4 + TMPFS_MAX_NAME_LEN + 2];
        long_path[0] = '/';
        long_path[1] = 'a';
        long_path[2] = '/';
        for (uint32_t i = 0; i <= TMPFS_MAX_NAME_LEN; ++i) {
            long_path[3 + i] = 'x';
        }
        long_path[3 + TMPFS_MAX_NAME_LEN + 1] = '\0';

        path_t p{};
        check(vfs_path_walk(view, {nullptr, long_path}, 0, &p) == E_NTOOLONG,
              "walk: 256B name -> -ENAMETOOLONG");
    }

    // ── 12. 收尾：删 f / b / a，umount，两表归零 ──
    {
        dentry_t* d_f = vfs_dentry_alloc(sb, root_d, "f", 1);
        check(d_f != nullptr, "walk: carrier f");
        check(iop->unlink(a, d_f) == 0, "walk: unlink /a/f -> 0");
        dput(d_f);
        vfs_inode_put(f);
        f = nullptr;

        dentry_t* d_b = vfs_dentry_alloc(sb, root_d, "b", 1);
        check(d_b != nullptr, "walk: carrier b");
        check(iop->rmdir(a, d_b) == 0, "walk: rmdir /a/b -> 0");
        dput(d_b);
        vfs_inode_put(b);
        b = nullptr;

        dentry_t* d_a = vfs_dentry_alloc(sb, root_d, "a", 1);
        check(d_a != nullptr, "walk: carrier a");
        check(iop->rmdir(root, d_a) == 0, "walk: rmdir /a -> 0");
        dput(d_a);
        vfs_inode_put(a);
        a = nullptr;
    }

    root->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "walk: umount -> 0");
    check(view->root == nullptr, "walk: umount clears view.root");
    check(view->mounts.empty(), "walk: umount empties view.mounts");
    check_u64(g_dcache.nr_entries, 0, "walk: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "walk: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M2-3b：open / mkdir / unlink / rmdir + 读写助手（vfs_open / vfs_read /
 * vfs_write / vfs_lseek / vfs_fstat）
 *
 * 用真实 tmpfs 后端 + 私有 view（不碰主 view 的根）：mount → mkdir /a →
 * 逐条打 flags 状态机、O_TRUNC / O_APPEND 语义、fstat 字段、负项与删除。
 * 全部经 VFS 公共入口，不直接调后端 ops（那归 M2-2a 的用例）。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_open_ops()
{
    const int E_INVAL    = e(EINVAL_V);
    const int E_NOENT    = e(ENOENT_V);
    const int E_EXIST    = e(EEXIST_V);
    const int E_ISDIR    = e(EISDIR_V);
    const int E_NOTDIR   = e(ENOTDIR_V);
    const int E_NOTSUPP  = e(EOPNOTSUPP_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "open: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "open: mount /");
    if (!mnt) {
        vfs_view_put(view);
        return;
    }

    superblock_t*     sb   = mnt->mnt_sb;
    tmpfs_sb_info_t*  info = sb->s_fs_info;

    // ── 1. O_CREAT 建 /a/f，写 / seek / 读回 / fstat ──
    check(vfs_mkdir(view, nullptr, "/a", 0755) == 0, "open: mkdir /a");
    check(vfs_mkdir(view, nullptr, "/a", 0755) == E_EXIST,
          "open: mkdir /a again -> -EEXIST");

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/a/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "open: O_CREAT|O_RDWR /a/f -> 0");
    check(f != nullptr, "open: returns file");
    if (!f) {
        std::printf("##TMPFS_UNIT_FAIL## open: create /a/f returned null\n");
        vfs_view_put(view);
        return;
    }
    check(SPARROW_S_ISREG(f->f_inode->i_mode), "open: /a/f is REG");
    check_u64(f->f_pos, 0, "open: fresh file f_pos == 0");

    check(vfs_write(f, "hello", 5) == 5, "open: write 5 -> 5");
    check(vfs_lseek(f, 0, SEEK_SET) == 0, "open: lseek SET 0 -> 0");

    char buf[8] = {};
    check(vfs_read(f, buf, 5) == 5, "open: read 5 -> 5");
    check(std::memcmp(buf, "hello", 5) == 0, "open: read back \"hello\"");
    check_u64(f->f_pos, 5, "open: read advanced f_pos to 5");

    sparrow_stat st{};
    check(vfs_fstat(f, &st) == 0, "open: fstat -> 0");
    check_u64(st.st_size, 5, "open: fstat size == 5");
    check(SPARROW_S_ISREG(st.st_mode), "open: fstat S_ISREG");
    check_u64(st.st_blocks, 8, "open: fstat blocks == 8 (one 4K page)");
    check_u64(st.st_blksize, 4096, "open: fstat blksize == 4096");
    check_u64(st.st_ino, f->f_inode->i_ino, "open: fstat st_ino == inode");
    check_u64(st.st_dev, sb->s_dev, "open: fstat st_dev == sb->s_dev");
    check_u64(st.st_nlink, 1, "open: fstat nlink == 1");

    // ── 2. 再打开同一路径：无 CREATE 成功；O_EXCL|O_CREAT -> -EEXIST ──
    file_t* f2 = nullptr;
    check(vfs_open(view, {nullptr, "/a/f"}, {O_RDWR, 0}, &f2) == 0,
          "open: reopen O_RDWR -> 0");
    if (f2) vfs_file_put(f2);

    file_t* fex = reinterpret_cast<file_t*>(0x1);
    check(vfs_open(view, {nullptr, "/a/f"}, {O_CREAT | O_EXCL | O_RDWR, 0644}, &fex)
              == E_EXIST,
          "open: O_CREAT|O_EXCL existing -> -EEXIST");
    check(fex == nullptr, "open: EEXIST clears *out");

    // ── 3. 类型错配：O_DIRECTORY 打文件 / O_RDWR 打目录 / 目录 O_RDONLY ──
    {
        file_t* t = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/a/f"}, {O_RDONLY | O_DIRECTORY, 0}, &t)
                  == E_NOTDIR,
              "open: O_DIRECTORY on file -> -ENOTDIR");
        check(t == nullptr, "open: ENOTDIR clears *out");

        check(vfs_open(view, {nullptr, "/a"}, {O_RDWR, 0}, &t) == E_ISDIR,
              "open: dir with O_RDWR -> -EISDIR");
        check(vfs_open(view, {nullptr, "/a"}, {O_RDONLY | O_TRUNC, 0}, &t) == E_ISDIR,
              "open: dir with O_TRUNC -> -EISDIR");

        file_t* dirf = nullptr;
        check(vfs_open(view, {nullptr, "/a"}, {O_RDONLY | O_DIRECTORY, 0}, &dirf) == 0,
              "open: dir O_RDONLY|O_DIRECTORY -> 0");
        if (dirf) {
            check(SPARROW_S_ISDIR(dirf->f_inode->i_mode), "open: dir file inode is DIR");
            check(vfs_read(dirf, buf, 8) == E_ISDIR, "open: read dir -> -EISDIR");
            vfs_file_put(dirf);
        }
    }

    // ── 4. O_TRUNC：size 归 0，读回 0 ──
    file_t* ftr = nullptr;
    check(vfs_open(view, {nullptr, "/a/f"}, {O_RDWR | O_TRUNC, 0}, &ftr) == 0,
          "open: O_TRUNC -> 0");
    if (ftr) {
        sparrow_stat st2{};
        check(vfs_fstat(ftr, &st2) == 0, "open: fstat after trunc -> 0");
        check_u64(st2.st_size, 0, "open: O_TRUNC size == 0");
        check(vfs_read(ftr, buf, 8) == 0, "open: read after trunc -> 0 (EOF)");
        vfs_file_put(ftr);
    }
    check(vfs_open(view, {nullptr, "/a/f"}, {O_RDONLY | O_TRUNC, 0}, &ftr) == E_INVAL,
          "open: O_RDONLY|O_TRUNC -> -EINVAL");

    // ── 5. O_APPEND：两次写都落在末尾 ──
    {
        file_t* fa = nullptr;
        check(vfs_open(view, {nullptr, "/a/f"}, {O_WRONLY | O_APPEND, 0}, &fa) == 0,
              "open: O_WRONLY|O_APPEND -> 0");
        if (fa) {
            check(vfs_write(fa, "ab", 2) == 2, "open: append write 1 -> 2");
            check(vfs_write(fa, "cd", 2) == 2, "open: append write 2 -> 2");
            check_u64(fa->f_pos, 4, "open: append leaves f_pos at end");
            vfs_file_put(fa);
        }
        // 用第一个 fd 读回拼接结果
        check(vfs_lseek(f, 0, SEEK_SET) == 0, "open: append readback lseek 0");
        char ab[8] = {};
        check(vfs_read(f, ab, 8) == 4, "open: append readback -> 4");
        check(std::memcmp(ab, "abcd", 4) == 0, "open: append bytes \"abcd\"");
    }

    // ── 6. 非法 flags -> -EOPNOTSUPP ──
    {
        file_t* t = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/a/f"}, {O_TMPFILE, 0}, &t) == E_NOTSUPP,
              "open: O_TMPFILE -> -EOPNOTSUPP");
        check(vfs_open(view, {nullptr, "/a/f"}, {O_RDONLY | O_DIRECT, 0}, &t) == E_NOTSUPP,
              "open: O_DIRECT -> -EOPNOTSUPP");
        check(vfs_open(view, {nullptr, "/a/f"}, {O_PATH, 0}, &t) == E_NOTSUPP,
              "open: O_PATH -> -EOPNOTSUPP");
        check(t == nullptr, "open: bad flags leave *out null");
    }

    // ── 7. mkdir / rmdir / unlink 的类型与名字规则 ──
    check(vfs_mkdir(view, nullptr, "/d", 0755) == 0, "open: mkdir /d");
    check(vfs_mkdir(view, nullptr, "/d", 0755) == E_EXIST,
          "open: mkdir /d again -> -EEXIST");
    check(vfs_mkdir(view, nullptr, "/d/.", 0755) == E_INVAL,
          "open: mkdir \"d/.\" -> -EINVAL");
    check(vfs_mkdir(view, nullptr, "/d/..", 0755) == E_INVAL,
          "open: mkdir \"d/..\" -> -EINVAL");
    check(vfs_unlink(view, nullptr, "/d") == E_ISDIR, "open: unlink dir -> -EISDIR");
    check(vfs_rmdir(view, nullptr, "/a/f") == E_NOTDIR, "open: rmdir file -> -ENOTDIR");
    check(vfs_rmdir(view, nullptr, "/d") == 0, "open: rmdir /d -> 0");
    check(vfs_rmdir(view, nullptr, "/d") == E_NOENT, "open: rmdir gone -> -ENOENT");

    // ── 8. unlink → 打开失败；负项留在 dcache ──
    {
        check(vfs_unlink(view, nullptr, "/a/f") == 0, "open: unlink /a/f -> 0");

        file_t* g = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/a/f"}, {O_RDWR, 0}, &g) == E_NOENT,
              "open: open after unlink -> -ENOENT");
        check(g == nullptr, "open: ENOENT clears *out");

        path_t pa{};
        check(vfs_path_walk(view, {nullptr, "/a"}, 0, &pa) == 0, "open: walk /a");
        if (pa.dentry) {
            dentry_t* neg = d_lookup(sb, pa.dentry, "f", 1);
            check(neg != nullptr, "open: negative dentry stays in dcache");
            check(neg && neg->d_inode == nullptr && (neg->d_flags & DCACHE_NEGATIVE),
                  "open: cached dentry is negative");
            if (neg) dput(neg);
        }
        path_put(pa);
    }

    // ── 9. EOF / lseek 边界 ──
    {
        check(vfs_lseek(f, 0, SEEK_END) == 4, "open: lseek END -> 4");
        check(vfs_read(f, buf, 8) == 0, "open: read at EOF -> 0");
        check(vfs_lseek(f, -1, SEEK_SET) == E_INVAL, "open: lseek NEG -> -EINVAL");
        check(vfs_lseek(f, -10, SEEK_CUR) == E_INVAL, "open: lseek below 0 -> -EINVAL");
        check(vfs_lseek(f, 0, 99) == E_INVAL, "open: bad whence -> -EINVAL");
        check(vfs_lseek(f, -2, SEEK_END) == 2, "open: lseek END-2 -> 2");
        check(vfs_lseek(f, 1000000, SEEK_SET) == 1000000,
              "open: lseek past EOF allowed");
    }

    // ── 10. 收尾：删空目录、放 fd、umount、计数归零 ──
    vfs_file_put(f);
    check(vfs_rmdir(view, nullptr, "/a") == 0, "open: rmdir /a -> 0");

    check_u64(info->nr_inodes, 1, "open: only root inode left");
    check_u64(info->nr_pages, 0, "open: all pages released");
    check(g_frames_outstanding == 0, "open: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "open: umount -> 0");
    check(view->root == nullptr, "open: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "open: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "open: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M2-4a：子挂载 / umount 子挂载（vfs_mount 非根路径 + 跨挂载解析）
 *
 * 用两个「手工造的裸 sb」验证 mount 关系的建立与拆除：sb2 挂 /m、跨挂载
 * 解析命中 m2、在已挂载点上再挂 → -EBUSY、/m/f 经子挂载读写、umount 后 /m
 * 恢复普通目录；最后卸根挂载，两张全局表归零。
 *
 * 不直接调 vfs_mount_tmpfs 造 sb2：那条路径是「建 sb + vfs_mount」的封装，
 * 这里要单测 vfs_mount 的子挂载分支，所以复用 super.cpp 同款构造步骤
 * （vfs_sb_alloc + 根 inode/dentry + s_root）把 sb 先摆好。
 * ══════════════════════════════════════════════════════════════════════════ */

/* 造一个「已就绪、尚未挂进任何 view」的 tmpfs sb（与 fs/tmpfs/super.cpp 同款）。 */
static superblock_t* make_bare_tmpfs_sb(uint64_t max_pages, uint64_t max_inodes)
{
    tmpfs_sb_info_t* info = new tmpfs_sb_info_t{};
    if (!info) return nullptr;
    info->ino_next   = 2;
    info->max_pages  = max_pages;
    info->max_inodes = max_inodes;

    superblock_t* sb =
        vfs_sb_alloc(tmpfs_super_ops(), TMPFS_MAGIC, TMPFS_MAX_NAME_LEN);
    if (!sb) {
        delete info;
        return nullptr;
    }
    sb->s_fs_info = info;          /* 释放归 tmpfs_put_super（vfs_sb_free 调用） */

    inode_t* root_ino = vfs_inode_alloc(sb);
    if (!root_ino) {
        vfs_sb_free(sb);
        return nullptr;
    }
    root_ino->i_ino   = 1;
    root_ino->i_mode  = static_cast<uint32_t>(S_IFDIR) | 0755u;
    root_ino->i_nlink = 2;
    root_ino->i_op    = tmpfs_inode_ops();
    root_ino->i_fop   = tmpfs_file_ops();
    if (tmpfs_inode_init_dir(root_ino) != 0) {
        root_ino->i_nlink = 0;
        vfs_inode_put(root_ino);
        vfs_sb_free(sb);
        return nullptr;
    }
    inode_hash_add(root_ino);
    info->nr_inodes = 1;

    dentry_t* root = vfs_dentry_alloc(sb, nullptr, "/", 1);
    if (!root) {
        root_ino->i_nlink = 0;
        vfs_inode_put(root_ino);
        vfs_sb_free(sb);
        return nullptr;
    }
    d_add(root, root_ino);         /* inode 引用所有权转交 dentry */
    sb->s_root = root;             /* sb 的钉引用 */
    return sb;
}

/* 放弃一个没挂上的裸 sb：与 super.cpp 失败回滚同序（根 dentry → 身份表 → sb）。 */
static void discard_bare_tmpfs_sb(superblock_t* sb)
{
    if (!sb) return;
    dentry_t* root = sb->s_root;
    sb->s_root = nullptr;
    inode_t* root_ino = root ? root->d_inode : nullptr;
    if (root_ino) root_ino->i_nlink = 0;
    if (root) dput(root);          /* count 1→0：摘链、vfs_inode_put、free */
    inode_hash_drain_sb(sb);
    vfs_sb_free(sb);
}

static void test_submount()
{
    const int E_INVAL  = e(EINVAL_V);
    const int E_NOTDIR = e(ENOTDIR_V);
    const int E_BUSY   = e(EBUSY_V);
    const int E_NOENT  = e(ENOENT_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "sub: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "sub: mount /");
    if (!root) {
        vfs_view_put(view);
        return;
    }

    // ── 1. /m 普通目录，记下它的 ino 供后面比对 ──
    check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "sub: mkdir /m");
    uint64_t m_ino = 0;
    {
        path_t pm{};
        check(vfs_path_walk(view, {nullptr, "/m"}, VFS_WALK_DIRECTORY, &pm) == 0,
              "sub: walk /m before mount");
        m_ino = (pm.dentry && pm.dentry->d_inode) ? pm.dentry->d_inode->i_ino : 0;
        check_u64(m_ino, 2, "sub: /m ino == 2");
        path_put(pm);
    }

    // ── 2. 子挂载：mnt_parent / mnt_mountpoint / 三个计数 ──
    superblock_t* sb2 = make_bare_tmpfs_sb(1024, 256);
    check(sb2 != nullptr, "sub: bare sb2");
    if (!sb2) {
        vfs_rmdir(view, nullptr, "/m");
        root->mnt_sb->s_root->d_inode->i_nlink = 0;
        vfs_umount(view, root);
        vfs_view_put(view);
        return;
    }

    vfsmount_t* m2 = nullptr;
    check(vfs_mount(view, "/m", sb2, &m2) == 0, "sub: mount /m -> 0");
    if (!m2) {
        discard_bare_tmpfs_sb(sb2);
        vfs_view_put(view);
        return;
    }
    check(m2->mnt_parent == root, "sub: m2.mnt_parent == view root mount");
    check(m2->mnt_mountpoint != nullptr, "sub: m2 has mountpoint dentry");
    check_u64(m2->mnt_mountpoint ? m2->mnt_mountpoint->d_inode->i_ino : 0, m_ino,
              "sub: m2.mnt_mountpoint ino == /m ino");
    check_u64(m2->mnt_mountpoint->d_mount_count, 1, "sub: d_mount_count == 1");
    check_u64(sb2->s_mount_count, 1, "sub: sb2.s_mount_count == 1");
    check_u64(view->mounts.size(), 2, "sub: view.mounts.size() == 2");
    check(view->root == root, "sub: subtree mount leaves view.root alone");

    // ── 3. 跨挂载解析：/m 落在 m2 的根上 ──
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/m"}, VFS_WALK_DIRECTORY, &p) == 0,
              "sub: walk /m crosses mount");
        check(p.mnt == m2, "sub: /m resolves into m2");
        check(p.dentry == m2->mnt_root, "sub: /m dentry == m2.mnt_root");
        path_put(p);
    }

    // ── 4. 已挂载点上再挂 → -EBUSY（不消费 sb3 引用）──
    {
        superblock_t* sb3 = make_bare_tmpfs_sb(64, 16);
        check(sb3 != nullptr, "sub: bare sb3");
        if (sb3) {
            vfsmount_t* bad = reinterpret_cast<vfsmount_t*>(0x1);
            check(vfs_mount(view, "/m", sb3, &bad) == E_BUSY,
                  "sub: remount /m -> -EBUSY");
            check(bad == nullptr, "sub: EBUSY clears *out");
            check_u64(sb3->s_mount_count, 0, "sub: EBUSY takes no sb ref");
            discard_bare_tmpfs_sb(sb3);
        }
        check_u64(view->mounts.size(), 2, "sub: EBUSY keeps mounts.size() == 2");
    }

    // ── 5. 子挂载内建文件：/m/f 写后读回（跨挂载 lookup 正常）──
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/m/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "sub: create /m/f via submount");
        if (f) {
            check(vfs_write(f, "sub", 3) == 3, "sub: write /m/f");
            check(f->f_inode->i_sb == sb2, "sub: /m/f belongs to sb2");
            vfs_file_put(f);

            file_t* rf = nullptr;
            check(vfs_open(view, {nullptr, "/m/f"}, {O_RDONLY, 0}, &rf) == 0,
                  "sub: reopen /m/f");
            if (rf) {
                char buf[4] = {};
                check(vfs_read(rf, buf, 3) == 3, "sub: read /m/f");
                check(std::memcmp(buf, "sub", 3) == 0, "sub: /m/f content matches");
                vfs_file_put(rf);
            }
            check(vfs_unlink(view, nullptr, "/m/f") == 0, "sub: unlink /m/f");
        }
    }

    // ── 6. umount 子挂载：/m 恢复普通目录 ──
    sb2->s_root->d_inode->i_nlink = 0;     /* 子 sb 的根 inode 走销毁路径 */
    check(vfs_umount(view, m2) == 0, "sub: umount /m -> 0");
    check_u64(view->mounts.size(), 1, "sub: umount leaves mounts.size() == 1");
    check(view->root == root, "sub: umount leaves view.root");
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/m"}, VFS_WALK_DIRECTORY, &p) == 0,
              "sub: walk /m after umount");
        check(p.mnt == view->root, "sub: /m resolves in root mount again");
        check_u64(p.dentry ? p.dentry->d_mount_count : 1, 0,
                  "sub: /m d_mount_count back to 0");
        path_put(p);
    }

    // ── 7. 错误码：非绝对路径 / 挂到普通文件 / 不存在的挂载点 ──
    {
        superblock_t* sb4 = make_bare_tmpfs_sb(64, 16);
        check(sb4 != nullptr, "sub: bare sb4");
        if (sb4) {
            vfsmount_t* bad = nullptr;
            check(vfs_mount(view, "m", sb4, &bad) == E_INVAL,
                  "sub: relative mountpoint -> -EINVAL");
            check(bad == nullptr, "sub: relative path clears *out");

            file_t* nf = nullptr;
            check(vfs_open(view, {nullptr, "/plain"}, {O_CREAT | O_RDWR, 0644}, &nf)
                      == 0,
                  "sub: create /plain");
            if (nf) vfs_file_put(nf);
            bad = reinterpret_cast<vfsmount_t*>(0x1);
            check(vfs_mount(view, "/plain", sb4, &bad) == E_NOTDIR,
                  "sub: mount on regular file -> -ENOTDIR");
            check(bad == nullptr, "sub: ENOTDIR clears *out");

            bad = reinterpret_cast<vfsmount_t*>(0x1);
            check(vfs_mount(view, "/nope", sb4, &bad) == E_NOENT,
                  "sub: missing mountpoint -> -ENOENT");
            check(bad == nullptr, "sub: ENOENT clears *out");
            check_u64(sb4->s_mount_count, 0,
                      "sub: rejected sub mounts take no sb ref");

            check(vfs_unlink(view, nullptr, "/plain") == 0, "sub: unlink /plain");
            discard_bare_tmpfs_sb(sb4);
        }
    }

    // ── 8. 卸根挂载：两表归零 ──
    check(vfs_rmdir(view, nullptr, "/m") == 0, "sub: rmdir /m");
    root->mnt_sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "sub: umount / -> 0");
    check(view->root == nullptr, "sub: umount / clears view.root");
    check(view->mounts.empty(), "sub: umount / empties view.mounts");
    check_u64(g_dcache.nr_entries, 0, "sub: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "sub: g_inode_hash.nr_inodes == 0");
    check(g_frames_outstanding == 0, "sub: no frame leak");

    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M4-1：mkdir / rmdir 语义（命名空间，含负向与挂载点保护）
 *
 * 覆盖 §5.2「mkdir / rmdir」：
 *   · 建/删往返；重复 mkdir → -EEXIST；名字 "." / ".." → -EINVAL；
 *   · 父不是目录（普通文件下 mkdir）→ -ENOTDIR；文件 rmdir → -ENOTDIR；
 *   · 非空目录 rmdir → -ENOTEMPTY；目录 i_nlink = 2 + 直属子目录数；
 *   · 挂载点上 rmdir → -EBUSY；umount 后同一路径 rmdir 成功；
 *   · 不存在 → -ENOENT（删两次）。
 *
 * 挂载点 EBUSY 是 M4-1 之前缺的那一块：VFS 的 remove_locked 必须从**父目录
 * 一侧**取挂载点 dentry 的 d_mount_count（终局 walk 会跨进子挂载）。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_mkdir_rmdir()
{
    const int E_INVAL    = e(EINVAL_V);
    const int E_NOENT    = e(ENOENT_V);
    const int E_EXIST    = e(EEXIST_V);
    const int E_NOTDIR   = e(ENOTDIR_V);
    const int E_NOTEMPTY = e(ENOTEMPTY_V);
    const int E_BUSY     = e(EBUSY_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "mkrmdir: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "mkrmdir: mount /");
    if (!root) {
        vfs_view_put(view);
        return;
    }
    superblock_t*    sb   = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;

    // ── 1. 建目录；重复 / 名字规则 / 父类型 ──
    check(vfs_mkdir(view, nullptr, "/a", 0755) == 0, "mkrmdir: mkdir /a");
    check(vfs_mkdir(view, nullptr, "/a", 0755) == E_EXIST,
          "mkrmdir: mkdir /a again -> -EEXIST");
    check(vfs_mkdir(view, nullptr, "/a/.", 0755) == E_INVAL,
          "mkrmdir: mkdir \"/a/.\" -> -EINVAL");
    check(vfs_mkdir(view, nullptr, "/a/..", 0755) == E_INVAL,
          "mkrmdir: mkdir \"/a/..\" -> -EINVAL");

    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "mkrmdir: create /f");
        if (f) vfs_file_put(f);
        check(vfs_mkdir(view, nullptr, "/f/sub", 0755) == E_NOTDIR,
              "mkrmdir: mkdir under regular file -> -ENOTDIR");
        check(vfs_rmdir(view, nullptr, "/f") == E_NOTDIR,
              "mkrmdir: rmdir regular file -> -ENOTDIR");
    }

    // ── 2. 非空目录 → -ENOTEMPTY；nlink = 2 + 子目录数 ──
    check(vfs_mkdir(view, nullptr, "/a/sub", 0755) == 0,
          "mkrmdir: mkdir /a/sub");
    {
        uint32_t nlink = 0;
        path_t   p{};
        check(vfs_path_walk(view, {nullptr, "/a"}, VFS_WALK_DIRECTORY, &p) == 0,
              "mkrmdir: walk /a");
        if (p.dentry && p.dentry->d_inode) nlink = p.dentry->d_inode->i_nlink;
        path_put(p);
        check_u64(nlink, 3, "mkrmdir: /a nlink == 3 (2 + one subdir)");
    }
    check(vfs_rmdir(view, nullptr, "/a") == E_NOTEMPTY,
          "mkrmdir: rmdir non-empty -> -ENOTEMPTY");

    // ── 3. 删空子目录 → 父 nlink 回落；连删两次 → -ENOENT ──
    check(vfs_rmdir(view, nullptr, "/a/sub") == 0, "mkrmdir: rmdir /a/sub");
    check(vfs_rmdir(view, nullptr, "/a/sub") == E_NOENT,
          "mkrmdir: rmdir gone /a/sub -> -ENOENT");
    {
        uint32_t nlink = 0;
        path_t   p{};
        check(vfs_path_walk(view, {nullptr, "/a"}, VFS_WALK_DIRECTORY, &p) == 0,
              "mkrmdir: walk /a after sub rmdir");
        if (p.dentry && p.dentry->d_inode) nlink = p.dentry->d_inode->i_nlink;
        path_put(p);
        check_u64(nlink, 2, "mkrmdir: /a nlink back to 2");
    }
    check(vfs_rmdir(view, nullptr, "/a") == 0, "mkrmdir: rmdir /a");
    check(vfs_rmdir(view, nullptr, "/a") == E_NOENT,
          "mkrmdir: rmdir gone /a -> -ENOENT");

    // ── 4. 挂载点保护：rmdir → -EBUSY；umount 后同一路径可删 ──
    check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "mkrmdir: mkdir /m");
    {
        vfsmount_t* sub = nullptr;
        tmpfs_mount_opts_t sopts{ 64, 16 };
        check(vfs_mount_tmpfs(view, "/m", &sopts, &sub) == 0,
              "mkrmdir: mount /m -> 0");
        if (sub) {
            check(vfs_rmdir(view, nullptr, "/m") == E_BUSY,
                  "mkrmdir: rmdir mountpoint -> -EBUSY");

            sub->mnt_sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, sub) == 0, "mkrmdir: umount /m -> 0");
            check(vfs_rmdir(view, nullptr, "/m") == 0,
                  "mkrmdir: rmdir /m after umount -> 0");
        }
    }

    // ── 5. 收尾：文件删掉、计数归零 ──
    check(vfs_unlink(view, nullptr, "/f") == 0, "mkrmdir: unlink /f");
    check_u64(info->nr_inodes, 1, "mkrmdir: only root inode left");
    check_u64(info->nr_pages, 0, "mkrmdir: no pages allocated");
    check(g_frames_outstanding == 0, "mkrmdir: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "mkrmdir: umount / -> 0");
    check(view->root == nullptr, "mkrmdir: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "mkrmdir: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "mkrmdir: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M4-2：unlink 语义（非目录检查 / nlink-- / orphan / dcache 负项失效）
 *
 * 覆盖 §5.2「unlink」与 POSIX 的打开-删-关闭时序：
 *   1) fd 仍打开时 unlink：目录条目消失，但 inode 不销毁（nr_inodes 不变、
 *      页不释放）；最后一个 file 引用释放后才销毁（nr_inodes / nr_pages 回落）；
 *   2) 删除后路径立刻 -ENOENT，并在 dcache 里生成负项（d_inode==null +
 *      DCACHE_NEGATIVE）；
 *   3) 旧 fd 在 unlink 后仍读回原内容；同名重建是**新 inode**，旧 fd 读旧内容、
 *      新 fd 读新内容；
 *   4) 目录 → -EISDIR；不存在 → -ENOENT；名字 "." / ".." → -EINVAL（含 /dir/.）；
 *   5) 旧 fd 的 fstat 看到 st_nlink == 0（I_ORPHAN 语义）；
 *   6) 负项失效：unlink → 失败 open 留下负项 → 同名 O_CREAT 重建后，dcache
 *      命中必须是新正项，不是旧负项。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_unlink()
{
    const int E_INVAL  = e(EINVAL_V);
    const int E_NOENT  = e(ENOENT_V);
    const int E_ISDIR  = e(EISDIR_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "unlink: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "unlink: mount /");
    if (!root) {
        vfs_view_put(view);
        return;
    }
    superblock_t*    sb   = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    dentry_t*        root_d = sb->s_root;

    // ── 1. 建 /u 写 "abc"：root + /u == 2 个 inode ──
    file_t* fd = nullptr;
    check(vfs_open(view, {nullptr, "/u"}, {O_CREAT | O_RDWR, 0644}, &fd) == 0,
          "unlink: create /u");
    if (!fd) {
        vfs_view_put(view);
        return;
    }
    const uint32_t ino_old = fd->f_inode->i_ino;
    check(vfs_write(fd, "abc", 3) == 3, "unlink: write \"abc\" -> 3");
    check_u64(info->nr_inodes, 2, "unlink: nr_inodes == 2 (root + /u)");
    check_u64(info->nr_pages, 1, "unlink: /u holds one data page");

    // ── 2. fd 仍打开时 unlink：inode 不销毁（POSIX orphan 语义）──
    check(vfs_unlink(view, nullptr, "/u") == 0, "unlink: unlink /u -> 0");
    check_u64(info->nr_inodes, 2, "unlink: open fd keeps orphan inode alive");
    check_u64(info->nr_pages, 1, "unlink: orphan keeps its data page");
    check((fd->f_inode->i_flags & I_ORPHAN) != 0, "unlink: inode marked I_ORPHAN");

    // ── 3. 旧 fd 读回原内容；fstat 看到 nlink == 0 ──
    {
        sparrow_stat st{};
        check(vfs_fstat(fd, &st) == 0, "unlink: fstat orphan -> 0");
        check_u64(st.st_nlink, 0, "unlink: fstat nlink == 0 after unlink");
        check_u64(st.st_size, 3, "unlink: fstat size still 3");

        check(vfs_lseek(fd, 0, SEEK_SET) == 0, "unlink: orphan lseek 0");
        char got[4] = {};
        check(vfs_read(fd, got, 3) == 3, "unlink: orphan read 3 -> 3");
        check(std::memcmp(got, "abc", 3) == 0, "unlink: orphan reads old \"abc\"");
    }

    // ── 4. 路径立刻不可再打开（-ENOENT）；lookup 留下负项 ──
    {
        file_t* g = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/u"}, {O_RDWR, 0}, &g) == E_NOENT,
              "unlink: reopen after unlink -> -ENOENT");
        check(g == nullptr, "unlink: ENOENT clears *out");

        dentry_t* neg = d_lookup(sb, root_d, "u", 1);
        check(neg != nullptr, "unlink: failed open caches a dentry");
        check(neg && neg->d_inode == nullptr && (neg->d_flags & DCACHE_NEGATIVE),
              "unlink: cached dentry is negative (d_inode==null)");
        // 负项还把「不存在」钉在缓存里：再打开仍然 -ENOENT
        if (neg) dput(neg);
        file_t* g2 = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/u"}, {O_RDWR, 0}, &g2) == E_NOENT,
              "unlink: negative dentry still -> -ENOENT");
    }

    // ── 5. 同名重建 → 新 inode；负项被正项替换（不拿旧负项）──
    file_t* nfd = nullptr;
    check(vfs_open(view, {nullptr, "/u"}, {O_CREAT | O_RDWR, 0644}, &nfd) == 0,
          "unlink: recreate /u -> 0");
    if (!nfd) {
        vfs_file_put(fd);
        vfs_view_put(view);
        return;
    }
    const uint32_t ino_new = nfd->f_inode->i_ino;
    check(ino_new != ino_old, "unlink: recreated file has a new inode");
    check(vfs_write(nfd, "xyz", 3) == 3, "unlink: new file write xyz");
    check_u64(info->nr_inodes, 3, "unlink: orphan + new inode coexist");

    {
        dentry_t* pos = d_lookup(sb, root_d, "u", 1);
        check(pos != nullptr, "unlink: dcache positive after recreate");
        check(pos && pos->d_inode != nullptr, "unlink: dcache entry is positive");
        check(pos && !(pos->d_flags & DCACHE_NEGATIVE),
              "unlink: negative flag cleared on recreate");
        check_u64(pos && pos->d_inode ? pos->d_inode->i_ino : 0, ino_new,
                  "unlink: dcache points at the new inode");
        if (pos) dput(pos);
    }

    // 旧 fd 仍是旧内容；新 fd 是全新内容（互不串页）
    {
        check(vfs_lseek(fd, 0, SEEK_SET) == 0, "unlink: old fd lseek 0");
        char oldb[4] = {};
        check(vfs_read(fd, oldb, 3) == 3, "unlink: old fd read 3");
        check(std::memcmp(oldb, "abc", 3) == 0, "unlink: old fd still reads \"abc\"");

        check(vfs_lseek(nfd, 0, SEEK_SET) == 0, "unlink: new fd lseek 0");
        char newb[4] = {};
        check(vfs_read(nfd, newb, 3) == 3, "unlink: new fd read 3");
        check(std::memcmp(newb, "xyz", 3) == 0, "unlink: new fd reads \"xyz\"");
    }

    // ── 6. 关掉旧 fd：orphan 此刻才销毁（inode / 页一起回落）──
    vfs_file_put(fd);
    fd = nullptr;
    check_u64(info->nr_inodes, 2, "unlink: close orphan frees its inode");
    check_u64(info->nr_pages, 1, "unlink: close orphan frees its page");

    // 新 fd 关掉后数据页仍归 inode（名字还挂着，inode 不销毁）
    vfs_file_put(nfd);
    nfd = nullptr;
    check_u64(info->nr_inodes, 2, "unlink: named inode stays after close");
    check_u64(info->nr_pages, 1, "unlink: named inode keeps its page after close");
    {
        sparrow_stat st{};
        file_t* rd = nullptr;
        check(vfs_open(view, {nullptr, "/u"}, {O_RDONLY, 0}, &rd) == 0,
              "unlink: reopen named /u after fd close -> 0");
        if (rd) {
            check(vfs_fstat(rd, &st) == 0, "unlink: fstat rebuilt file -> 0");
            check_u64(st.st_nlink, 1, "unlink: rebuilt file nlink == 1");
            check_u64(st.st_ino, ino_new, "unlink: rebuilt file keeps new ino");
            vfs_file_put(rd);
        }
    }

    // ── 7. 错误面：目录 / 不存在 / "." ".." ──
    check(vfs_mkdir(view, nullptr, "/dir", 0755) == 0, "unlink: mkdir /dir");
    check(vfs_unlink(view, nullptr, "/dir") == E_ISDIR,
          "unlink: directory -> -EISDIR");
    check(vfs_unlink(view, nullptr, "/nope") == E_NOENT,
          "unlink: missing path -> -ENOENT");
    check(vfs_unlink(view, nullptr, "/dir/.") == E_INVAL,
          "unlink: \"/dir/.\" -> -EINVAL");
    check(vfs_unlink(view, nullptr, "/dir/..") == E_INVAL,
          "unlink: \"/dir/..\" -> -EINVAL");
    check(vfs_unlink(view, nullptr, "/.") == E_INVAL, "unlink: \"/.\" -> -EINVAL");
    check(vfs_unlink(view, nullptr, "/") == E_INVAL, "unlink: \"/\" -> -EINVAL");

    // ── 8. 收尾：删 /u、/dir；计数归零 ──
    check(vfs_unlink(view, nullptr, "/u") == 0, "unlink: unlink /u at cleanup");
    check(vfs_unlink(view, nullptr, "/u") == E_NOENT,
          "unlink: unlink twice -> -ENOENT");
    check(vfs_rmdir(view, nullptr, "/dir") == 0, "unlink: rmdir /dir");

    check_u64(info->nr_inodes, 1, "unlink: only root inode left");
    check_u64(info->nr_pages, 0, "unlink: no pages left");
    check(g_frames_outstanding == 0, "unlink: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "unlink: umount / -> 0");
    check(view->root == nullptr, "unlink: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "unlink: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "unlink: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M4-3：rename 语义（同目录原位改键 / 跨目录迁移 / 替换 / dcache 迁移）
 *
 * 覆盖 §5.2「rename」：
 *   1) 同目录改名：dentry 对象不变、数据与 inode 保留、旧名不可达；
 *   2) 跨目录移动：文件 nlink 不变；目录移动后两端父 nlink 按「2+子目录数」；
 *   3) 替换文件：目标 inode orphan（有 fd 时延后销毁、无 fd 时立即销毁），
 *      新路径内容来自源文件；
 *   4) RENAME_NOREPLACE → -EEXIST；RENAME_EXCHANGE → -EOPNOTSUPP；不存在源
 *      → -ENOENT；"." / ".." → -EINVAL；
 *   5) 目录后代：rename /d /d/sub → -EINVAL；rename /d /d → 0；
 *   6) 跨 sb → -EXDEV（两个方向）；
 *   7) 挂载点 → -EBUSY，umount 后可 rename；
 *   8) 类型错配：文件→目录 -EISDIR、目录→文件 -ENOTDIR、目录→非空目录
 *      -ENOTEMPTY；
 *   9) dcache：旧名查不到正项、新名命中同一个 dentry、目标负项被清掉。
 * ══════════════════════════════════════════════════════════════════════════ */

static inode_t* rename_walk_inode(vfs_view_t* view, const char* path)
{
    path_t p{};
    if (vfs_path_walk(view, {nullptr, path}, 0, &p) != 0) return nullptr;
    inode_t* ino = p.dentry->d_inode;
    path_put(p);
    return ino;   /* 名字仍挂着，inode 在本用例内保持存活 */
}

static void test_rename()
{
    const int E_INVAL    = e(EINVAL_V);
    const int E_NOENT    = e(ENOENT_V);
    const int E_EXIST    = e(EEXIST_V);
    const int E_ISDIR    = e(EISDIR_V);
    const int E_NOTDIR   = e(ENOTDIR_V);
    const int E_NOTEMPTY = e(ENOTEMPTY_V);
    const int E_BUSY     = e(EBUSY_V);
    const int E_XDEV     = e(EXDEV_V);
    const int E_NOTSUPP  = e(EOPNOTSUPP_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "rename: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 2048, 512 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "rename: mount /");
    if (!root) { vfs_view_put(view); return; }

    superblock_t*    sb   = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    dentry_t*        root_d = sb->s_root;

    // ── 1. 同目录改名：dentry 对象不变、数据与 inode 保留 ──
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/a"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "rename: create /a");
        if (!f) { vfs_view_put(view); return; }
        check(vfs_write(f, "hello", 5) == 5, "rename: write /a");
        const uint64_t ino_a = f->f_inode->i_ino;
        vfs_file_put(f);

        dentry_t* d_old = d_lookup(sb, root_d, "a", 1);
        check(d_old != nullptr, "rename: /a cached before rename");

        check(vfs_rename(view, {nullptr, "/a"}, {nullptr, "/b"}, 0) == 0,
              "rename: same-dir /a -> /b -> 0");
        check(rename_walk_inode(view, "/a") == nullptr,
              "rename: old path /a is gone");

        file_t* g = nullptr;
        check(vfs_open(view, {nullptr, "/b"}, {O_RDONLY, 0}, &g) == 0,
              "rename: open /b");
        if (g) {
            sparrow_stat st{};
            check(vfs_fstat(g, &st) == 0, "rename: fstat /b");
            check_u64(st.st_size, 5, "rename: data preserved (size 5)");
            check_u64(st.st_ino, ino_a, "rename: same inode after rename");
            check_u64(st.st_nlink, 1, "rename: nlink stays 1");
            char buf[8] = {};
            check(vfs_read(g, buf, 5) == 5, "rename: read /b");
            check(std::memcmp(buf, "hello", 5) == 0,
                  "rename: content preserved");
            vfs_file_put(g);
        }

        dentry_t* d_new = d_lookup(sb, root_d, "b", 1);
        check(d_new == d_old, "rename: d_move keeps the same dentry object");
        if (d_new) dput(d_new);
        if (d_old) dput(d_old);

        dentry_t* d_gone = d_lookup(sb, root_d, "a", 1);
        check(d_gone == nullptr || d_gone->d_inode == nullptr,
              "rename: old name absent/negative in dcache");
        if (d_gone) dput(d_gone);
    }

    // ── 2. 跨目录：文件 nlink 不变；目录移动改两端父 nlink ──
    {
        check(vfs_mkdir(view, nullptr, "/d1", 0755) == 0, "rename: mkdir /d1");
        check(vfs_mkdir(view, nullptr, "/d2", 0755) == 0, "rename: mkdir /d2");

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/d1/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "rename: create /d1/f");
        if (f) { check(vfs_write(f, "moved", 5) == 5, "rename: write /d1/f");
                 vfs_file_put(f); }

        check(vfs_rename(view, {nullptr, "/d1/f"}, {nullptr, "/d2/f"}, 0) == 0,
              "rename: cross-dir file move -> 0");
        check(rename_walk_inode(view, "/d1/f") == nullptr,
              "rename: /d1/f gone after move");

        file_t* g = nullptr;
        check(vfs_open(view, {nullptr, "/d2/f"}, {O_RDONLY, 0}, &g) == 0,
              "rename: open moved /d2/f");
        if (g) {
            sparrow_stat st{};
            check(vfs_fstat(g, &st) == 0, "rename: fstat moved file");
            check_u64(st.st_nlink, 1, "rename: moved file nlink == 1");
            char buf[8] = {};
            check(vfs_read(g, buf, 5) == 5, "rename: read moved file");
            check(std::memcmp(buf, "moved", 5) == 0,
                  "rename: moved file content");
            vfs_file_put(g);
        }

        check(vfs_mkdir(view, nullptr, "/d1/sub", 0755) == 0,
              "rename: mkdir /d1/sub");
        inode_t* d1 = rename_walk_inode(view, "/d1");
        inode_t* d2 = rename_walk_inode(view, "/d2");
        check(d1 && d1->i_nlink == 3, "rename: /d1 nlink == 3 with subdir");
        check(d2 && d2->i_nlink == 2, "rename: /d2 nlink == 2 before move");

        check(vfs_rename(view, {nullptr, "/d1/sub"}, {nullptr, "/d2/sub"}, 0) == 0,
              "rename: cross-dir dir move -> 0");
        d1 = rename_walk_inode(view, "/d1");
        d2 = rename_walk_inode(view, "/d2");
        check(d1 && d1->i_nlink == 2, "rename: /d1 nlink back to 2");
        check(d2 && d2->i_nlink == 3, "rename: /d2 nlink == 3 after move");
    }

    // ── 3. 替换文件：orphan 时序 + 源内容成为目标内容 ──
    {
        file_t* s = nullptr;
        check(vfs_open(view, {nullptr, "/d1/src"}, {O_CREAT | O_RDWR, 0644}, &s) == 0,
              "rename: create /d1/src");
        const uint64_t ino_src = s ? s->f_inode->i_ino : 0;
        if (s) { check(vfs_write(s, "src", 3) == 3, "rename: write src");
                 vfs_file_put(s); }

        file_t* d = nullptr;
        check(vfs_open(view, {nullptr, "/d1/dst"}, {O_CREAT | O_RDWR, 0644}, &d) == 0,
              "rename: create /d1/dst");
        if (!d) { vfs_view_put(view); return; }
        const uint64_t ino_dst = d->f_inode->i_ino;
        check(vfs_write(d, "dst", 3) == 3, "rename: write dst");

        const uint32_t nr_before = info->nr_inodes;
        check(vfs_rename(view, {nullptr, "/d1/src"}, {nullptr, "/d1/dst"}, 0) == 0,
              "rename: replace file -> 0");

        /* 目标旧 inode 仍被打开 fd 钉住：nlink=0 但不销毁。 */
        check_u64(info->nr_inodes, nr_before,
                  "rename: open target fd keeps orphan inode");
        sparrow_stat st{};
        check(vfs_fstat(d, &st) == 0, "rename: fstat replaced target fd");
        check_u64(st.st_nlink, 0, "rename: replaced target nlink == 0");
        check_u64(st.st_ino, ino_dst, "rename: target fd still old inode");
        check(vfs_lseek(d, 0, SEEK_SET) == 0, "rename: target fd lseek 0");
        char oldb[4] = {};
        check(vfs_read(d, oldb, 3) == 3, "rename: target fd reads old bytes");
        check(std::memcmp(oldb, "dst", 3) == 0,
              "rename: replaced inode keeps old content");

        file_t* r = nullptr;
        check(vfs_open(view, {nullptr, "/d1/dst"}, {O_RDONLY, 0}, &r) == 0,
              "rename: open new /d1/dst");
        if (r) {
            sparrow_stat nst{};
            check(vfs_fstat(r, &nst) == 0, "rename: fstat new target");
            check_u64(nst.st_ino, ino_src, "rename: new name points at src inode");
            check_u64(nst.st_nlink, 1, "rename: new name nlink == 1");
            char newb[4] = {};
            check(vfs_read(r, newb, 3) == 3, "rename: read new target");
            check(std::memcmp(newb, "src", 3) == 0,
                  "rename: source content becomes target content");
            vfs_file_put(r);
        }

        vfs_file_put(d);
        check_u64(info->nr_inodes, nr_before - 1,
                  "rename: closing orphan destroys replaced inode");

        /* 无打开 fd 的替换：目标 inode 立即销毁。 */
        file_t* p = nullptr;
        check(vfs_open(view, {nullptr, "/d2/p"}, {O_CREAT | O_RDWR, 0644}, &p) == 0,
              "rename: create /d2/p");
        if (p) { check(vfs_write(p, "p", 1) == 1, "rename: write p");
                 vfs_file_put(p); }
        file_t* q = nullptr;
        check(vfs_open(view, {nullptr, "/d2/q"}, {O_CREAT | O_RDWR, 0644}, &q) == 0,
              "rename: create /d2/q");
        if (q) { check(vfs_write(q, "q", 1) == 1, "rename: write q");
                 vfs_file_put(q); }

        const uint32_t nr2 = info->nr_inodes;
        check(vfs_rename(view, {nullptr, "/d2/p"}, {nullptr, "/d2/q"}, 0) == 0,
              "rename: replace unopened file -> 0");
        check_u64(info->nr_inodes, nr2 - 1,
                  "rename: replaced inode destroyed immediately");
    }

    // ── 4. flags / 名字错误 ──
    {
        file_t* a = nullptr;
        check(vfs_open(view, {nullptr, "/d1/nr"}, {O_CREAT | O_RDWR, 0644}, &a) == 0,
              "rename: create /d1/nr");
        if (a) vfs_file_put(a);
        file_t* b = nullptr;
        check(vfs_open(view, {nullptr, "/d1/exists"}, {O_CREAT | O_RDWR, 0644}, &b) == 0,
              "rename: create /d1/exists");
        if (b) vfs_file_put(b);

        check(vfs_rename(view, {nullptr, "/d1/nr"},
                         {nullptr, "/d1/exists"}, RENAME_NOREPLACE) == E_EXIST,
              "rename: RENAME_NOREPLACE -> -EEXIST");
        check(rename_walk_inode(view, "/d1/nr") != nullptr,
              "rename: NOREPLACE keeps source");

        check(vfs_rename(view, {nullptr, "/d1/nr"},
                         {nullptr, "/d1/exists"}, RENAME_EXCHANGE) == E_NOTSUPP,
              "rename: RENAME_EXCHANGE -> -EOPNOTSUPP");
        check(vfs_rename(view, {nullptr, "/d1/missing"}, {nullptr, "/d1/x"}, 0)
                  == E_NOENT,
              "rename: missing source -> -ENOENT");
        check(vfs_rename(view, {nullptr, "/d1/."}, {nullptr, "/d1/x"}, 0) == E_INVAL,
              "rename: source \".\" -> -EINVAL");
        check(vfs_rename(view, {nullptr, "/d1/nr"}, {nullptr, "/d1/.."}, 0) == E_INVAL,
              "rename: target \"..\" -> -EINVAL");
    }

    // ── 5. 目录后代检查 + 同路径 rename ──
    {
        check(vfs_mkdir(view, nullptr, "/d", 0755) == 0, "rename: mkdir /d");
        check(vfs_mkdir(view, nullptr, "/d/sub", 0755) == 0, "rename: mkdir /d/sub");
        check(vfs_rename(view, {nullptr, "/d"}, {nullptr, "/d/sub"}, 0) == E_INVAL,
              "rename: dir into own descendant -> -EINVAL");
        check(vfs_rename(view, {nullptr, "/d"}, {nullptr, "/d"}, 0) == 0,
              "rename: same path -> 0");
        inode_t* d = rename_walk_inode(view, "/d");
        check(d && SPARROW_S_ISDIR(d->i_mode), "rename: /d still a directory");
    }

    // ── 6. 跨 sb → -EXDEV（两个方向）──
    {
        check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "rename: mkdir /m");
        vfsmount_t* sub = nullptr;
        tmpfs_mount_opts_t sopts{ 64, 16 };
        check(vfs_mount_tmpfs(view, "/m", &sopts, &sub) == 0,
              "rename: mount /m -> 0");
        if (sub) {
            file_t* x = nullptr;
            check(vfs_open(view, {nullptr, "/x"}, {O_CREAT | O_RDWR, 0644}, &x) == 0,
                  "rename: create /x");
            if (x) vfs_file_put(x);

            check(vfs_rename(view, {nullptr, "/x"}, {nullptr, "/m/x"}, 0) == E_XDEV,
                  "rename: root -> submount sb -> -EXDEV");

            file_t* mx = nullptr;
            check(vfs_open(view, {nullptr, "/m/x"}, {O_CREAT | O_RDWR, 0644}, &mx) == 0,
                  "rename: create /m/x");
            if (mx) vfs_file_put(mx);
            check(vfs_rename(view, {nullptr, "/m/x"}, {nullptr, "/x"}, 0) == E_XDEV,
                  "rename: submount sb -> root -> -EXDEV");
            check(vfs_unlink(view, nullptr, "/m/x") == 0, "rename: unlink /m/x");

            sub->mnt_sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, sub) == 0, "rename: umount /m -> 0");
        }
    }

    // ── 7. 挂载点 → -EBUSY；umount 后可 rename ──
    {
        check(vfs_mkdir(view, nullptr, "/mp", 0755) == 0, "rename: mkdir /mp");
        vfsmount_t* sub = nullptr;
        tmpfs_mount_opts_t sopts{ 64, 16 };
        check(vfs_mount_tmpfs(view, "/mp", &sopts, &sub) == 0,
              "rename: mount /mp -> 0");
        check(vfs_mkdir(view, nullptr, "/xdir", 0755) == 0,
              "rename: mkdir /xdir");
        if (sub) {
            check(vfs_rename(view, {nullptr, "/xdir"}, {nullptr, "/mp"}, 0) == E_BUSY,
                  "rename: target mountpoint -> -EBUSY");
            check(vfs_rename(view, {nullptr, "/mp"}, {nullptr, "/mp2"}, 0) == E_BUSY,
                  "rename: source mountpoint -> -EBUSY");

            sub->mnt_sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, sub) == 0, "rename: umount /mp -> 0");
            check(vfs_rename(view, {nullptr, "/xdir"}, {nullptr, "/mp"}, 0) == 0,
                  "rename: mountpoint name usable after umount");
        }
    }

    // ── 8. 类型错配 ──
    {
        file_t* file = nullptr;
        check(vfs_open(view, {nullptr, "/file"}, {O_CREAT | O_RDWR, 0644}, &file) == 0,
              "rename: create /file");
        if (file) vfs_file_put(file);
        check(vfs_mkdir(view, nullptr, "/dir", 0755) == 0, "rename: mkdir /dir");
        check(vfs_mkdir(view, nullptr, "/nonempty", 0755) == 0,
              "rename: mkdir /nonempty");
        file_t* nf = nullptr;
        check(vfs_open(view, {nullptr, "/nonempty/f"}, {O_CREAT | O_RDWR, 0644}, &nf)
                  == 0,
              "rename: create /nonempty/f");
        if (nf) vfs_file_put(nf);
        check(vfs_mkdir(view, nullptr, "/src", 0755) == 0, "rename: mkdir /src");

        check(vfs_rename(view, {nullptr, "/file"}, {nullptr, "/dir"}, 0) == E_ISDIR,
              "rename: file over dir -> -EISDIR");
        check(vfs_rename(view, {nullptr, "/dir"}, {nullptr, "/file"}, 0) == E_NOTDIR,
              "rename: dir over file -> -ENOTDIR");
        check(vfs_rename(view, {nullptr, "/src"}, {nullptr, "/nonempty"}, 0)
                  == E_NOTEMPTY,
              "rename: dir over non-empty dir -> -ENOTEMPTY");
    }

    // ── 9. dcache：目标负项被清掉、新名命中源 dentry ──
    {
        file_t* miss = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/d1/tgt"}, {O_RDONLY, 0}, &miss) == E_NOENT,
              "rename: first open /d1/tgt -> -ENOENT (negative cached)");
        check(miss == nullptr, "rename: ENOENT clears *out");

        path_t pd1{};
        check(vfs_path_walk(view, {nullptr, "/d1"}, VFS_WALK_DIRECTORY, &pd1) == 0,
              "rename: walk /d1");
        dentry_t* neg = d_lookup(sb, pd1.dentry, "tgt", 3);
        check(neg != nullptr && neg->d_inode == nullptr,
              "rename: /d1/tgt negative dentry present");

        file_t* from = nullptr;
        check(vfs_open(view, {nullptr, "/d1/from"}, {O_CREAT | O_RDWR, 0644}, &from)
                  == 0,
              "rename: create /d1/from");
        if (from) { check(vfs_write(from, "cc", 2) == 2, "rename: write from");
                    vfs_file_put(from); }

        check(vfs_rename(view, {nullptr, "/d1/from"}, {nullptr, "/d1/tgt"}, 0) == 0,
              "rename: onto cached negative -> 0");

        dentry_t* pos = d_lookup(sb, pd1.dentry, "tgt", 3);
        check(pos != nullptr && pos->d_inode != nullptr,
              "rename: target name now positive in dcache");
        if (pos) dput(pos);

        dentry_t* oldn = d_lookup(sb, pd1.dentry, "from", 4);
        check(oldn == nullptr || oldn->d_inode == nullptr,
              "rename: source name absent/negative in dcache");
        if (oldn) dput(oldn);
        if (neg) dput(neg);
        path_put(pd1);
    }

    // ── 收尾：清空所有名字，计数归零 ──
    check(vfs_unlink(view, nullptr, "/b") == 0, "rename: cleanup /b");
    check(vfs_unlink(view, nullptr, "/d1/dst") == 0, "rename: cleanup /d1/dst");
    check(vfs_unlink(view, nullptr, "/d1/nr") == 0, "rename: cleanup /d1/nr");
    check(vfs_unlink(view, nullptr, "/d1/exists") == 0,
          "rename: cleanup /d1/exists");
    check(vfs_unlink(view, nullptr, "/d1/tgt") == 0, "rename: cleanup /d1/tgt");
    check(vfs_rmdir(view, nullptr, "/d1") == 0, "rename: cleanup rmdir /d1");
    check(vfs_unlink(view, nullptr, "/d2/f") == 0, "rename: cleanup /d2/f");
    check(vfs_unlink(view, nullptr, "/d2/q") == 0, "rename: cleanup /d2/q");
    check(vfs_rmdir(view, nullptr, "/d2/sub") == 0, "rename: cleanup /d2/sub");
    check(vfs_rmdir(view, nullptr, "/d2") == 0, "rename: cleanup rmdir /d2");
    check(vfs_rmdir(view, nullptr, "/d/sub") == 0, "rename: cleanup /d/sub");
    check(vfs_rmdir(view, nullptr, "/d") == 0, "rename: cleanup rmdir /d");
    check(vfs_unlink(view, nullptr, "/x") == 0, "rename: cleanup /x");
    check(vfs_rmdir(view, nullptr, "/m") == 0, "rename: cleanup rmdir /m");
    check(vfs_rmdir(view, nullptr, "/mp") == 0, "rename: cleanup rmdir /mp");
    check(vfs_unlink(view, nullptr, "/file") == 0, "rename: cleanup /file");
    check(vfs_rmdir(view, nullptr, "/dir") == 0, "rename: cleanup rmdir /dir");
    check(vfs_unlink(view, nullptr, "/nonempty/f") == 0,
          "rename: cleanup /nonempty/f");
    check(vfs_rmdir(view, nullptr, "/nonempty") == 0,
          "rename: cleanup rmdir /nonempty");
    check(vfs_rmdir(view, nullptr, "/src") == 0, "rename: cleanup rmdir /src");

    check_u64(info->nr_inodes, 1, "rename: only root inode left");
    check_u64(info->nr_pages, 0, "rename: no pages left");
    check(g_frames_outstanding == 0, "rename: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "rename: umount / -> 0");
    check(view->root == nullptr, "rename: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "rename: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "rename: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M4-4：link 语义（同 inode 两个名字 / nlink++ / 错误面 / dcache 负项转正）
 *
 * 覆盖 §5.2「link」：
 *   1) link 后两个名字 fstat 同 ino、nlink==2，读回同一内容；
 *   2) unlink 一个名字后另一个仍可打开、nlink==1、内容不变；再删第二个后
 *      inode 才销毁，计数回落；
 *   3) 错误面：目录 → -EPERM；目标已存在 → -EEXIST；源不存在 → -ENOENT；
 *      新父不存在 → -ENOENT；"." / ".." → -EINVAL；nlink 满 → -EMLINK；
 *      跨 sb → -EXDEV；
 *   4) dcache：目标名原本是负项，link 成功后原地变正项，指向源 inode。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_link()
{
    const int E_INVAL = e(EINVAL_V);
    const int E_NOENT = e(ENOENT_V);
    const int E_EXIST = e(EEXIST_V);
    const int E_PERM  = e(EPERM_V);
    const int E_MLINK = e(EMLINK_V);
    const int E_XDEV  = e(EXDEV_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "link: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "link: mount /");
    if (!root) { vfs_view_put(view); return; }

    superblock_t*    sb   = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;

    check(vfs_mkdir(view, nullptr, "/l", 0755) == 0, "link: mkdir /l");

    // ── 1. 建 /l/f 写 "link"；目标名先留一个负项 ──
    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/l/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "link: create /l/f");
    if (!f) { vfs_view_put(view); return; }
    const uint64_t ino_f = f->f_inode->i_ino;
    check(vfs_write(f, "link", 4) == 4, "link: write /l/f");
    vfs_file_put(f);
    check_u64(info->nr_inodes, 3, "link: nr_inodes == 3 (root + /l + /l/f)");

    {
        file_t* miss = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/l/g"}, {O_RDONLY, 0}, &miss) == E_NOENT,
              "link: first open /l/g -> -ENOENT (negative cached)");
        check(miss == nullptr, "link: ENOENT clears *out");
    }

    path_t pl{};
    check(vfs_path_walk(view, {nullptr, "/l"}, VFS_WALK_DIRECTORY, &pl) == 0,
          "link: walk /l");
    dentry_t* neg = d_lookup(sb, pl.dentry, "g", 1);
    check(neg != nullptr && neg->d_inode == nullptr,
          "link: /l/g has a negative dentry before link");

    // ── 2. link：不分配 inode，目标名原地转正 ──
    check(vfs_link(view, {nullptr, "/l/f"}, {nullptr, "/l/g"}) == 0,
          "link: /l/f -> /l/g -> 0");
    check_u64(info->nr_inodes, 3, "link: link allocates no inode");

    {
        dentry_t* pos = d_lookup(sb, pl.dentry, "g", 1);
        check(pos != nullptr, "link: /l/g cached after link");
        check(pos == neg, "link: cached negative instantiated in place");
        check(pos && pos->d_inode != nullptr && !(pos->d_flags & DCACHE_NEGATIVE),
              "link: /l/g dentry is positive");
        check_u64(pos && pos->d_inode ? pos->d_inode->i_ino : 0, ino_f,
                  "link: /l/g points at source inode");
        if (pos) dput(pos);
    }
    if (neg) dput(neg);
    path_put(pl);

    // 两个名字同 ino、nlink==2，两边读回同一内容
    {
        file_t* a = nullptr;
        file_t* b = nullptr;
        check(vfs_open(view, {nullptr, "/l/f"}, {O_RDONLY, 0}, &a) == 0,
              "link: open /l/f after link");
        check(vfs_open(view, {nullptr, "/l/g"}, {O_RDONLY, 0}, &b) == 0,
              "link: open /l/g after link");
        if (a && b) {
            sparrow_stat sa{};
            sparrow_stat sb_st{};
            check(vfs_fstat(a, &sa) == 0, "link: fstat /l/f");
            check(vfs_fstat(b, &sb_st) == 0, "link: fstat /l/g");
            check_u64(sa.st_ino, ino_f, "link: /l/f keeps source ino");
            check_u64(sb_st.st_ino, ino_f, "link: /l/g has same ino");
            check_u64(sa.st_nlink, 2, "link: /l/f nlink == 2");
            check_u64(sb_st.st_nlink, 2, "link: /l/g nlink == 2");
            check_u64(sa.st_size, 4, "link: /l/f size 4");
            check_u64(sb_st.st_size, 4, "link: /l/g size 4");

            check(vfs_lseek(a, 0, SEEK_SET) == 0, "link: lseek /l/f");
            char ba[8] = {};
            check(vfs_read(a, ba, 4) == 4, "link: read /l/f");
            check(std::memcmp(ba, "link", 4) == 0, "link: /l/f content");
            check(vfs_lseek(b, 0, SEEK_SET) == 0, "link: lseek /l/g");
            char bb[8] = {};
            check(vfs_read(b, bb, 4) == 4, "link: read /l/g");
            check(std::memcmp(bb, "link", 4) == 0, "link: /l/g same content");
        }
        if (a) vfs_file_put(a);
        if (b) vfs_file_put(b);
    }

    // ── 3. 删一个名字：另一个仍有效；再删第二个才销毁 inode ──
    check(vfs_unlink(view, nullptr, "/l/f") == 0, "link: unlink /l/f");
    check_u64(info->nr_inodes, 3, "link: /l/g keeps inode alive");
    {
        file_t* g = nullptr;
        check(vfs_open(view, {nullptr, "/l/g"}, {O_RDONLY, 0}, &g) == 0,
              "link: /l/g still opens after /l/f unlink");
        if (g) {
            sparrow_stat st{};
            check(vfs_fstat(g, &st) == 0, "link: fstat /l/g after first unlink");
            check_u64(st.st_nlink, 1, "link: nlink back to 1");
            check_u64(st.st_ino, ino_f, "link: /l/g keeps ino");
            char buf[8] = {};
            check(vfs_read(g, buf, 4) == 4, "link: read /l/g after first unlink");
            check(std::memcmp(buf, "link", 4) == 0,
                  "link: content survives first unlink");
            vfs_file_put(g);
        }
    }
    check(vfs_unlink(view, nullptr, "/l/g") == 0, "link: unlink /l/g");
    check_u64(info->nr_inodes, 2, "link: last name gone -> inode destroyed");
    check_u64(info->nr_pages, 0, "link: data page released with inode");
    check(g_frames_outstanding == 0, "link: no frame leak after unlink");

    // ── 4. 错误面 ──
    {
        file_t* a = nullptr;
        file_t* b = nullptr;
        check(vfs_open(view, {nullptr, "/l/a"}, {O_CREAT | O_RDWR, 0644}, &a) == 0,
              "link: create /l/a");
        if (a) vfs_file_put(a);
        check(vfs_open(view, {nullptr, "/l/b"}, {O_CREAT | O_RDWR, 0644}, &b) == 0,
              "link: create /l/b");
        if (b) vfs_file_put(b);

        check(vfs_mkdir(view, nullptr, "/ld", 0755) == 0, "link: mkdir /ld");
        check(vfs_link(view, {nullptr, "/ld"}, {nullptr, "/ld2"}) == E_PERM,
              "link: directory source -> -EPERM");
        check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/l/b"}) == E_EXIST,
              "link: existing target -> -EEXIST");
        check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/l/a"}) == E_EXIST,
              "link: same name -> -EEXIST");
        check(vfs_link(view, {nullptr, "/l/nope"}, {nullptr, "/l/x"}) == E_NOENT,
              "link: missing source -> -ENOENT");
        check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/nodir/x"}) == E_NOENT,
              "link: missing new parent -> -ENOENT");
        check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/l/."}) == E_INVAL,
              "link: target \".\" -> -EINVAL");
        check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/l/.."}) == E_INVAL,
              "link: target \"..\" -> -EINVAL");
        check(vfs_link(view, {nullptr, "/l/."}, {nullptr, "/l/x"}) == E_INVAL,
              "link: source \".\" -> -EINVAL");

        // nlink 满：手工把计数顶到上限（宿主可直接改），失败后恢复
        inode_t* ia = rename_walk_inode(view, "/l/a");
        check(ia != nullptr, "link: walk /l/a inode");
        if (ia) {
            const uint32_t saved = ia->i_nlink;
            ia->i_nlink = static_cast<uint32_t>(UINT32_MAX);
            check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/l/full"}) == E_MLINK,
                  "link: nlink == UINT32_MAX -> -EMLINK");
            ia->i_nlink = saved;
        }
        check(rename_walk_inode(view, "/l/full") == nullptr,
              "link: EMLINK leaves target absent");

        // 跨 sb → -EXDEV（old 根 → 子挂载）
        check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "link: mkdir /m");
        vfsmount_t* sub = nullptr;
        tmpfs_mount_opts_t sopts{ 64, 16 };
        check(vfs_mount_tmpfs(view, "/m", &sopts, &sub) == 0,
              "link: mount /m -> 0");
        if (sub) {
            check(vfs_link(view, {nullptr, "/l/a"}, {nullptr, "/m/a"}) == E_XDEV,
                  "link: root file -> submount sb -> -EXDEV");
            sub->mnt_sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, sub) == 0, "link: umount /m -> 0");
        }
    }

    // ── 5. 收尾：名字清空、计数归零 ──
    check(vfs_unlink(view, nullptr, "/l/a") == 0, "link: cleanup /l/a");
    check(vfs_unlink(view, nullptr, "/l/b") == 0, "link: cleanup /l/b");
    check(vfs_rmdir(view, nullptr, "/ld") == 0, "link: cleanup rmdir /ld");
    check(vfs_rmdir(view, nullptr, "/m") == 0, "link: cleanup rmdir /m");
    check(vfs_rmdir(view, nullptr, "/l") == 0, "link: cleanup rmdir /l");

    check_u64(info->nr_inodes, 1, "link: only root inode left");
    check_u64(info->nr_pages, 0, "link: no pages left");
    check(g_frames_outstanding == 0, "link: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "link: umount / -> 0");
    check(view->root == nullptr, "link: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "link: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "link: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M5-1：符号链接（symlink / readlink / 路径解析跟随）
 *
 * 覆盖 §5.2「symlink / readlink」与 §7.1 的展开规则：
 *   1) 绝对目标 + readlink 原始字节 + 经链接 open 读回目标文件；
 *   2) 相对目标以「链接所在目录」为基准；绝对目标从 view 根解析（子挂载验证）；
 *   3) 悬空链接：open → -ENOENT，readlink 仍可读；
 *   4) 环 → -ELOOP；40 段链成功 / 41 段 → -ELOOP；
 *   5) O_NOFOLLOW 命中最终链接 → -ELOOP，非链接不受影响，尾斜杠按目录跟随；
 *   6) readlink 错误面（非 LNK / bufsiz 0 / 短缓冲只拷前缀）；
 *   7) symlink 错误面（EEXIST/ENOENT/EINVAL/ENAMETOOLONG）；
 *   8) 目标页随 inode 销毁释放；umount 后计数归零。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_symlink()
{
    const int E_INVAL  = e(EINVAL_V);
    const int E_NOENT  = e(ENOENT_V);
    const int E_EXIST  = e(EEXIST_V);
    const int E_NOTDIR = e(ENOTDIR_V);
    const int E_LOOP   = e(ELOOP_V);
    const int E_NTOOL  = e(ENAMETOOLONG_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "sym: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "sym: mount /");
    if (!root) { vfs_view_put(view); return; }

    superblock_t*    sb   = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;

    // ── 1. /f 写 "abc"；/link -> "/f"；readlink 原始字节；open 读回 ──
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "sym: create /f");
        if (!f) { vfs_view_put(view); return; }
        check(vfs_write(f, "abc", 3) == 3, "sym: write /f");
        vfs_file_put(f);
    }

    check(vfs_symlink(view, nullptr, "/link", "/f") == 0,
          "sym: symlink /f -> /link");
    {
        char buf[64] = {};
        const int n = vfs_readlink(view, {nullptr, "/link"}, buf, sizeof(buf));
        check(n == 2, "sym: readlink /link returns 2 bytes");
        check(n == 2 && std::memcmp(buf, "/f", 2) == 0,
              "sym: readlink /link == \"/f\" (no NUL appended)");
    }
    {
        file_t* lf = nullptr;
        check(vfs_open(view, {nullptr, "/link"}, {O_RDONLY, 0}, &lf) == 0,
              "sym: open /link follows to /f");
        if (lf) {
            check(!SPARROW_S_ISLNK(lf->f_inode->i_mode),
                  "sym: open /link yields the target inode");
            char buf[8] = {};
            check(vfs_read(lf, buf, 3) == 3, "sym: read through /link");
            check(std::memcmp(buf, "abc", 3) == 0, "sym: /link content == /f");
            vfs_file_put(lf);
        }
    }

    // ── 2. 相对目标：/d/r -> "../f"；绝对目标从 view 根解析（含子挂载）──
    check(vfs_mkdir(view, nullptr, "/d", 0755) == 0, "sym: mkdir /d");
    check(vfs_symlink(view, nullptr, "/d/r", "../f") == 0,
          "sym: symlink ../f -> /d/r");
    {
        char buf[64] = {};
        const int n = vfs_readlink(view, {nullptr, "/d/r"}, buf, sizeof(buf));
        check(n == 4 && std::memcmp(buf, "../f", 4) == 0,
              "sym: readlink /d/r == \"../f\"");

        file_t* rf = nullptr;
        check(vfs_open(view, {nullptr, "/d/r"}, {O_RDONLY, 0}, &rf) == 0,
              "sym: open /d/r (relative target)");
        if (rf) {
            char rb[8] = {};
            check(vfs_read(rf, rb, 3) == 3, "sym: read /d/r");
            check(std::memcmp(rb, "abc", 3) == 0, "sym: /d/r reaches /f");
            vfs_file_put(rf);
        }
        /* 中间段链接：/mnt 是 /d 的链接时 /d 段被展开 */
        check(vfs_symlink(view, nullptr, "/dl", "/d") == 0,
              "sym: symlink /d -> /dl");
        file_t* mf = nullptr;
        check(vfs_open(view, {nullptr, "/dl/r"}, {O_RDONLY, 0}, &mf) == 0,
              "sym: open /dl/r (mid-path + final link)");
        if (mf) {
            char mb[8] = {};
            check(vfs_read(mf, mb, 3) == 3, "sym: read /dl/r");
            check(std::memcmp(mb, "abc", 3) == 0, "sym: /dl/r reaches /f");
            vfs_file_put(mf);
        }
    }
    {
        /* 绝对目标 "/f" 从 view 根解析：链接放在子挂载里，目标仍在根 sb。 */
        check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "sym: mkdir /m");
        vfsmount_t* sub = nullptr;
        tmpfs_mount_opts_t sopts{ 64, 16 };
        check(vfs_mount_tmpfs(view, "/m", &sopts, &sub) == 0,
              "sym: mount /m -> 0");
        if (sub) {
            check(vfs_symlink(view, nullptr, "/m/sl", "/f") == 0,
                  "sym: symlink /f -> /m/sl (inside submount)");
            file_t* af = nullptr;
            check(vfs_open(view, {nullptr, "/m/sl"}, {O_RDONLY, 0}, &af) == 0,
                  "sym: open /m/sl resolves absolute target at view root");
            if (af) {
                check(af->f_inode->i_sb == sb,
                      "sym: absolute target lands in root sb, not submount");
                char ab[8] = {};
                check(vfs_read(af, ab, 3) == 3, "sym: read /m/sl");
                check(std::memcmp(ab, "abc", 3) == 0, "sym: /m/sl content");
                vfs_file_put(af);
            }
            check(vfs_unlink(view, nullptr, "/m/sl") == 0, "sym: unlink /m/sl");
            sub->mnt_sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, sub) == 0, "sym: umount /m -> 0");
        }
        check(vfs_rmdir(view, nullptr, "/m") == 0, "sym: rmdir /m");
    }

    // ── 3. 悬空链接：open → -ENOENT；链接本身可 readlink ──
    check(vfs_symlink(view, nullptr, "/dang", "/nope") == 0,
          "sym: symlink /nope -> /dang (dangling)");
    {
        file_t* df = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/dang"}, {O_RDONLY, 0}, &df) == E_NOENT,
              "sym: open dangling link -> -ENOENT");
        check(df == nullptr, "sym: dangling open clears *out");

        char buf[64] = {};
        const int n = vfs_readlink(view, {nullptr, "/dang"}, buf, sizeof(buf));
        check(n == 5 && std::memcmp(buf, "/nope", 5) == 0,
              "sym: dangling link still readable");
    }

    // ── 4. 环：/a <-> /b → -ELOOP；40 段链成功 / 41 段 → -ELOOP ──
    check(vfs_symlink(view, nullptr, "/a", "/b") == 0, "sym: symlink /b -> /a");
    check(vfs_symlink(view, nullptr, "/b", "/a") == 0, "sym: symlink /a -> /b");
    {
        file_t* cf = nullptr;
        check(vfs_open(view, {nullptr, "/a"}, {O_RDONLY, 0}, &cf) == E_LOOP,
              "sym: two-link cycle -> -ELOOP");
        check(cf == nullptr, "sym: ELOOP clears *out");
    }
    check(vfs_unlink(view, nullptr, "/a") == 0, "sym: cleanup /a");
    check(vfs_unlink(view, nullptr, "/b") == 0, "sym: cleanup /b");

    {
        /* /chain_target + /c0../c39 共 40 段链接：末段 -> /chain_target。 */
        file_t* tf = nullptr;
        check(vfs_open(view, {nullptr, "/chain_target"}, {O_CREAT | O_RDWR, 0644}, &tf) == 0, "sym: create /chain_target");
        if (tf) {
            check(vfs_write(tf, "deep", 4) == 4, "sym: write /chain_target");
            vfs_file_put(tf);
        }

        char target[32];
        char name[32];
        for (int i = 0; i < 40; ++i) {
            std::snprintf(name, sizeof(name), "/c%d", i);
            if (i == 39) {
                std::snprintf(target, sizeof(target), "/chain_target");
            } else {
                std::snprintf(target, sizeof(target), "/c%d", i + 1);
            }
            check(vfs_symlink(view, nullptr, name, target) == 0,
                  "sym: build 40-link chain");
        }
        file_t* chain = nullptr;
        check(vfs_open(view, {nullptr, "/c0"}, {O_RDONLY, 0}, &chain) == 0,
              "sym: 40-link chain resolves");
        if (chain) {
            char cb[8] = {};
            check(vfs_read(chain, cb, 4) == 4, "sym: read through 40-link chain");
            check(std::memcmp(cb, "deep", 4) == 0, "sym: 40-link target content");
            vfs_file_put(chain);
        }

        /* 再加一段成为 41 段 → -ELOOP。 */
        check(vfs_symlink(view, nullptr, "/d0", "/c0") == 0,
              "sym: symlink /c0 -> /d0");
        file_t* over = nullptr;
        check(vfs_open(view, {nullptr, "/d0"}, {O_RDONLY, 0}, &over) == E_LOOP,
              "sym: 41-link chain -> -ELOOP");
        check(over == nullptr, "sym: 41-link ELOOP clears *out");

        check(vfs_unlink(view, nullptr, "/d0") == 0, "sym: cleanup /d0");
        for (int i = 0; i < 40; ++i) {
            std::snprintf(name, sizeof(name), "/c%d", i);
            check(vfs_unlink(view, nullptr, name) == 0, "sym: cleanup chain link");
        }
        check(vfs_unlink(view, nullptr, "/chain_target") == 0,
              "sym: cleanup /chain_target");
    }

    // ── 5. O_NOFOLLOW：链接 → -ELOOP；非链接无影响；尾斜杠按目录跟随 ──
    {
        file_t* nf = nullptr;
        check(vfs_open(view, {nullptr, "/link"}, {O_RDONLY | O_NOFOLLOW, 0}, &nf)
                  == E_LOOP,
              "sym: O_NOFOLLOW on final link -> -ELOOP");
        check(nf == nullptr, "sym: O_NOFOLLOW ELOOP clears *out");

        file_t* plain = nullptr;
        check(vfs_open(view, {nullptr, "/f"}, {O_RDONLY | O_NOFOLLOW, 0}, &plain) == 0,
              "sym: O_NOFOLLOW on regular file is a no-op");
        if (plain) vfs_file_put(plain);

        check(vfs_symlink(view, nullptr, "/sdl", "/d") == 0,
              "sym: symlink /d -> /sdl");
        file_t* sl = nullptr;
        check(vfs_open(view, {nullptr, "/sdl/"}, {O_RDONLY, 0}, &sl) == 0,
              "sym: trailing slash follows link to directory");
        if (sl) {
            check(SPARROW_S_ISDIR(sl->f_inode->i_mode),
                  "sym: /sdl/ opens the directory");
            vfs_file_put(sl);
        }
        file_t* bad = nullptr;
        check(vfs_open(view, {nullptr, "/link/"}, {O_RDONLY, 0}, &bad) == E_NOTDIR,
              "sym: trailing slash on file link -> -ENOTDIR");
        check(bad == nullptr, "sym: ENOTDIR clears *out");
    }

    // ── 6. readlink 错误面 / 短缓冲前缀 ──
    {
        char buf[64] = {};
        check(vfs_readlink(view, {nullptr, "/f"}, buf, sizeof(buf)) == E_INVAL,
              "sym: readlink regular file -> -EINVAL");
        check(vfs_readlink(view, {nullptr, "/link"}, buf, 0) == E_INVAL,
              "sym: readlink bufsiz 0 -> -EINVAL");
        check(vfs_readlink(view, {nullptr, "/nope"}, buf, sizeof(buf)) == E_NOENT,
              "sym: readlink missing path -> -ENOENT");

        char small[1] = {};
        const int n = vfs_readlink(view, {nullptr, "/link"}, small, 1);
        check(n == 1 && small[0] == '/',
              "sym: readlink short buffer copies only the prefix");
    }

    // ── 7. symlink 错误面 + 目标页随 inode 销毁释放 ──
    {
        check(vfs_symlink(view, nullptr, "/link", "/x") == E_EXIST,
              "sym: existing name -> -EEXIST");
        check(vfs_symlink(view, nullptr, "/d", "/x") == E_EXIST,
              "sym: existing directory name -> -EEXIST");
        check(vfs_symlink(view, nullptr, "/nodir/l", "/f") == E_NOENT,
              "sym: missing parent -> -ENOENT");
        check(vfs_symlink(view, nullptr, "/d/.", "/f") == E_INVAL,
              "sym: name \".\" -> -EINVAL");
        check(vfs_symlink(view, nullptr, "/d/..", "/f") == E_INVAL,
              "sym: name \"..\" -> -EINVAL");
        /* 父是普通文件时，vfs_path_parent 先报 -ENOTDIR（与 link/unlink 同口径）。 */
        check(vfs_symlink(view, nullptr, "/f/.", "/f") == E_NOTDIR,
              "sym: \".\" under a regular file -> -ENOTDIR");
        check(vfs_symlink(view, nullptr, "/trailing/", "/f") == E_INVAL,
              "sym: trailing slash -> -EINVAL");
        check(vfs_symlink(view, nullptr, "/empty", "") == E_NOENT,
              "sym: empty target -> -ENOENT");

        char* long_target = new char[VFS_PATH_MAX + 1];
        for (uint32_t i = 0; i < VFS_PATH_MAX; ++i) long_target[i] = 'a';
        long_target[VFS_PATH_MAX] = '\0';
        check(vfs_symlink(view, nullptr, "/toolong", long_target) == E_NTOOL,
              "sym: target length > VFS_PATH_MAX-1 -> -ENAMETOOLONG");
        delete[] long_target;
        check(rename_walk_inode(view, "/toolong") == nullptr,
              "sym: ENAMETOOLONG leaves name absent");

        const uint64_t before_pages = info->nr_pages;
        check(vfs_symlink(view, nullptr, "/tmpL", "/f") == 0,
              "sym: create /tmpL for page-release check");
        check_u64(info->nr_pages, before_pages + 1,
                  "sym: symlink target occupies one page");
        check(vfs_unlink(view, nullptr, "/tmpL") == 0, "sym: unlink /tmpL");
        check_u64(info->nr_pages, before_pages,
                  "sym: target page released with the LNK inode");
    }

    // ── 8. 收尾：删净名字，umount 后计数归零 ──
    check(vfs_unlink(view, nullptr, "/link") == 0, "sym: cleanup /link");
    check(vfs_unlink(view, nullptr, "/sdl") == 0, "sym: cleanup /sdl");
    check(vfs_unlink(view, nullptr, "/dang") == 0, "sym: cleanup /dang");
    check(vfs_unlink(view, nullptr, "/dl") == 0, "sym: cleanup /dl");
    check(vfs_unlink(view, nullptr, "/d/r") == 0, "sym: cleanup /d/r");
    check(vfs_rmdir(view, nullptr, "/d") == 0, "sym: cleanup /d");
    check(vfs_unlink(view, nullptr, "/f") == 0, "sym: cleanup /f");

    check_u64(info->nr_inodes, 1, "sym: only root inode left");
    check_u64(info->nr_pages, 0, "sym: no pages left");
    check(g_frames_outstanding == 0, "sym: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "sym: umount / -> 0");
    check(view->root == nullptr, "sym: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "sym: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "sym: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M5-2：getdents64（vfs_getdents + tmpfs 后端）
 *
 * 覆盖：
 *   1) 空目录只有 . / ..（d_ino 本目录 / 父，off 1/2，DT_DIR），EOF → 0；
 *   2) 建 f1/f2/link 后按创建序返回，d_off 从 3 递增，type 8/8/10；
 *   3) 分块续读：只够 2 条 → 删未读条目 → 建新条目 → 续读不重复不错位；
 *   4) lseek(fd,0) 后重读与首轮完全一致；
 *   5) 根 `..` == 根 ino；子目录 `..` == 父 ino；跨父 rename 后 `..` 跟随新父；
 *   6) 错误面：非目录 fd → ENOTDIR；cap 连一条都放不下 → EINVAL；EOF → 0；
 *      f_pos 由 vfs 推进（lseek CUR 可验证），后端不直接写；
 *   7) d_reclen 8 字节对齐 / 名字带 NUL / 记录链长度自洽。
 * ══════════════════════════════════════════════════════════════════════════ */

namespace {

struct got_dirent {
    uint64_t ino;
    int64_t  off;
    uint8_t  type;
    uint32_t name_len;
    char     name[128];
};

struct dirent_list {
    int  count;
    int  bytes;
    bool aligned;    /* 每条 d_reclen 与记录起点都 8 字节对齐 */
    bool reclen;     /* d_reclen ≥ 头+名字+NUL，且记录链正好铺满 n 字节 */
    bool nul;        /* 名字区在 d_reclen 内确实有 NUL */
    got_dirent e[32];
};

/* 把 staging 里的记录逐条拆成 got_dirent；任何结构性异常记进标志位。 */
bool collect_dirents(const void* kbuf, int n, dirent_list* out)
{
    out->count   = 0;
    out->bytes   = n;
    out->aligned = true;
    out->reclen  = true;
    out->nul     = true;

    const uint32_t hdr =
        static_cast<uint32_t>(offsetof(sparrow_linux_dirent64, d_name));
    const uint8_t* base = static_cast<const uint8_t*>(kbuf);

    int off = 0;
    while (off + static_cast<int>(hdr) <= n) {
        if (out->count >= static_cast<int>(sizeof(out->e) / sizeof(out->e[0]))) {
            out->reclen = false;
            return false;
        }
        const sparrow_linux_dirent64* de =
            reinterpret_cast<const sparrow_linux_dirent64*>(base + off);
        const uint32_t reclen = de->d_reclen;
        if (reclen == 0 || off + static_cast<int>(reclen) > n) {
            out->reclen = false;
            return false;
        }
        if ((reclen & 7u) != 0 || (off & 7) != 0) out->aligned = false;

        got_dirent& g = out->e[out->count];
        g.ino  = de->d_ino;
        g.off  = de->d_off;
        g.type = de->d_type;

        const uint32_t maxlen = reclen - hdr;
        uint32_t nl = 0;
        while (nl < maxlen && de->d_name[nl] != '\0') ++nl;
        if (nl >= maxlen) out->nul = false;          /* 记录内没有 NUL */
        if (nl >= sizeof(g.name)) { out->reclen = false; return false; }

        std::memcpy(g.name, de->d_name, nl);
        g.name[nl]   = '\0';
        g.name_len   = nl;
        if (reclen < hdr + nl + 1u) out->reclen = false;

        ++out->count;
        off += static_cast<int>(reclen);
    }
    if (off != n) out->reclen = false;
    return true;
}

/* 一次 vfs_getdents + 解析；返回 vfs 的 n（可为负）。 */
int read_dirents(file_t* f, uint32_t cap, dirent_list* out)
{
    char* buf = new char[cap];
    const int n = vfs_getdents(f, buf, cap);
    if (n >= 0) collect_dirents(buf, n, out);
    delete[] buf;
    return n;
}

void check_one(const dirent_list& l, int idx, const char* name,
               uint64_t ino, int64_t off, uint8_t type, const char* tag)
{
    char label[128];

    std::snprintf(label, sizeof label, "%s [%d] name", tag, idx);
    check(idx < l.count && std::strcmp(l.e[idx].name, name) == 0, label);

    std::snprintf(label, sizeof label, "%s [%d] ino", tag, idx);
    check_u64(idx < l.count ? l.e[idx].ino : 0, ino, label);

    std::snprintf(label, sizeof label, "%s [%d] off", tag, idx);
    check_u64(idx < l.count ? static_cast<uint64_t>(l.e[idx].off) : 0,
              static_cast<uint64_t>(off), label);

    std::snprintf(label, sizeof label, "%s [%d] type", tag, idx);
    check_u64(idx < l.count ? l.e[idx].type : 0, type, label);
}

file_t* getdents_open_dir(vfs_view_t* view, const char* path)
{
    file_t* f = nullptr;
    if (vfs_open(view, {nullptr, path}, {O_RDONLY | O_DIRECTORY, 0}, &f) != 0) {
        return nullptr;
    }
    return f;
}

bool getdents_make_file(vfs_view_t* view, const char* path)
{
    file_t* f = nullptr;
    if (vfs_open(view, {nullptr, path}, {O_CREAT | O_RDWR, 0644}, &f) != 0) {
        return false;
    }
    vfs_file_put(f);
    return true;
}

uint64_t ino_of(vfs_view_t* view, const char* path, bool dir)
{
    file_t* f = nullptr;
    const uint32_t flags = dir ? (O_RDONLY | O_DIRECTORY) : O_RDONLY;
    if (vfs_open(view, {nullptr, path}, {flags, 0}, &f) != 0) return 0;

    sparrow_stat st{};
    uint64_t ino = 0;
    if (vfs_fstat(f, &st) == 0) ino = st.st_ino;
    vfs_file_put(f);
    return ino;
}

/* 不跟随最终符号链接的 ino（getdents 条目里的 d_ino 就是链接自己的）。 */
uint64_t ino_nofollow(vfs_view_t* view, const char* path)
{
    path_t p{};
    if (vfs_path_walk(view, {nullptr, path}, VFS_WALK_NOFOLLOW, &p) != 0) return 0;
    uint64_t ino = (p.dentry && p.dentry->d_inode)
                       ? p.dentry->d_inode->i_ino : 0;
    path_put(p);
    return ino;
}

/* getcwd 的字符串比较助手：字符串与 out_len 分开判，失败时能看出是哪一个坏了。
 * 返回 0 成功（*out_len 写所需字节数；成功时含 NUL）；否则返回 -errno。 */
int cwd_read(vfs_view_t* view, const path_t& cwd, char* buf, uint64_t size,
             uint64_t* out_len)
{
    *out_len = 0;
    vfs_path_buf b{buf, size, 0};
    const int rc = vfs_getcwd(view, cwd, &b);
    *out_len = b.len;
    return rc;
}

} // namespace

/* ══════════════════════════════════════════════════════════════════════════
 * 0.2.0.2 / J4：vfs_stat（路径版 fstat）宿主验收
 *
 * 覆盖：
 *   1) 路径 stat 文件 / 目录（模式与 st_size）；
 *   2) AT_SYMLINK_NOFOLLOW 对 LNK 返回链接本身，缺省跟随到目标 REG；
 *   3) AT_NO_AUTOMOUNT 接受并忽略（0.2 无自动挂载）；
 *   4) 空路径 + AT_EMPTY_PATH 对 base（path_t）取 inode；缺 base / 缺 flag
 *      → -ENOENT；
 *   5) 白名单外 flags（AT_REMOVEDIR）→ -EINVAL（VFS 层防御，§8 R8）；
 *   6) 不存在的路径 → -ENOENT。
 * 与 vfs_fstat 共享 fill_stat：本测试同时校验 st_size，能反证「不是另一份
 * 填充逻辑」。
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_vfs_stat()
{
    const int E_INVAL = e(EINVAL_V);
    const int E_NOENT = e(ENOENT_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "vstat: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "vstat: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t* sb = mnt->mnt_sb;

    /* 夹具：/f = "hello"(5)，/d 目录，/lnk -> /f */
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "vstat: create /f");
        if (!f) { vfs_view_put(view); return; }
        check(vfs_write(f, "hello", 5) == 5, "vstat: write /f");
        vfs_file_put(f);
    }
    check(vfs_mkdir(view, nullptr, "/d", 0755) == 0, "vstat: mkdir /d");
    check(vfs_symlink(view, nullptr, "/lnk", "/f") == 0, "vstat: symlink /lnk");

    sparrow_stat st{};

    /* ── 1. 路径 stat 文件 / 目录 ── */
    check(vfs_stat(view, {nullptr, "/f"}, 0, &st) == 0 &&
              SPARROW_S_ISREG(st.st_mode) && st.st_size == 5,
          "vstat: /f is REG with size 5");
    check(vfs_stat(view, {nullptr, "/d"}, 0, &st) == 0 &&
              SPARROW_S_ISDIR(st.st_mode),
          "vstat: /d is DIR");

    /* ── 2. NOFOLLOW：LNK 本身；缺省：跟随到目标 ── */
    check(vfs_stat(view, {nullptr, "/lnk"}, AT_SYMLINK_NOFOLLOW, &st) == 0 &&
              SPARROW_S_ISLNK(st.st_mode),
          "vstat: NOFOLLOW /lnk is LNK");
    check(vfs_stat(view, {nullptr, "/lnk"}, 0, &st) == 0 &&
              SPARROW_S_ISREG(st.st_mode) && st.st_size == 5,
          "vstat: default /lnk follows to REG target");

    /* ── 3. AT_NO_AUTOMOUNT 接受并忽略 ── */
    check(vfs_stat(view, {nullptr, "/f"}, AT_NO_AUTOMOUNT, &st) == 0 &&
              SPARROW_S_ISREG(st.st_mode),
          "vstat: AT_NO_AUTOMOUNT accepted and ignored");

    /* ── 4. 空路径 + AT_EMPTY_PATH 对 base ── */
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/d"}, 0, &p) == 0,
              "vstat: walk /d for base");
        if (p.dentry != nullptr) {
            check(vfs_stat(view, {&p, ""}, AT_EMPTY_PATH, &st) == 0 &&
                      SPARROW_S_ISDIR(st.st_mode),
                  "vstat: empty path + AT_EMPTY_PATH stats base /d");
            path_put(p);
        }
    }
    check(vfs_stat(view, {nullptr, ""}, 0, &st) == E_NOENT,
          "vstat: empty path without AT_EMPTY_PATH -> ENOENT");
    check(vfs_stat(view, {nullptr, nullptr}, 0, &st) == E_NOENT,
          "vstat: null path without AT_EMPTY_PATH -> ENOENT");
    check(vfs_stat(view, {nullptr, ""}, AT_EMPTY_PATH, &st) == E_NOENT,
          "vstat: empty path + AT_EMPTY_PATH without base -> ENOENT");

    /* ── 5. 白名单外 flags → EINVAL ── */
    check(vfs_stat(view, {nullptr, "/f"}, AT_REMOVEDIR, &st) == E_INVAL,
          "vstat: AT_REMOVEDIR -> EINVAL");

    /* ── 6. 不存在 ── */
    check(vfs_stat(view, {nullptr, "/nope"}, 0, &st) == E_NOENT,
          "vstat: missing path -> ENOENT");

    /* 收尾 */
    check(vfs_unlink(view, nullptr, "/lnk") == 0, "vstat: cleanup /lnk");
    check(vfs_unlink(view, nullptr, "/f") == 0, "vstat: cleanup /f");
    check(vfs_rmdir(view, nullptr, "/d") == 0, "vstat: cleanup /d");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "vstat: umount / -> 0");
    check_u64(g_dcache.nr_entries, 0, "vstat: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "vstat: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* WP 9C-V：未锁 walker 加 s_vfs_lock(shared) 回归。
 * 每个入口调用一次，断言宿主 krwlock 桩观测到 shared 取锁计数增加。 */
static void test_walk_shared_lock_regression()
{
    const int E_INVAL = e(EINVAL_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "walklock: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "walklock: mount /");
    if (!mnt) { vfs_view_put(view); return; }
    superblock_t* sb = mnt->mnt_sb;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "walklock: create /f");
    if (f) vfs_file_put(f);
    check(vfs_mkdir(view, nullptr, "/d", 0755) == 0, "walklock: mkdir /d");
    check(vfs_symlink(view, nullptr, "/lnk", "/f") == 0, "walklock: symlink");

    sparrow_stat st{};
    sparrow_statfs sfs{};
    char buf[16];

    uint64_t b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_stat(view, {nullptr, "/f"}, 0, &st) == 0 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_stat takes shared s_vfs_lock");

    path_t dp{};
    check(vfs_path_walk(view, {nullptr, "/d"}, 0, &dp) == 0,
          "walklock: walk /d for AT_EMPTY_PATH");
    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_stat(view, {&dp, ""}, AT_EMPTY_PATH, &st) == 0 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_stat AT_EMPTY_PATH takes shared s_vfs_lock");
    path_put(dp);

    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_truncate(view, nullptr, "/f", 0) == 0 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_truncate takes shared s_vfs_lock");

    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_fallocate(view, {nullptr, "/f"}, {0, 0, 4096}) == 0 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_fallocate takes shared s_vfs_lock");

    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_statfs(view, nullptr, "/", &sfs) == 0 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_statfs takes shared s_vfs_lock");

    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_swapon(view, {nullptr, "/f"}, 0) == -static_cast<int>(EOPNOTSUPP) &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_swapon takes shared s_vfs_lock");

    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_readlink(view, {nullptr, "/lnk"}, buf, sizeof(buf)) == 2 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_readlink takes shared s_vfs_lock");

    path_t cp{};
    b = g_krw_shared_acqs.load(std::memory_order_relaxed);
    check(vfs_chdir(view, nullptr, "/d", &cp) == 0 &&
              g_krw_shared_acqs.load(std::memory_order_relaxed) > b,
          "walklock: vfs_chdir takes shared s_vfs_lock");
    path_put(cp);

    check(vfs_unlink(view, nullptr, "/lnk") == 0, "walklock: cleanup /lnk");
    check(vfs_unlink(view, nullptr, "/f") == 0, "walklock: cleanup /f");
    check(vfs_rmdir(view, nullptr, "/d") == 0, "walklock: cleanup /d");
    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "walklock: umount /");
    check_u64(g_dcache.nr_entries, 0, "walklock: dcache drained");
    check_u64(g_inode_hash.nr_inodes, 0, "walklock: inode_hash drained");
    vfs_view_put(view);
    (void)E_INVAL;
}

static void test_getdents()
{
    const int E_INVAL  = e(EINVAL_V);
    const int E_NOTDIR = e(ENOTDIR_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "dir: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "dir: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t* sb   = mnt->mnt_sb;
    inode_t*      root = sb->s_root->d_inode;

    /* ── 1. 空目录：只有 . / ..，d_ino 分别本目录 / 父，off 1/2，DT_DIR ── */
    {
        file_t* f = getdents_open_dir(view, "/");
        check(f != nullptr, "dir: open / as dir");
        if (!f) { vfs_view_put(view); return; }

        dirent_list dl{};
        const int n = read_dirents(f, 4096, &dl);
        check(n == 48, "dir: empty dir getdents returns 48 bytes");
        check_u64(static_cast<uint64_t>(dl.count), 2, "dir: empty dir has 2 entries");
        check_one(dl, 0, ".",  root->i_ino, 1, DT_DIR, "dir: empty");
        check_one(dl, 1, "..", root->i_ino, 2, DT_DIR, "dir: empty");
        check(dl.aligned && dl.reclen && dl.nul, "dir: empty records well formed");
        check((int64_t)vfs_lseek(f, 0, SEEK_CUR) == 2,
              "dir: vfs advances f_pos to last d_off (2)");

        dirent_list eof{};
        check(read_dirents(f, 4096, &eof) == 0, "dir: EOF returns 0");
        check_u64(static_cast<uint64_t>(eof.count), 0, "dir: EOF has no entries");
        check((int64_t)vfs_lseek(f, 0, SEEK_CUR) == 2,
              "dir: EOF does not move f_pos");

        vfs_file_put(f);
    }

    /* ── 2. 建 f1/f2/link：创建序 + 类型 + d_off 连续 ── */
    check(getdents_make_file(view, "/f1"), "dir: create /f1");
    check(getdents_make_file(view, "/f2"), "dir: create /f2");
    check(vfs_symlink(view, nullptr, "/link", "/f1") == 0, "dir: symlink /link");

    const uint64_t f1_ino   = ino_of(view, "/f1", false);
    const uint64_t f2_ino   = ino_of(view, "/f2", false);
    /* 链接条目持有链接 inode 自己（getdents 不跟随）。 */
    const uint64_t link_ino = ino_nofollow(view, "/link");
    check(link_ino != 0 && link_ino != f1_ino,
          "dir: /link inode differs from its target");

    dirent_list full1{};
    {
        file_t* f = getdents_open_dir(view, "/");
        check(f != nullptr, "dir: reopen /");
        if (!f) { vfs_view_put(view); return; }

        const int n = read_dirents(f, 4096, &full1);
        check(n > 0, "dir: populated getdents returns bytes");
        check_u64(static_cast<uint64_t>(full1.count), 5,
                  "dir: populated root has 5 entries");
        check_one(full1, 0, ".",  root->i_ino, 1, DT_DIR, "dir: seq");
        check_one(full1, 1, "..", root->i_ino, 2, DT_DIR, "dir: seq");
        check_one(full1, 2, "f1", f1_ino, 3, DT_REG, "dir: seq");
        check_one(full1, 3, "f2", f2_ino, 4, DT_REG, "dir: seq");
        check_one(full1, 4, "link", link_ino, 5, DT_LNK, "dir: seq");
        check(full1.e[4].ino != f1_ino,
              "dir: /link entry carries the symlink inode (no follow)");
        check(full1.aligned && full1.reclen && full1.nul,
              "dir: populated records well formed");
        check((int64_t)vfs_lseek(f, 0, SEEK_CUR) == 5,
              "dir: f_pos == last real d_off (5)");

        /* ── 4. lseek(0) 重读与首轮完全一致 ── */
        check(vfs_lseek(f, 0, SEEK_SET) == 0, "dir: lseek 0");
        dirent_list again{};
        check(read_dirents(f, 4096, &again) > 0, "dir: reread returns bytes");
        bool same = (again.count == full1.count);
        for (int i = 0; same && i < full1.count; ++i) {
            same = (again.e[i].ino == full1.e[i].ino) &&
                   (again.e[i].off == full1.e[i].off) &&
                   (again.e[i].type == full1.e[i].type) &&
                   (std::strcmp(again.e[i].name, full1.e[i].name) == 0);
        }
        check(same, "dir: reread after lseek(0) is identical");

        vfs_file_put(f);
    }

    /* ── 3. 分块续读：先只读 2 条，删未读条目 + 建新条目，再续读 ── */
    check(vfs_mkdir(view, nullptr, "/a", 0755) == 0, "dir: mkdir /a");
    check(getdents_make_file(view, "/a/e1"), "dir: create /a/e1");
    check(getdents_make_file(view, "/a/e2"), "dir: create /a/e2");
    check(getdents_make_file(view, "/a/e3"), "dir: create /a/e3");
    check(getdents_make_file(view, "/a/e4"), "dir: create /a/e4");
    const uint64_t a_ino = ino_of(view, "/a", true);
    check(a_ino != 0, "dir: /a ino");
    const uint64_t e1_ino = ino_of(view, "/a/e1", false);
    const uint64_t e2_ino = ino_of(view, "/a/e2", false);
    const uint64_t e4_ino = ino_of(view, "/a/e4", false);
    check(e1_ino != 0 && e2_ino != 0 && e4_ino != 0, "dir: /a entry inos");
    {
        file_t* f = getdents_open_dir(view, "/a");
        check(f != nullptr, "dir: open /a as dir");
        if (!f) { vfs_view_put(view); return; }

        /* 两条记录的字节数 = 24 + 24（"." / ".."）。 */
        dirent_list first{};
        const int n1 = read_dirents(f, 48, &first);
        check(n1 == 48, "dir: chunk1 returns exactly 2 records");
        check_u64(static_cast<uint64_t>(first.count), 2, "dir: chunk1 count");
        check_one(first, 0, ".",  a_ino, 1, DT_DIR, "dir: chunk1");
        check_one(first, 1, "..", root->i_ino, 2, DT_DIR, "dir: chunk1");

        /* 删一个**未读**条目（e3）并建新条目（e5）：旧 cookie 之后继续。 */
        check(vfs_unlink(view, nullptr, "/a/e3") == 0, "dir: unlink unread /a/e3");
        check(getdents_make_file(view, "/a/e5"), "dir: create /a/e5");

        dirent_list second{};
        check(read_dirents(f, 4096, &second) > 0, "dir: chunk2 returns bytes");
        check_u64(static_cast<uint64_t>(second.count), 4, "dir: chunk2 count");
        check_one(second, 0, "e1", e1_ino, 3, DT_REG, "dir: chunk2");
        check_one(second, 1, "e2", e2_ino, 4, DT_REG, "dir: chunk2");
        check_one(second, 2, "e4", e4_ino, 6, DT_REG, "dir: chunk2");
        /* e5 是本轮新建：只断言 off=7（cookie 不复用）与类型/名字。 */
        check_one(second, 3, "e5", second.e[3].ino, 7, DT_REG, "dir: chunk2");
        check(second.e[3].ino != 0, "dir: e5 carries a real ino");

        /* 不重复：两段名字集合不相交，且 e3 不再出现、e5 只出现一次。 */
        bool dup = false;
        for (int i = 0; i < first.count; ++i) {
            for (int j = 0; j < second.count; ++j) {
                if (std::strcmp(first.e[i].name, second.e[j].name) == 0) {
                    dup = true;
                }
            }
        }
        check(!dup, "dir: chunk1/chunk2 have no duplicate names");
        check(first.e[0].ino == a_ino, "dir: /a \".\" d_ino is /a itself");

        vfs_file_put(f);
    }
    {
        /* 清掉 /a 里的文件（e1/e2/e4/e5），准备后面的 parent 用例。 */
        check(vfs_unlink(view, nullptr, "/a/e1") == 0, "dir: unlink /a/e1");
        check(vfs_unlink(view, nullptr, "/a/e2") == 0, "dir: unlink /a/e2");
        check(vfs_unlink(view, nullptr, "/a/e4") == 0, "dir: unlink /a/e4");
        check(vfs_unlink(view, nullptr, "/a/e5") == 0, "dir: unlink /a/e5");
    }

    /* ── 5. `..` 的 d_ino：根 == 自己；子目录 == 父；跨父 rename 跟随新父 ── */
    {
        file_t* f = getdents_open_dir(view, "/a");
        check(f != nullptr && a_ino != 0, "dir: open /a for parent test");
        if (f && a_ino != 0) {
            dirent_list dl{};
            check(read_dirents(f, 4096, &dl) > 0, "dir: /a getdents");
            check_one(dl, 0, ".",  a_ino,    1, DT_DIR, "dir: /a dot");
            check_one(dl, 1, "..", root->i_ino, 2, DT_DIR, "dir: /a dotdot == root");
            vfs_file_put(f);
        }

        check(vfs_mkdir(view, nullptr, "/x", 0755) == 0, "dir: mkdir /x");
        const uint64_t x_ino = ino_of(view, "/x", true);
        check(x_ino != 0, "dir: /x ino");

        /* 跨父移动目录：/a -> /x/a，`..` 必须跟到 /x。 */
        check(vfs_rename(view, {nullptr, "/a"}, {nullptr, "/x/a"}, 0) == 0,
              "dir: rename /a -> /x/a");

        file_t* m = getdents_open_dir(view, "/x/a");
        check(m != nullptr, "dir: open /x/a after rename");
        if (m) {
            dirent_list dl{};
            check(read_dirents(m, 4096, &dl) > 0, "dir: /x/a getdents");
            check_one(dl, 0, ".",  a_ino, 1, DT_DIR, "dir: moved dot");
            check_one(dl, 1, "..", x_ino, 2, DT_DIR,
                      "dir: moved dotdot follows new parent");
            vfs_file_put(m);
        }
    }

    /* ── 6. 错误面：非目录 → ENOTDIR；cap 连一条都放不下 → EINVAL ── */
    {
        file_t* reg = nullptr;
        check(vfs_open(view, {nullptr, "/f1"}, {O_RDONLY, 0}, &reg) == 0,
              "dir: open /f1 regular");
        if (reg) {
            char small[64];
            check(vfs_getdents(reg, small, sizeof(small)) == E_NOTDIR,
                  "dir: getdents on regular -> -ENOTDIR");
            vfs_file_put(reg);
        }

        file_t* d = getdents_open_dir(view, "/");
        check(d != nullptr, "dir: open / for small-cap test");
        if (d) {
            char tiny[8];
            check(vfs_getdents(d, tiny, sizeof(tiny)) == E_INVAL,
                  "dir: cap < one record -> -EINVAL");
            check((int64_t)vfs_lseek(d, 0, SEEK_CUR) == 0,
                  "dir: failed small-cap call leaves f_pos untouched");
            /* 同一条 fd 用足够 cap 继续正常工作（证明没有半写状态）。 */
            dirent_list dl{};
            check(read_dirents(d, 4096, &dl) > 0, "dir: retry after EINVAL");
            check_u64(static_cast<uint64_t>(dl.count), 6, "dir: retry count 6");
            vfs_file_put(d);
        }
    }

    /* ── 7. 收尾：删干净 → umount → 两表归零 ── */
    check(vfs_unlink(view, nullptr, "/f1") == 0, "dir: unlink /f1");
    check(vfs_unlink(view, nullptr, "/f2") == 0, "dir: unlink /f2");
    check(vfs_unlink(view, nullptr, "/link") == 0, "dir: unlink /link");
    check(vfs_rmdir(view, nullptr, "/x/a") == 0, "dir: rmdir /x/a");
    check(vfs_rmdir(view, nullptr, "/x") == 0, "dir: rmdir /x");

    root->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "dir: umount / -> 0");
    check(view->root == nullptr, "dir: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "dir: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "dir: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M5-3：chdir / getcwd（vfs_chdir / vfs_getcwd）
 *
 * 覆盖：
 *   1) 根 cwd：getcwd 得 "/"，out_len == 2；
 *   2) 绝对 chdir("/a") 后再以 /a 为 base 相对 chdir("sub")；相对 open 命中
 *      /a/sub/f；getcwd 得 "/a/sub"；
 *   3) 重命名 cwd：cwd 在 /a/sub 时 rename("/a" → "/b")，getcwd 得 "/b/sub"
 *      （dentry 对象被 d_move，名字/父链更新）；
 *   4) 跨挂载 `..`：chdir("/m") → "/m"；以 cwd 为 base `..` 后仍 "/m"
 *      （停在父挂载的挂载点）；再 `..` → "/"；
 *   5) getcwd 缓冲边界：size == out_len 成功；小 1 字节 → -ERANGE 且
 *      out_len 报所需值；根同规则；
 *   6) chdir 错误面：普通文件 → -ENOTDIR；不存在 → -ENOENT；空串 → -ENOENT；
 *      相对路径 base 属于别的 view → -ENOENT；
 *   7) 收尾计数归零（inode / pages / frames / dcache / inode_hash）。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_cwd()
{
    const int E_NOENT  = e(ENOENT_V);
    const int E_NOTDIR = e(ENOTDIR_V);
    const int E_RANGE  = e(ERANGE_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "cwd: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "cwd: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t* sb       = mnt->mnt_sb;
    tmpfs_sb_info_t* info  = sb->s_fs_info;
    inode_t* root_inode    = sb->s_root->d_inode;

    /* ctx.cwd 的起点：根 path，持引用（与 tmpfs_test 的 mount / 一致）。 */
    path_t cwd{ view->root, view->root->mnt_root };
    path_get(cwd);

    char buf[256];
    uint64_t len = 0;

    /* ── 1. 根 cwd："/" 含 NUL 共 2 字节 ── */
    check(cwd_read(view, cwd, buf, sizeof(buf), &len) == 0,
          "cwd: getcwd(/) -> 0");
    check(std::strcmp(buf, "/") == 0, "cwd: getcwd(/) == \"/\"");
    check_u64(len, 2, "cwd: getcwd(/) out_len == 2");

    /* ── 2. 绝对 + 相对 chdir；相对路径命中 ── */
    check(vfs_mkdir(view, nullptr, "/a", 0755) == 0, "cwd: mkdir /a");
    check(vfs_mkdir(view, nullptr, "/a/sub", 0755) == 0, "cwd: mkdir /a/sub");

    path_t a{};
    check(vfs_chdir(view, &cwd, "/a", &a) == 0, "cwd: chdir /a (absolute)");
    check(a.mnt != nullptr && a.dentry != nullptr, "cwd: /a path filled");
    path_put(cwd);            /* 旧引用先放，再转移新引用 */
    cwd = a;

    path_t sub{};
    check(vfs_chdir(view, &cwd, "sub", &sub) == 0,
          "cwd: chdir sub (relative to /a)");
    path_put(cwd);
    cwd = sub;

    check(cwd_read(view, cwd, buf, sizeof(buf), &len) == 0,
          "cwd: getcwd(/a/sub) -> 0");
    check(std::strcmp(buf, "/a/sub") == 0, "cwd: getcwd == \"/a/sub\"");
    check_u64(len, 7, "cwd: /a/sub out_len == 7");

    /* 相对 open / 相对 walk 都以 cwd 为 base；文件真落到 /a/sub/f。 */
    {
        file_t* f = nullptr;
        check(vfs_open(view, {&cwd, "f"}, {O_RDWR | O_CREAT, 0644}, &f) == 0,
              "cwd: open f relative to cwd");
        if (f) {
            check(vfs_write(f, "abc", 3) == 3, "cwd: write via relative fd");
            check((int64_t)vfs_lseek(f, 0, SEEK_SET) == 0, "cwd: lseek 0");
            char rb[8] = {};
            check(vfs_read(f, rb, sizeof(rb)) == 3, "cwd: read back 3");
            check(std::memcmp(rb, "abc", 3) == 0, "cwd: read back abc");
            vfs_file_put(f);
        }

        path_t hit{};
        check(vfs_path_walk(view, {&cwd, "f"}, 0, &hit) == 0,
              "cwd: relative walk hits cwd/f");
        if (hit.dentry != nullptr && hit.dentry->d_parent != nullptr) {
            check(hit.dentry->d_parent->d_inode == cwd.dentry->d_inode,
                  "cwd: cwd/f parent is the cwd dentry");
        }
        path_put(hit);
    }

    /* ── 3. 重命名 cwd：/a → /b，cwd 的父链跟着 d_move ── */
    check(vfs_rename(view, {&cwd, "/a"}, {&cwd, "/b"}, 0) == 0,
          "cwd: rename /a -> /b");
    check(cwd_read(view, cwd, buf, sizeof(buf), &len) == 0,
          "cwd: getcwd after rename -> 0");
    check(std::strcmp(buf, "/b/sub") == 0, "cwd: getcwd == \"/b/sub\"");
    check_u64(len, 7, "cwd: /b/sub out_len == 7");

    /* 相对名在新父链下仍可达（不是只改了字符串）。 */
    {
        path_t moved{};
        check(vfs_path_walk(view, {&cwd, "f"}, 0, &moved) == 0,
              "cwd: /b/sub/f reachable after rename");
        path_put(moved);
    }

    /* ── 5. 缓冲边界：size == out_len 成功；小 1 → -ERANGE + 所需长度 ── */
    check(cwd_read(view, cwd, buf, len, &len) == 0,
          "cwd: getcwd size == out_len -> 0");
    check(std::strcmp(buf, "/b/sub") == 0, "cwd: exact-size buffer content");

    len = 0;
    check(cwd_read(view, cwd, buf, 6, &len) == E_RANGE,
          "cwd: getcwd size-1 -> -ERANGE");
    check_u64(len, 7, "cwd: ERANGE reports required 7 bytes");

    /* 同样规则对根成立（"/" 需 2 字节）。 */
    {
        path_t root_path{ view->root, view->root->mnt_root };
        path_get(root_path);

        len = 0;
        check(cwd_read(view, root_path, buf, 2, &len) == 0,
              "cwd: root getcwd size 2 -> 0");
        check(std::strcmp(buf, "/") == 0, "cwd: root exact-size content");

        len = 0;
        check(cwd_read(view, root_path, buf, 1, &len) == E_RANGE,
              "cwd: root size 1 -> -ERANGE");
        check_u64(len, 2, "cwd: root ERANGE reports required 2 bytes");

        path_put(root_path);
    }

    /* ── 4. 跨挂载 `..`：停在父挂载的挂载点 ── */
    check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "cwd: mkdir /m");
    {
        tmpfs_mount_opts_t sopts{ 64, 16 };
        vfsmount_t* submnt = nullptr;
        check(vfs_mount_tmpfs(view, "/m", &sopts, &submnt) == 0,
              "cwd: mount sub tmpfs on /m");
        check(submnt != nullptr, "cwd: sub mount returned");

        path_t m{};
        check(vfs_chdir(view, &cwd, "/m", &m) == 0, "cwd: chdir /m");
        path_put(cwd);
        cwd = m;

        check(cwd_read(view, cwd, buf, sizeof(buf), &len) == 0,
              "cwd: getcwd(/m) -> 0");
        check(std::strcmp(buf, "/m") == 0, "cwd: getcwd == \"/m\"");

        /* 子挂载根上的 `..` → 父挂载的挂载点（仍是 "/m"）。 */
        path_t up1{};
        check(vfs_chdir(view, &cwd, "..", &up1) == 0,
              "cwd: chdir .. from submount root");
        path_put(cwd);
        cwd = up1;

        check(cwd_read(view, cwd, buf, sizeof(buf), &len) == 0,
              "cwd: getcwd after cross-mount .. -> 0");
        check(std::strcmp(buf, "/m") == 0,
              "cwd: cross-mount .. stops at the mountpoint");
        check_u64(len, 3, "cwd: /m out_len == 3");

        /* 再 `..`：回到根挂载的 "/"。 */
        path_t up2{};
        check(vfs_chdir(view, &cwd, "..", &up2) == 0, "cwd: second chdir ..");
        path_put(cwd);
        cwd = up2;

        check(cwd_read(view, cwd, buf, sizeof(buf), &len) == 0,
              "cwd: getcwd after second .. -> 0");
        check(std::strcmp(buf, "/") == 0, "cwd: second .. returns to root");

        /* cwd 已不在子挂载里，umount 才不 EBUSY。 */
        check(vfs_umount(view, submnt) == 0, "cwd: umount /m -> 0");
        check(vfs_rmdir(view, nullptr, "/m") == 0, "cwd: rmdir /m");
    }

    /* ── 6. chdir 错误面 ── */
    {
        path_t bad{};

        check(vfs_chdir(view, &cwd, "/b/sub/f", &bad) == E_NOTDIR,
              "cwd: chdir regular file -> -ENOTDIR");
        check(bad.mnt == nullptr && bad.dentry == nullptr,
              "cwd: failed chdir leaves out empty");

        check(vfs_chdir(view, &cwd, "/nope", &bad) == E_NOENT,
              "cwd: chdir nonexistent -> -ENOENT");
        check(vfs_chdir(view, &cwd, "", &bad) == E_NOENT,
              "cwd: chdir empty string -> -ENOENT");

        /* 相对路径的 base 属于别的 view：不许跨 view 走。 */
        vfs_view_t* other = vfs_view_create();
        check(other != nullptr, "cwd: second view_create");
        if (other) {
            vfsmount_t* omnt = nullptr;
            check(vfs_mount_tmpfs(other, "/", &opts, &omnt) == 0,
                  "cwd: mount second view root");
            if (omnt) {
                path_t obase{ other->root, other->root->mnt_root };
                path_get(obase);
                check(vfs_chdir(view, &obase, "sub", &bad) == E_NOENT,
                      "cwd: relative base of another view -> -ENOENT");
                path_put(obase);

                omnt->mnt_sb->s_root->d_inode->i_nlink = 0;
                check(vfs_umount(other, omnt) == 0,
                      "cwd: umount second view root");
            }
            vfs_view_put(other);
        }
    }

    /* ── 7. 收尾：删干净 → umount → 计数归零 ── */
    check(vfs_unlink(view, nullptr, "/b/sub/f") == 0, "cwd: unlink /b/sub/f");
    check(vfs_rmdir(view, nullptr, "/b/sub") == 0, "cwd: rmdir /b/sub");
    check(vfs_rmdir(view, nullptr, "/b") == 0, "cwd: rmdir /b");

    /* cwd 仍持根 path：必须在 umount 前放掉。 */
    path_put(cwd);
    check(cwd.mnt == nullptr && cwd.dentry == nullptr,
          "cwd: path_put clears cwd handle");

    check_u64(info->nr_inodes, 1, "cwd: only root inode left");
    check_u64(info->nr_pages, 0, "cwd: no pages allocated");
    check(g_frames_outstanding == 0, "cwd: no frame leak");

    root_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "cwd: umount / -> 0");
    check(view->root == nullptr, "cwd: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "cwd: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "cwd: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M6-1：truncate / fallocate（vfs_truncate / vfs_fallocate + tmpfs 后端）
 *
 * 覆盖：
 *   1) truncate 往返：写 10 → 截 4（读 4 + EOF）→ 长 8（[4,8) 零）→ 在 [6,8)
 *      写 XY → 截 6 → 再长 8，确认 [6,8) 不暴露旧数据（I9）；
 *   2) mode 0：空文件预分配 4096 → size/blocks/nr_pages、读全零；已有字节区
 *      再 fallocate 不覆盖内容；off=4096 追加预分配把 size 推到 8192；
 *   3) KEEP_SIZE：空文件 [8192,12288) 预分配 → size 仍 0；truncate 12288 后
 *      读到零；
 *   4) PUNCH_HOLE|KEEP_SIZE："hello world" 打 [0,5)；3 页文件打 [1000,11000)
 *      （非页对齐边缘 + 释放整页 1 页），size 不变；
 *   5) 错误面：ZERO_RANGE / PUNCH 单独 → EOPNOTSUPP；len 0 → EINVAL；
 *      目录 → EISDIR；off+len 溢出 → EFBIG；路径不存在 → ENOENT；
 *   6) ENOSPC：max_pages=2 时一次要 3 页 → ENOSPC 且 nr_pages 不变；
 *   7) 收尾计数归零（inode/pages/frames/dcache/inode_hash）。
 * ══════════════════════════════════════════════════════════════════════════ */

static int64_t falloc_read_at(file_t* f, uint64_t off, void* buf, uint64_t len)
{
    if (vfs_lseek(f, static_cast<int64_t>(off), SEEK_SET) !=
        static_cast<int64_t>(off)) {
        return -1;
    }
    return vfs_read(f, buf, len);
}

static int64_t falloc_write_at(file_t* f, uint64_t off, const void* buf,
                               uint64_t len)
{
    if (vfs_lseek(f, static_cast<int64_t>(off), SEEK_SET) !=
        static_cast<int64_t>(off)) {
        return -1;
    }
    return vfs_write(f, buf, len);
}

static uint64_t falloc_size(file_t* f)
{
    sparrow_stat st{};
    if (vfs_fstat(f, &st) != 0) return ~0ull;
    return static_cast<uint64_t>(st.st_size);
}

static bool bytes_are(const uint8_t* p, uint64_t n, uint8_t v)
{
    for (uint64_t i = 0; i < n; ++i) {
        if (p[i] != v) return false;
    }
    return true;
}

static void test_fallocate()
{
    const int E_INVAL     = e(EINVAL_V);
    const int E_ISDIR     = e(EISDIR_V);
    const int E_NOSPC     = e(ENOSPC_V);
    const int E_OPNOTSUPP = e(EOPNOTSUPP_V);
    const int E_FBIG      = e(EFBIG_V);
    const int E_NOENT     = e(ENOENT_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "falloc: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "falloc: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t*    sb   = mnt->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    inode_t*         root_inode = sb->s_root->d_inode;

    /* ── 1. truncate 往返 + I9（缩小后再增长不暴露旧数据）── */
    {
        file_t* t = nullptr;
        check(vfs_open(view, {nullptr, "/t"}, {O_RDWR | O_CREAT, 0644}, &t) == 0,
              "falloc: open /t");
        if (!t) { std::printf("##TMPFS_UNIT_FAIL## falloc /t open\n"); }
        else {
            check(vfs_write(t, "abcdefghij", 10) == 10, "falloc: write 10 -> 10");
            check(vfs_truncate(view, nullptr, "/t", 4) == 0,
                  "falloc: truncate /t 4");
            check_u64(falloc_size(t), 4, "falloc: /t size 4");

            char rb[16];
            std::memset(rb, 0x7F, sizeof rb);
            check(falloc_read_at(t, 0, rb, 4) == 4, "falloc: read 4 after shrink");
            check(std::memcmp(rb, "abcd", 4) == 0, "falloc: [0,4) == abcd");
            check(falloc_read_at(t, 4, rb, 4) == 0, "falloc: read at EOF -> 0");

            check(vfs_truncate(view, nullptr, "/t", 8) == 0,
                  "falloc: regrow /t 8");
            check(falloc_read_at(t, 0, rb, 8) == 8, "falloc: read 8 after regrow");
            check(std::memcmp(rb, "abcd", 4) == 0, "falloc: grow keeps abcd");
            check(bytes_are(reinterpret_cast<uint8_t*>(rb) + 4, 4, 0),
                  "falloc: grow [4,8) zeroed (I9)");

            /* 在 [6,8) 落旧数据，再缩小、再增长：旧数据不得复活。 */
            check(falloc_write_at(t, 6, "XY", 2) == 2, "falloc: write XY at 6");
            check(vfs_truncate(view, nullptr, "/t", 6) == 0,
                  "falloc: truncate /t 6");
            check(vfs_truncate(view, nullptr, "/t", 8) == 0,
                  "falloc: regrow /t 8 again");
            check(falloc_read_at(t, 0, rb, 8) == 8, "falloc: read 8 final");
            check(std::memcmp(rb, "abcd", 4) == 0, "falloc: abcd preserved");
            check(bytes_are(reinterpret_cast<uint8_t*>(rb) + 4, 4, 0),
                  "falloc: [4,8) zeroed after shrink/regrow");

            vfs_file_put(t);
        }
    }

    /* ── 2. mode 0：预分配缺失页 + 扩展 size，不覆盖已有数据 ── */
    {
        file_t* p = nullptr;
        check(vfs_open(view, {nullptr, "/p"}, {O_RDWR | O_CREAT, 0644}, &p) == 0,
              "falloc: open /p");
        if (!p) { std::printf("##TMPFS_UNIT_FAIL## falloc /p open\n"); }
        else {
            const uint64_t pages0 = info->nr_pages;
            check_u64(falloc_size(p), 0, "falloc: /p empty");

            check(vfs_fallocate(view, {nullptr, "/p"}, {0, 0, 4096}) == 0,
                  "falloc: mode0 [0,4096) -> 0");
            check_u64(falloc_size(p), 4096, "falloc: /p size 4096");
            check_u64(info->nr_pages, pages0 + 1, "falloc: /p nr_pages +1");

            sparrow_stat st{};
            check(vfs_fstat(p, &st) == 0, "falloc: fstat /p");
            check_u64(static_cast<uint64_t>(st.st_blocks), 8,
                      "falloc: /p st_blocks == 8");

            uint8_t* zb = new uint8_t[4096];
            if (zb) {
                std::memset(zb, 0x5A, 4096);
                check(falloc_read_at(p, 0, zb, 4096) == 4096,
                      "falloc: read preallocated page -> 4096");
                check(bytes_are(zb, 4096, 0), "falloc: preallocated page all zero");
                delete[] zb;
            }

            /* 已有页再 fallocate：内容不覆盖、不重复计费。 */
            check(falloc_write_at(p, 0, "hello", 5) == 5, "falloc: write hello");
            check(vfs_fallocate(view, {nullptr, "/p"}, {0, 0, 4096}) == 0,
                  "falloc: mode0 again -> 0");
            check_u64(info->nr_pages, pages0 + 1,
                      "falloc: existing page not reallocated");
            char hb[8];
            check(falloc_read_at(p, 0, hb, 5) == 5, "falloc: read hello back");
            check(std::memcmp(hb, "hello", 5) == 0,
                  "falloc: existing bytes untouched");

            /* 追加预分配：size 推到 8192，第二页 +1。 */
            check(vfs_fallocate(view, {nullptr, "/p"}, {0, 4096, 4096}) == 0,
                  "falloc: mode0 [4096,8192) -> 0");
            check_u64(falloc_size(p), 8192, "falloc: /p size 8192");
            check_u64(info->nr_pages, pages0 + 2, "falloc: /p nr_pages +2");

            vfs_file_put(p);
        }
    }

    /* ── 3. KEEP_SIZE：预分配但不改 size ── */
    {
        file_t* k = nullptr;
        check(vfs_open(view, {nullptr, "/k"}, {O_RDWR | O_CREAT, 0644}, &k) == 0,
              "falloc: open /k");
        if (!k) { std::printf("##TMPFS_UNIT_FAIL## falloc /k open\n"); }
        else {
            const uint64_t pages0 = info->nr_pages;
            check(vfs_fallocate(view, {nullptr, "/k"}, {FALLOC_FL_KEEP_SIZE, 8192, 4096}) == 0,
                  "falloc: KEEP_SIZE [8192,12288) -> 0");
            check_u64(falloc_size(k), 0, "falloc: KEEP_SIZE leaves size 0");
            check_u64(info->nr_pages, pages0 + 1, "falloc: KEEP_SIZE allocates 1");

            check(vfs_truncate(view, nullptr, "/k", 12288) == 0,
                  "falloc: truncate /k 12288");
            uint8_t kb[4096];
            std::memset(kb, 0x5A, sizeof kb);
            check(falloc_read_at(k, 8192, kb, 4096) == 4096,
                  "falloc: read [8192,12288) -> 4096");
            check(bytes_are(kb, 4096, 0),
                  "falloc: KEEP_SIZE range reads zero");

            vfs_file_put(k);
        }
    }

    /* ── 4. PUNCH_HOLE|KEEP_SIZE：释放整页 + 零化非对齐边缘，size 不变 ── */
    {
        file_t* h = nullptr;
        check(vfs_open(view, {nullptr, "/h"}, {O_RDWR | O_CREAT, 0644}, &h) == 0,
              "falloc: open /h");
        if (!h) { std::printf("##TMPFS_UNIT_FAIL## falloc /h open\n"); }
        else {
            check(vfs_write(h, "hello world", 11) == 11,
                  "falloc: write hello world");
            check(vfs_fallocate(view, {nullptr, "/h"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 5}) == 0,
                  "falloc: punch [0,5) -> 0");
            check_u64(falloc_size(h), 11, "falloc: punch keeps size 11");
            char hb[16];
            check(falloc_read_at(h, 0, hb, 11) == 11, "falloc: read 11 after punch");
            check(bytes_are(reinterpret_cast<uint8_t*>(hb), 5, 0),
                  "falloc: punched [0,5) zeroed");
            check(std::memcmp(hb + 5, " world", 6) == 0,
                  "falloc: [5,11) == ' world'");
            vfs_file_put(h);
        }
    }

    /* 3 页文件打非页对齐中间洞：边缘零化、整页释放、size 不变。 */
    {
        file_t* h3 = nullptr;
        check(vfs_open(view, {nullptr, "/h3"}, {O_RDWR | O_CREAT, 0644}, &h3) == 0,
              "falloc: open /h3");
        if (!h3) { std::printf("##TMPFS_UNIT_FAIL## falloc /h3 open\n"); }
        else {
            uint8_t* pat = new uint8_t[12288];
            if (pat) {
                std::memset(pat, 0xAA, 12288);
                check(vfs_write(h3, pat, 12288) == 12288,
                      "falloc: write 3 pages -> 12288");
                const uint64_t pages0 = info->nr_pages;
                check(vfs_fallocate(view, {nullptr, "/h3"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 1000, 10000}) == 0,
                      "falloc: punch [1000,11000) -> 0");
                check_u64(falloc_size(h3), 12288, "falloc: /h3 size unchanged");
                check_u64(info->nr_pages, pages0 - 1,
                          "falloc: punch releases middle page only");

                uint8_t rb[12288];
                std::memset(rb, 0x5A, sizeof rb);
                check(falloc_read_at(h3, 0, rb, 12288) == 12288,
                      "falloc: read /h3 -> 12288");
                check(bytes_are(rb, 1000, 0xAA), "falloc: head [0,1000) intact");
                check(bytes_are(rb + 1000, 4096 - 1000, 0),
                      "falloc: [1000,4096) zeroed");
                check(bytes_are(rb + 4096, 4096, 0),
                      "falloc: released page reads zero");
                check(bytes_are(rb + 8192, 11000 - 8192, 0),
                      "falloc: [8192,11000) zeroed");
                check(bytes_are(rb + 11000, 12288 - 11000, 0xAA),
                      "falloc: tail [11000,12288) intact");
                delete[] pat;
            }
            vfs_file_put(h3);
        }
    }

    /* ── 5. 错误面 ── */
    {
        file_t* e1 = nullptr;
        check(vfs_open(view, {nullptr, "/e"}, {O_RDWR | O_CREAT, 0644}, &e1) == 0,
              "falloc: open /e");
        check(vfs_fallocate(view, {nullptr, "/e"}, {FALLOC_FL_ZERO_RANGE, 0, 4096})
                  == E_OPNOTSUPP,
              "falloc: ZERO_RANGE -> -EOPNOTSUPP");
        check(vfs_fallocate(view, {nullptr, "/e"}, {FALLOC_FL_PUNCH_HOLE, 0, 4096})
                  == E_OPNOTSUPP,
              "falloc: PUNCH without KEEP_SIZE -> -EOPNOTSUPP");
        check(vfs_fallocate(view, {nullptr, "/e"}, {FALLOC_FL_KEEP_SIZE | FALLOC_FL_ZERO_RANGE, 0, 4096})
                  == E_OPNOTSUPP,
              "falloc: KEEP_SIZE|ZERO_RANGE -> -EOPNOTSUPP");
        check(vfs_fallocate(view, {nullptr, "/e"}, {0, 0, 0}) == E_INVAL,
              "falloc: len 0 -> -EINVAL");
        check(vfs_fallocate(view, {nullptr, "/e"}, {0, ~0ull - 1, 4}) == E_FBIG,
              "falloc: off+len overflow -> -EFBIG");
        check(vfs_fallocate(view, {nullptr, "/nope"}, {0, 0, 4096}) == E_NOENT,
              "falloc: missing path -> -ENOENT");

        check(vfs_mkdir(view, nullptr, "/d", 0755) == 0, "falloc: mkdir /d");
        check(vfs_fallocate(view, {nullptr, "/d"}, {0, 0, 4096}) == E_ISDIR,
              "falloc: directory -> -EISDIR");

        if (e1) vfs_file_put(e1);
    }

    /* ── 6. ENOSPC：max_pages=2 时一次要 3 页，必须在分配前判定 ── */
    {
        vfs_view_t* v2 = vfs_view_create();
        check(v2 != nullptr, "falloc: view2_create");
        if (v2) {
            vfsmount_t* mnt2 = nullptr;
            tmpfs_mount_opts_t opts2{ 2, 16 };
            check(vfs_mount_tmpfs(v2, "/", &opts2, &mnt2) == 0,
                  "falloc: view2 mount (max_pages=2)");
            if (mnt2) {
                tmpfs_sb_info_t* info2 = mnt2->mnt_sb->s_fs_info;
                file_t* f2 = nullptr;
                check(vfs_open(v2, {nullptr, "/f"}, {O_RDWR | O_CREAT, 0644}, &f2) == 0,
                      "falloc: view2 open /f");
                if (f2) {
                    check(vfs_fallocate(v2, {nullptr, "/f"}, {0, 0, 12288}) == E_NOSPC,
                          "falloc: ENOSPC before allocating any page");
                    check_u64(info2->nr_pages, 0,
                              "falloc: ENOSPC leaves nr_pages 0");
                    check_u64(falloc_size(f2), 0, "falloc: ENOSPC leaves size 0");

                    check(vfs_fallocate(v2, {nullptr, "/f"}, {0, 0, 8192}) == 0,
                          "falloc: exact budget [0,8192) -> 0");
                    check_u64(info2->nr_pages, 2, "falloc: budget page count == 2");
                    vfs_file_put(f2);
                }
                check(vfs_unlink(v2, nullptr, "/f") == 0, "falloc: view2 unlink /f");
                mnt2->mnt_sb->s_root->d_inode->i_nlink = 0;
                check(vfs_umount(v2, mnt2) == 0, "falloc: view2 umount");
            }
            vfs_view_put(v2);
        }
    }

    /* ── 6b. J5：fd 版助手（ftruncate / fallocate_at / pread / pwrite）── */
    {
        file_t* fd = nullptr;
        check(vfs_open(view, {nullptr, "/fd"}, {O_RDWR | O_CREAT, 0644}, &fd) == 0,
              "fdj5: open /fd");
        if (fd) {
            /* ftruncate 与路径版一致：同一文件两种入口得到同一尺寸/内容。 */
            check(vfs_write(fd, "abcdefghij", 10) == 10, "fdj5: write 10");
            check(vfs_ftruncate(fd, 4) == 0, "fdj5: ftruncate 4");
            check_u64(falloc_size(fd), 4, "fdj5: ftruncate size 4");

            char b[16];
            check(falloc_read_at(fd, 0, b, 4) == 4, "fdj5: read 4");
            check(std::memcmp(b, "abcd", 4) == 0, "fdj5: [0,4) abcd");

            check(vfs_truncate(view, nullptr, "/fd", 6) == 0,
                  "fdj5: path truncate 6");
            check_u64(falloc_size(fd), 6, "fdj5: path truncate size 6");

            /* fallocate_at：mode0 扩展 + KEEP_SIZE/PUNCH 打洞 + 错误面。 */
            check(vfs_fallocate_at(fd, 0, 0, 4096) == 0,
                  "fdj5: fallocate_at mode0");
            check_u64(falloc_size(fd), 4096, "fdj5: fallocate_at grows size");
            check(vfs_fallocate_at(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                                   0, 4) == 0,
                  "fdj5: fallocate_at punch");
            check(falloc_read_at(fd, 0, b, 4) == 4, "fdj5: punch read 4");
            check(bytes_are(reinterpret_cast<uint8_t*>(b), 4, 0),
                  "fdj5: punched [0,4) zero");
            check_u64(falloc_size(fd), 4096, "fdj5: punch keeps size");
            check(vfs_fallocate_at(fd, FALLOC_FL_ZERO_RANGE, 0, 1) == E_OPNOTSUPP,
                  "fdj5: fallocate_at bad mode -> -EOPNOTSUPP");
            check(vfs_fallocate_at(fd, 0, 0, 0) == E_INVAL,
                  "fdj5: fallocate_at len 0 -> -EINVAL");

            /* pread/pwrite 不推进真实 f_pos（§8 R3）。 */
            check(vfs_lseek(fd, 0, SEEK_SET) == 0, "fdj5: lseek 0");
            const uint64_t pos0 =
                static_cast<uint64_t>(vfs_lseek(fd, 0, SEEK_CUR));
            check(vfs_pwrite(fd, "XY", 2, 8) == 2, "fdj5: pwrite at 8");
            check_u64(static_cast<uint64_t>(vfs_lseek(fd, 0, SEEK_CUR)), pos0,
                      "fdj5: pwrite does not move f_pos");

            std::memset(b, 0, sizeof b);
            check(vfs_pread(fd, b, 2, 8) == 2, "fdj5: pread at 8");
            check(std::memcmp(b, "XY", 2) == 0, "fdj5: pread bytes");
            check_u64(static_cast<uint64_t>(vfs_lseek(fd, 0, SEEK_CUR)), pos0,
                      "fdj5: pread does not move f_pos");

            /* 快照不参与 f_count / 不持 inode 引用：助手前后计数不变。 */
            const uint32_t cnt0 = fd->f_count;
            check(vfs_pread(fd, b, 1, 0) == 1, "fdj5: pread count probe");
            check(vfs_pwrite(fd, "Z", 1, 0) == 1, "fdj5: pwrite count probe");
            check_u64(fd->f_count, cnt0, "fdj5: snapshot leaves f_count");

            vfs_file_put(fd);
        }

        /* pwrite 对 O_APPEND 文件不追加：写 offset 0，size 不变（D-g）。 */
        file_t* ap = nullptr;
        check(vfs_open(view, {nullptr, "/fda"}, {O_RDWR | O_CREAT | O_APPEND, 0644}, &ap) == 0, "fdj5: open O_APPEND");
        if (ap) {
            check(vfs_write(ap, "ab", 2) == 2, "fdj5: append write ab");
            const uint64_t end0 = falloc_size(ap);
            const uint64_t pos1 =
                static_cast<uint64_t>(vfs_lseek(ap, 0, SEEK_CUR));
            check(vfs_pwrite(ap, "Q", 1, 0) == 1, "fdj5: pwrite O_APPEND off 0");
            check_u64(falloc_size(ap), end0, "fdj5: pwrite does not append");
            check_u64(static_cast<uint64_t>(vfs_lseek(ap, 0, SEEK_CUR)), pos1,
                      "fdj5: append file f_pos unchanged");

            char q[4];
            check(vfs_pread(ap, q, 2, 0) == 2, "fdj5: read back pwrite");
            check(q[0] == 'Q' && q[1] == 'b',
                  "fdj5: O_APPEND pwrite lands at offset 0");
            vfs_file_put(ap);
        }
    }

    /* ── 7. 收尾：删干净 → umount → 计数归零 ── */
    check(vfs_unlink(view, nullptr, "/t") == 0, "falloc: unlink /t");
    check(vfs_unlink(view, nullptr, "/p") == 0, "falloc: unlink /p");
    check(vfs_unlink(view, nullptr, "/k") == 0, "falloc: unlink /k");
    check(vfs_unlink(view, nullptr, "/h") == 0, "falloc: unlink /h");
    check(vfs_unlink(view, nullptr, "/h3") == 0, "falloc: unlink /h3");
    check(vfs_unlink(view, nullptr, "/e") == 0, "falloc: unlink /e");
    check(vfs_unlink(view, nullptr, "/fd") == 0, "falloc: unlink /fd");
    check(vfs_unlink(view, nullptr, "/fda") == 0, "falloc: unlink /fda");
    check(vfs_rmdir(view, nullptr, "/d") == 0, "falloc: rmdir /d");

    check_u64(info->nr_inodes, 1, "falloc: only root inode left");
    check_u64(info->nr_pages, 0, "falloc: no pages left");
    check(g_frames_outstanding == 0, "falloc: no frame leak");

    root_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "falloc: umount / -> 0");
    check(view->root == nullptr, "falloc: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "falloc: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "falloc: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M6-2：statfs + 限额 / ENOSPC 对账
 *
 * 口径（结构草案 §5.2）：f_type=s_magic；f_bsize=f_frsize=4096；
 * f_blocks=max_pages；f_bfree=f_bavail=max_pages-nr_pages；f_files=max_inodes；
 * f_ffree=max_inodes-nr_inodes；f_namelen=s_max_name_len；f_flags=s_flags；
 * f_fsid 是按 ABI 拆成两个 int32 的 s_dev。
 *
 * 另证：计数随写页/建 inode 下降、truncate/unlink 回升；max_pages 写满后
 * 第 17 页 -ENOSPC；max_inodes 写满后 mkdir/create -ENOSPC；空 view / 不存在
 * 路径 / 后端 statfs 为空三条错误面；收尾计数归零。
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_statfs()
{
    const int E_INVAL      = e(EINVAL_V);
    const int E_NOENT      = e(ENOENT_V);
    const int E_NOSPC      = e(ENOSPC_V);
    const int E_OPNOTSUPP  = e(EOPNOTSUPP_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "statfs: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 16, 8 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "statfs: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t*    sb   = mnt->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    inode_t*         root_inode = sb->s_root->d_inode;

    /* ── 1. 新挂载的全量字段 ── */
    sparrow_statfs st{};
    check(vfs_statfs(view, nullptr, "/", &st) == 0, "statfs: root statfs");
    check_u64(static_cast<uint64_t>(st.f_type), TMPFS_MAGIC,
              "statfs: type == TMPFS_MAGIC");
    check_u64(static_cast<uint64_t>(st.f_bsize), 4096, "statfs: bsize 4096");
    check_u64(static_cast<uint64_t>(st.f_frsize), 4096, "statfs: frsize 4096");
    check_u64(st.f_blocks, 16, "statfs: blocks 16");
    check_u64(st.f_bfree, 16, "statfs: bfree 16");
    check_u64(st.f_bavail, 16, "statfs: bavail 16");
    check_u64(st.f_files, 8, "statfs: files 8");
    check_u64(st.f_ffree, 7, "statfs: ffree 7 (root occupies one)");
    check_u64(static_cast<uint64_t>(st.f_namelen), 255, "statfs: namelen 255");

    /* f_flags 只反映 s_flags（0.2.0 恒 0），不是 f_flag 能力位。 */
    check(sb->s_flags == 0 && st.f_flags == 0,
          "statfs: f_flags == s_flags == 0");
    check(st.f_fsid.val[0] ==
              static_cast<int32_t>(static_cast<uint32_t>(sb->s_dev)),
          "statfs: fsid low half == s_dev low");
    check(st.f_fsid.val[1] ==
              static_cast<int32_t>(static_cast<uint32_t>(sb->s_dev >> 32)),
          "statfs: fsid high half == s_dev high");
    check(st.f_spare[0] == 0 && st.f_spare[1] == 0 &&
              st.f_spare[2] == 0 && st.f_spare[3] == 0,
          "statfs: f_spare all zero");

    /* 空路径 = view 根。 */
    sparrow_statfs st_root{};
    check(vfs_statfs(view, nullptr, "", &st_root) == 0 &&
              st_root.f_blocks == 16,
          "statfs: empty path resolves to view root");

    /* ── 2. 写一页 + 建文件 → bfree / ffree 下降；truncate / unlink 回升 ── */
    uint8_t pg[4096];
    std::memset(pg, 0xAB, sizeof pg);

    file_t* a = nullptr;
    check(vfs_open(view, {nullptr, "/a"}, {O_RDWR | O_CREAT, 0644}, &a) == 0,
          "statfs: open /a");
    if (a) {
        check(vfs_write(a, pg, 4096) == 4096, "statfs: write one page to /a");
    }
    file_t* b = nullptr;
    check(vfs_open(view, {nullptr, "/b"}, {O_RDWR | O_CREAT, 0644}, &b) == 0,
          "statfs: open /b");
    if (b) vfs_file_put(b);

    check(vfs_statfs(view, nullptr, "/", &st) == 0, "statfs: after /a + /b");
    check_u64(info->nr_pages, 1, "statfs: nr_pages 1");
    check_u64(info->nr_inodes, 3, "statfs: nr_inodes 3 (root,/a,/b)");
    check_u64(st.f_bfree, 15, "statfs: bfree 15 after one page");
    check_u64(st.f_ffree, 5, "statfs: ffree 5 after two inodes");

    check(vfs_unlink(view, nullptr, "/b") == 0, "statfs: unlink /b");
    check(vfs_statfs(view, nullptr, "/", &st) == 0, "statfs: after unlink /b");
    check_u64(st.f_ffree, 6, "statfs: ffree back to 6");

    check(vfs_truncate(view, nullptr, "/a", 0) == 0, "statfs: truncate /a to 0");
    if (a) vfs_file_put(a);
    check(vfs_statfs(view, nullptr, "/", &st) == 0, "statfs: after truncate /a");
    check_u64(st.f_bfree, 16, "statfs: bfree back to 16");
    check(vfs_unlink(view, nullptr, "/a") == 0, "statfs: unlink /a");
    check(vfs_statfs(view, nullptr, "/", &st) == 0, "statfs: after unlink /a");
    check_u64(st.f_ffree, 7, "statfs: ffree back to 7");

    /* ── 3. max_pages 写满：第 16 页成功、第 17 页 -ENOSPC；删一页后再写 ── */
    file_t* full = nullptr;
    check(vfs_open(view, {nullptr, "/full"}, {O_RDWR | O_CREAT, 0644}, &full) == 0,
          "statfs: open /full");
    if (full) {
        bool wrote = true;
        for (int i = 0; i < 16; ++i) {
            if (vfs_write(full, pg, 4096) != 4096) wrote = false;
        }
        check(wrote, "statfs: 16 pages written");

        check(vfs_statfs(view, nullptr, "/", &st) == 0,
              "statfs: after 16 pages");
        check_u64(info->nr_pages, 16, "statfs: nr_pages 16 (full)");
        check_u64(st.f_bfree, 0, "statfs: bfree 0 when full");
        check_u64(st.f_bavail, 0, "statfs: bavail 0 when full");

        check(vfs_write(full, pg, 4096) == E_NOSPC,
              "statfs: 17th page -> -ENOSPC");
        check_u64(info->nr_pages, 16, "statfs: ENOSPC left nr_pages 16");

        /* 截掉末页 → 释放 1 页；再在下一页写回 → 分配成功、bfree 再归 0。 */
        check(vfs_truncate(view, nullptr, "/full", 15 * 4096) == 0,
              "statfs: truncate /full to 15 pages");
        check(vfs_statfs(view, nullptr, "/", &st) == 0,
              "statfs: after truncate one page");
        check_u64(st.f_bfree, 1, "statfs: bfree 1 after freeing one page");

        check(vfs_lseek(full, 16 * 4096, SEEK_SET) == 16 * 4096,
              "statfs: seek beyond EOF");
        check(vfs_write(full, pg, 4096) == 4096,
              "statfs: write succeeds after freeing a page");
        check(vfs_statfs(view, nullptr, "/", &st) == 0,
              "statfs: after refill");
        check_u64(st.f_bfree, 0, "statfs: bfree 0 after refill");

        check(vfs_truncate(view, nullptr, "/full", 0) == 0,
              "statfs: truncate /full to 0");
        vfs_file_put(full);
        check(vfs_unlink(view, nullptr, "/full") == 0, "statfs: unlink /full");
    }

    /* ── 4. max_inodes 写满：8 个 inode（含根）用完后 mkdir/create -ENOSPC ── */
    file_t* many[7] = {};
    for (int i = 0; i < 7; ++i) {
        char p[16];
        std::snprintf(p, sizeof p, "/i%d", i);
        check(vfs_open(view, {nullptr, p}, {O_RDWR | O_CREAT, 0644}, &many[i]) == 0,
              "statfs: create inode file");
    }
    for (int i = 0; i < 7; ++i) {
        if (many[i]) vfs_file_put(many[i]);
    }
    check(vfs_statfs(view, nullptr, "/", &st) == 0,
          "statfs: after 7 inode files");
    check_u64(info->nr_inodes, 8, "statfs: nr_inodes 8 (root + 7)");
    check_u64(st.f_ffree, 0, "statfs: ffree 0 when inodes full");

    check(vfs_mkdir(view, nullptr, "/xd", 0755) == E_NOSPC,
          "statfs: mkdir at inode limit -> -ENOSPC");
    {
        file_t* xf = nullptr;
        check(vfs_open(view, {nullptr, "/xf"}, {O_RDWR | O_CREAT, 0644}, &xf)
                  == E_NOSPC,
              "statfs: create at inode limit -> -ENOSPC");
        check(xf == nullptr, "statfs: failed create clears *out");
    }

    check(vfs_unlink(view, nullptr, "/i0") == 0, "statfs: unlink /i0");
    check(vfs_statfs(view, nullptr, "/", &st) == 0,
          "statfs: after freeing one inode");
    check_u64(st.f_ffree, 1, "statfs: ffree 1 after unlink");
    check(vfs_mkdir(view, nullptr, "/xd", 0755) == 0,
          "statfs: mkdir succeeds after freeing an inode");

    for (int i = 1; i < 7; ++i) {
        char p[16];
        std::snprintf(p, sizeof p, "/i%d", i);
        check(vfs_unlink(view, nullptr, p) == 0, "statfs: unlink inode file");
    }
    check(vfs_rmdir(view, nullptr, "/xd") == 0, "statfs: rmdir /xd");

    check_u64(info->nr_inodes, 1, "statfs: only root inode left");
    check_u64(info->nr_pages, 0, "statfs: no pages left");
    check(g_frames_outstanding == 0, "statfs: no frame leak");

    /* ── 5. 错误面 ── */
    sparrow_statfs est{};
    vfs_view_t* empty_view = vfs_view_create();
    check(empty_view != nullptr, "statfs: empty view_create");
    if (empty_view) {
        check(vfs_statfs(empty_view, nullptr, "/", &est) == E_NOENT,
              "statfs: view without root -> -ENOENT");
        vfs_view_put(empty_view);
    }
    check(vfs_statfs(view, nullptr, "/nope", &est) == E_NOENT,
          "statfs: missing path -> -ENOENT");
    check(vfs_statfs(view, nullptr, "/", nullptr) == E_INVAL,
          "statfs: null out -> -EINVAL");

    /* 后端 statfs 为空 → VFS 翻 -EOPNOTSUPP（不调后端）。 */
    {
        super_ops no_statfs{ sb->s_op->alloc_inode, sb->s_op->destroy_inode,
                             nullptr, sb->s_op->put_super };
        const super_ops* saved = sb->s_op;
        sb->s_op = &no_statfs;
        check(vfs_statfs(view, nullptr, "/", &est) == E_OPNOTSUPP,
              "statfs: backend without statfs -> -EOPNOTSUPP");
        sb->s_op = saved;
    }

    /* ── 6. 收尾：计数归零 ── */
    check(vfs_statfs(view, nullptr, "/", &st) == 0, "statfs: final statfs");
    check_u64(st.f_bfree, 16, "statfs: final bfree 16");
    check_u64(st.f_ffree, 7, "statfs: final ffree 7");

    root_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "statfs: umount / -> 0");
    check(view->root == nullptr, "statfs: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "statfs: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "statfs: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M6-3：mknod 空桩 + fsync + ioctl 错误面
 *
 * 覆盖 §5.2「mknod（0.2.0 进，空桩）」：
 *   1) CHR / BLK：建 inode、stat / rdev 可见；open → -ENODEV（RDONLY / RDWR）；
 *   2) REG：mknod 建普通文件，open / 写 / 读正常；
 *   3) 错误面：FIFO / SOCK / DIR → -EOPNOTSUPP；已存在 → -EEXIST；
 *      父不存在 → -ENOENT；"." / ".." → -EINVAL；
 *   4) fsync：普通 fd 与目录 fd 都是 0；ioctl：合法 file → -ENOTTY、null → -EINVAL；
 *   5) 收尾计数归零。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_mknod()
{
    const int E_INVAL      = e(EINVAL_V);
    const int E_NOENT      = e(ENOENT_V);
    const int E_EXIST      = e(EEXIST_V);
    const int E_OPNOTSUPP  = e(EOPNOTSUPP_V);
    const int E_NODEV      = e(ENODEV_V);
    const int E_NOTTY      = e(ENOTTY_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "mknod: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 64, 16 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "mknod: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t*    sb   = mnt->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;

    /* ── 1. CHR：建 → 路径 walk 读 mode/rdev → open ENODEV ── */
    check(vfs_mknod(view, {nullptr, "/c"}, static_cast<uint32_t>(S_IFCHR) | 0644u, 0x1234u) == 0,
          "mknod: create CHR /c");
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/c"}, 0, &p) == 0,
              "mknod: walk /c");
        inode_t* ino = p.dentry ? p.dentry->d_inode : nullptr;
        check(ino != nullptr, "mknod: /c inode present");
        if (ino) {
            check((ino->i_mode & S_IFMT) == S_IFCHR,
                  "mknod: /c mode is CHR");
            check((ino->i_mode & 07777u) == 0644u,
                  "mknod: /c perms 0644");
            check_u64(ino->i_rdev, 0x1234u, "mknod: /c i_rdev == 0x1234");
            check_u64(ino->i_nlink, 1, "mknod: /c i_nlink == 1");
            check(ino->i_fop == tmpfs_file_ops(),
                  "mknod: /c i_fop is tmpfs file_ops");
        }
        path_put(p);
    }
    {
        file_t* f = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/c"}, {O_RDONLY, 0}, &f) == E_NODEV,
              "mknod: open /c RDONLY -> -ENODEV");
        check(f == nullptr, "mknod: failed device open clears *out");
        check(vfs_open(view, {nullptr, "/c"}, {O_RDWR, 0}, &f) == E_NODEV,
              "mknod: open /c RDWR -> -ENODEV");
        check(f == nullptr, "mknod: failed device open clears *out (RDWR)");
    }

    /* ── 2. BLK：同样可建、open ENODEV、path walk 可见 rdev ── */
    check(vfs_mknod(view, {nullptr, "/b"}, static_cast<uint32_t>(S_IFBLK) | 0600u, 0x5678u) == 0,
          "mknod: create BLK /b");
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/b"}, 0, &p) == 0,
              "mknod: walk /b");
        inode_t* ino = p.dentry ? p.dentry->d_inode : nullptr;
        if (ino) {
            check((ino->i_mode & S_IFMT) == S_IFBLK,
                  "mknod: /b mode is BLK");
            check((ino->i_mode & 07777u) == 0600u,
                  "mknod: /b perms 0600");
            check_u64(ino->i_rdev, 0x5678u, "mknod: /b i_rdev == 0x5678");
        } else {
            check(false, "mknod: /b inode present");
        }
        path_put(p);
    }
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/b"}, {O_RDONLY, 0}, &f) == E_NODEV,
              "mknod: open /b RDONLY -> -ENODEV");
        check(f == nullptr, "mknod: failed BLK open clears *out");
    }

    /* ── 3. REG：mknod 建普通文件，open / 写 / 读正常 ── */
    check(vfs_mknod(view, {nullptr, "/r"}, static_cast<uint32_t>(S_IFREG) | 0644u, 0) == 0,
          "mknod: create REG /r");
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/r"}, {O_RDWR, 0}, &f) == 0,
              "mknod: open /r RDWR");
        if (f) {
            check(vfs_write(f, "hi", 2) == 2, "mknod: write /r");
            check(vfs_lseek(f, 0, SEEK_SET) == 0, "mknod: rewind /r");
            char rb[4] = {};
            check(vfs_read(f, rb, 2) == 2, "mknod: read /r");
            check(rb[0] == 'h' && rb[1] == 'i', "mknod: /r content 'hi'");

            sparrow_stat st{};
            check(vfs_fstat(f, &st) == 0, "mknod: fstat /r");
            check((st.st_mode & S_IFMT) == S_IFREG, "mknod: /r st_mode REG");
            check_u64(st.st_rdev, 0, "mknod: /r st_rdev == 0");

            /* fsync：普通 fd 返回 0（tmpfs 无写回）。 */
            check(vfs_fsync(f) == 0, "mknod: fsync(REG fd) -> 0");
            /* ioctl：合法 file 一律 -ENOTTY。 */
            check(vfs_ioctl(f, 0, 0) == E_NOTTY,
                  "mknod: ioctl(file) -> -ENOTTY");
            vfs_file_put(f);
        }
    }

    /* 目录 fd：fsync → 0；ioctl → -ENOTTY。 */
    {
        file_t* dfd = nullptr;
        check(vfs_open(view, {nullptr, "/"}, {O_RDONLY, 0}, &dfd) == 0,
              "mknod: open / as dir fd");
        if (dfd) {
            check(vfs_fsync(dfd) == 0, "mknod: fsync(dir fd) -> 0");
            check(vfs_ioctl(dfd, 0, 0) == E_NOTTY,
                  "mknod: ioctl(dir fd) -> -ENOTTY");
            vfs_file_put(dfd);
        }
    }
    check(vfs_ioctl(nullptr, 0, 0) == E_INVAL,
          "mknod: ioctl(nullptr) -> -EINVAL");

    /* ── 4. 错误面 ── */
    check(vfs_mknod(view, {nullptr, "/fifo"}, static_cast<uint32_t>(S_IFIFO) | 0644u, 0) == E_OPNOTSUPP,
          "mknod: FIFO -> -EOPNOTSUPP");
    check(vfs_mknod(view, {nullptr, "/sock"}, static_cast<uint32_t>(S_IFSOCK) | 0644u, 0) == E_OPNOTSUPP,
          "mknod: SOCK -> -EOPNOTSUPP");
    check(vfs_mknod(view, {nullptr, "/dir"}, static_cast<uint32_t>(S_IFDIR) | 0755u, 0) == E_OPNOTSUPP,
          "mknod: DIR -> -EOPNOTSUPP (mknod 不建目录)");
    check(vfs_mknod(view, {nullptr, "/c"}, static_cast<uint32_t>(S_IFCHR) | 0644u, 0) == E_EXIST,
          "mknod: existing /c -> -EEXIST");
    check(vfs_mknod(view, {nullptr, "/nope/x"}, static_cast<uint32_t>(S_IFREG) | 0644u, 0) == E_NOENT,
          "mknod: missing parent -> -ENOENT");
    check(vfs_mknod(view, {nullptr, "."}, static_cast<uint32_t>(S_IFREG) | 0644u, 0) == E_INVAL,
          "mknod: \".\" -> -EINVAL");
    check(vfs_mknod(view, {nullptr, ".."}, static_cast<uint32_t>(S_IFREG) | 0644u, 0) == E_INVAL,
          "mknod: \"..\" -> -EINVAL");

    /* ── 5. 收尾：删节点、计数归零 ── */
    check(vfs_unlink(view, nullptr, "/c") == 0, "mknod: unlink /c");
    check(vfs_unlink(view, nullptr, "/b") == 0, "mknod: unlink /b");
    check(vfs_unlink(view, nullptr, "/r") == 0, "mknod: unlink /r");
    check_u64(info->nr_inodes, 1, "mknod: only root inode left");
    check_u64(info->nr_pages, 0, "mknod: no pages allocated");
    check(g_frames_outstanding == 0, "mknod: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "mknod: umount / -> 0");
    check(view->root == nullptr, "mknod: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "mknod: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "mknod: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M7-1：dcache 回收（dcache_prune_unused / dcache_prune_all）
 *
 * 覆盖：
 *   1) 建 /a、/a/f1、/a/f2、/a/sub、/b 后 dput 全部路径引用 → LRU 有条目；
 *      prune_all 后 nr_entries 只剩被钉住的（本用例里为 0），LRU 清空，
 *      g_inode_hash.nr_inodes 不变（目录条目仍持有 inode 引用）；
 *   2) prune 后 reopen /a/f1 内容一致；getdents /a 与 prune 前逐字段相同；
 *      path_walk / fstat 正常（证明 dcache 只是缓存）；
 *   3) prune_unused(1) 只摘 1 条；nr==0 返回 0 且不动链；
 *   4) path_get 钉住的 dentry 与子挂载挂载点不会被摘（仍在哈希里）；
 *   5) prune 后再 umount → dcache / inode_hash 归零；
 *   6) 收尾：inode 计数 / 页帧 / 两张全局表归零。
 * ══════════════════════════════════════════════════════════════════════════ */

static bool prune_dirents_equal(const dirent_list& a, const dirent_list& b)
{
    if (a.count != b.count || a.bytes != b.bytes) return false;
    for (int i = 0; i < a.count; ++i) {
        if (a.e[i].ino != b.e[i].ino) return false;
        if (a.e[i].off != b.e[i].off) return false;
        if (a.e[i].type != b.e[i].type) return false;
        if (std::strcmp(a.e[i].name, b.e[i].name) != 0) return false;
    }
    return true;
}

static void prune_make_file(vfs_view_t* view, const char* path, const char* text)
{
    file_t* f = nullptr;
    char label[128];
    std::snprintf(label, sizeof label, "prune: create %s", path);
    check(vfs_open(view, {nullptr, path}, {O_CREAT | O_RDWR, 0644}, &f) == 0, label);
    if (!f) return;

    const int64_t n = vfs_write(f, text, std::strlen(text));
    std::snprintf(label, sizeof label, "prune: write %s", path);
    check(n == static_cast<int64_t>(std::strlen(text)), label);
    vfs_file_put(f);
}

static void test_prune()
{
    const int E_NOENT = e(ENOENT_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "prune: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "prune: mount /");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t*    sb   = mnt->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;

    /* ── 1. 建树：所有路径操作自己 path_put，dentry 全部进 LRU ── */
    check(vfs_mkdir(view, nullptr, "/a", 0755) == 0, "prune: mkdir /a");
    check(vfs_mkdir(view, nullptr, "/b", 0755) == 0, "prune: mkdir /b");
    check(vfs_mkdir(view, nullptr, "/a/sub", 0755) == 0, "prune: mkdir /a/sub");
    prune_make_file(view, "/a/f1", "aaa");
    prune_make_file(view, "/a/f2", "bbb");

    const uint32_t entries_full = g_dcache.nr_entries;
    const uint32_t inodes_full  = g_inode_hash.nr_inodes;
    check_u64(entries_full, 5, "prune: 5 hashed dentries (a, b, a/sub, a/f1, a/f2)");
    check_u64(inodes_full, 6, "prune: 6 inodes (root + 5)");
    check(g_dcache.lru.size() >= 3,
          "prune: LRU holds the unreferenced dentries (parent may be busy)");

    const uint64_t f1_ino_before = ino_of(view, "/a/f1", false);
    check(f1_ino_before != 0, "prune: /a/f1 ino before prune");

    /* prune 前抓 /a 的目录串做基准（fd 只钉 inode，不钉 dentry）。 */
    dirent_list before{};
    {
        file_t* dfd = getdents_open_dir(view, "/a");
        check(dfd != nullptr, "prune: open /a before prune");
        if (!dfd) { vfs_view_put(view); return; }
        check(read_dirents(dfd, 4096, &before) > 0, "prune: getdents /a before");
        vfs_file_put(dfd);
    }

    /* ── 3a. nr == 0：返回 0，链不动 ── */
    const uint32_t lru_before_zero = static_cast<uint32_t>(g_dcache.lru.size());
    check(dcache_prune_unused(0) == 0, "prune: unused(0) -> 0");
    check_u64(g_dcache.nr_entries, entries_full, "prune: unused(0) keeps entries");
    check_u64(g_dcache.lru.size(), lru_before_zero, "prune: unused(0) keeps LRU");

    /* ── 3b. nr == 1：只摘 1 条（LRU 头的 /a 可能因持有子引用被跳过）── */
    check(dcache_prune_unused(1) == 1, "prune: unused(1) removes exactly 1");
    check_u64(g_dcache.nr_entries, entries_full - 1,
              "prune: nr_entries down by exactly 1");

    /* ── 1/2. prune_all：全部未引用条目被摘，inode 表不变 ── */
    const int removed = dcache_prune_all();
    check(removed == static_cast<int>(entries_full) - 1,
          "prune: prune_all removes the rest (children then parents)");
    check_u64(g_dcache.nr_entries, 0, "prune: all hashed dentries reclaimed");
    check_u64(g_dcache.lru.size(), 0, "prune: LRU emptied");
    check_u64(g_inode_hash.nr_inodes, inodes_full,
              "prune: inode hash unchanged (backend entries still own inodes)");

    /* ── 2. dcache 只是缓存：reopen / getdents / walk / fstat 全部照旧 ── */
    {
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/a/f1"}, {O_RDONLY, 0}, &f) == 0,
              "prune: reopen /a/f1 after prune");
        if (f) {
            char buf[4] = {};
            check(vfs_read(f, buf, 3) == 3, "prune: read /a/f1 after prune");
            check(buf[0] == 'a' && buf[1] == 'a' && buf[2] == 'a',
                  "prune: /a/f1 content survives prune");

            sparrow_stat st{};
            check(vfs_fstat(f, &st) == 0, "prune: fstat /a/f1 after prune");
            check_u64(st.st_ino, f1_ino_before,
                      "prune: reopened fd sees the same inode");
            vfs_file_put(f);
        }
    }
    {
        file_t* dfd = getdents_open_dir(view, "/a");
        check(dfd != nullptr, "prune: reopen /a after prune");
        if (dfd) {
            dirent_list after{};
            check(read_dirents(dfd, 4096, &after) > 0,
                  "prune: getdents /a after prune");
            check(prune_dirents_equal(before, after),
                  "prune: getdents /a identical before/after prune");
            vfs_file_put(dfd);
        }
    }
    {
        path_t p{};
        check(vfs_path_walk(view, {nullptr, "/a/f2"}, 0, &p) == 0,
              "prune: path_walk /a/f2 after prune");
        check(p.dentry != nullptr && p.dentry->d_inode != nullptr,
              "prune: walk repopulates the dentry");
        if (p.dentry && p.dentry->d_inode) {
            check_u64(p.dentry->d_inode->i_ino, ino_of(view, "/a/f2", false),
                      "prune: walk inode matches backend identity");
        }
        path_put(p);
    }
    {
        file_t* f = reinterpret_cast<file_t*>(0x1);
        check(vfs_open(view, {nullptr, "/nope"}, {O_RDONLY, 0}, &f) == E_NOENT,
              "prune: prune does not resurrect removed names");
        check(f == nullptr, "prune: failed open clears *out");
    }

    /* 清掉这一轮新建的 dentry/负项，回到空缓存再测钉住语义。 */
    check(dcache_prune_all() > 0, "prune: reopened cache reclaimed again");
    check_u64(g_dcache.nr_entries, 0, "prune: cache empty before pin test");

    /* ── 4a. path_get 钉住的 dentry 不被摘；其子项照摘 ── */
    check(vfs_mkdir(view, nullptr, "/p", 0755) == 0, "prune: mkdir /p");
    path_t pin{};
    check(vfs_path_walk(view, {nullptr, "/p"}, 0, &pin) == 0, "prune: pin /p");
    prune_make_file(view, "/p/x", "px");
    check_u64(g_dcache.nr_entries, 2, "prune: /p + /p/x hashed");

    check(dcache_prune_all() == 1, "prune: pinned /p survives, /p/x removed");
    check_u64(g_dcache.nr_entries, 1, "prune: only the pinned dentry stays");
    {
        dentry_t* hit = d_lookup(sb, sb->s_root, "p", 1);
        check(hit == pin.dentry, "prune: pinned /p still in the hash");
        if (hit) dput(hit);

        check(g_dcache.lru.is_linked(*pin.dentry) == false,
              "prune: pinned /p is not on the LRU");
    }
    path_put(pin);
    check(dcache_prune_all() == 1, "prune: unpinned /p reclaimed next round");
    check_u64(g_dcache.nr_entries, 0, "prune: cache empty after unpin");
    check(vfs_unlink(view, nullptr, "/p/x") == 0, "prune: unlink /p/x");
    check(vfs_rmdir(view, nullptr, "/p") == 0, "prune: rmdir /p");

    /* ── 4b. 子挂载挂载点不被摘（d_count / d_mount_count 钉住）── */
    check(vfs_mkdir(view, nullptr, "/m", 0755) == 0, "prune: mkdir /m");
    vfsmount_t* sub = nullptr;
    tmpfs_mount_opts_t sopts{ 16, 16 };
    check(vfs_mount_tmpfs(view, "/m", &sopts, &sub) == 0,
          "prune: mount sub tmpfs on /m");
    prune_make_file(view, "/m/x", "mx");
    check_u64(g_dcache.nr_entries, 2, "prune: mountpoint /m + /m/x hashed");

    check(dcache_prune_all() == 1, "prune: mountpoint /m survives, /m/x removed");
    check_u64(g_dcache.nr_entries, 1, "prune: only the mountpoint stays");
    {
        dentry_t* hit = d_lookup(sb, sb->s_root, "m", 1);
        check(hit != nullptr, "prune: mountpoint /m still in the hash");
        if (hit) {
            check_u64(hit->d_mount_count, 1, "prune: /m still has a mount");
            dput(hit);
        }
    }

    check(vfs_unlink(view, nullptr, "/m/x") == 0, "prune: unlink /m/x");
    check(vfs_umount(view, sub) == 0, "prune: umount /m");
    check(dcache_prune_all() == 1, "prune: /m reclaimed after umount");
    check_u64(g_dcache.nr_entries, 0, "prune: cache empty after sub umount");
    check(vfs_rmdir(view, nullptr, "/m") == 0, "prune: rmdir /m");

    /* ── 5. 清理后端条目 → prune → umount → 两张全局表归零 ── */
    check(vfs_unlink(view, nullptr, "/a/f1") == 0, "prune: unlink /a/f1");
    check(vfs_unlink(view, nullptr, "/a/f2") == 0, "prune: unlink /a/f2");
    check(vfs_rmdir(view, nullptr, "/a/sub") == 0, "prune: rmdir /a/sub");
    check(vfs_rmdir(view, nullptr, "/a") == 0, "prune: rmdir /a");
    check(vfs_rmdir(view, nullptr, "/b") == 0, "prune: rmdir /b");

    (void)dcache_prune_all();
    check_u64(g_dcache.nr_entries, 0, "prune: pre-umount dcache empty");

    check_u64(info->nr_pages, 0, "prune: no pages allocated");
    check(g_frames_outstanding == 0, "prune: no frame leak");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "prune: umount / -> 0");
    check(view->root == nullptr, "prune: umount clears view.root");
    check_u64(g_dcache.nr_entries, 0, "prune: g_dcache.nr_entries == 0");
    check_u64(g_dcache.lru.size(), 0, "prune: g_dcache.lru empty");
    check_u64(g_inode_hash.nr_inodes, 0, "prune: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * M7-2：泄漏与计数（churn + 强制 umount）
 *
 * 私有 view 用最小配额（32 页 / 64 inode），循环 64 轮：
 *   mkdir /c → create /c/f → 写 4B → fallocate 1 页 → punch 头 2B →
 *   rename /c/f → /c/g → link /c/g → /c/h → unlink g/h → close → rmdir /c →
 *   dcache_prune_all()
 * 每轮后断言 sb 计数回到「只剩根」：nr_inodes == 1、nr_pages == 0。
 * 循环结束：dcache 已空（umount 前）、无残留 frame；umount 后两张全局表归零。
 *
 * 打洞断言不是为了测 fallocate 本身（data.tmt 已覆盖），而是每轮都确认
 * 「页确实分配过、也确实释放过」——否则 nr_pages 归零可能是根本没分配。
 * ══════════════════════════════════════════════════════════════════════════ */

static void test_churn()
{
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "churn: view_create");
    if (!view) return;

    vfsmount_t* mnt = nullptr;
    tmpfs_mount_opts_t opts{ 32, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "churn: mount / 32 64");
    if (!mnt) { vfs_view_put(view); return; }

    superblock_t*    sb   = mnt->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    check_u64(info->nr_inodes, 1, "churn: one root inode at start");
    check_u64(info->nr_pages, 0, "churn: no pages at start");

    constexpr int kRounds = 64;
    for (int i = 0; i < kRounds; ++i) {
        check(vfs_mkdir(view, nullptr, "/c", 0755) == 0, "churn: mkdir /c");
        check_u64(info->nr_inodes, 2, "churn: mkdir adds one inode");
        check_u64(info->nr_pages, 0, "churn: empty dir holds no page");

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/c/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "churn: create /c/f");
        if (!f) { vfs_view_put(view); return; }

        check(vfs_write(f, "abcd", 4) == 4, "churn: write 4 bytes");
        check_u64(info->nr_pages, 1, "churn: write allocates one page");

        check(vfs_fallocate(view, {nullptr, "/c/f"}, {0, 0, 4096}) == 0,
              "churn: fallocate one page");
        check(vfs_fallocate(view, {nullptr, "/c/f"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 2}) == 0,
              "churn: punch head 2 bytes");

        check(vfs_lseek(f, 0, SEEK_SET) == 0, "churn: lseek 0");
        char buf[4] = {};
        check(vfs_read(f, buf, 4) == 4, "churn: read 4 bytes");
        check(buf[0] == '\0' && buf[1] == '\0' && buf[2] == 'c' && buf[3] == 'd',
              "churn: punched head is zero, tail survives");

        check(vfs_rename(view, {nullptr, "/c/f"}, {nullptr, "/c/g"}, 0) == 0,
              "churn: rename /c/f -> /c/g");
        check(vfs_link(view, {nullptr, "/c/g"}, {nullptr, "/c/h"}) == 0,
              "churn: link /c/g -> /c/h");
        check(vfs_unlink(view, nullptr, "/c/g") == 0, "churn: unlink /c/g");
        check(vfs_unlink(view, nullptr, "/c/h") == 0, "churn: unlink /c/h");

        vfs_file_put(f);   /* 最后一个引用 → orphan inode + 页此刻释放 */
        f = nullptr;

        check(vfs_rmdir(view, nullptr, "/c") == 0, "churn: rmdir /c");
        (void)dcache_prune_all();

        /* 每轮不变量：后端只剩根 inode、没有计费页。 */
        check_u64(info->nr_inodes, 1, "churn: nr_inodes back to 1");
        check_u64(info->nr_pages, 0, "churn: nr_pages back to 0");
    }

    /* 收尾：缓存/帧/全局表全部归零（umount 前后各看一次）。 */
    check_u64(g_dcache.nr_entries, 0, "churn: dcache empty before umount");
    check_u64(g_dcache.lru.size(), 0, "churn: LRU empty before umount");
    check(g_frames_outstanding == 0, "churn: no frame leak");
    check_u64(info->nr_inodes, 1, "churn: only root inode left");
    check_u64(info->nr_pages, 0, "churn: no pages left");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, mnt) == 0, "churn: umount / -> 0");
    check(view->root == nullptr, "churn: umount clears view.root");
    check(view->mounts.empty(), "churn: umount empties view.mounts");
    check_u64(g_dcache.nr_entries, 0, "churn: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "churn: g_inode_hash.nr_inodes == 0");
    check(g_frames_outstanding == 0, "churn: no frame leak after umount");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * H-2：inode host 接线 + read_kernel 读接口宿主验收
 *   覆盖：host.klass / tree.klass / host.ops / tree.host；range_ok 忽略
 *         window_size 按 i_size；read_kernel 对已驻留页 / 洞 / EOF 语义
 *         （不分配源页）；vfs_inode_read_kernel 包装（参数/溢出校验 + 直通）。
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_h2_inode_read_and_host()
{
    const int E_EFBIG = e(EFBIG_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "h2: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h2: mount /");
    if (!root) { vfs_view_put(view); return; }

    superblock_t*    sb   = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    dentry_t*        root_d = sb->s_root;

    /* 目录 inode 也接好 host 字段（ops 非空），但不参与页缓存 release。 */
    inode_t* root_ino = root_d->d_inode;
    check(root_ino->host.klass == CONTENT_INODE, "h2: dir host.klass == INODE");
    check(root_ino->host.ops == vfs_inode_host_ops(),
          "h2: dir host.ops == vfs_inode_host_ops()");
    check(root_ino->tree.klass == CONTENT_INODE, "h2: dir tree.klass == INODE");

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/h2f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "h2: create /h2f");
    if (!f) { vfs_view_put(view); return; }
    inode_t* ino = f->f_inode;
    check(vfs_write(f, "hello", 5) == 5, "h2: write 5 bytes");

    /* ── 1. host/tree 接线字段 ── */
    check(ino->host.klass == CONTENT_INODE, "h2: REG host.klass == CONTENT_INODE");
    check(ino->host.ops != nullptr && ino->host.ops == vfs_inode_host_ops(),
          "h2: REG host.ops filled");
    check(ino->tree.klass == CONTENT_INODE, "h2: REG tree.klass == CONTENT_INODE");
    check(ino->tree.host == &ino->host, "h2: REG tree.host == &ino->host");

    /* ── 2. range_ok 忽略 window_size，按 i_size 快照 ── */
    ino->host.window_size = 0;   /* 若误读 window_size，5 字节会判越界 */
    check(ino->host.ops->range_ok(&ino->host, 0, 5),
          "h2: range_ok(0,5) true with window_size==0 (ignores window_size)");
    check(!ino->host.ops->range_ok(&ino->host, 0, 6),
          "h2: range_ok(0,6) false at i_size==5");
    check(!ino->host.ops->range_ok(&ino->host, 6, 0),
          "h2: range_ok off>i_size false");
    ino->host.window_size = 1;   /* 若误读 window_size，合法范围也会被拒 */
    check(ino->host.ops->range_ok(&ino->host, 0, 5),
          "h2: range_ok(0,5) true with window_size==1");
    ino->host.window_size = 0;

    /* ── 2b. D1/R-01 range_page_ok：只查页对齐/无溢出，不按 i_size/window 截断 ── */
    check(ino->host.ops->range_page_ok != nullptr,
          "h2: inode host provides range_page_ok");
    if (ino->host.ops->range_page_ok) {
        check(ino->host.ops->range_page_ok(&ino->host, 0, 4096),
              "h2: range_page_ok(0,4096) true despite i_size==5/window==0");
        check(ino->host.ops->range_page_ok(&ino->host, 4096, 4096),
              "h2: range_page_ok beyond i_size true (D7 allows over-EOF map)");
        check(ino->host.ops->range_page_ok(&ino->host, 0, 0),
              "h2: range_page_ok len==0 aligned true");
        check(!ino->host.ops->range_page_ok(&ino->host, 1, 4096),
              "h2: range_page_ok unaligned off false");
        check(!ino->host.ops->range_page_ok(&ino->host, ~0ull, 4096),
              "h2: range_page_ok overflow off+len false");
        check(!ino->host.ops->range_page_ok(&ino->host, 4096, ~0ull),
              "h2: range_page_ok overflow len false");
    }

    /* ── 3. vfs_inode_read_kernel：已驻留页 / 短读 / EOF ── */
    char buf[32];
    std::memset(buf, 0xCC, sizeof buf);
    check(vfs_inode_read_kernel(ino, 0, buf, 5) == 5,
          "h2: read_kernel existing page -> 5");
    check(std::memcmp(buf, "hello", 5) == 0,
          "h2: read_kernel existing page bytes");
    std::memset(buf, 0xCC, sizeof buf);
    check(vfs_inode_read_kernel(ino, 2, buf, 10) == 3,
          "h2: read_kernel near EOF short read -> 3");
    check(std::memcmp(buf, "llo", 3) == 0, "h2: read_kernel short bytes");
    check(vfs_inode_read_kernel(ino, 5, buf, 10) == 0,
          "h2: read_kernel off==size -> 0");

    /* ── 4. 洞：填 0 且不分配源页/不动 nr_pages ── */
    check(ino->i_op->truncate(ino, 5000) == 0, "h2: truncate grow to 5000");
    const uint64_t pages_before = info->nr_pages;
    std::memset(buf, 0xCC, sizeof buf);
    check(vfs_inode_read_kernel(ino, 4096, buf, 10) == 10,
          "h2: read_kernel hole -> 10");
    bool all_zero = true;
    for (int i = 0; i < 10; ++i) if (buf[i] != 0) all_zero = false;
    check(all_zero, "h2: read_kernel hole bytes are zero");
    check_u64(info->nr_pages, pages_before, "h2: hole read allocates no page");

    /* ── 5. 包装层参数校验（不触回调）── */
    check(vfs_inode_read_kernel(ino, 0, nullptr, 0) == 0,
          "h2: wrapper len==0 allows null kbuf -> 0");
    check(vfs_inode_read_kernel(ino, 0, nullptr, 1) == -EINVAL_V,
          "h2: wrapper null kbuf len>0 -> -EINVAL");
    check(vfs_inode_read_kernel(nullptr, 0, buf, 1) == -EINVAL_V,
          "h2: wrapper null inode -> -EINVAL");
    check(vfs_inode_read_kernel(ino, ~0ull - 3, buf, 5) == E_EFBIG,
          "h2: wrapper off+len overflow -> -EFBIG");

    /* ── 7. 收尾 ── */
    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/h2f") == 0, "h2: unlink /h2f");
    check_u64(info->nr_pages, 0, "h2: pages released");
    check(g_frames_outstanding == 0, "h2: no frame leak");

    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "h2: umount /");
    check_u64(g_dcache.nr_entries, 0, "h2: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "h2: g_inode_hash.nr_inodes == 0");
    vfs_view_put(view);
}

/* H-4 宿主 FPA 桩未归还帧计数（host_inode_stubs.cpp）。 */
extern int g_host_fpa_frames_outstanding;

/* H-3 测试辅助函数（定义在 H-3 段）：H-4 复用树计数/全零判断。 */
static uint64_t h3_tree_chunks(inode_t* ino);
static bool h3_all_zero(const uint8_t* p, size_t n);

/* ══════════════════════════════════════════════════════════════════════════
 * H-4：private_file_t 懒播种宿主（VFS 侧）
 *
 * 覆盖：
 *   A) 创建校验（空 src / 零窗口 / 非对齐 / file_bytes>window / 越 i_size /
 *      溢出）返回 nullptr + 负 errno、不泄漏源 inode 引用；成功创建不分配
 *      chunk/帧、klass/tree/window/引用正确；
 *   B) 懒播种：部分页尾部零填充（不泄漏源后续字节）、未触达页不分配、
 *      命中快路径复用同 chunk 不重复分配；
 *   C) 跨页窗口：第二页来自源的 [0,n) 正确、其余零；范围/偏移校验；
 *   D) C9 两个都是：源稀疏洞不分配源页、源 tree/nr_pages 不变；改私有帧
 *      后源内容不变、不回写源缓存；
 *   E) 短读（源被 truncate 缩短）按零填充口径；release 非驻留不误 free 槽；
 *   F) release 归还帧、回落源 inode 引用、无泄漏。
 * ══════════════════════════════════════════════════════════════════════════ */

static uint64_t h4_tree_chunks(private_file_t* pf)
{
    spinlock_interrupt_about_guard g(pf->host.lock);
    return pf->tree.pages.nr_entries();
}

static void h4_unpin(private_file_t* pf, chunk* c)
{
    if (!c) return;
    spinlock_interrupt_about_guard g(pf->host.lock);
    if (c->pin_count > 0) --c->pin_count;
}

static chunk* h4_load(private_file_t* pf, uint64_t off, int* out_rc)
{
    return host_load(&pf->host, off, out_rc);
}

static void h4_release(private_file_t* pf)
{
    pf->own_refcount = 0;
    pf->host.ops->release(&pf->host);
}

static uint8_t* h4_page_va(chunk* c)
{
    return reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
}

static void test_h4_private_file_host()
{
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "h4: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h4: mount /");
    if (!root) { vfs_view_put(view); return; }

    superblock_t* sb = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    inode_t* root_ino = sb->s_root->d_inode;

    /* ── 准备源文件 /src：5000 字节非页对齐内容 ── */
    static uint8_t src_data[5000];
    for (size_t i = 0; i < sizeof src_data; ++i) {
        src_data[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xffu);
    }
    file_t* fd_src = nullptr;
    check(vfs_open(view, {nullptr, "/src"}, {O_CREAT | O_RDWR, 0644}, &fd_src) == 0,
          "h4: open /src");
    if (!fd_src) { vfs_view_put(view); return; }
    inode_t* src = fd_src->f_inode;
    check(vfs_write(fd_src, src_data, sizeof src_data) == (int64_t)sizeof src_data,
          "h4: write 5000 source bytes");
    check_u64(src->i_size, sizeof src_data, "h4: source i_size == 5000");
    check_u64(info->nr_pages, 2, "h4: source occupies 2 tmpfs pages");
    check_u64(g_frames_outstanding, 2, "h4: 2 tmpfs source frames");

    const uint64_t src_ref_base = src->i_count;

    /* ── A. 创建校验：非法参数全部拒绝且不泄漏源引用 ── */
    {
        auto expect_bad = [&](inode_t* s, uint64_t so, uint64_t fb,
                              uint64_t wb, const char* label) {
            int k{};
            content_host_t* h = pf_create(
                s, so, fb, wb, PRIVATE_FILE_ELF_TAIL, &k);
            check(h == nullptr && k != 0, label);
        };
        expect_bad(nullptr, 0, 0, 4096, "h4: null src rejected");
        expect_bad(src, 0, 0, 0, "h4: zero window rejected");
        expect_bad(src, 0, 0, 4097, "h4: unaligned window rejected");
        expect_bad(src, 1, 0, 4096, "h4: unaligned source_off rejected");
        expect_bad(src, 0, 8192, 4096, "h4: file_bytes > window rejected");
        expect_bad(src, 0, 5001, 8192, "h4: source_off+file_bytes > i_size rejected");
        expect_bad(src, 4096, 4096, 8192, "h4: window tail beyond i_size rejected");
        expect_bad(src, ~0ull & ~4095ull, 4096, 8192,
                   "h4: source_off+file_bytes overflow rejected");
        check_u64(src->i_count, src_ref_base,
                  "h4: rejected creates leak no source inode ref");
    }

    /* 成功后元数据/零分配/源引用 +1；release 回落。 */
    {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 4096, 4096, PRIVATE_FILE_ELF_TAIL, &k);
        check(h != nullptr && k == 0,
              "h4: valid create succeeds");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            check(h->klass == CONTENT_PRIVATE_FILE,
                  "h4: host.klass == CONTENT_PRIVATE_FILE");
            check(pf->tree.klass == CONTENT_PRIVATE_FILE,
                  "h4: tree.klass == CONTENT_PRIVATE_FILE");
            check(pf->tree.host == &pf->host, "h4: tree.host == &host");
            check(h->ops == vfs_private_file_host_ops(),
                  "h4: host.ops == vfs_private_file_host_ops()");
            check_u64(h->window_size, 4096, "h4: host.window_size == window");
            check_u64(host_refcount_load(h), 1, "h4: create refcount == 1");
            check(pf->source_inode == src, "h4: source_inode == src");
            check_u64(pf->source_off, 0, "h4: source_off == 0");
            check_u64(pf->file_bytes, 4096, "h4: file_bytes == 4096");
            check_u64(src->i_count, src_ref_base + 1,
                      "h4: create takes one source inode ref");
            check_u64(h4_tree_chunks(pf), 0, "h4: create allocates no chunk");
            check_u64(g_host_fpa_frames_outstanding, 0,
                      "h4: create allocates no frame");
            check_u64(info->nr_pages, 2, "h4: create does not touch source pages");
            h4_release(pf);
            check_u64(src->i_count, src_ref_base,
                      "h4: release drops source inode ref");
            check_u64(g_host_fpa_frames_outstanding, 0,
                      "h4: release leaves no frame");
        }
    }

    /* ── B. 部分页：头部播种 + 尾部零填充（不泄漏源后续字节）── */
    {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 1000, 4096, PRIVATE_FILE_ELF_TAIL, &k);
        check(h != nullptr, "h4B: create partial host");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);

            /* range_ok 边界（窗口 4096）；D1/R-01：private_file 不提供 range_page_ok。 */
            check(pf->host.ops->range_page_ok == nullptr,
                  "h4B: private_file host has no range_page_ok");
            check(pf->host.ops->range_ok(&pf->host, 0, 4096),
                  "h4B: range_ok(0,4096) true");
            check(!pf->host.ops->range_ok(&pf->host, 0, 4097),
                  "h4B: range_ok(0,4097) false");
            check(pf->host.ops->range_ok(&pf->host, 4096, 0),
                  "h4B: range_ok(4096,0) true");
            check(!pf->host.ops->range_ok(&pf->host, 4096, 1),
                  "h4B: range_ok(4096,1) false");
            check(!pf->host.ops->range_ok(&pf->host, 4097, 0),
                  "h4B: range_ok(4097,0) false");
            check(!pf->host.ops->range_ok(&pf->host, 1, ~0ull),
                  "h4B: range_ok overflow len false");
            check(!pf->host.ops->range_ok(&pf->host, ~0ull, 1),
                  "h4B: range_ok overflow off false");

            int kl{};
            chunk* c = h4_load(pf, 0, &kl);
            check(c != nullptr && kl == 0,
                  "h4B: first load returns pinned chunk");
            check(c && c->state() == ummu::chunk_state::resident && c->real_address != 0,
                  "h4B: chunk RESIDENT with paddr");
            check_u64(c ? c->pin_count : 0, 1, "h4B: pin_count == 1");
            check_u64(h4_tree_chunks(pf), 1, "h4B: tree has 1 chunk");
            check_u64(g_host_fpa_frames_outstanding, 1,
                      "h4B: one private frame allocated");

            bool head_ok = true;
            bool tail_zero = true;
            if (c) {
                uint8_t* p = h4_page_va(c);
                if (std::memcmp(p, src_data, 1000) != 0) head_ok = false;
                for (size_t i = 1000; i < 4096; ++i) {
                    if (p[i] != 0) tail_zero = false;
                }
            }
            check(head_ok, "h4B: seeded [0,1000) matches source");
            check(tail_zero, "h4B: tail [1000,4096) zero-filled (no leak)");
            h4_unpin(pf, c);

            /* 快路径：同 chunk、不重复分配。 */
            int kl2{};
            chunk* c2 = h4_load(pf, 0, &kl2);
            check(c2 == c && kl2 == 0,
                  "h4B: second load returns same chunk");
            check_u64(c2 ? c2->pin_count : 0, 1, "h4B: second load pin_count == 1");
            check_u64(g_host_fpa_frames_outstanding, 1,
                      "h4B: second load allocates no new frame");
            check_u64(h4_tree_chunks(pf), 1, "h4B: still 1 chunk");
            h4_unpin(pf, c2);

            /* 越界/错对齐/out 空：失败且不产生 pin/帧。 */
            int ke{};
            check(h4_load(pf, 4096, &ke) == nullptr &&
                      ke != 0,
                  "h4B: off==window_size rejected");
            check(h4_load(pf, 1, &ke) == nullptr &&
                      ke != 0,
                  "h4B: unaligned off rejected");
            check(pf->host.ops->chunk_load_or_found(&pf->host, 0, nullptr)
                      == -EINVAL,
                  "h4B: null out rejected");
            check_u64(g_host_fpa_frames_outstanding, 1,
                      "h4B: rejected loads allocate no frame");

            h4_release(pf);
            check_u64(g_host_fpa_frames_outstanding, 0,
                      "h4B: release frees private frame");
            check_u64(src->i_count, src_ref_base,
                      "h4B: release drops source ref");
        }
    }

    /* ── C. 跨页窗口（8192）：第二页局部播种 + 其余零；未触达页不分配 ── */
    {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 5000, 8192, PRIVATE_FILE_ELF_TAIL, &k);
        check(h != nullptr, "h4C: create 2-page window host");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            check(pf->host.ops->range_ok(&pf->host, 4096, 4096),
                  "h4C: range_ok(4096,4096) true in 8192 window");
            check(!pf->host.ops->range_ok(&pf->host, 4096, 4097),
                  "h4C: range_ok(4096,4097) false");
            check(pf->host.ops->range_ok(&pf->host, 0, 8192),
                  "h4C: range_ok(0,8192) true");

            /* 先触达第二页：第一页仍未分配。 */
            int k2{};
            chunk* c1 = h4_load(pf, 4096, &k2);
            check(c1 != nullptr && k2 == 0,
                  "h4C: load page 4096");
            check_u64(h4_tree_chunks(pf), 1,
                      "h4C: untouched page 0 not allocated");
            check_u64(g_host_fpa_frames_outstanding, 1,
                      "h4C: one frame for page 4096 only");
            bool p2_ok = true;
            bool p2_tail_zero = true;
            if (c1) {
                uint8_t* p = h4_page_va(c1);
                if (std::memcmp(p, src_data + 4096, 904) != 0) p2_ok = false;
                for (size_t i = 904; i < 4096; ++i) {
                    if (p[i] != 0) p2_tail_zero = false;
                }
            }
            check(p2_ok, "h4C: page 4096 seeded [0,904) matches source");
            check(p2_tail_zero, "h4C: page 4096 tail [904,4096) zero");
            h4_unpin(pf, c1);

            /* 再触达第一页：整页来自源。 */
            int k0{};
            chunk* c0 = h4_load(pf, 0, &k0);
            check(c0 != nullptr && k0 == 0,
                  "h4C: load page 0");
            check_u64(h4_tree_chunks(pf), 2, "h4C: both pages allocated");
            check_u64(g_host_fpa_frames_outstanding, 2, "h4C: 2 frames");
            check(c0 && std::memcmp(h4_page_va(c0), src_data, 4096) == 0,
                  "h4C: page 0 bytes match source");
            h4_unpin(pf, c0);

            /* 两页快路径复用。 */
            chunk* c1b = h4_load(pf, 4096, &k2);
            chunk* c0b = h4_load(pf, 0, &k0);
            check(c1b == c1 && c0b == c0, "h4C: fast path reuses chunks");
            h4_unpin(pf, c1b);
            h4_unpin(pf, c0b);
            check_u64(g_host_fpa_frames_outstanding, 2,
                      "h4C: no duplicate allocation");

            h4_release(pf);
            check_u64(g_host_fpa_frames_outstanding, 0,
                      "h4C: release frees both frames");
            check_u64(src->i_count, src_ref_base,
                      "h4C: release drops source ref");
        }
    }

    /* ── D1. C9：源稀疏洞 → private 读出全零，源不分配页/nr_pages 不变 ── */
    {
        file_t* fd_sp = nullptr;
        check(vfs_open(view, {nullptr, "/sparse"}, {O_CREAT | O_RDWR, 0644}, &fd_sp)
                  == 0, "h4D1: open /sparse");
        if (fd_sp) {
            inode_t* sp = fd_sp->f_inode;
            check(vfs_truncate(view, nullptr, "/sparse", 8192) == 0,
                  "h4D1: truncate sparse to 8192");
            const uint64_t nr_before = info->nr_pages;
            const int frames_before = g_frames_outstanding;
            const uint64_t sp_ref_base = sp->i_count;
            check_u64(h3_tree_chunks(sp), 0, "h4D1: sparse source tree empty");

            int k{};
            content_host_t* h = pf_create(
                sp, 0, 8192, 8192, PRIVATE_FILE_ELF_TAIL, &k);
            check(h != nullptr, "h4D1: create private host over sparse inode");
            if (h) {
                private_file_t* pf = reinterpret_cast<private_file_t*>(h);
                int k0{};
                chunk* c0 = h4_load(pf, 0, &k0);
                int k1{};
                chunk* c1 = h4_load(pf, 4096, &k1);
                check(c0 != nullptr && c1 != nullptr,
                      "h4D1: fault both sparse pages");
                check(c0 && h3_all_zero(h4_page_va(c0), 4096),
                      "h4D1: page 0 from hole is all zero");
                check(c1 && h3_all_zero(h4_page_va(c1), 4096),
                      "h4D1: page 4096 from hole is all zero");
                check_u64(h3_tree_chunks(sp), 0,
                          "h4D1: source tree still has no chunk");
                check_u64(info->nr_pages, nr_before,
                          "h4D1: source sb nr_pages unchanged");
                check_u64(g_frames_outstanding, (uint64_t)frames_before,
                          "h4D1: no source frame allocated");
                h4_unpin(pf, c0);
                h4_unpin(pf, c1);
                h4_release(pf);
                check_u64(sp->i_count, sp_ref_base,
                          "h4D1: source ref restored");
                check_u64(g_host_fpa_frames_outstanding, 0,
                          "h4D1: private frames freed");
            }
            vfs_file_put(fd_sp);
            check(vfs_unlink(view, nullptr, "/sparse") == 0,
                  "h4D1: unlink /sparse");
        }
    }

    /* ── D2. C9：改私有页后源 inode 内容不变（不回写源缓存）── */
    {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 4096, 4096, PRIVATE_FILE_ELF_TAIL, &k);
        check(h != nullptr, "h4D2: create private host over /src");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            chunk* src_chunk = nullptr;
            {
                spinlock_interrupt_about_guard g(src->host.lock);
                src_chunk = src->tree.pages.find(0);
            }
            check(src_chunk != nullptr && src_chunk->real_address != 0,
                  "h4D2: source page 0 is resident");

            int kl{};
            chunk* pc = h4_load(pf, 0, &kl);
            check(pc != nullptr && kl == 0,
                  "h4D2: load private page 0");
            check(pc && src_chunk &&
                      pc->real_address != src_chunk->real_address,
                  "h4D2: private frame is a distinct copy");
            if (pc) {
                std::memset(h4_page_va(pc), 0xA5, 4096);
            }
            h4_unpin(pf, pc);

            static uint8_t back[4096];
            check(tmpfs_pages_read(src, 0, back, sizeof back)
                      == (int64_t)sizeof back,
                  "h4D2: read source page 0 back");
            check(std::memcmp(back, src_data, 4096) == 0,
                  "h4D2: source content unchanged after private write");
            check(src_chunk &&
                      std::memcmp(h4_page_va(src_chunk), src_data, 4096)
                          == 0,
                  "h4D2: source cache frame unchanged");

            h4_release(pf);
            check_u64(g_host_fpa_frames_outstanding, 0,
                      "h4D2: private frame freed");
            check_u64(src->i_count, src_ref_base,
                      "h4D2: source ref restored");
        }
    }

    /* ── E1. 短读口径：创建后源被 truncate 缩短，剩余页保持零填充 ── */
    {
        static uint8_t shr[1000];
        for (size_t i = 0; i < sizeof shr; ++i) {
            shr[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xffu);
        }
        file_t* fd_shr = nullptr;
        check(vfs_open(view, {nullptr, "/shr"}, {O_CREAT | O_RDWR, 0644}, &fd_shr)
                  == 0, "h4E1: open /shr");
        if (fd_shr) {
            inode_t* sh = fd_shr->f_inode;
            check(vfs_write(fd_shr, shr, sizeof shr) == (int64_t)sizeof shr,
                  "h4E1: write 1000 bytes");
            int k{};
            content_host_t* h = pf_create(
                sh, 0, 1000, 4096, PRIVATE_FILE_ELF_TAIL, &k);
            check(h != nullptr, "h4E1: create private host");
            if (h) {
                private_file_t* pf = reinterpret_cast<private_file_t*>(h);
                check(vfs_truncate(view, nullptr, "/shr", 100) == 0,
                      "h4E1: shrink source to 100");
                int kl{};
                chunk* c = h4_load(pf, 0, &kl);
                check(c != nullptr && kl == 0,
                      "h4E1: load with shortened source succeeds");
                bool ok = true;
                if (c) {
                    uint8_t* p = h4_page_va(c);
                    if (std::memcmp(p, shr, 100) != 0) ok = false;
                    for (size_t i = 100; i < 4096; ++i) {
                        if (p[i] != 0) ok = false;
                    }
                }
                check(ok, "h4E1: short read keeps [0,100) and zeros tail");
                h4_unpin(pf, c);
                h4_release(pf);
                check_u64(g_host_fpa_frames_outstanding, 0,
                          "h4E1: frame freed");
            }
            vfs_file_put(fd_shr);
            check(vfs_unlink(view, nullptr, "/shr") == 0, "h4E1: unlink /shr");
        }
    }

    /* ── E2. release 非驻留：不把槽编码当物理帧 free（阶段4/5 统一分派）── */
    {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 4096, 4096, PRIVATE_FILE_ELF_TAIL, &k);
        check(h != nullptr, "h4E2: create host for swap-release test");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            int kl{};
            chunk* c = h4_load(pf, 0, &kl);
            check(c != nullptr, "h4E2: load page 0");
            if (c) {
                const uint64_t pa = c->real_address;
                check_u64(g_host_fpa_frames_outstanding, 1,
                          "h4E2: one frame before simulated swap-out");
                (void)FreePagesAllocator::free(pa, 4096, /*exact=*/true);
                {
                    spinlock_interrupt_about_guard g(pf->host.lock);
                    c->set_state(ummu::chunk_state::swapped);
                    c->real_address = 0x00AB000000000001ull;
                    c->pin_count = 0;
                }
                check_u64(g_host_fpa_frames_outstanding, 0,
                          "h4E2: frame already returned on swap-out");
                h4_release(pf);   /* must not free slot encoding */
                check_u64(g_host_fpa_frames_outstanding, 0,
                          "h4E2: release non-resident frees no frame");
            } else {
                h4_release(pf);
            }
            check_u64(src->i_count, src_ref_base,
                      "h4E2: source ref restored");
        }
    }

    /* ── G. R-02：用户文件映射模式 vs ELF 尾零模式（EOF 边界）── */
    {
        /* 源 /src 为 5000 字节：page 0 满页、page 4096 部分页（有效 904B）。
         * 窗口 12288：page 8192 是文件有效页之外的整页。 */
      {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 5000, 12288, PRIVATE_FILE_USER_MAP, &k);
        check(h != nullptr && k == 0,
              "h4G: create USER_MAP host succeeds");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            check(pf->mode == PRIVATE_FILE_USER_MAP, "h4G: mode == USER_MAP");

            int kl{};
            chunk* c0 = h4_load(pf, 0, &kl);
            check(c0 != nullptr && kl == 0,
                  "h4G: USER_MAP page 0 valid");
            h4_unpin(pf, c0);
            int kl1{};
            chunk* c1 = h4_load(pf, 4096, &kl1);
            check(c1 != nullptr && kl1 == 0,
                  "h4G: USER_MAP last partial page 4096 valid");
            bool tail_zero = false;
            if (c1) {
                uint8_t* p = h4_page_va(c1);
                tail_zero = true;
                for (size_t i = 904; i < 4096; ++i) {
                    if (p[i] != 0) { tail_zero = false; break; }
                }
            }
            check(tail_zero, "h4G: last partial page tail zero-filled");
            h4_unpin(pf, c1);

            const uint64_t chunks_before = h4_tree_chunks(pf);
            const int frames_before = g_host_fpa_frames_outstanding;
            int ke{};
            chunk* cx = h4_load(pf, 8192, &ke);
            check(cx == nullptr && ke != 0,
                  "h4G: USER_MAP page beyond file pages -> error (kill path)");
            check_u64(h4_tree_chunks(pf), chunks_before,
                      "h4G: failed over-EOF load inserts no chunk");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)frames_before,
                      "h4G: failed over-EOF load allocates no frame");
            int kwin{};
            check(h4_load(pf, 12288, &kwin) == nullptr &&
                      kwin != 0,
                  "h4G: off == window_size still rejected");
            h4_release(pf);
            check_u64(g_host_fpa_frames_outstanding, 0,
                      "h4G: USER_MAP release frees frames");
            check_u64(src->i_count, src_ref_base,
                      "h4G: USER_MAP release drops source ref");
        }
      }

        /* 空文件 USER_MAP：file_bytes==0，任何整页都越 EOF → 失败。 */
      {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 0, 4096, PRIVATE_FILE_USER_MAP, &k);
        check(h != nullptr && k == 0,
              "h4G: create empty USER_MAP host succeeds");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            int ke{};
            check(h4_load(pf, 0, &ke) == nullptr &&
                      ke != 0,
                  "h4G: empty USER_MAP page 0 -> error");
            h4_release(pf);
        }
      }

        /* ELF 模式保持：file_bytes=1000、window=8192 时 page 4096 仍是合法零页。 */
      {
        int k{};
        content_host_t* h = pf_create(
            src, 0, 1000, 8192, PRIVATE_FILE_ELF_TAIL, &k);
        check(h != nullptr && k == 0,
              "h4G: create ELF_TAIL host succeeds");
        if (h) {
            private_file_t* pf = reinterpret_cast<private_file_t*>(h);
            int ke{};
            chunk* c = h4_load(pf, 4096, &ke);
            check(c != nullptr && ke == 0,
                  "h4G: ELF_TAIL BSS/zero page beyond file_bytes still valid");
            if (c) {
                check(h3_all_zero(h4_page_va(c), 4096),
                      "h4G: ELF_TAIL zero page is all zero");
            }
            h4_unpin(pf, c);
            h4_release(pf);
        }

        int kb{};
        check(pf_create(
                  src, 0, 1000, 4096,
                  static_cast<private_file_mode_t>(2), &kb) == nullptr,
              "h4G: invalid mode rejected");
        check_u64(src->i_count, src_ref_base,
                  "h4G: rejected/finished hosts drop source ref");
      }
    }

    /* ── F. 收尾：源文件与挂载归零 ── */
    vfs_file_put(fd_src);
    check(vfs_unlink(view, nullptr, "/src") == 0, "h4: unlink /src");
    check_u64(info->nr_pages, 0, "h4: all tmpfs pages released");
    check_u64(g_frames_outstanding, 0, "h4: no tmpfs frame leak");
    check_u64(g_host_fpa_frames_outstanding, 0, "h4: no FPA frame leak");

    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "h4: umount /");
    check_u64(g_dcache.nr_entries, 0, "h4: dcache empty");
    check_u64(g_inode_hash.nr_inodes, 0, "h4: inode_hash empty");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * H-3：tmpfs 页路径收敛 + 稀疏 #PF 懒分配 + max_pages 逻辑容量计费（D11）
 *
 * 覆盖：
 *   A) 稀疏大文件 truncate 撑大后洞读不分配、nr_pages 不变；inode host
 *      chunk_load_or_found 只对首次 touch 的页懒分配零页（+1），重复访问
 *      不重复计费，read_kernel 可读该页；
 *   B) 同 sb 多文件共享 max_pages；边界下一缺页失败（nullptr + 负 errno，
 *      树不污染、无帧泄漏、nr_pages 不越界）；write / fallocate 与 #PF 计数
 *      一致；truncate / punch / unlink 后 nr_pages 回落；
 *   C) write / fallocate / #PF 混用计数一致；
 *   D) page_miss_alloc 空槽（其他后端）走通用回退不阻塞创建；
 *   E) 非驻留（SWAPPED）H-6 前统一返回错误，且回收不把槽编码当物理帧 free。
 * ══════════════════════════════════════════════════════════════════════════ */
static chunk* h3_load_page(inode_t* ino, uint64_t off, int* out_rc)
{
    return host_load(&ino->host, off, out_rc);
}

/* H-3 D 用例用：模拟「有 readpage_paddr、无 page_miss_alloc」的后端。 */
static int h3_fallback_readpage_paddr(inode_t* ino, uint64_t page_off,
                                      phyaddr_t pa)
{
    (void)ino; (void)page_off; (void)pa;
    return 0;
}

static void h3_unpin(inode_t* ino, chunk* c)
{
    if (!c) return;
    spinlock_interrupt_about_guard g(ino->host.lock);
    if (c->pin_count > 0) --c->pin_count;
}

static uint64_t h3_tree_chunks(inode_t* ino)
{
    spinlock_interrupt_about_guard g(ino->host.lock);
    return ino->tree.pages.nr_entries();
}

static bool h3_all_zero(const uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (p[i] != 0) return false;
    return true;
}

static void test_h3_lazy_and_capacity()
{
    const int E_NOSPC = e(ENOSPC_V);
    const int E_IO    = e(EIO_V);

    /* ── A. 稀疏文件洞读不分配 + #PF 懒分配/计费/read_kernel ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3A: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 16, 32 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3A: mount /");
        if (!root) { vfs_view_put(view); return; }

        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/sparse"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "h3A: open /sparse");
        if (!f) { vfs_view_put(view); return; }
        inode_t* ino = f->f_inode;

        /* 撑大到 1 MiB（256 页）：只改 i_size，不预分配。 */
        check(vfs_truncate(view, nullptr, "/sparse", 1ull << 20) == 0,
              "h3A: truncate to 1MiB");
        check_u64(ino->i_size, 1ull << 20, "h3A: i_size == 1MiB");
        check_u64(info->nr_pages, 0, "h3A: truncate grow allocates nothing");
        check_u64(h3_tree_chunks(ino), 0, "h3A: tree empty after grow");

        /* tmpfs_pages_read 洞读：填零、不分配、nr_pages 不变。 */
        uint8_t rb[32];
        std::memset(rb, 0xCC, sizeof rb);
        check(tmpfs_pages_read(ino, 1ull << 19, rb, sizeof rb) == (int64_t)sizeof rb,
              "h3A: hole read -> 32");
        check(h3_all_zero(rb, sizeof rb), "h3A: hole read bytes zero");
        check_u64(info->nr_pages, 0, "h3A: hole read keeps nr_pages 0");
        check_u64(h3_tree_chunks(ino), 0, "h3A: hole read inserts no chunk");

        /* read_kernel 洞读：零、不分配。 */
        std::memset(rb, 0xCC, sizeof rb);
        check(vfs_inode_read_kernel(ino, 1ull << 19, rb, sizeof rb)
                  == (int64_t)sizeof rb,
              "h3A: read_kernel hole -> 32");
        check(h3_all_zero(rb, sizeof rb), "h3A: read_kernel hole zero");
        check_u64(info->nr_pages, 0, "h3A: read_kernel hole keeps nr_pages 0");

        /* inode host #PF 懒分配：只 touch 的页 +1。 */
        int k{};
        chunk* c = h3_load_page(ino, 8192, &k);
        check(c != nullptr && k == 0,
              "h3A: #PF miss lazy-alloc returns pinned chunk");
        check(c != nullptr && c->state() == ummu::chunk_state::resident &&
                  c->real_address != 0,
              "h3A: lazy chunk RESIDENT with paddr");
        check_u64(c ? c->pin_count : 0, 1, "h3A: lazy chunk pin_count == 1");
        check_u64(info->nr_pages, 1, "h3A: lazy page nr_pages +1");
        check_u64(g_frames_outstanding, 1, "h3A: lazy page holds one frame");
        h3_unpin(ino, c);

        /* 已存在页再次访问：复用、不重复计费。 */
        int k2{};
        chunk* c2 = h3_load_page(ino, 8192, &k2);
        check(c2 == c && k2 == 0,
              "h3A: second access returns same chunk");
        check_u64(info->nr_pages, 1, "h3A: second access no double charge");
        check_u64(g_frames_outstanding, 1, "h3A: second access no new frame");
        h3_unpin(ino, c2);

        /* read_kernel 可读懒分配零页。 */
        uint8_t z[16];
        std::memset(z, 0xCC, sizeof z);
        check(vfs_inode_read_kernel(ino, 8192, z, sizeof z)
                  == (int64_t)sizeof z,
              "h3A: read_kernel lazy page -> 16");
        check(h3_all_zero(z, sizeof z), "h3A: lazy page content zero");

        /* write 落一页，再经 inode host 访问已有页：数据可读，不重复计费。 */
        check(tmpfs_pages_write(ino, 4096, "hello", 5) == 5,
              "h3A: write page 4096");
        check_u64(info->nr_pages, 2, "h3A: write page nr_pages == 2");
        int k3{};
        chunk* c3 = h3_load_page(ino, 4096, &k3);
        check(c3 != nullptr && c3 != c && k3 == 0,
              "h3A: #PF hit existing written page");
        check_u64(info->nr_pages, 2, "h3A: hit written page no charge");
        h3_unpin(ino, c3);
        char hb[8] = {};
        check(vfs_inode_read_kernel(ino, 4096, hb, 5) == 5,
              "h3A: read_kernel written page -> 5");
        check(std::memcmp(hb, "hello", 5) == 0,
              "h3A: read_kernel written page bytes");

        /* 收尾：计数与帧归零。 */
        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/sparse") == 0, "h3A: unlink /sparse");
        check_u64(info->nr_pages, 0, "h3A: unlink releases all pages");
        check_u64(g_frames_outstanding, 0, "h3A: no frame leak");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3A: umount");
        vfs_view_put(view);
    }

    /* ── B. 同 sb 多文件共享 max_pages + 边界失败不污染树/不泄漏 ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3B: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 3, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3B: mount max_pages=3");
        if (!root) { vfs_view_put(view); return; }

        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* fa = nullptr;
        file_t* fb = nullptr;
        check(vfs_open(view, {nullptr, "/a"}, {O_CREAT | O_RDWR, 0644}, &fa) == 0,
              "h3B: open /a");
        check(vfs_open(view, {nullptr, "/b"}, {O_CREAT | O_RDWR, 0644}, &fb) == 0,
              "h3B: open /b");
        if (!fa || !fb) { vfs_view_put(view); return; }
        inode_t* a = fa->f_inode;
        inode_t* b = fb->f_inode;
        check(vfs_truncate(view, nullptr, "/a", 65536) == 0, "h3B: grow /a");
        check(vfs_truncate(view, nullptr, "/b", 65536) == 0, "h3B: grow /b");
        check_u64(info->nr_pages, 0, "h3B: sparse grow charges 0");

        int k{};
        chunk* ca0 = h3_load_page(a, 0, &k);
        check(ca0 != nullptr && k == 0, "h3B: /a[0] lazy");
        h3_unpin(a, ca0);
        chunk* ca1 = h3_load_page(a, 4096, &k);
        check(ca1 != nullptr && k == 0, "h3B: /a[1] lazy");
        h3_unpin(a, ca1);
        chunk* cb0 = h3_load_page(b, 0, &k);
        check(cb0 != nullptr && k == 0, "h3B: /b[0] lazy");
        h3_unpin(b, cb0);
        check_u64(info->nr_pages, 3, "h3B: shared nr_pages == 3 (full)");
        check_u64(g_frames_outstanding, 3, "h3B: 3 frames outstanding");

        /* 下一缺页：失败、树不插、不扣/涨计数、无帧泄漏、无 pin 泄漏。 */
        int kfail{};
        chunk* cf = h3_load_page(b, 4096, &kfail);
        check(cf == nullptr, "h3B: over max_pages returns nullptr");
        check(kfail != 0,
              "h3B: over max_pages returns negative errno");
        check_u64(info->nr_pages, 3, "h3B: failed miss keeps nr_pages == 3");
        check_u64(h3_tree_chunks(b), 1, "h3B: failed miss leaves no chunk in /b");
        check_u64(g_frames_outstanding, 3, "h3B: failed miss leaks no frame");

        /* write / fallocate 在满容量边界也在落页前 -ENOSPC。 */
        check(tmpfs_pages_write(a, 8192, "x", 1) == E_NOSPC,
              "h3B: write new page at full -> -ENOSPC");
        check(vfs_fallocate(view, {nullptr, "/b"}, {0, 8192, 4096}) == E_NOSPC,
              "h3B: fallocate new page at full -> -ENOSPC");
        check_u64(info->nr_pages, 3, "h3B: ENOSPC leaves nr_pages == 3");
        /* 已有 RESIDENT 页的 fallocate / write 仍成功且不重复计费。 */
        check(vfs_fallocate(view, {nullptr, "/b"}, {0, 0, 4096}) == 0,
              "h3B: fallocate existing resident page -> 0");
        check(tmpfs_pages_write(b, 0, "Z", 1) == 1,
              "h3B: overwrite existing page at full -> 1");
        check_u64(info->nr_pages, 3, "h3B: reuse existing page charges 0");

        /* truncate 释放 /a 的 2 页 → 容量回落，/b 缺页此刻可分配。 */
        check(vfs_truncate(view, nullptr, "/a", 0) == 0, "h3B: truncate /a to 0");
        check_u64(info->nr_pages, 1, "h3B: truncate releases /a pages -> 1");
        check_u64(g_frames_outstanding, 1, "h3B: truncate releases frames -> 1");
        check_u64(h3_tree_chunks(a), 0, "h3B: /a tree empty");
        chunk* cb1 = h3_load_page(b, 4096, &k);
        check(cb1 != nullptr && k == 0,
              "h3B: /b[1] lazy after capacity freed");
        h3_unpin(b, cb1);
        check_u64(info->nr_pages, 2, "h3B: nr_pages == 2 after refill");

        /* punch_hole 释放整页 → 计数回落。 */
        check(vfs_fallocate(view, {nullptr, "/b"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 4096}) == 0,
              "h3B: punch /b page 4096");
        check_u64(info->nr_pages, 1, "h3B: punch releases one page -> 1");
        check_u64(g_frames_outstanding, 1, "h3B: punch releases one frame");

        vfs_file_put(fa);
        vfs_file_put(fb);
        check(vfs_unlink(view, nullptr, "/a") == 0, "h3B: unlink /a");
        check(vfs_unlink(view, nullptr, "/b") == 0, "h3B: unlink /b");
        check_u64(info->nr_pages, 0, "h3B: all pages released");
        check_u64(g_frames_outstanding, 0, "h3B: no frame leak");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3B: umount");
        vfs_view_put(view);
    }

    /* ── C. write / fallocate / #PF 计数口径一致 + truncate 回落 ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3C: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 8, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3C: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/c"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "h3C: open /c");
        if (!f) { vfs_view_put(view); return; }
        inode_t* cino = f->f_inode;

        check(tmpfs_pages_write(cino, 0, "a", 1) == 1, "h3C: write page 0");
        check_u64(info->nr_pages, 1, "h3C: write -> nr_pages 1");
        check(tmpfs_pages_write(cino, 8192, "b", 1) == 1,
              "h3C: write hole page 8192");
        check_u64(info->nr_pages, 2, "h3C: hole write -> nr_pages 2");
        check(vfs_fallocate(view, {nullptr, "/c"}, {0, 4096, 4096}) == 0,
              "h3C: fallocate page 4096");
        check_u64(info->nr_pages, 3, "h3C: fallocate -> nr_pages 3");
        /* 撑大 i_size 到 4 页（稀疏洞），#PF 才能懒分配 page 12288。 */
        check(vfs_truncate(view, nullptr, "/c", 16384) == 0,
              "h3C: grow i_size to 16384");
        check_u64(info->nr_pages, 3, "h3C: grow does not allocate");
        int k{};
        chunk* c3 = h3_load_page(cino, 12288, &k);
        check(c3 != nullptr && k == 0,
              "h3C: #PF lazy page 12288");
        h3_unpin(cino, c3);
        check_u64(info->nr_pages, 4, "h3C: #PF -> nr_pages 4");
        check_u64(h3_tree_chunks(cino), 4, "h3C: 4 chunks in tree");

        /* 再写 12288 已有页：复用不重复计费。 */
        check(tmpfs_pages_write(cino, 12288, "d", 1) == 1,
              "h3C: overwrite lazy page");
        check_u64(info->nr_pages, 4, "h3C: overwrite no charge");

        /* truncate 到 8192：页 8192/12288 被摘除（8192 在 [8192,?) → 保留
         * keep_end=8192 时释放 >= 8192 的页，剩 0/4096 两页）。 */
        check(vfs_truncate(view, nullptr, "/c", 8192) == 0,
              "h3C: truncate to 8192");
        check_u64(info->nr_pages, 2, "h3C: shrink -> nr_pages 2");
        check_u64(h3_tree_chunks(cino), 2, "h3C: shrink -> 2 chunks");
        check_u64(g_frames_outstanding, 2, "h3C: shrink -> 2 frames");

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/c") == 0, "h3C: unlink /c");
        check_u64(info->nr_pages, 0, "h3C: unlink -> nr_pages 0");
        check_u64(g_frames_outstanding, 0, "h3C: no frame leak");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3C: umount");
        vfs_view_put(view);
    }

    /* ── D. page_miss_alloc 空槽（其他后端）走通用回退不阻塞创建 ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3D: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 8, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3D: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/g"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "h3D: open /g");
        if (!f) { vfs_view_put(view); return; }
        inode_t* gino = f->f_inode;
        check(vfs_truncate(view, nullptr, "/g", 8192) == 0, "h3D: grow /g");

        inode_ops fallback_ops = *tmpfs_inode_ops();
        fallback_ops.page_miss_alloc = nullptr;
        fallback_ops.readpage_paddr = h3_fallback_readpage_paddr;
        gino->i_op = &fallback_ops;

        int k{};
        chunk* gc = h3_load_page(gino, 4096, &k);
        check(gc != nullptr && k == 0,
              "h3D: null page_miss_alloc slot falls back to readpage_paddr path");
        check_u64(h3_tree_chunks(gino), 1, "h3D: fallback inserted chunk");
        check_u64(info->nr_pages, 0,
                  "h3D: fallback backend does no tmpfs capacity accounting");
        h3_unpin(gino, gc);

        /* 手工清理 fallback chunk（帧来自 host_inode_stubs 的 FPA 桩，
         * 不经 tmpfs_frame_alloc 计数，故直接归还桩分配器）。 */
        chunk* detached = nullptr;
        {
            spinlock_interrupt_about_guard g(gino->host.lock);
            detached = gino->tree.pages.erase(4096);
        }
        check(detached != nullptr, "h3D: detach fallback chunk");
        if (detached) {
            (void)FreePagesAllocator::free(detached->real_address, 4096, true);
            delete detached;
        }
        gino->i_op = tmpfs_inode_ops();

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/g") == 0, "h3D: unlink /g");
        check_u64(info->nr_pages, 0, "h3D: nr_pages 0");
        check_u64(g_frames_outstanding, 0, "h3D: no tmpfs frame leak");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3D: umount");
        vfs_view_put(view);
    }

    /* ── E. 非驻留 chunk：无 swap storage 时被动换入失败(-EIO)，回收不误当物理帧 ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3E: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 4, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3E: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/sw"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "h3E: open /sw");
        if (!f) { vfs_view_put(view); return; }
        inode_t* sino = f->f_inode;
        check(tmpfs_pages_write(sino, 0, "data", 4) == 4, "h3E: write page 0");
        check_u64(info->nr_pages, 1, "h3E: nr_pages 1");
        check_u64(g_frames_outstanding, 1, "h3E: one frame");

        chunk* swc = nullptr;
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            swc = sino->tree.pages.find(0);
        }
        check(swc != nullptr, "h3E: find chunk 0");
        if (swc) {
            /* 模拟换出：物理帧已归还，real_address 变槽编码（非合法指针）。 */
            tmpfs_frame_free(swc->real_address);
            {
                spinlock_interrupt_about_guard g(sino->host.lock);
                swc->set_state(ummu::chunk_state::swapped);
                swc->real_address = 0x00AB000000000001ull;
            }
            check_u64(g_frames_outstanding, 0, "h3E: frame released on swap-out");

            uint8_t tb[4] = {};
            check(tmpfs_pages_read(sino, 0, tb, 4) == E_IO,
                  "h3E: read non-resident -> -EIO (swap-in without storage)");
            check(tmpfs_read_kernel(sino, 0, tb, 4) == E_IO,
                  "h3E: read_kernel non-resident -> -EIO (swap-in without storage)");
            check(tmpfs_pages_write(sino, 0, "x", 1) == E_IO,
                  "h3E: write non-resident -> -EIO (swap-in without storage)");
            int k{};
            check(h3_load_page(sino, 0, &k) == nullptr &&
                      k != 0,
                  "h3E: #PF non-resident -> nullptr + negative errno (no storage)");
            check_u64(info->nr_pages, 1,
                      "h3E: non-resident still occupies logical capacity");
        }

        /* truncate(0) 摘除 SWAPPED chunk：逻辑容量 -1，且不得把槽编码当帧 free。 */
        check(vfs_truncate(view, nullptr, "/sw", 0) == 0,
              "h3E: truncate releases swapped chunk");
        check_u64(info->nr_pages, 0, "h3E: swapped chunk logical capacity -1");
        check_u64(g_frames_outstanding, 0, "h3E: no bogus frame free");

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/sw") == 0, "h3E: unlink /sw");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3E: umount");
        vfs_view_put(view);
    }

    /* ── F. 0.2.3 阶段 4：SWAPPED 有效槽编码 → punch/truncate 归还槽，
     *       不把槽编码当 paddr；punch 与 truncate 路径都走统一分派。 ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3F: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 4, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3F: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        g_p4_slot_release_calls = 0;
        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/sw2"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "h3F: open /sw2");
        if (!f) { vfs_view_put(view); return; }
        inode_t* sino = f->f_inode;
        check(tmpfs_pages_write(sino, 0, "data", 4) == 4, "h3F: write page 0");
        chunk* swc = nullptr;
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            swc = sino->tree.pages.find(0);
        }
        check(swc != nullptr, "h3F: find chunk 0");
        if (swc) {
            tmpfs_frame_free(swc->real_address);
            {
                spinlock_interrupt_about_guard g(sino->host.lock);
                swc->set_state(ummu::chunk_state::swapped);
                swc->real_address = swap_encode_slot(1, 5);
            }
            check_u64(g_frames_outstanding, 0, "h3F: frame gone on fake swapout");
            check(vfs_fallocate(view, {nullptr, "/sw2"},
                                {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 4096}) == 0,
                  "h3F: punch SWAPPED page -> 0");
            check(g_p4_slot_release_calls == 1,
                  "h3F: punch releases slot via unified dispatch");
            check_u64(g_p4_slot_release_area, 1, "h3F: decoded area_id 1");
            check_u64(g_p4_slot_release_order, 0, "h3F: order 0");
            check_u64(g_p4_slot_release_slot, 5, "h3F: decoded base_slot 5");
            check_u64(info->nr_pages, 0, "h3F: punch logical capacity -1");
            check_u64(g_frames_outstanding, 0, "h3F: no bogus frame free");
        }
        check(tmpfs_pages_write(sino, 0, "data", 4) == 4, "h3F: write page for truncate");
        chunk* c2 = nullptr;
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            c2 = sino->tree.pages.find(0);
        }
        check(c2 != nullptr, "h3F: find second chunk");
        if (c2) {
            tmpfs_frame_free(c2->real_address);
            {
                spinlock_interrupt_about_guard g(sino->host.lock);
                c2->set_state(ummu::chunk_state::swapped);
                c2->real_address = swap_encode_slot(2, 7);
            }
        }
        check_u64(g_frames_outstanding, 0, "h3F: second frame released on fake swapout");
        check(vfs_truncate(view, nullptr, "/sw2", 0) == 0,
              "h3F: truncate SWAPPED page -> 0");
        check(g_p4_slot_release_calls == 2,
              "h3F: truncate releases slot via unified dispatch");
        check_u64(g_p4_slot_release_area, 2, "h3F: truncate decoded area 2");
        check_u64(g_p4_slot_release_slot, 7, "h3F: truncate decoded slot 7");
        check_u64(info->nr_pages, 0, "h3F: truncate logical capacity 0");
        check_u64(g_frames_outstanding, 0,
                  "h3F: truncate never frees slot encoding as frame");

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/sw2") == 0, "h3F: unlink /sw2");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3F: umount");
        vfs_view_put(view);
    }

    /* ── G. 在途 kOnDma / FAULTING：truncate 延迟不摘记录/不放帧 ── */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "h3G: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 8, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "h3G: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/swb"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "h3G: open /swb");
        if (!f) { vfs_view_put(view); return; }
        inode_t* bino = f->f_inode;
        uint8_t two[8192];
        std::memset(two, 0x5A, sizeof two);
        check(tmpfs_pages_write(bino, 0, two, sizeof two) == (int64_t)sizeof two,
              "h3G: write 2 pages");
        check_u64(info->nr_pages, 2, "h3G: nr_pages 2");
        check_u64(g_frames_outstanding, 2, "h3G: 2 frames");

        {
            spinlock_interrupt_about_guard g(bino->host.lock);
            chunk* c1 = bino->tree.pages.find(4096);
            check(c1 != nullptr, "h3G: find page 1 chunk");
            if (c1) c1->add_flag(ummu::chunk_flags::kOnDma);
        }
        check(vfs_truncate(view, nullptr, "/swb", 4096) == 0,
              "h3G: truncate while page 1 busy");
        check_u64(info->nr_pages, 2, "h3G: busy chunk keeps logical capacity");
        check_u64(g_frames_outstanding, 2, "h3G: busy chunk frame not freed");
        {
            spinlock_interrupt_about_guard g(bino->host.lock);
            chunk* c1 = bino->tree.pages.find(4096);
            check(c1 != nullptr, "h3G: busy chunk remains in tree");
            if (c1) c1->clear_flag(ummu::chunk_flags::kOnDma);
        }
        check(vfs_truncate(view, nullptr, "/swb", 0) == 0,
              "h3G: retry truncate after busy cleared");
        check_u64(info->nr_pages, 0, "h3G: nr_pages 0 after retry");
        check_u64(g_frames_outstanding, 0, "h3G: frames freed after retry");

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/swb") == 0, "h3G: unlink /swb");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "h3G: umount");
        vfs_view_put(view);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * 0.2.3 阶段 9C：inode 销毁公共不变量 / SWAPPED fail-closed 宿主回归
 *   1) SWAPPED 页直接 unlink → destroy：还槽成功、tree 空、nr_pages 0；
 *   2) SWAPPED 还槽失败：tmpfs_pages_release_all 返回负 errno + remaining=1，
 *      记录保留在 tree.pages（不丢槽/不扣容量）；恢复后可重试收口；
 *   3) truncate 遇还槽失败：返回负 errno、记录保留；
 *   4) destroy 时残留 pin 违反不变量：panic_v2 fail-fast（子进程 abort）。
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_phase9c_closeout()
{
    /* 1) SWAPPED 页直接 unlink → destroy 归还槽 */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "9c1: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 8, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "9c1: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/swdel"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "9c1: open /swdel");
        if (!f) { vfs_view_put(view); return; }
        inode_t* sino = f->f_inode;
        check(tmpfs_pages_write(sino, 0, "data", 4) == 4, "9c1: write page 0");
        chunk* swc = nullptr;
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            swc = sino->tree.pages.find(0);
        }
        check(swc != nullptr, "9c1: find chunk 0");
        if (swc) {
            tmpfs_frame_free(swc->real_address);
            {
                spinlock_interrupt_about_guard g(sino->host.lock);
                swc->set_state(ummu::chunk_state::swapped);
                swc->real_address = swap_encode_slot(1, 5);
            }
        }
        g_p4_slot_release_calls = 0;
        g_p4_slot_release_fail_rc = 0;
        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/swdel") == 0, "9c1: unlink /swdel");
        check(g_p4_slot_release_calls == 1,
              "9c1: destroy returns swapped slot exactly once");
        check_u64(g_p4_slot_release_area, 1, "9c1: decoded area 1");
        check_u64(g_p4_slot_release_slot, 5, "9c1: decoded slot 5");
        check_u64(info->nr_pages, 0, "9c1: nr_pages 0 after destroy");
        check_u64(g_frames_outstanding, 0, "9c1: no frame leak");

        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "9c1: umount");
        vfs_view_put(view);
    }

    /* 2) SWAPPED 还槽失败：fail-closed 保留记录/返回错误，恢复后重试成功 */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "9c2: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 8, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "9c2: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/swfail"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "9c2: open /swfail");
        if (!f) { vfs_view_put(view); return; }
        inode_t* sino = f->f_inode;
        check(tmpfs_pages_write(sino, 0, "data", 4) == 4, "9c2: write page 0");
        chunk* swc = nullptr;
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            swc = sino->tree.pages.find(0);
        }
        check(swc != nullptr, "9c2: find chunk 0");
        if (swc) {
            tmpfs_frame_free(swc->real_address);
            {
                spinlock_interrupt_about_guard g(sino->host.lock);
                swc->set_state(ummu::chunk_state::swapped);
                swc->real_address = swap_encode_slot(2, 6);
            }
        }
        g_p4_slot_release_calls = 0;
        g_p4_slot_release_fail_rc = -EIO;
        uint64_t remaining = 99;
        const int rc1 = tmpfs_pages_release_all(sino, &remaining);
        check(rc1 == -EIO, "9c2: release_all returns slot-return error");
        check_u64(remaining, 1, "9c2: release_all reports remaining 1");
        check_u64(g_p4_slot_release_calls, 1, "9c2: release attempted once");
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            chunk* still = sino->tree.pages.find(0);
            check(still == swc, "9c2: failed record retained in tree");
            check(still != nullptr &&
                      still->state() == ummu::chunk_state::swapped &&
                      still->real_address == swap_encode_slot(2, 6),
                  "9c2: retained record fields unchanged");
            check_u64(sino->tree.pages.nr_entries(), 1,
                      "9c2: tree still has 1 entry");
        }
        check_u64(info->nr_pages, 1, "9c2: nr_pages unchanged on failure");
        check_u64(g_frames_outstanding, 0, "9c2: no frame leak");

        g_p4_slot_release_fail_rc = 0;
        remaining = 99;
        const int rc2 = tmpfs_pages_release_all(sino, &remaining);
        check(rc2 == 0, "9c2: retry release_all succeeds");
        check_u64(remaining, 0, "9c2: retry remaining 0");
        check_u64(g_p4_slot_release_calls, 2, "9c2: retry returns slot");
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            check_u64(sino->tree.pages.nr_entries(), 0,
                      "9c2: tree empty after retry");
        }
        check_u64(info->nr_pages, 0, "9c2: nr_pages 0 after retry");

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/swfail") == 0, "9c2: unlink /swfail");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "9c2: umount");
        vfs_view_put(view);
    }

    /* 3) truncate 遇还槽失败：不吞错误、记录保留 */
    {
        vfs_view_t* view = vfs_view_create();
        check(view != nullptr, "9c3: view_create");
        if (!view) return;
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 8, 16 };
        check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "9c3: mount");
        if (!root) { vfs_view_put(view); return; }
        superblock_t* sb = root->mnt_sb;
        tmpfs_sb_info_t* info = sb->s_fs_info;
        inode_t* root_ino = sb->s_root->d_inode;

        file_t* f = nullptr;
        check(vfs_open(view, {nullptr, "/swtr"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
              "9c3: open /swtr");
        if (!f) { vfs_view_put(view); return; }
        inode_t* sino = f->f_inode;
        check(tmpfs_pages_write(sino, 0, "data", 4) == 4, "9c3: write page 0");
        chunk* swc = nullptr;
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            swc = sino->tree.pages.find(0);
        }
        check(swc != nullptr, "9c3: find chunk 0");
        if (swc) {
            tmpfs_frame_free(swc->real_address);
            {
                spinlock_interrupt_about_guard g(sino->host.lock);
                swc->set_state(ummu::chunk_state::swapped);
                swc->real_address = swap_encode_slot(3, 7);
            }
        }
        g_p4_slot_release_calls = 0;
        g_p4_slot_release_fail_rc = -EIO;
        check(vfs_truncate(view, nullptr, "/swtr", 0) == -EIO,
              "9c3: truncate propagates slot-return error");
        {
            spinlock_interrupt_about_guard g(sino->host.lock);
            check(sino->tree.pages.find(0) == swc,
                  "9c3: failed truncate retains swapped record");
        }
        check_u64(info->nr_pages, 1, "9c3: nr_pages unchanged after failed truncate");

        g_p4_slot_release_fail_rc = 0;
        /* i_size 已在首次 truncate 生效（0）；用 PUNCH_HOLE 重试回收保留的
         * SWAPPED 记录（destroy/release_all 同样可收口）。 */
        check(vfs_fallocate(view, {nullptr, "/swtr"},
                            {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 4096}) == 0,
              "9c3: retry punch reclaims retained record");
        check_u64(info->nr_pages, 0, "9c3: nr_pages 0 after retry punch");
        check_u64(g_p4_slot_release_calls, 2, "9c3: retry returns slot");

        vfs_file_put(f);
        check(vfs_unlink(view, nullptr, "/swtr") == 0, "9c3: unlink /swtr");
        root_ino->i_nlink = 0;
        check(vfs_umount(view, root) == 0, "9c3: umount");
        vfs_view_put(view);
    }

    /* 4) destroy 前残留 pin → 不变量 fail-fast（panic_v2 → abort） */
    {
        std::fflush(nullptr);
        const pid_t pid = fork();
        if (pid == 0) {
            (void)std::freopen("/dev/null", "w", stderr);
            vfs_view_t* view = vfs_view_create();
            if (!view) _exit(2);
            vfsmount_t* root = nullptr;
            tmpfs_mount_opts_t opts{ 4, 8 };
            if (vfs_mount_tmpfs(view, "/", &opts, &root) != 0) _exit(3);
            file_t* f = nullptr;
            if (vfs_open(view, {nullptr, "/pin"}, {O_CREAT | O_RDWR, 0644}, &f) != 0)
                _exit(4);
            inode_t* ino = f->f_inode;
            if (tmpfs_pages_write(ino, 0, "x", 1) != 1) _exit(5);
            {
                spinlock_interrupt_about_guard g(ino->host.lock);
                chunk* c = ino->tree.pages.find(0);
                if (!c) _exit(6);
                c->pin_count = 1;
            }
            vfs_file_put(f);
            (void)vfs_unlink(view, nullptr, "/pin");   /* destroy → panic */
            _exit(7);
        }
        int st = 0;
        check(pid > 0 && waitpid(pid, &st, 0) == pid, "9c4: fork/wait child");
        check(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
              "9c4: destroy invariant violation aborts via panic_v2");
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * 0.2.2 第一阶段：D2/R-06/R-07 失效顺序 + R-05 map_count 对称 + teardown 计数
 *
 * 覆盖：
 *   1) truncate 缩小严格顺序：i_size 已改 → ummu_host_unmap_range 清 PTE/TLB
 *      扣 map_count → 最后 release_all_ge（hook 断言 release 未先发生）；
 *   2) punch_hole 整页释放前同序先失效后 release；
 *   3) ummu_host_unmap_range 直接失效后 chunk 仍在树中且 map_count 归零；
 *   4) ummu_interval_unmap_range（munmap/teardown 统一出口）扣 map_count 对称；
 *   5) ummu_bind 走 range_page_ok 回退允许越 EOF 绑定、非对齐拒绝。
 * ══════════════════════════════════════════════════════════════════════════ */
static inode_t* g_022_inode = nullptr;
static uint64_t g_022_size_at_hook = 0;
static int g_022_frames_at_hook = -1;
static int g_022_free_calls_at_hook = -1;
static int g_022_hook_calls = 0;

static void hook_022_disable(uint64_t vpn, uint64_t npages)
{
    (void)vpn;
    (void)npages;
    ++g_022_hook_calls;
    g_022_size_at_hook = g_022_inode ? g_022_inode->i_size : 0;
    g_022_frames_at_hook = g_frames_outstanding;
    g_022_free_calls_at_hook = g_tmpfs_frame_free_calls;
}

static chunk* h022_find_chunk(inode_t* ino, uint64_t off)
{
    spinlock_interrupt_about_guard g(ino->host.lock);
    return ino->tree.pages.find(off);
}

static void test_vfs_022_phase1()
{
    const int E_NOSPC = e(ENOSPC_V);
    (void)E_NOSPC;

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "022: view_create");
    if (!view) return;
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 64, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "022: mount /");
    if (!root) { vfs_view_put(view); return; }
    superblock_t* sb = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    inode_t* root_ino = sb->s_root->d_inode;

    const int base_frames = g_frames_outstanding;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/f"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "022: create /f");
    if (!f) { vfs_view_put(view); return; }
    inode_t* ino = f->f_inode;

    static uint8_t data[3 * 4096];
    for (size_t i = 0; i < sizeof data; ++i)
        data[i] = static_cast<uint8_t>((i * 7u + 3u) & 0xffu);
    check(vfs_write(f, data, sizeof data) == (int64_t)sizeof data,
          "022: write 3 pages");
    check_u64(info->nr_pages, 3, "022: 3 tmpfs pages resident");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)(base_frames + 3),
              "022: 3 tmpfs frames");

    /* ── 建 interval/binding（3 页 VA 0x10000..0x13000，绑 inode host）── */
    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    pgaccess prot{};
    prot.is_kernel = 0;
    prot.is_writeable = 1;
    prot.is_readable = 1;
    prot.is_executable = 0;
    prot.is_global = 0;
    prot.cache_strategy = WB;

    ummu_interval_t* iv = create_interval(0x10000, 3, prot);
    check(iv != nullptr,
          "022: interval create");
    if (!iv) { vfs_file_put(f); vfs_view_put(view); return; }
    iv->owner_slot = &vm;

    const uint64_t ino_ref_base = ino->i_count;
    const int bind_ret = ummu_bind(iv, &ino->host, 0x10000, 3 * 4096, 0);
    check(bind_ret == 0,
          "022: ummu_bind inode host");
    check_u64(host_refcount_load(&ino->host), ino_ref_base + 1,
              "022: bind takes one host ref");

    /* 通过真实 ummu_chunk_map 建立 3 个 PTE（map_count 各 1）。 */
    host_fake_as_reset();
    for (uint64_t p = 0; p < 3; ++p) {
        int lk{};
        chunk* c = host_load(&ino->host, p * 4096, &lk);
        check(c != nullptr && lk == 0, "022: load chunk for PTE map");
        if (!c) continue;
        ummu_chunk_map_req req{};
        req.as = host_fake_as_ptr();
        req.host = &ino->host;
        req.c = c;
        req.vbase = 0x10000 + p * 4096;
        req.phys_base = c->real_address & ~0xFFFull;
        req.npages = 1;
        req.prot = prot;
        ummu_chunk_map_result mr{};
        int mk = ummu_chunk_map(&req, &mr);
        check(mk == 0,
              "022: map PTE");
        check_u64(mr.pages_new, 1, "022: map pte_new == 1");
        check_u64(c->map_count, 1, "022: map_count == 1 after map");
        check_u64(c->pin_count, 0, "022: pin consumed after map");
    }
    check_u64(host_fake_as_pte_count(), 3, "022: fake AS holds 3 PTEs");
    check_u64(g_host_fake_as_enable_pages, 3, "022: 3 pages enabled");

    /* ── 1. truncate 缩小到 8192：先 i_size → 失效 → 最后 release ── */
    g_022_inode = ino;
    g_022_hook_calls = 0;
    g_022_frames_at_hook = -1;
    g_022_free_calls_at_hook = -1;
    g_022_size_at_hook = 0;
    g_host_fake_as_disable_hook = hook_022_disable;
    const int free_before_trunc = g_tmpfs_frame_free_calls;

    check(vfs_truncate(view, nullptr, "/f", 8192) == 0,
          "022: truncate to 8192 -> 0");
    check_u64(ino->i_size, 8192, "022: i_size == 8192");
    check(g_022_hook_calls > 0, "022: truncate disabled at least one PTE");
    check_u64(g_022_size_at_hook, 8192,
              "022: i_size already updated before PTE invalidation");
    check_u64((uint64_t)g_022_free_calls_at_hook, (uint64_t)free_before_trunc,
              "022: no frame freed before PTE invalidation (truncate)");
    check(g_022_frames_at_hook == base_frames + 3,
          "022: all 3 frames alive at invalidation hook");
    check_u64((uint64_t)g_tmpfs_frame_free_calls,
              (uint64_t)(free_before_trunc + 1),
              "022: truncate frees exactly one frame after unmap");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)(base_frames + 2),
              "022: 2 frames remain after truncate");
    check_u64(info->nr_pages, 2, "022: nr_pages == 2 after truncate");
    check_u64(host_fake_as_pte_count(), 2, "022: 2 PTEs remain after truncate");
    check_u64(g_host_fake_as_invalidate_pages, 1,
              "022: truncate invalidates 1 page");
    {
        chunk* c0 = h022_find_chunk(ino, 0);
        chunk* c1 = h022_find_chunk(ino, 4096);
        chunk* c2 = h022_find_chunk(ino, 8192);
        check(c0 != nullptr && c1 != nullptr && c2 == nullptr,
              "022: truncate releases page 8192 chunk only");
        check_u64(c0 ? c0->map_count : 99, 1,
                  "022: surviving page 0 map_count stays 1");
        check_u64(c1 ? c1->map_count : 99, 1,
                  "022: surviving page 4096 map_count stays 1");
    }

    /* ── 2. punch_hole 整页：先失效扣账，再 release，i_size 不变 ── */
    g_022_hook_calls = 0;
    g_022_frames_at_hook = -1;
    g_022_free_calls_at_hook = -1;
    g_022_size_at_hook = 0;
    const int free_before_punch = g_tmpfs_frame_free_calls;
    check(vfs_fallocate(view, {nullptr, "/f"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 4096}) == 0,
          "022: punch page 4096 -> 0");
    check_u64(ino->i_size, 8192, "022: punch keeps i_size == 8192");
    check(g_022_hook_calls > 0, "022: punch invalidated PTE");
    check_u64(g_022_size_at_hook, 8192,
              "022: punch keeps i_size at invalidate time");
    check_u64((uint64_t)g_022_free_calls_at_hook, (uint64_t)free_before_punch,
              "022: no frame freed before PTE invalidation (punch)");
    check(g_022_frames_at_hook == base_frames + 2,
          "022: both frames alive at punch invalidation hook");
    check_u64((uint64_t)g_tmpfs_frame_free_calls,
              (uint64_t)(free_before_punch + 1),
              "022: punch frees exactly one frame after unmap");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)(base_frames + 1),
              "022: 1 frame remains after punch");
    check_u64(info->nr_pages, 1, "022: nr_pages == 1 after punch");
    check_u64(host_fake_as_pte_count(), 1, "022: 1 PTE remains after punch");
    {
        chunk* c0 = h022_find_chunk(ino, 0);
        chunk* c1 = h022_find_chunk(ino, 4096);
        check(c0 != nullptr && c1 == nullptr,
              "022: punch removes page 4096 chunk");
        check_u64(c0 ? c0->map_count : 99, 1,
                  "022: surviving page 0 map_count stays 1 after punch");
    }

    /* ── 3. ummu_host_unmap_range 直接失效：扣 map_count、chunk 仍在树 ── */
    g_host_fake_as_disable_hook = nullptr;
    const uint64_t inv_before = g_host_fake_as_invalidate_calls;
    ummu_unmap_result ur{};
    int uk = ummu_host_unmap_range(&ino->host, 0, UINT64_MAX, &ur);
    check(uk == 0, "022: host_unmap_range succeeds");
    check_u64(ur.pte_cleared, 1, "022: host_unmap_range clears 1 PTE");
    check_u64(host_fake_as_pte_count(), 0,
              "022: fake AS empty after host_unmap_range");
    check(g_host_fake_as_invalidate_calls > inv_before,
          "022: host_unmap_range invalidates TLB");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)(base_frames + 1),
              "022: host_unmap_range does not free frames");
    {
        chunk* c0 = h022_find_chunk(ino, 0);
        check(c0 != nullptr, "022: chunk stays in tree after PTE unmap");
        check_u64(c0 ? c0->map_count : 99, 0,
                  "022: host_unmap_range decrements map_count to 0");
    }

    /* ── 4. 重映射后走 interval 统一出口（munmap/teardown 计数）── */
    {
        int lk{};
        chunk* c = host_load(&ino->host, 0, &lk);
        check(c != nullptr, "022: reload page 0 for teardown-style unmap");
        if (c) {
            ummu_chunk_map_req req{};
            req.as = host_fake_as_ptr();
            req.host = &ino->host;
            req.c = c;
            req.vbase = 0x10000;
            req.phys_base = c->real_address & ~0xFFFull;
            req.npages = 1;
            req.prot = prot;
            ummu_chunk_map_result mr{};
            int mk = ummu_chunk_map(&req, &mr);
            check(mk == 0 && mr.pages_new == 1,
                  "022: remap page 0");
            check_u64(c->map_count, 1, "022: remap map_count == 1");
        }
    }
    ummu_unmap_result ir{};
    int ik2 = ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                           iv->vbase, iv->vend, &ir);
    check(ik2 == 0,
          "022: interval_unmap_range succeeds");
    check_u64(ir.pte_cleared, 1, "022: interval_unmap_range clears 1 PTE");
    check_u64(host_fake_as_pte_count(), 0,
              "022: fake AS empty after interval_unmap_range");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)(base_frames + 1),
              "022: interval unmap (teardown path) does not free frames");
    {
        chunk* c0 = h022_find_chunk(ino, 0);
        check_u64(c0 ? c0->map_count : 99, 0,
                  "022: interval unmap decrements map_count symmetrically");
    }

    /* ── 5. ummu_bind 的 range_page_ok 回退 ── */
    {
        int tk{};
        ummu_interval_t* tiv = create_interval(0x30000, 1, prot);
        check(tiv != nullptr, "022: temp interval for range_page_ok bind");
        if (tiv) {
            /* i_size==8192：host_off=16384 越 i_size，range_ok 失败，range_page_ok 放行。 */
            int r = ummu_bind(tiv, &ino->host, 0x30000, 4096, 16384);
            check(r == 0,
                  "022: bind beyond i_size succeeds via range_page_ok");
            check_u64(host_refcount_load(&ino->host), ino_ref_base + 2,
                      "022: over-EOF bind took a host ref");
            /* 非页对齐 host_off：两个 range 校验都失败。 */
            int badk{};
            int br = ummu_bind(tiv, &ino->host, 0x30000, 4096, 16385);
            check(br != 0,
                  "022: unaligned host_off rejected");
            check_u64(host_refcount_load(&ino->host), ino_ref_base + 2,
                      "022: rejected bind leaves refcount unchanged");
            int ubk{};
            (void)ummu_unbind_all(tiv);
            check_u64(host_refcount_load(&ino->host), ino_ref_base + 1,
                      "022: unbind temp binding drops ref");
            int dk{};
            (void)ummu_interval_destroy(tiv);
        }
    }

    /* ── 收尾：解绑主 interval，关闭/删除文件，计数归零 ── */
    {
        int ubk{};
        (void)ummu_unbind_all(iv);
        check_u64(host_refcount_load(&ino->host), ino_ref_base,
                  "022: unbind main drops binding ref (file refs remain)");
        int dk{};
        (void)ummu_interval_destroy(iv);
    }
    g_022_inode = nullptr;

    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/f") == 0, "022: unlink /f");
    check_u64(info->nr_pages, 0, "022: unlink frees all pages");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)base_frames,
              "022: no frame leak");
    check_u64(host_fake_as_pte_count(), 0,
              "022: no fake PTE left at cleanup");

    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "022: umount / -> 0");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 0.2.2 第 3 步：private_file 空洞 sweep 回收 / inode 缓存保留 / partial unmap
 * split 后 host_off / mprotect 文件背衬 split + PTE prot
 *
 * 覆盖：
 *   1) 3 页 private_file USER_MAP 绑到 3 页 interval，split 成左/中/右三段：
 *      binding host_off 0/4096/8192、host.refcount/rmap 对称；
 *   2) mprotect 文件背衬：mid->prot 改 R + protect_low_half_range 只改中页
 *      的 fake PTE prot，左右页保持 RW，元数据/引用不变；
 *   3) 中间段 partial unmap（清 PTE 扣 map_count）→ teardown_sweep：
 *      private_file 孤儿 chunk（host_off=4096）被回收、物理帧归还；
 *      左右存活段 chunk 保留；源 inode 页缓存/内容不动；
 *   4) CONTENT_INODE 调 sweep 直接返回、页缓存 chunk 不被回收；
 *   5) 收尾释放 private host：剩余私有帧/源 inode 引用归还，无泄漏；
 *   6) USER_MAP file_bytes==0 允许 source_off > i_size（ELF 仍拒绝）；
 *      源 truncate 后未驻留页按当前 i_size 判越 EOF、保留页尾零。
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_vfs_022_phase2()
{
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "022p: view_create");
    if (!view) return;
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 64, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "022p: mount /");
    if (!root) { vfs_view_put(view); return; }
    superblock_t* sb = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    inode_t* root_ino = sb->s_root->d_inode;
    const int base_frames = g_frames_outstanding;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/p"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "022p: create /p");
    if (!f) { vfs_view_put(view); return; }
    inode_t* src = f->f_inode;
    static uint8_t data[3 * 4096];
    for (size_t i = 0; i < sizeof data; ++i)
        data[i] = static_cast<uint8_t>((i * 29u + 17u) & 0xffu);
    check(vfs_write(f, data, sizeof data) == (int64_t)sizeof data,
          "022p: write 3 tmpfs pages");
    check_u64(info->nr_pages, 3, "022p: 3 tmpfs pages");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)(base_frames + 3),
              "022p: 3 tmpfs frames");

    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    pgaccess prot{};
    prot.is_kernel = 0;
    prot.is_writeable = 1;
    prot.is_readable = 1;
    prot.is_executable = 0;
    prot.is_global = 0;
    prot.cache_strategy = WB;

    int k{};
    content_host_t* h = pf_create(
        src, 0, 3 * 4096, 3 * 4096, PRIVATE_FILE_USER_MAP, &k);
    check(h != nullptr && k == 0,
          "022p: private USER_MAP create");
    if (!h) { vfs_file_put(f); vfs_view_put(view); return; }
    private_file_t* pf = reinterpret_cast<private_file_t*>(h);
    const uint64_t src_ref_with_host = src->i_count;

    ummu_interval_t* iv = create_interval(0x20000, 3, prot);
    check(iv != nullptr, "022p: interval create 3 pages");
    iv->owner_slot = &vm;
    check(vm.insert_interval(*iv), "022p: insert main interval");
    int bk{};
    check(ummu_bind(iv, h, 0x20000, 3 * 4096, 0) == 0,
          "022p: bind private host");
    {
        int pk{};
        (void)ummu_host_put(h);   /* 放弃创建引用，只剩 binding 引用 */
    }
    check_u64(host_refcount_load(h), 1, "022p: host refcount == 1 after bind");

    /* 3 个 chunk 通过真实 ummu_chunk_map 进 fake PTE 表（map_count=1）。 */
    host_fake_as_reset();
    for (uint64_t p = 0; p < 3; ++p) {
        int lk{};
        chunk* c = host_load(h, p * 4096, &lk);
        check(c != nullptr && lk == 0,
              "022p: private load chunk");
        if (!c) continue;
        ummu_chunk_map_req req{};
        req.as = host_fake_as_ptr();
        req.host = h;
        req.c = c;
        req.vbase = 0x20000 + p * 4096;
        req.phys_base = c->real_address & ~0xFFFull;
        req.npages = 1;
        req.prot = prot;
        ummu_chunk_map_result mr{};
        check(ummu_chunk_map(&req, &mr) == 0 &&
                  mr.pages_new == 1,
              "022p: map private chunk PTE");
        check_u64(c->map_count, 1, "022p: private map_count == 1");
    }
    check_u64(host_fake_as_pte_count(), 3, "022p: 3 PTEs mapped");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, 3,
              "022p: 3 private FPA frames");

    /* split → left/mid/right：binding host_off 0/4096/8192。 */
    ummu_interval_t* mid = split_interval(iv, 0x21000);
    check(mid != nullptr, "022p: split at 0x21000");
    ummu_interval_t* right = mid ? split_interval(mid, 0x22000) : nullptr;
    check(right != nullptr, "022p: split at 0x22000");
    if (!mid || !right) {
        /* 防御性收尾：直接释放 host/文件，避免影响后续断言。 */
        vfs_file_put(f);
        vfs_view_put(view);
        return;
    }
    check_u64(mid->bindings.front()->bytes, 4096, "022p: mid binding bytes 4096");
    check_u64(mid->bindings.front()->host_off, 4096,
              "022p: mid binding host_off 4096");
    check_u64(right->bindings.front()->host_off, 8192,
              "022p: right binding host_off 8192");
    check_u64(iv->bindings.front()->bytes, 4096, "022p: left binding bytes 4096");
    check_u64(iv->bindings.front()->host_off, 0, "022p: left binding host_off 0");
    check_u64(host_refcount_load(h), 3, "022p: split adds host refs (3 bindings)");
    {
        uint32_t rn = 0;
        for (auto it = h->rmap.begin(); it != h->rmap.end(); ++it) {
            (void)it;
            ++rn;
        }
        check_u64(rn, 3, "022p: host.rmap has 3 nodes");
    }

    /* mprotect 文件背衬：mid 改 R，只刷 mid 页 PTE prot。 */
    pgaccess ro{};
    ro.is_kernel = 0;
    ro.is_writeable = 0;
    ro.is_readable = 1;
    ro.is_executable = 0;
    ro.is_global = 0;
    ro.cache_strategy = WB;
    mid->prot = ro;
    check(host_fake_as_ptr()->protect_low_half_range(
              mid->vbase >> 12, 1, ro) == 0,
          "022p: mprotect prototype protect_low_half_range");
    {
        pgaccess gp{};
        check(host_fake_as_get_prot(0x21000 >> 12, &gp),
              "022p: mid PTE prot present");
        check(gp.is_readable == 1 && gp.is_writeable == 0 &&
                  gp.is_executable == 0,
              "022p: mid PTE prot == R");
        check(host_fake_as_get_prot(0x20000 >> 12, &gp) &&
                  gp.is_writeable == 1 && gp.is_readable == 1,
              "022p: left PTE prot unchanged RW");
        check(host_fake_as_get_prot(0x22000 >> 12, &gp) &&
                  gp.is_writeable == 1 && gp.is_readable == 1,
              "022p: right PTE prot unchanged RW");
    }
    check_u64(g_host_fake_as_protect_calls, 1, "022p: one protect call");
    check_u64(g_host_fake_as_protect_pages, 1, "022p: one PTE prot updated");
    check_u64(host_refcount_load(h), 3, "022p: mprotect leaves host refcount");
    mid->prot = prot;   /* 恢复 RW，后续无影响 */

    /* 中间段 partial unmap：清 mid PTE → erase → teardown_sweep。 */
    ummu_unmap_result ur{};
    check(ummu_interval_unmap_range(host_fake_as_ptr(), mid,
                                    mid->vbase, mid->vend, &ur) == 0,
          "022p: unmap mid range succeeds");
    check_u64(ur.pte_cleared, 1, "022p: mid range clears 1 PTE");
    check_u64(host_fake_as_pte_count(), 2, "022p: left/right PTEs remain");
    check_u64(host_refcount_load(h), 3, "022p: unmap range does not unbind yet");
    {
        const int fpa_before = g_host_fpa_frames_outstanding;
        check(vm.erase_interval(*mid), "022p: erase mid interval");
        check(ummu_interval_teardown_sweep(mid) == 0,
              "022p: teardown_sweep mid succeeds");
        check_u64(host_refcount_load(h), 2, "022p: mid unbind leaves 2 bindings");
        check_u64((uint64_t)g_host_fpa_frames_outstanding,
                  (uint64_t)(fpa_before - 1),
                  "022p: sweep reclaims orphan private frame");
        check_u64(h4_tree_chunks(pf), 2,
                  "022p: sweep removes only orphan chunk 4096");
        chunk* gone = nullptr;
        chunk* keep0 = nullptr;
        chunk* keep2 = nullptr;
        {
            spinlock_interrupt_about_guard g(pf->host.lock);
            gone = pf->tree.pages.find(4096);
            keep0 = pf->tree.pages.find(0);
            keep2 = pf->tree.pages.find(8192);
        }
        check(gone == nullptr, "022p: orphan chunk 4096 gone");
        check(keep0 != nullptr && keep2 != nullptr,
              "022p: covered chunks 0/8192 kept");
        check_u64(keep0 ? keep0->map_count : 99, 1,
                  "022p: left chunk map_count stays 1");
        check_u64(keep2 ? keep2->map_count : 99, 1,
                  "022p: right chunk map_count stays 1");
    }

    /* CONTENT_INODE sweep：共享页缓存不释放 chunk。 */
    {
        const int src_frames = g_frames_outstanding;
        const uint64_t src_chunks = h3_tree_chunks(src);
        ummu_proxy_sweep_holes(&src->host);
        check_u64(h3_tree_chunks(src), src_chunks,
                  "022p: inode sweep keeps page-cache chunks");
        check_u64((uint64_t)g_frames_outstanding, (uint64_t)src_frames,
                  "022p: inode sweep frees no tmpfs frames");
        check_u64(info->nr_pages, 3, "022p: inode sweep keeps nr_pages");
        /* 源内容/页缓存保持可读（卷须未被 sweep 破坏） */
        uint8_t back[16] = {};
        check(tmpfs_pages_read(src, 4096, back, sizeof back) ==
                  (int64_t)sizeof back,
              "022p: source page 1 still readable");
        bool same = true;
        for (size_t i = 0; i < sizeof back; ++i)
            if (back[i] != data[4096 + i]) same = false;
        check(same, "022p: source page 1 content preserved");
    }

    /* 收尾：左/右两段 PTE 撤除 + teardown，最后一个 unbind 释放 private host。 */
    {
        ummu_unmap_result lr{};
        check(ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                        iv->vbase, iv->vend, &lr) == 0,
              "022p: unmap left range");
        check(ummu_interval_unmap_range(host_fake_as_ptr(), right,
                                        right->vbase, right->vend, &lr) == 0,
              "022p: unmap right range");
        check_u64(host_fake_as_pte_count(), 0, "022p: no fake PTE left");
        check(vm.erase_interval(*iv) && vm.erase_interval(*right),
              "022p: erase left/right intervals");
        int tk{};
        check(ummu_interval_teardown(iv) == 0,
              "022p: teardown left");
        check_u64(host_refcount_load(h), 1, "022p: right binding keeps host alive");
        check(ummu_interval_teardown(right) == 0,
              "022p: teardown right releases private host");
        check_u64(src->i_count, src_ref_with_host - 1,
                  "022p: private host release drops source inode ref");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, 0,
                  "022p: all private FPA frames freed");
    }

    /* USER_MAP file_bytes==0 且 source_off > i_size 允许；ELF 仍拒绝。 */
    {
        int uk{};
        content_host_t* hu = pf_create(
            src, 16384, 0, 4096, PRIVATE_FILE_USER_MAP, &uk);
        check(hu != nullptr && uk == 0,
              "022p: USER_MAP file_bytes=0 source_off>i_size allowed");
        if (hu) {
            int lk{};
            chunk* c = host_load(hu, 0, &lk);
            check(c == nullptr && lk != 0,
                  "022p: empty-by-offset USER_MAP page load fails (kill path)");
            int dk{};
            (void)ummu_host_put(hu);
        }
        int ek{};
        check(pf_create(src, 16384, 0, 4096,
                                      PRIVATE_FILE_ELF_TAIL, &ek) == nullptr,
              "022p: ELF_TAIL source_off>i_size still rejected");
        check_u64(src->i_count, src_ref_with_host - 1,
                  "022p: create checks leave source ref unchanged");
    }

    /* 源 truncate 后的未驻留页按当前 i_size 判越 EOF；保留页尾零。 */
    {
        file_t* ft = nullptr;
        check(vfs_open(view, {nullptr, "/pt"}, {O_CREAT | O_RDWR, 0644}, &ft) == 0,
              "022p: create /pt");
        if (ft) {
            inode_t* ti = ft->f_inode;
            static uint8_t tdata[8192];
            for (size_t i = 0; i < sizeof tdata; ++i)
                tdata[i] = static_cast<uint8_t>((i * 53u + 9u) & 0xffu);
            check(vfs_write(ft, tdata, sizeof tdata) ==
                      (int64_t)sizeof tdata,
                  "022p: write /pt 2 pages");
            int pk{};
            content_host_t* ph = pf_create(
                ti, 0, 8192, 8192, PRIVATE_FILE_USER_MAP, &pk);
            check(ph != nullptr, "022p: create /pt private USER_MAP");
            if (ph) {
                check(vfs_truncate(view, nullptr, "/pt", 100) == 0,
                      "022p: truncate /pt to 100");
                int lk0{};
                chunk* c0 = host_load(ph, 0, &lk0);
                check(c0 != nullptr && lk0 == 0,
                      "022p: retained page 0 loads after truncate");
                if (c0) {
                    uint8_t* p = h4_page_va(c0);
                    bool ok = (std::memcmp(p, tdata, 100) == 0);
                    for (size_t i = 100; i < 4096; ++i)
                        if (p[i] != 0) ok = false;
                    check(ok, "022p: truncated partial page tail zero-filled");
                    spinlock_interrupt_about_guard g(ph->lock);
                    if (c0->pin_count > 0) --c0->pin_count;
                }
                int lk1{};
                chunk* c1 = host_load(ph, 4096, &lk1);
                check(c1 == nullptr && lk1 != 0,
                      "022p: unseeded truncated page 4096 fails (EOF kill)");
                int dk{};
                (void)ummu_host_put(ph);
            }
            vfs_file_put(ft);
            check(vfs_unlink(view, nullptr, "/pt") == 0, "022p: unlink /pt");
        }
    }

    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/p") == 0, "022p: unlink /p");
    check_u64(info->nr_pages, 0, "022p: all tmpfs pages released");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)base_frames,
              "022p: no tmpfs frame leak");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, 0,
              "022p: no private FPA frame leak");
    check_u64(host_fake_as_pte_count(), 0, "022p: no fake PTE left at end");

    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "022p: umount /");
    vfs_view_put(view);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 0.2.2 第 4 步：文件背衬 MAP_SHARED（绑 inode host）
 *
 * 覆盖：
 *   1) 同一 inode host 两个 VA/两个 binding 共享页缓存 chunk（同指针）；
 *   2) 两个 binding 各映射同一 chunk 时 map_count 精确对称（== 实际 PTE 数）；
 *   3) truncate 缩小只清被截页 PTE 并扣 map_count，存活页双 PTE 保留；
 *   4) punch_hole 只清被 punch 页在两条 binding 上的 PTE，另一页保持；
 *   5) 逐 interval unmap 后 map_count 归零；unbind 后 inode host.refcount 归零；
 *   6) 空文件 / offset>=i_size 的 shared binding 允许建立，缺页加载失败；
 *   7) shared 写页缓存与 read 共享同一 chunk 内容，且不改 i_size（由 tmpfs
 *      write 路径验证）。无泄漏。
 * ══════════════════════════════════════════════════════════════════════════ */
static void test_vfs_022_phase3_shared()
{
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "022s: view_create");
    if (!view) return;
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 64, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "022s: mount /");
    if (!root) { vfs_view_put(view); return; }
    superblock_t* sb = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    inode_t* root_ino = sb->s_root->d_inode;
    const int base_frames = g_frames_outstanding;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/s"}, {O_CREAT | O_RDWR, 0644}, &f) == 0,
          "022s: create /s");
    if (!f) { vfs_view_put(view); return; }
    inode_t* ino = f->f_inode;
    static uint8_t data[3 * 4096];
    for (size_t i = 0; i < sizeof data; ++i)
        data[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xffu);
    check(vfs_write(f, data, sizeof data) == (int64_t)sizeof data,
          "022s: write 3 pages");
    check_u64(info->nr_pages, 3, "022s: 3 tmpfs pages");
    const uint64_t ino_ref_base = ino->i_count;
    check_u64(host_refcount_load(&ino->host), ino_ref_base,
              "022s: inode host refcount == unified i_count (file refs)");

    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    pgaccess prot{};
    prot.is_kernel = 0;
    prot.is_writeable = 1;
    prot.is_readable = 1;
    prot.is_executable = 0;
    prot.is_global = 0;
    prot.cache_strategy = WB;

    int k{};
    ummu_interval_t* ivA = create_interval(0x40000, 3, prot);
    ummu_interval_t* ivB = create_interval(0x50000, 2, prot);
    check(ivA != nullptr && ivB != nullptr, "022s: interval create A/B");
    if (!ivA || !ivB) { vfs_file_put(f); vfs_view_put(view); return; }
    ivA->owner_slot = &vm;
    ivB->owner_slot = &vm;

    int bk{};
    check(ummu_bind(ivA, &ino->host, 0x40000, 3 * 4096, 0) == 0,
          "022s: bind A shared inode host");
    check(ummu_bind(ivB, &ino->host, 0x50000, 2 * 4096, 0) == 0,
          "022s: bind B shared inode host");
    check_u64(host_refcount_load(&ino->host), ino_ref_base + 2,
              "022s: two shared bindings take two host refs");
    check(ivB->bindings.front()->host_off == 0, "022s: B host_off 0");

    /* 同一 chunk 在两个 VA 各建一个 PTE：map_count 应为 2。 */
    host_fake_as_reset();
    auto map_one = [&](uint64_t host_off, uint64_t vbase) -> chunk* {
        int lk{};
        chunk* c = host_load(&ino->host, host_off, &lk);
        check(c != nullptr && lk == 0,
              "022s: shared load chunk");
        if (!c) return nullptr;
        ummu_chunk_map_req req{};
        req.as = host_fake_as_ptr();
        req.host = &ino->host;
        req.c = c;
        req.vbase = vbase;
        req.phys_base = c->real_address & ~0xFFFull;
        req.npages = 1;
        req.prot = prot;
        ummu_chunk_map_result mr{};
        check(ummu_chunk_map(&req, &mr) == 0 &&
                  mr.pages_new == 1,
              "022s: map shared PTE");
        return c;
    };

    chunk* c0 = map_one(0, 0x40000);
    chunk* c0b = map_one(0, 0x50000);
    check(c0 != nullptr && c0 == c0b, "022s: same inode chunk shared by two VAs");
    chunk* c1 = map_one(4096, 0x41000);
    chunk* c1b = map_one(4096, 0x51000);
    check(c1 != nullptr && c1 == c1b, "022s: page 1 shared chunk across bindings");
    chunk* c2 = map_one(8192, 0x42000);
    check(c2 != nullptr, "022s: page 2 loaded");
    check_u64(c0 ? c0->map_count : 99, 2, "022s: page 0 map_count == 2");
    check_u64(c1 ? c1->map_count : 99, 2, "022s: page 1 map_count == 2");
    check_u64(c2 ? c2->map_count : 99, 1, "022s: page 2 map_count == 1");
    check_u64(host_fake_as_pte_count(), 5, "022s: fake AS holds 5 PTEs");

    /* 共享页内容：通过 chunk 指针读到原文件数据；再经 pread 验证同源。 */
    if (c0) {
        uint8_t* va = h4_page_va(c0);
        check(std::memcmp(va, data, 16) == 0,
              "022s: shared chunk content == file bytes");
    }

    /* truncate 到 8192：只撤 page2 在 A 的 PTE，page0/page1 双 PTE 保留。 */
    check(vfs_truncate(view, nullptr, "/s", 8192) == 0,
          "022s: truncate shared file to 8192");
    check_u64(info->nr_pages, 2, "022s: page2 released after truncate");
    check_u64(h3_tree_chunks(ino), 2, "022s: tree keeps 2 chunks");
    check_u64(host_fake_as_pte_count(), 4, "022s: 4 PTEs remain after truncate");
    {
        chunk* k0 = h022_find_chunk(ino, 0);
        chunk* k1 = h022_find_chunk(ino, 4096);
        chunk* k2 = h022_find_chunk(ino, 8192);
        check(k0 != nullptr && k1 != nullptr && k2 == nullptr,
              "022s: truncate drops chunk 8192 only");
        check_u64(k0 ? k0->map_count : 99, 2,
                  "022s: surviving page 0 keeps map_count 2");
        check_u64(k1 ? k1->map_count : 99, 2,
                  "022s: surviving page 1 keeps map_count 2");
    }

    /* punch_hole 页 1（4096..8192）：清 A/B 两条 binding 的该页 PTE，页 0 不动。 */
    check(vfs_fallocate(view, {nullptr, "/s"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 4096}) == 0,
          "022s: punch shared page 1");
    check_u64(info->nr_pages, 1, "022s: punched page released");
    check_u64(ino->i_size, 8192, "022s: punch keeps i_size");
    check_u64(host_fake_as_pte_count(), 2, "022s: only page0 dual PTEs remain");
    {
        chunk* k0 = h022_find_chunk(ino, 0);
        chunk* k1 = h022_find_chunk(ino, 4096);
        check(k0 != nullptr && k1 == nullptr,
              "022s: punch drops only page 1 chunk");
        check_u64(k0 ? k0->map_count : 99, 2,
                  "022s: page 0 map_count survives punch");
    }

    /* interval A unmap：只清 A 的 page0 PTE，B 的仍有效，map_count 1。 */
    ummu_unmap_result ur{};
    check(ummu_interval_unmap_range(host_fake_as_ptr(), ivA,
                                    ivA->vbase, ivA->vend, &ur) == 0,
          "022s: unmap interval A");
    check_u64(ur.pte_cleared, 1, "022s: A unmap clears 1 PTE (page0)");
    check_u64(host_fake_as_pte_count(), 1, "022s: B PTE still present");
    {
        chunk* k0 = h022_find_chunk(ino, 0);
        check_u64(k0 ? k0->map_count : 99, 1,
                  "022s: page0 map_count drops to 1 after A unmap");
    }
    check(ummu_interval_unmap_range(host_fake_as_ptr(), ivB,
                                    ivB->vbase, ivB->vend, &ur) == 0,
          "022s: unmap interval B");
    check_u64(ur.pte_cleared, 1, "022s: B unmap clears 1 PTE (page0)");
    check_u64(host_fake_as_pte_count(), 0, "022s: no fake PTE remains");
    {
        chunk* k0 = h022_find_chunk(ino, 0);
        check_u64(k0 ? k0->map_count : 99, 0,
                  "022s: page0 map_count returns to 0");
    }

    /* unbind：A 后 refcount 1，B 后归零（inode 仍由 file/i_count 持有）。 */
    {
        int ubk{};
        check(ummu_unbind_all(ivA) == 0,
              "022s: unbind A");
        check_u64(host_refcount_load(&ino->host), ino_ref_base + 1,
                  "022s: unbind A leaves one binding ref");
        check(ummu_unbind_all(ivB) == 0,
              "022s: unbind B");
        check_u64(host_refcount_load(&ino->host), ino_ref_base,
                  "022s: unbind B drops binding refs (file refs remain)");
        check(ivA->bindings.empty() && ivB->bindings.empty(),
              "022s: bindings emptied");
        check_u64(h3_tree_chunks(ino), 1,
                  "022s: inode survives bound==0 with file open");
        int dk{};
        check(ummu_interval_destroy(ivA) == 0,
              "022s: destroy A");
        check(ummu_interval_destroy(ivB) == 0,
              "022s: destroy B");
    }

    /* 空文件 / offset>=i_size 的 shared binding 可建立（range_page_ok），
     * 缺页加载失败（chunk_load_or_found 的 off>=i_size 拒绝）。 */
    {
        file_t* ef = nullptr;
        check(vfs_open(view, {nullptr, "/e"}, {O_CREAT | O_RDWR, 0644}, &ef) == 0,
              "022s: create /e empty");
        if (ef) {
            inode_t* ei = ef->f_inode;
            ummu_interval_t* eiv = create_interval(0x60000, 1, prot);
            check(eiv != nullptr, "022s: empty interval create");
            if (eiv) {
                eiv->owner_slot = &vm;
                int ebk{};
                check(ummu_bind(eiv, &ei->host, 0x60000, 4096, 0) == 0,
                      "022s: bind empty file shared beyond EOF");
                int lk{};
                chunk* ec = host_load(&ei->host, 0, &lk);
                check(ec == nullptr && lk != 0,
                      "022s: empty file shared page load fails (kill path)");
                int ubk{};
                check(ummu_unbind_all(eiv) == 0,
                      "022s: unbind empty interval");
                int dk{};
                check(ummu_interval_destroy(eiv) == 0,
                      "022s: destroy empty interval");
            }
            vfs_file_put(ef);
            check(vfs_unlink(view, nullptr, "/e") == 0, "022s: unlink /e");
        }
    }

    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/s") == 0, "022s: unlink /s");
    check_u64(info->nr_pages, 0, "022s: all tmpfs pages released");
    check_u64((uint64_t)g_frames_outstanding, (uint64_t)base_frames,
              "022s: no tmpfs frame leak");
    check_u64(host_fake_as_pte_count(), 0, "022s: no fake PTE left at end");

    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "022s: umount /");
    vfs_view_put(view);
}

int main()
{
    (void)ummu_init();
    (void)ummu_tree_registry_init(64);
    const int E_INVAL = e(EINVAL_V);
    const int E_EXIST = e(EEXIST_V);
    const int E_NTOOLONG = e(ENAMETOOLONG_V);
    const int E_NOTDIR = e(ENOTDIR_V);
    const int E_ISDIR = e(EISDIR_V);
    const int E_NOENT = e(ENOENT_V);
    const int E_NOSPC = e(ENOSPC_V);
    const int E_NOTEMPTY = e(ENOTEMPTY_V);

    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "view_create");
    if (!view) {
        std::printf("##TMPFS_UNIT_FAIL## view_create returned null\n");
        return 1;
    }

    // ── 1. 显式 mount 参数 ──
    vfsmount_t* mnt = reinterpret_cast<vfsmount_t*>(0x1);
    check(vfs_mount_tmpfs(view, "/", nullptr, &mnt) == E_INVAL,
          "opts == nullptr -> -EINVAL");
    check(mnt == nullptr, "failed mount clears *out");

    tmpfs_mount_opts_t bad_pages{ 0, 256 };
    check(vfs_mount_tmpfs(view, "/", &bad_pages, &mnt) == E_INVAL,
          "max_pages == 0 -> -EINVAL");

    tmpfs_mount_opts_t bad_inodes{ 1024, 0 };
    check(vfs_mount_tmpfs(view, "/", &bad_inodes, &mnt) == E_INVAL,
          "max_inodes == 0 -> -EINVAL");

    check(view->root == nullptr, "rejected mounts leave view root empty");

    // ── 2. 根挂载 ──
    tmpfs_mount_opts_t opts{ 1024, 256 };
    check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0, "mount / -> 0");
    check(mnt != nullptr, "mount returns vfsmount");
    if (!mnt) {
        vfs_view_put(view);
        std::printf("##TMPFS_UNIT_FAIL## mount failed\n");
        return 1;
    }
    check(view->root == mnt, "view.root == mount");

    superblock_t* sb = mnt->mnt_sb;
    check(sb != nullptr, "mnt->mnt_sb");
    check_u64(sb->s_magic, TMPFS_MAGIC, "sb.s_magic == TMPFS_MAGIC");
    check_u64(sb->s_max_name_len, TMPFS_MAX_NAME_LEN, "sb.s_max_name_len == 255");
    check_u64(sb->s_flags, 0, "sb.s_flags == 0");

    tmpfs_sb_info_t* info = sb->s_fs_info;
    check(info != nullptr, "sb.s_fs_info");
    if (!info) {
        vfs_view_put(view);
        std::printf("##TMPFS_UNIT_FAIL## s_fs_info null\n");
        return 1;
    }
    check_u64(info->max_pages, 1024, "s_fs_info.max_pages");
    check_u64(info->max_inodes, 256, "s_fs_info.max_inodes");
    check_u64(info->ino_next, 2, "s_fs_info.ino_next == 2");
    check_u64(info->nr_inodes, 1, "s_fs_info.nr_inodes == 1 (root)");
    check_u64(info->nr_pages, 0, "s_fs_info.nr_pages == 0");
    check_u64(info->mount_time_s, 0, "s_fs_info.mount_time_s == 0 (no clock)");

    // ── 3. 根 inode ──
    dentry_t* root_d = sb->s_root;
    check(root_d != nullptr, "sb.s_root");
    inode_t* root = root_d ? root_d->d_inode : nullptr;
    check(root != nullptr, "root dentry instantiated");
    if (!root) {
        vfs_view_put(view);
        std::printf("##TMPFS_UNIT_FAIL## root inode null\n");
        return 1;
    }
    check_u64(root->i_ino, 1, "root i_ino == 1");
    check(SPARROW_S_ISDIR(root->i_mode), "root i_mode is DIR");
    check((root->i_mode & 07777u) == 0755u, "root i_mode perms 0755");
    check_u64(root->i_nlink, 2, "root i_nlink == 2");
    check(root->i_op == tmpfs_inode_ops(), "root i_op == tmpfs_inode_ops()");
    check(root->i_fop == tmpfs_file_ops(), "root i_fop == tmpfs_file_ops()");
    check_u64(root->i_size, 0, "root i_size == 0 (entry count)");
    check(tmpfs_i(root)->k == tmpfs_inode_t::kind::dir,
          "tmpfs_i(root)->k == dir");

    inode_t* hash_hit = inode_hash_find(sb, 1);
    check(hash_hit == root, "inode_hash_find(sb, 1) hits root");
    if (hash_hit) vfs_inode_put(hash_hit);   // 释放 find 取的引用

    // ── 4. 目录真相：add 两个 REG ──
    inode_t* a = vfs_inode_alloc(sb);
    inode_t* b = vfs_inode_alloc(sb);
    check(a != nullptr && b != nullptr, "child inode alloc");
    if (!a || !b) {
        vfs_view_put(view);
        std::printf("##TMPFS_UNIT_FAIL## child inode alloc failed\n");
        return 1;
    }
    a->i_ino = 2;
    a->i_mode = static_cast<uint32_t>(S_IFREG) | 0644u;
    a->i_nlink = 1;
    b->i_ino = 3;
    b->i_mode = static_cast<uint32_t>(S_IFREG) | 0644u;
    b->i_nlink = 1;

    tmpfs_dirent_t* de_a = nullptr;
    tmpfs_dirent_t* de_b = nullptr;
    check(tmpfs_dir_add(root, a, "a", 1, &de_a) == 0, "dir_add a -> 0");
    check(de_a != nullptr, "dir_add a returns dirent");
    check(tmpfs_dir_add(root, b, "b", 1, &de_b) == 0, "dir_add b -> 0");
    check(de_b != nullptr, "dir_add b returns dirent");
    if (!de_a || !de_b) {
        vfs_view_put(view);
        std::printf("##TMPFS_UNIT_FAIL## dir_add failed\n");
        return 1;
    }

    check_u64(de_a->d_off, 3, "first d_off == 3");
    check_u64(de_b->d_off, 4, "second d_off == 4");
    check(de_a->target == a && de_b->target == b, "dirent targets");
    check_u64(a->i_count, 2, "dir_add takes inode ref (a)");
    check_u64(b->i_count, 2, "dir_add takes inode ref (b)");

    tmpfs_dir_t& td = tmpfs_i(root)->u.dir;
    check_u64(td.nr_entries, 2, "dir nr_entries == 2");
    check_u64(td.next_off, 5, "dir next_off == 5");
    check_u64(root->i_size, 2, "root i_size == 2 (entries)");

    // by_off 创建序：3, 4
    {
        uint64_t last = 0;
        uint32_t n = 0;
        for (tmpfs_dirent_t* cur = td.by_off.front(); cur;
             cur = td.by_off.next_of(*cur)) {
            check(cur->d_off > last, "by_off d_off strictly increasing");
            last = cur->d_off;
            ++n;
        }
        check_u64(n, 2, "by_off walk sees 2 entries");
    }

    // ── 5. find / EEXIST / ENAMETOOLONG ──
    check(tmpfs_dir_find(root, "a", 1) == de_a, "find(a) hits entry");
    check(tmpfs_dir_find(root, "b", 1) == de_b, "find(b) hits entry");
    check(tmpfs_dir_find(root, "c", 1) == nullptr, "find(c) miss");
    check(tmpfs_dir_find(root, "a", 0) == nullptr, "find empty name -> null");

    check(tmpfs_dir_add(root, a, "a", 1, nullptr) == E_EXIST,
          "duplicate add -> -EEXIST");
    check_u64(td.nr_entries, 2, "EEXIST does not grow nr_entries");
    check_u64(td.next_off, 5, "EEXIST does not consume d_off");

    char long_name[TMPFS_MAX_NAME_LEN + 2];
    for (uint32_t i = 0; i <= TMPFS_MAX_NAME_LEN; ++i) long_name[i] = 'x';
    check(tmpfs_dir_add(root, a, long_name,
                        static_cast<uint16_t>(TMPFS_MAX_NAME_LEN + 1), nullptr)
              == E_NTOOLONG,
          "name 256B -> -ENAMETOOLONG");
    check(tmpfs_dir_find(root, long_name,
                         static_cast<uint16_t>(TMPFS_MAX_NAME_LEN + 1)) == nullptr,
          "find 256B name -> null");

    // ── 6. del ──
    check(tmpfs_dir_del(root, de_b) == 0, "dir_del b -> 0");
    check_u64(td.nr_entries, 1, "del -> nr_entries == 1");
    check_u64(root->i_size, 1, "del -> root i_size == 1");
    check_u64(b->i_count, 1, "del drops target inode ref (b)");
    check(tmpfs_dir_find(root, "b", 1) == nullptr, "find(b) after del -> null");

    // 收尾清理：删掉 a，目录真相归空（umount 不负责释放残留 dirent）。
    check(tmpfs_dir_del(root, de_a) == 0, "dir_del a -> 0");
    check_u64(td.nr_entries, 0, "del all -> nr_entries == 0");
    check_u64(root->i_size, 0, "del all -> root i_size == 0");
    check_u64(a->i_count, 1, "del drops target inode ref (a)");

    // ══════════════════════════════════════════════════════════════════
    // M2-2a：namei 五回调（lookup / create / mkdir / unlink / rmdir）
    //   调用都走 inode_ops 函数指针，模拟 VFS 的真实消费方式；
    //   dentry 只是名字载体：vfs_dentry_alloc 造、不入哈希、用完 dput。
    // ══════════════════════════════════════════════════════════════════
    const inode_ops* iop = tmpfs_inode_ops();
    check(iop->lookup != nullptr && iop->create != nullptr &&
              iop->mkdir != nullptr && iop->unlink != nullptr &&
              iop->rmdir != nullptr,
          "inode_ops: lookup/create/mkdir/unlink/rmdir filled");
    check(iop->mknod != nullptr, "inode_ops: mknod filled (M6-3)");
    check(iop->stat == nullptr, "inode_ops: stat still null (M6-3 not in scope)");
    check(iop->fallocate != nullptr, "inode_ops: M6-1 fallocate filled");
    check(iop->getdents == tmpfs_getdents,
          "inode_ops: getdents filled (M5-2)");
    check(iop->symlink != nullptr && iop->readlink != nullptr,
          "inode_ops: symlink/readlink filled (M5-1)");
    check(iop->rename != nullptr,
          "inode_ops.rename filled (M4-3)");
    check(iop->link != nullptr,
          "inode_ops.link filled (M4-4)");
    check(tmpfs_file_ops()->read != nullptr && tmpfs_file_ops()->write != nullptr,
          "file_ops: read/write filled (M2-2b)");
    check(iop->truncate == tmpfs_truncate,
          "inode_ops.truncate == tmpfs_truncate (M2-2b)");
    check(iop->readpage_paddr == nullptr,
          "inode_ops.readpage_paddr null (tmpfs uses page_miss_alloc)");
    check(iop->read_kernel == tmpfs_read_kernel && iop->read_kernel != nullptr,
          "inode_ops.read_kernel == tmpfs_read_kernel (H-2)");
    check(iop->page_miss_alloc == tmpfs_page_miss_alloc &&
              iop->page_miss_alloc != nullptr,
          "inode_ops.page_miss_alloc == tmpfs_page_miss_alloc (H-3)");

    // ── 7. lookup 未命中：0 + nullptr（负项归 VFS 决定）──
    {
        dentry_t* d_nope = vfs_dentry_alloc(sb, root_d, "nope", 4);
        check(d_nope != nullptr, "dentry carrier nope");
        inode_t* out = reinterpret_cast<inode_t*>(0x1);
        check(iop->lookup(root, d_nope, &out) == 0, "lookup miss -> 0");
        check(out == nullptr, "lookup miss -> *out == nullptr");
        dput(d_nope);
    }

    // ── 8. create：REG / ino=2 / nlink=1 / 计数与父 i_size ──
    dentry_t* d_a = vfs_dentry_alloc(sb, root_d, "a", 1);
    check(d_a != nullptr, "dentry carrier a");
    inode_t* a_new = nullptr;
    check(iop->create(root, d_a, 0644, &a_new) == 0, "create a -> 0");
    check(a_new != nullptr, "create a returns inode");
    if (!a_new) {
        std::printf("##TMPFS_UNIT_FAIL## create a returned null\n");
        return 1;
    }
    check_u64(a_new->i_ino, 2, "create a i_ino == 2");
    check_u64(a_new->i_nlink, 1, "create a i_nlink == 1");
    check(SPARROW_S_ISREG(a_new->i_mode), "create a i_mode is REG");
    check((a_new->i_mode & 07777u) == 0644u, "create a perms 0644");
    check(a_new->i_op == tmpfs_inode_ops(), "create a i_op");
    check_u64(info->nr_inodes, 2, "create a: nr_inodes == 2");
    check_u64(root->i_size, 1, "create a: root i_size == 1");
    check(tmpfs_dir_find(root, "a", 1) != nullptr, "create a: dir truth has a");

    // ── lookup 命中：同一指针 + 额外引用（put 回去）──
    {
        dentry_t* d_a2 = vfs_dentry_alloc(sb, root_d, "a", 1);
        inode_t* hit = nullptr;
        const uint64_t before = a_new->i_count;
        check(iop->lookup(root, d_a2, &hit) == 0, "lookup a -> 0");
        check(hit == a_new, "lookup a returns same inode");
        check_u64(a_new->i_count, before + 1u, "lookup a takes one ref");
        vfs_inode_put(hit);
        dput(d_a2);
        check_u64(a_new->i_count, before, "lookup ref released");
    }

    // ── 重复 create → -EEXIST，且不消耗 ino / 不建条目 ──
    {
        inode_t* dup = reinterpret_cast<inode_t*>(0x1);
        check(iop->create(root, d_a, 0644, &dup) == E_EXIST,
              "duplicate create -> -EEXIST");
        check(dup == nullptr, "EEXIST clears *out_inode");
        check_u64(info->nr_inodes, 2, "EEXIST does not grow nr_inodes");
        check_u64(info->ino_next, 3, "EEXIST does not consume ino");
        check_u64(root->i_size, 1, "EEXIST leaves root i_size");
    }

    // ── 9. mkdir：DIR / ino=3 / nlink=2 / 父 nlink=3 ──
    dentry_t* d_d = vfs_dentry_alloc(sb, root_d, "d", 1);
    check(d_d != nullptr, "dentry carrier d");
    inode_t* d_ino = nullptr;
    check(iop->mkdir(root, d_d, 0755, &d_ino) == 0, "mkdir d -> 0");
    check(d_ino != nullptr, "mkdir d returns inode");
    if (!d_ino) {
        std::printf("##TMPFS_UNIT_FAIL## mkdir d returned null\n");
        return 1;
    }
    check_u64(d_ino->i_ino, 3, "mkdir d i_ino == 3");
    check(SPARROW_S_ISDIR(d_ino->i_mode), "mkdir d i_mode is DIR");
    check((d_ino->i_mode & 07777u) == 0755u, "mkdir d perms 0755");
    check_u64(d_ino->i_nlink, 2, "mkdir d i_nlink == 2");
    check(tmpfs_i(d_ino)->k == tmpfs_inode_t::kind::dir,
          "mkdir d: u.dir initialized");
    check_u64(root->i_nlink, 3, "mkdir d: root i_nlink == 3");
    check_u64(root->i_size, 2, "mkdir d: root i_size == 2");
    check_u64(info->nr_inodes, 3, "mkdir d: nr_inodes == 3");

    // ── 10. unlink("a")：nlink 归 0 + I_ORPHAN；引用归零后 destroy ──
    check(iop->unlink(root, d_a) == 0, "unlink a -> 0");
    check_u64(root->i_size, 1, "unlink a: root i_size == 1");
    check(tmpfs_dir_find(root, "a", 1) == nullptr, "unlink a: dir truth empty");
    check_u64(a_new->i_nlink, 0, "unlink a: i_nlink == 0");
    check((a_new->i_flags & I_ORPHAN) != 0, "unlink a: I_ORPHAN set");
    check_u64(info->nr_inodes, 3, "unlink a: still counted while ref held");
    vfs_inode_put(a_new);            // create 返回的引用（dir 内部引用已由 del 放掉）
    a_new = nullptr;
    check_u64(info->nr_inodes, 2, "unlink a: destroyed -> nr_inodes == 2");
    dput(d_a);
    d_a = nullptr;

    // ── 11. unlink(dir) -> -EISDIR；rmdir 删空目录 ──
    check(iop->unlink(root, d_d) == E_ISDIR, "unlink dir -> -EISDIR");
    check_u64(root->i_size, 1, "EISDIR leaves entry");
    check(iop->rmdir(root, d_d) == 0, "rmdir d -> 0");
    check_u64(root->i_nlink, 2, "rmdir d: root i_nlink back to 2");
    check_u64(root->i_size, 0, "rmdir d: root i_size == 0");
    check_u64(d_ino->i_nlink, 0, "rmdir d: i_nlink == 0");
    check((d_ino->i_flags & I_ORPHAN) != 0, "rmdir d: I_ORPHAN set");
    vfs_inode_put(d_ino);
    d_ino = nullptr;
    check_u64(info->nr_inodes, 1, "rmdir d: destroyed -> nr_inodes == 1");
    dput(d_d);
    d_d = nullptr;

    // ── 12. 错误码：未命中 / 非目录父 / 非空 rmdir ──
    {
        dentry_t* d_z = vfs_dentry_alloc(sb, root_d, "z", 1);
        check(iop->unlink(root, d_z) == E_NOENT, "unlink miss -> -ENOENT");
        check(iop->rmdir(root, d_z) == E_NOENT, "rmdir miss -> -ENOENT");

        // 非空目录：mkdir d2 + create d2/x，rmdir d2 -> -ENOTEMPTY
        inode_t* d2 = nullptr;
        check(iop->mkdir(root, d_z, 0700, &d2) == 0, "mkdir z -> 0");
        dentry_t* d_zx = vfs_dentry_alloc(sb, root_d, "x", 1);
        inode_t* x = nullptr;
        check(iop->create(d2, d_zx, 0600, &x) == 0, "create z/x -> 0");
        check(iop->rmdir(root, d_z) == E_NOTEMPTY,
              "rmdir non-empty -> -ENOTEMPTY");
        check(iop->unlink(d2, d_zx) == 0, "unlink z/x -> 0");
        vfs_inode_put(x);
        x = nullptr;
        check(iop->rmdir(root, d_z) == 0, "rmdir z (now empty) -> 0");
        vfs_inode_put(d2);
        d2 = nullptr;

        // 父不是目录：在 root 下 create 一个 REG，再用它当 dir
        dentry_t* d_r = vfs_dentry_alloc(sb, root_d, "r", 1);
        inode_t* r_ino = nullptr;
        check(iop->create(root, d_r, 0644, &r_ino) == 0, "create r (REG) -> 0");
        if (r_ino) {
            inode_t* o = nullptr;
            check(iop->lookup(r_ino, d_z, &o) == E_NOTDIR,
                  "lookup on REG -> -ENOTDIR");
            check(iop->create(r_ino, d_z, 0644, &o) == E_NOTDIR,
                  "create on REG -> -ENOTDIR");
            check(iop->unlink(root, d_r) == 0, "unlink r -> 0");
            vfs_inode_put(r_ino);
        }
        dput(d_r);
        dput(d_zx);
        dput(d_z);
    }

    // ── 13. max_inodes 边界：max_inodes=2，root 占 1 个名额 ──
    {
        vfs_view_t* view2 = vfs_view_create();
        check(view2 != nullptr, "view2_create");
        vfsmount_t* mnt2 = nullptr;
        tmpfs_mount_opts_t opts2{ 1024, 2 };
        check(vfs_mount_tmpfs(view2, "/", &opts2, &mnt2) == 0,
              "mount view2 with max_inodes=2");
        check(mnt2 != nullptr, "view2 mount returned");
        if (mnt2) {
            superblock_t* sb2 = mnt2->mnt_sb;
            tmpfs_sb_info_t* info2 = sb2->s_fs_info;
            inode_t* root2 = sb2->s_root->d_inode;
            check_u64(info2->nr_inodes, 1, "view2: root occupies 1 of 2");

            // 边界内：第 2 个 inode 允许
            dentry_t* d_e = vfs_dentry_alloc(sb2, sb2->s_root, "e", 1);
            inode_t* e2 = nullptr;
            check(iop->create(root2, d_e, 0644, &e2) == 0,
                  "view2: create up to max_inodes -> 0");
            check_u64(info2->nr_inodes, 2, "view2: nr_inodes == max_inodes");

            // 越界：再来一个 -> -ENOSPC
            dentry_t* d_f = vfs_dentry_alloc(sb2, sb2->s_root, "f", 1);
            inode_t* f2 = reinterpret_cast<inode_t*>(0x1);
            check(iop->create(root2, d_f, 0644, &f2) == E_NOSPC,
                  "view2: over max_inodes -> -ENOSPC");
            check(f2 == nullptr, "view2: ENOSPC clears *out_inode");
            check_u64(info2->nr_inodes, 2, "view2: ENOSPC does not grow count");

            dput(d_f);
            // 收尾：unlink e（放条目引用）→ put e（销毁）→ 根 nlink 0 → umount
            check(iop->unlink(root2, d_e) == 0, "view2: unlink e -> 0");
            vfs_inode_put(e2);
            check_u64(info2->nr_inodes, 1, "view2: e destroyed -> nr_inodes 1");
            dput(d_e);

            root2->i_nlink = 0;
            check(vfs_umount(view2, mnt2) == 0, "view2: umount -> 0");
            // 全局两表此时还有主 view 的根在：只断言 view2 自身摘干净。
            check(view2->root == nullptr, "view2 umount clears view2.root");
            check(view2->mounts.empty(), "view2 umount empties view2.mounts");
        } else {
            std::printf("##TMPFS_UNIT_FAIL## view2 mount missing\n");
        }
        vfs_view_put(view2);
    }

    // ══════════════════════════════════════════════════════════════════
    // M2-2b：页数据面（read / write / truncate / ENOSPC / 释放）
    //   全部走 inode_ops / file_ops 的真实函数指针（模拟 VFS 的消费方式）；
    //   偏移一律经 file->f_pos 快照，fops 不推进 f_pos。
    // ══════════════════════════════════════════════════════════════════
    {
        const uint64_t pages0 = info->nr_pages;

        dentry_t* d_p = vfs_dentry_alloc(sb, root_d, "p", 1);
        inode_t* p_ino = nullptr;
        check(iop->create(root, d_p, 0644, &p_ino) == 0, "M2-2b: create p (REG) -> 0");
        check(p_ino != nullptr, "M2-2b: create p returns inode");
        if (!p_ino) {
            std::printf("##TMPFS_UNIT_FAIL## M2-2b create p failed\n");
            return 1;
        }

        file_t* pf = vfs_file_alloc(p_ino, 0, tmpfs_file_ops());
        check(pf != nullptr, "M2-2b: file_alloc p");

        // ── 1) 3 字节写 + 读回 + 时间戳 ──
        check(pf->f_op->write(pf, "abc", 3) == 3, "M2-2b: write 3 bytes -> 3");
        check_u64(p_ino->i_size, 3, "M2-2b: write i_size == 3");
        check_u64(info->nr_pages, pages0 + 1, "M2-2b: write nr_pages == 1");
        check_u64(pf->f_pos, 0, "M2-2b: fops write does not advance f_pos");
        check(p_ino->i_mtime_s == 1, "M2-2b: write i_mtime_s == 1 (1234567us)");
        check(p_ino->i_mtime_ns == 234567000u, "M2-2b: write i_mtime_ns");

        char rb[8] = {};
        pf->f_pos = 0;
        check(pf->f_op->read(pf, rb, 3) == 3, "M2-2b: read 3 bytes -> 3");
        check(rb[0] == 'a' && rb[1] == 'b' && rb[2] == 'c',
              "M2-2b: read back 'abc'");
        check(p_ino->i_atime_s == 1, "M2-2b: read i_atime_s == 1");

        // ── 2) 跨页写：off=4090, len=20 ──
        uint8_t pat[20];
        for (int i = 0; i < 20; ++i) pat[i] = static_cast<uint8_t>(0x40 + i);
        pf->f_pos = 4090;
        check(pf->f_op->write(pf, pat, 20) == 20, "M2-2b: cross-page write -> 20");
        check_u64(p_ino->i_size, 4110, "M2-2b: cross-page i_size == 4110");
        check_u64(info->nr_pages, pages0 + 2, "M2-2b: cross-page nr_pages == 2");

        pf->f_pos = 4000;
        uint8_t cb[110];
        std::memset(cb, 0xCC, sizeof cb);
        check(pf->f_op->read(pf, cb, 110) == 110,
              "M2-2b: read [4000,4110) -> 110");
        bool cross_ok = true;
        for (int i = 0; i < 90; ++i) if (cb[i] != 0) cross_ok = false;
        for (int i = 0; i < 20; ++i) if (cb[90 + i] != pat[i]) cross_ok = false;
        check(cross_ok, "M2-2b: cross-page holes zero + pattern matches");

        // ── 3) 洞读：truncate(20000) 后 read(10000,10) 全 0、不分配 ──
        check(iop->truncate(p_ino, 20000) == 0, "M2-2b: truncate(20000) -> 0");
        check_u64(p_ino->i_size, 20000, "M2-2b: grow i_size == 20000");
        const uint64_t pages_at_grow = info->nr_pages;
        pf->f_pos = 10000;
        uint8_t hb[10];
        std::memset(hb, 0xCC, sizeof hb);
        check(pf->f_op->read(pf, hb, 10) == 10, "M2-2b: hole read -> 10");
        bool hole_zero = true;
        for (int i = 0; i < 10; ++i) if (hb[i] != 0) hole_zero = false;
        check(hole_zero, "M2-2b: hole read returns zeros");
        check_u64(info->nr_pages, pages_at_grow, "M2-2b: hole read allocates nothing");

        // ── 4) 截断缩小：4095 → 4096 页释放；尾页零化（I9）──
        check(iop->truncate(p_ino, 4095) == 0, "M2-2b: truncate(4095) -> 0");
        check_u64(p_ino->i_size, 4095, "M2-2b: shrink i_size == 4095");
        check_u64(info->nr_pages, pages0 + 1, "M2-2b: shrink releases page 4096");

        check(iop->truncate(p_ino, 4110) == 0, "M2-2b: regrow to 4110 -> 0");
        pf->f_pos = 4090;
        uint8_t tb[20];
        std::memset(tb, 0xCC, sizeof tb);
        check(pf->f_op->read(pf, tb, 20) == 20, "M2-2b: read [4090,4110) -> 20");
        bool tail_ok = true;
        for (int i = 0; i < 5; ++i) if (tb[i] != pat[i]) tail_ok = false;
        for (int i = 5; i < 20; ++i) if (tb[i] != 0) tail_ok = false;
        check(tail_ok, "M2-2b: I9 tail zeroed, page 4096 stays a hole");
        check_u64(info->nr_pages, pages0 + 1, "M2-2b: regrow allocates nothing");

        // ── 5) ENOSPC：max_pages=1 时第二页写失败且计数不涨 ──
        vfs_view_t* view3 = vfs_view_create();
        check(view3 != nullptr, "M2-2b: view3_create");
        vfsmount_t* mnt3 = nullptr;
        tmpfs_mount_opts_t opts3{ 1, 8 };
        check(vfs_mount_tmpfs(view3, "/", &opts3, &mnt3) == 0,
              "M2-2b: view3 mount (max_pages=1)");
        if (mnt3) {
            superblock_t* sb3 = mnt3->mnt_sb;
            tmpfs_sb_info_t* info3 = sb3->s_fs_info;

            dentry_t* d_q = vfs_dentry_alloc(sb3, sb3->s_root, "q", 1);
            inode_t* q = nullptr;
            check(iop->create(sb3->s_root->d_inode, d_q, 0644, &q) == 0,
                  "M2-2b: view3 create q -> 0");

            file_t* qf = vfs_file_alloc(q, 0, tmpfs_file_ops());
            uint8_t pg[4096];
            std::memset(pg, 0x5A, sizeof pg);

            qf->f_pos = 0;
            check(qf->f_op->write(qf, pg, 4096) == 4096,
                  "M2-2b: view3 first page write -> 4096");
            check_u64(info3->nr_pages, 1, "M2-2b: view3 nr_pages == 1");

            qf->f_pos = 4096;
            check(qf->f_op->write(qf, pg, 1) == E_NOSPC,
                  "M2-2b: view3 second page -> -ENOSPC");
            check_u64(info3->nr_pages, 1, "M2-2b: ENOSPC keeps nr_pages == 1");

            vfs_file_put(qf);
            check(iop->unlink(sb3->s_root->d_inode, d_q) == 0,
                  "M2-2b: view3 unlink q -> 0");
            vfs_inode_put(q);
            dput(d_q);

            sb3->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view3, mnt3) == 0, "M2-2b: view3 umount -> 0");
        } else {
            std::printf("##TMPFS_UNIT_FAIL## M2-2b view3 mount missing\n");
        }
        vfs_view_put(view3);

        // ── 6) inode 销毁释放全部帧（tmpfs_pages_release_all）──
        vfs_file_put(pf);
        check(iop->unlink(root, d_p) == 0, "M2-2b: unlink p -> 0");
        vfs_inode_put(p_ino);   /* nlink==0 + 最后一个引用 → destroy_inode */
        dput(d_p);
        check_u64(info->nr_pages, 0, "M2-2b: destroy released all pages");
        check(g_frames_outstanding == 0, "M2-2b: all frames returned (no leak)");
    }

    // ── 14. umount：先放 nlink，再卸 ──
    root->i_nlink = 0;
    // a/b 是 M2-1 用例手工造的 inode（从未入身份表）：在 sb 还活着时销毁，
    // 避免 destroy_inode 在 umount 后读已释放的 s_fs_info。
    a->i_nlink = 0;
    b->i_nlink = 0;
    vfs_inode_put(a);
    vfs_inode_put(b);

    check(vfs_umount(view, mnt) == 0, "umount -> 0");
    check(view->root == nullptr, "umount clears view.root");
    check(view->mounts.empty(), "umount empties view.mounts");
    check_u64(g_dcache.nr_entries, 0, "umount: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "umount: g_inode_hash.nr_inodes == 0");

    // ── 14b. M2-3a：路径解析（自带私有 view，与上面互不共享）──
    test_path_walk();

    // ── 14c. M2-3b：open / mkdir / unlink / rmdir + 读写助手──
    test_open_ops();

    // ── 14d. M2-4a：子挂载 / umount 子挂载 + 跨挂载解析 ──
    test_submount();

    // ── 14e. M4-1：mkdir / rmdir（含挂载点 -EBUSY）──
    test_mkdir_rmdir();

    // ── 14f. M4-2：unlink（orphan 时序 / 负项失效）──
    test_unlink();

    // ── 14g. M4-3：rename（同目录 / 跨目录 / 替换 / EXDEV / EBUSY / 后代）──
    test_rename();

    // ── 14h. M4-4：link（同 inode 两名 / nlink / EMLINK / EXDEV / dcache）──
    test_link();

    // ── 14i. M5-1：symlink / readlink / 路径解析跟随（环 / NOFOLLOW / 尾斜杠）──
    test_symlink();

    // ── 14i-2. 0.2.0.2 J4：vfs_stat（路径版 fstat）──
    test_vfs_stat();

    // ── 14i-3. WP 9C-V：未锁 walker 补 s_vfs_lock(shared) 回归 ──
    test_walk_shared_lock_regression();

    // ── 14j. M5-2：getdents64（. / .. / 创建序 / 分块续读 / parent_ino）──
    test_getdents();

    // ── 14k. M5-3：chdir / getcwd（根 / 相对 / 重命名 / 跨挂载 .. / ERANGE）──
    test_cwd();

    // ── 14l. M6-1：truncate / fallocate（mode 0 / KEEP_SIZE / PUNCH_HOLE）──
    test_fallocate();

    // ── 14m. M6-2：statfs + 限额 / ENOSPC 对账 ──
    test_statfs();

    // ── 14n. M6-3：mknod 空桩 + fsync + ioctl 错误面 ──
    test_mknod();

    // ── 14o. M7-1：dcache 回收（prune 前后用户可见事实不变）──
    test_prune();

    // ── 14p. M7-2：泄漏与计数（64 轮 churn，每轮 sb 计数回到只剩根）──
    test_churn();

    // ── 14q. H-2：inode host 接线 + readpage/read_kernel 读接口 ──
    test_h2_inode_read_and_host();

    // ── 14r. H-3：tmpfs 页路径收敛 + 稀疏 #PF 懒分配 + max_pages 逻辑容量 ──
    test_h3_lazy_and_capacity();

    // ── 14s. H-4：private_file_t 懒播种宿主（VFS 侧）──
    test_h4_private_file_host();

    // ── 14t. 0.2.2 第一阶段：失效顺序 / map_count 对称 / range_page_ok ──
    test_vfs_022_phase1();

    // ── 14u. 0.2.2 第 3 步：private_file sweep / partial split host_off / mprotect ──
    test_vfs_022_phase2();

    // ── 14v. 0.2.2 第 4 步：文件背衬 MAP_SHARED（绑 inode host）---
    test_vfs_022_phase3_shared();

    // ── 14w. 0.2.3 阶段 9C：inode 销毁不变量 / SWAPPED fail-closed ──
    test_phase9c_closeout();

    // ── 15. view 收尾 ──
    vfs_view_put(view);

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##TMPFS_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
