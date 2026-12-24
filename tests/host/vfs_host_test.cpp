// vfs_host_test.cpp — VFS 对象骨架 + 全局 dcache / inode_hash 宿主单测
//
// 被测：../vfs/{object,dcache,inode_hash}.cpp + ../include/vfs/*.h
//       —— 与 kernel.elf 同一份代码。
//   覆盖：宿主偏移纪律（content_host_t 在 inode_t 偏移 0、内联 tree 紧随）、
//         superblock 初值、inode 分配/引用计数/destroy_inode 触发条件、
//         dentry 名字副本与父强引用、file 对 inode 的强引用与原子计数；
//         M1-2：dcache_init/inode_hash_init 幂等、d_lookup（正项/负项/跨 sb）、
//         d_add/d_drop、dput 归零进 LRU、inode_hash 增删查与两张表的 drain_sb；
//         M1-3：vfs_view_create/get/put、根挂载 vfs_mount、vfs_umount 的
//         BUSY/释放顺序、vfs_view_find_mount、path_get/path_put 计数。
//
// 只 include vfs/vfs.h + 三个标准头；假 super_ops 由本 TU 提供，
// 不需要任何后端实现（与 M2 的 tmpfs 解耦）。
//
// 失败打 `##VFS_UNIT_FAIL## <label>`；全过打 `##VFS_UNIT_PASS##` 并退出 0。
#include "vfs/vfs.h"
#include "vfs/fd_table.h"       /* M3-1：fd 表（fd≥3 → file_t* 红黑树） */
#include "Scheduler/process.h"  /* process::fds / fd_lock 的真实布局 */
#include "abi/usercall_abi.h"   /* VFS errno 数值（EINVAL_V/EBUSY_V/...） */
#include "user/mmap_validate.h" /* 0.2.2：mmap 纯参数/文件模式校验（宿主可测） */

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

/* ── krwlock 宿主实现 ──
 * mount.cpp 的子挂载路径要取 sb->s_vfs_lock（krwlock），宿主编译不链
 * scheduler/sleep_sync.cpp；用 std::shared_mutex 旁表提供同语义实现
 * （与 tmpfs_host_test.cpp 同款桩：锁体按 krwlock* 惰性创建）。 */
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

void krwlock::lock_shared()  { rw_of(this).lock_shared(); }
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }

/* ── kmutex 宿主实现（M3-1 fd_lock 要）──
 * fd_table.cpp 的 process::fd_lock 是 kmutex（内核 = scheduler/sleep_sync.cpp
 * 的可睡眠互斥）；宿主编译不链它。与 krwlock 同款旁表桩：
 * 按 kmutex* 惰性创建 std::mutex。task_wait_queue 成员只被默认构造，不参与
 * 宿主实现（真正睡眠/唤醒语义不在本测试覆盖范围）。 */
namespace {

std::mutex g_mx_registry_lock;
std::unordered_map<const kmutex*, std::mutex*> g_mx_registry;

std::mutex& mx_of(const kmutex* k)
{
    std::lock_guard<std::mutex> g(g_mx_registry_lock);
    auto it = g_mx_registry.find(k);
    if (it != g_mx_registry.end()) return *it->second;
    auto* m = new std::mutex();
    g_mx_registry.emplace(k, m);
    return *m;
}

} // namespace

void     kmutex::lock()       { mx_of(this).lock(); }
bool     kmutex::try_lock()   { return mx_of(this).try_lock(); }
void     kmutex::unlock()     { mx_of(this).unlock(); }
uint32_t kmutex::waiter_count(){ return 0; }

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##VFS_UNIT_FAIL## %s\n", what);
    }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##VFS_UNIT_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

// ── 假后端：只回答 alloc/destroy，statfs 不支持 ──
static int g_destroyed = 0;
static inode_t* fake_alloc(superblock_t* sb) { auto* i = new inode_t{}; i->i_sb = sb; return i; }
static void     fake_destroy(inode_t* i) { ++g_destroyed; delete i; }
static const super_ops g_fake_ops = { fake_alloc, fake_destroy, nullptr };

// ── 1. 宿主偏移纪律 ──
static void test_layout()
{
    std::printf("offsetof(inode_t, host) = %zu\n", offsetof(inode_t, host));
    std::printf("offsetof(inode_t, tree) = %zu\n", offsetof(inode_t, tree));
    std::printf("sizeof(content_host_t)  = %zu\n", sizeof(content_host_t));
    check(offsetof(inode_t, host) == 0, "inode_t.host offset == 0");
    check_u64(offsetof(inode_t, tree), sizeof(content_host_t),
              "inode_t.tree follows host inline");
}

// ── 2. superblock 分配 / 释放 ──
static void test_superblock()
{
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 0x53504152ull, 255);
    check(sb != nullptr, "sb alloc");
    if (!sb) return;

    check_u64(sb->s_dev, 0, "sb.s_dev == 0 (mount 时分配)");
    check_u64(sb->s_magic, 0x53504152ull, "sb.s_magic");
    check_u64(sb->s_max_name_len, 255, "sb.s_max_name_len");
    check_u64(sb->s_mount_count, 0, "sb.s_mount_count == 0");
    check_u64(sb->s_flags, 0, "sb.s_flags == 0");
    check(sb->s_op == &g_fake_ops, "sb.s_op");
    check(sb->s_root == nullptr, "sb.s_root == nullptr");
    check(sb->s_fs_info == nullptr, "sb.s_fs_info == nullptr");
    check(sb->s_dentries.empty(), "sb.s_dentries empty");
    check(sb->s_inodes.empty(), "sb.s_inodes empty");

    vfs_sb_free(sb);

    // 缺 alloc_inode 的后端：分配返回 nullptr，不 panic
    const super_ops no_alloc = { nullptr, nullptr, nullptr };
    superblock_t* sb2 = vfs_sb_alloc(&no_alloc, 1, 8);
    check(sb2 != nullptr, "sb2 alloc");
    check(vfs_inode_alloc(sb2) == nullptr, "inode alloc without alloc_inode -> nullptr");
    vfs_sb_free(sb2);
}

// ── 3. inode 分配与 put 的销毁条件 ──
static void test_inode_alloc_put()
{
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 1, 32);
    const int before = g_destroyed;

    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "inode alloc");
    if (!ino) { vfs_sb_free(sb); return; }

    check_u64(ino->i_count, 1, "inode.i_count == 1");
    check(ino->i_sb == sb, "inode.i_sb");
    check(ino->tree.host == &ino->host, "inode.tree.host == &ino->host");
    check(ino->host.klass == CONTENT_INODE, "inode.host.klass == INODE");
    check(ino->host.ops != nullptr && ino->host.ops == vfs_inode_host_ops(),
          "inode.host.ops == vfs_inode_host_ops() (H-2)");
    check(ino->tree.klass == CONTENT_INODE, "inode.tree.klass == INODE (H-2)");
    check_u64(ino->i_nlink, 0, "inode.i_nlink == 0 (backend 再置)");

    // nlink != 0：i_count 归零但不销毁
    ino->i_nlink = 1;
    vfs_inode_put(ino);
    check_u64(ino->i_count, 0, "inode.i_count -> 0");
    check_u64((uint64_t)g_destroyed, (uint64_t)before, "nlink!=0: no destroy_inode");

    // 再取一个引用，测试 i_nlink=0 后归零销毁
    vfs_inode_get(ino);
    check_u64(ino->i_count, 1, "inode.i_count after get");
    ino->i_nlink = 0;
    vfs_inode_put(ino);
    check_u64((uint64_t)g_destroyed, (uint64_t)(before + 1),
              "nlink==0 && count==0: destroy_inode once");

    vfs_sb_free(sb);
}

// ── 3b. H-2 / 9C-IV：inode 统一计数销毁协调（i_count == host.refcount）──
static void test_h2_inode_dual_ref_destroy()
{
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 0x48, 32);
    const int before = g_destroyed;
    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "h2 destroy: inode alloc");
    if (!ino) { vfs_sb_free(sb); return; }

    check(ino->host.refcount == &ino->i_count,
          "h2 destroy: host.refcount points to &i_count (unified counter)");

    ino->i_nlink = 1;
    vfs_inode_put(ino);   // i_count 0，但 nlink!=0：保留
    check_u64((uint64_t)g_destroyed, (uint64_t)before,
              "h2 destroy: nlink!=0 survives vfs_inode_put");

    ino->i_nlink = 0;
    __atomic_store_n(&ino->i_count, 1ull, __ATOMIC_RELEASE);
    vfs_inode_try_destroy(ino);
    check_u64((uint64_t)g_destroyed, (uint64_t)before,
              "h2 destroy: i_count!=0 survives try_destroy");

    __atomic_store_n(&ino->i_count, 0ull, __ATOMIC_RELEASE);
    check(ino->host.ops != nullptr && ino->host.ops->release != nullptr,
          "h2 destroy: inode host ops release present");
    ino->host.ops->release(&ino->host);   // 锁外 release -> try_destroy
    check_u64((uint64_t)g_destroyed, (uint64_t)(before + 1),
              "h2 destroy: release triggers destroy once all refs zero");

    vfs_sb_free(sb);
}

// ── 4. inode get/put 计数往返 ──
static void test_inode_refcount_roundtrip()
{
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 2, 32);
    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "inode alloc (roundtrip)");
    if (!ino) { vfs_sb_free(sb); return; }

    ino->i_nlink = 1;          // 防止归零销毁，只看计数
    vfs_inode_get(ino);
    vfs_inode_get(ino);
    check_u64(ino->i_count, 3, "inode.i_count == 3 after two gets");
    vfs_inode_put(ino);
    vfs_inode_put(ino);
    check_u64(ino->i_count, 1, "inode.i_count == 1 after two puts");

    ino->i_nlink = 0;
    vfs_inode_put(ino);        // 释放最后一个引用
    vfs_sb_free(sb);
}

// ── 5. dentry：名字副本 + 父强引用 ──
static void test_dentry()
{
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 3, 255);

    dentry_t* parent = vfs_dentry_alloc(sb, nullptr, "parent", 6);
    check(parent != nullptr, "parent dentry alloc");
    if (!parent) { vfs_sb_free(sb); return; }
    check_u64(parent->d_count, 1, "parent d_count == 1");
    check(parent->d_parent == nullptr, "parent has no parent");
    check_u64(parent->d_name_len, 6, "parent d_name_len");
    check(parent->d_flags == DCACHE_NEW, "parent d_flags == DCACHE_NEW");
    check(parent->d_inode == nullptr, "parent d_inode == nullptr");

    char name_buf[8];
    std::memcpy(name_buf, "child", 5);
    name_buf[5] = '\0';
    dentry_t* child = vfs_dentry_alloc(sb, parent, name_buf, 5);
    check(child != nullptr, "child dentry alloc");
    if (!child) { parent->d_count = 0; vfs_dentry_free(parent); vfs_sb_free(sb); return; }

    check(child->d_parent == parent, "child.d_parent == parent");
    check(child->d_sb == sb, "child.d_sb");
    check_u64(parent->d_count, 2, "parent d_count == 2 (child strong ref)");

    // 名字副本独立：改原 buffer 不影响 d_name
    name_buf[0] = 'X';
    check(child->d_name != nullptr && std::strcmp(child->d_name, "child") == 0,
          "dentry name copied independently");
    check(child->d_name[child->d_name_len] == '\0', "dentry name NUL terminated");

    // 非法入参
    check(vfs_dentry_alloc(sb, parent, nullptr, 4) == nullptr, "name==nullptr -> nullptr");
    check(vfs_dentry_alloc(sb, parent, "x", 0) == nullptr, "name_len==0 -> nullptr");

    // 释放子：父计数回落；free 前置 d_count == 0
    child->d_count = 0;
    vfs_dentry_free(child);
    check_u64(parent->d_count, 1, "parent d_count back to 1 after child free");

    parent->d_count = 0;
    vfs_dentry_free(parent);
    vfs_sb_free(sb);
}

// ── 6. file：inode 强引用 + f_count 原子往返 ──
static void test_file()
{
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 4, 32);
    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "file test inode alloc");
    if (!ino) { vfs_sb_free(sb); return; }
    ino->i_nlink = 1;
    check_u64(ino->i_count, 1, "file test inode count baseline");

    file_t* f = vfs_file_alloc(ino, 0x2u /* O_RDWR */, nullptr);
    check(f != nullptr, "file alloc");
    if (!f) { ino->i_nlink = 0; vfs_inode_put(ino); vfs_sb_free(sb); return; }

    check(f->f_inode == ino, "file.f_inode");
    check_u64(f->f_count, 1, "file.f_count == 1");
    check_u64(f->f_pos, 0, "file.f_pos == 0");
    check_u64(f->f_flags, 0x2u, "file.f_flags");
    check(f->f_private == nullptr, "file.f_private == nullptr");
    check_u64(ino->i_count, 2, "inode count +1 while file open");

    vfs_file_get(f);
    check_u64(f->f_count, 2, "file.f_count == 2 after get");
    vfs_file_put(f);
    check_u64(f->f_count, 1, "file.f_count == 1 after put");
    check_u64(ino->i_count, 2, "inode count still held by file");

    check(vfs_file_alloc(nullptr, 0, nullptr) == nullptr, "file alloc null inode -> nullptr");

    vfs_file_put(f);
    check_u64(ino->i_count, 1, "inode count back to 1 after file released");

    ino->i_nlink = 0;
    vfs_inode_put(ino);
    vfs_sb_free(sb);
}

// ═══════════════════════════ M1-2 追加：dcache / inode_hash ═══════════════

// 夹具：一个 fake sb（max_name_len 取 tmpfs 的 255）。
static superblock_t* make_sb(uint64_t magic)
{
    return vfs_sb_alloc(&g_fake_ops, magic, 255);
}

// 根 dentry：d_add 走「无父键 ⇒ 只挂 s_dentries、不插桶」的分支。
// root_ino 的所有权在此转交给 dentry（d_add 不额外取引用）。
static dentry_t* make_root(superblock_t* sb, inode_t** out_ino)
{
    inode_t* ino = vfs_inode_alloc(sb);
    if (!ino) return nullptr;
    ino->i_ino = 1;
    ino->i_nlink = 1;

    dentry_t* root = vfs_dentry_alloc(sb, nullptr, "/", 1);
    if (!root) {
        ino->i_nlink = 0;
        vfs_inode_put(ino);
        return nullptr;
    }
    d_add(root, ino);
    if (out_ino) *out_ino = ino;
    return root;
}

// 收尾：调用前把测试 inode 的 i_nlink 置 0（否则只归零计数不销毁，宿主进程里
// 就是泄漏）。dput 放掉本测试持有的根引用，再把两张全局表与 sb 两条拥有链清空。
static void teardown(superblock_t* sb, dentry_t* root)
{
    if (root) dput(root);
    dcache_drain_sb(sb);
    inode_hash_drain_sb(sb);
    vfs_sb_free(sb);
}

// ── 7. dcache_init / inode_hash_init 幂等 ──
static void test_dcache_init()
{
    dcache_init(16);
    check_u64(g_dcache.bucket_count, 16, "dcache_init(16) sets bucket_count");
    check(g_dcache.buckets != nullptr, "dcache_init allocates buckets");
    check_u64(g_dcache.nr_entries, 0, "dcache_init nr_entries == 0");
    check(g_dcache.lru.empty(), "dcache_init lru empty");

    dcache_init(64);   // 幂等：不重建、不清已有条目
    check_u64(g_dcache.bucket_count, 16, "dcache_init idempotent (still 16)");
    check_u64(g_dcache.nr_entries, 0, "dcache_init idempotent nr_entries == 0");

    inode_hash_init(16);
    check_u64(g_inode_hash.bucket_count, 16, "inode_hash_init(16) sets bucket_count");
    check(g_inode_hash.buckets != nullptr, "inode_hash_init allocates buckets");
    check_u64(g_inode_hash.nr_inodes, 0, "inode_hash_init nr_inodes == 0");

    inode_hash_init(64);
    check_u64(g_inode_hash.bucket_count, 16, "inode_hash_init idempotent (still 16)");
    check_u64(g_inode_hash.nr_inodes, 0, "inode_hash_init idempotent nr_inodes == 0");
}

// ── 8. d_lookup：正项 / 负项 / 跨 sb ──
static void test_dcache_lookup()
{
    superblock_t* sb = make_sb(0x1111ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "lookup: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    // 根 dentry 不入哈希（§3.5 语义 1）
    check(!root->d_hash_node.linked, "root dentry not hashed");
    check_u64(g_dcache.nr_entries, 0, "root not counted in nr_entries");

    check(d_lookup(sb, root, "a", 1) == nullptr, "d_lookup miss on empty dcache");

    inode_t* child_ino = vfs_inode_alloc(sb);
    check(child_ino != nullptr, "lookup: child inode alloc");
    if (!child_ino) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    child_ino->i_ino = 2;
    child_ino->i_nlink = 1;

    dentry_t* d = vfs_dentry_alloc(sb, root, "a", 1);
    check(d != nullptr, "lookup: child dentry alloc");
    if (!d) {
        child_ino->i_nlink = 0;
        vfs_inode_put(child_ino);
        root_ino->i_nlink = 0;
        teardown(sb, root);
        return;
    }
    check_u64(d->d_count, 1, "child dentry count == 1 before d_add");

    d_add(d, child_ino);   // child_ino 所有权转交
    check_u64(g_dcache.nr_entries, 1, "d_add -> nr_entries == 1");
    check(d->d_hash_node.linked, "d_add links hash node");
    check(d->d_sb_node.linked, "d_add links sb node");
    check(d->d_inode == child_ino, "d_add sets d_inode");
    check((d->d_flags & DCACHE_NEGATIVE) == 0, "positive: NEGATIVE cleared");
    check((d->d_flags & DCACHE_NEW) == 0, "positive: NEW cleared");
    check(child_ino->i_dentry_aliases.is_linked(*d), "d_add links inode alias");
    check_u64(child_ino->i_count, 1, "d_add takes ownership, no extra ref");

    dentry_t* hit = d_lookup(sb, root, "a", 1);
    check(hit == d, "d_lookup hit same pointer");
    check_u64(d->d_count, 2, "d_lookup hit +1 ref");
    check_u64(hit ? hit->d_name_len : 0, 1, "hit name_len == 1");
    check(hit && std::memcmp(hit->d_name, "a", 1) == 0, "hit name bytes match");
    if (hit) dput(hit);
    check_u64(d->d_count, 1, "dput releases the lookup ref");

    check(d_lookup(sb, root, "ab", 2) == nullptr, "d_lookup miss: longer name");
    check(d_lookup(sb, root, "b", 1) == nullptr, "d_lookup miss: other name");

    // 负项：d_inode == nullptr + DCACHE_NEGATIVE
    dentry_t* neg = vfs_dentry_alloc(sb, root, "n", 1);
    check(neg != nullptr, "negative dentry alloc");
    if (neg) {
        d_add(neg, nullptr);
        check_u64(g_dcache.nr_entries, 2, "negative d_add -> nr_entries == 2");
        check(neg->d_inode == nullptr, "negative d_inode == nullptr");
        check((neg->d_flags & DCACHE_NEGATIVE) != 0, "negative flag set");
        dentry_t* nhit = d_lookup(sb, root, "n", 1);
        check(nhit == neg, "negative d_lookup hit");
        check(nhit && nhit->d_inode == nullptr, "negative hit d_inode == nullptr");
        check(nhit && (nhit->d_flags & DCACHE_NEGATIVE) != 0, "negative hit flag");
        if (nhit) dput(nhit);
    }

    // 键含 sb：另一个 sb 上同名必须 miss
    superblock_t* sb2 = make_sb(0x2222ull);
    check(d_lookup(sb2, root, "a", 1) == nullptr, "same name on other sb -> miss");
    vfs_sb_free(sb2);

    if (neg) dput(neg);
    dput(d);
    child_ino->i_nlink = 0;
    root_ino->i_nlink = 0;
    teardown(sb, root);
    check_u64(g_dcache.nr_entries, 0, "lookup teardown: nr_entries == 0");
}

// ── 9. d_drop：摘链 + 丢 inode 引用 ──
static void test_dcache_drop()
{
    superblock_t* sb = make_sb(0x3333ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "drop: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    inode_t* child_ino = vfs_inode_alloc(sb);
    check(child_ino != nullptr, "drop: child inode alloc");
    if (!child_ino) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    child_ino->i_ino = 2;
    child_ino->i_nlink = 1;   // 尚未 unlink：i_count 归零也不销毁

    dentry_t* d = vfs_dentry_alloc(sb, root, "a", 1);
    check(d != nullptr, "drop: child dentry alloc");
    if (!d) {
        child_ino->i_nlink = 0;
        vfs_inode_put(child_ino);
        root_ino->i_nlink = 0;
        teardown(sb, root);
        return;
    }
    d_add(d, child_ino);

    dentry_t* hit = d_lookup(sb, root, "a", 1);
    check(hit == d, "drop: d_lookup hit before drop");
    if (hit) dput(hit);
    check_u64(child_ino->i_count, 1, "child inode held by dentry");

    const int destroyed_before = g_destroyed;
    d_drop(d);

    check(d_lookup(sb, root, "a", 1) == nullptr, "d_drop -> d_lookup miss");
    check_u64(g_dcache.nr_entries, 0, "d_drop -> nr_entries back to 0");
    check(!d->d_hash_node.linked, "d_drop unlinks hash node");
    check(!d->d_sb_node.linked, "d_drop unlinks sb chain");
    check(!d->d_child_node.linked, "d_drop unlinks parent subdirs");
    check(!d->d_alias_node.linked, "d_drop unlinks inode alias");
    check(!d->d_lru_node.linked, "d_drop leaves dentry off lru");
    check(d->d_inode == nullptr, "d_drop clears d_inode");
    check((d->d_flags & DCACHE_NEW) != 0, "d_drop sets DCACHE_NEW");
    check((d->d_flags & DCACHE_NEGATIVE) == 0, "d_drop clears NEGATIVE");
    check_u64(child_ino->i_count, 0, "child inode i_count -> 0 after d_drop");
    check_u64((uint64_t)g_destroyed, (uint64_t)destroyed_before,
              "nlink!=0: inode survives d_drop");

    // 模拟 unlink 完成后的最后一次 put：销毁 inode
    vfs_inode_get(child_ino);
    child_ino->i_nlink = 0;
    vfs_inode_put(child_ino);
    check_u64((uint64_t)g_destroyed, (uint64_t)(destroyed_before + 1),
              "child inode destroyed after unlink + put");

    // d 现在未入哈希、d_count 仍为 1；归零即释放（不进 LRU）
    check_u64(d->d_count, 1, "dropped dentry still held by test");
    dput(d);

    root_ino->i_nlink = 0;
    teardown(sb, root);
    check_u64(g_dcache.nr_entries, 0, "drop teardown: nr_entries == 0");
}

// ── 10. dput 归零：已入哈希进 LRU，未入哈希立即释放 ──
static void test_dput_zero()
{
    superblock_t* sb = make_sb(0x4444ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "dput: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    inode_t* child_ino = vfs_inode_alloc(sb);
    check(child_ino != nullptr, "dput: child inode alloc");
    if (!child_ino) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    child_ino->i_ino = 2;
    child_ino->i_nlink = 1;

    dentry_t* d = vfs_dentry_alloc(sb, root, "a", 1);
    check(d != nullptr, "dput: hashed dentry alloc");
    if (!d) {
        child_ino->i_nlink = 0;
        vfs_inode_put(child_ino);
        root_ino->i_nlink = 0;
        teardown(sb, root);
        return;
    }
    d_add(d, child_ino);
    check_u64(g_dcache.nr_entries, 1, "dput: hashed dentry counted");
    check(!d->d_lru_node.linked, "referenced dentry not on lru");

    dput(d);   // 1 -> 0，已入哈希：进 LRU，对象保留
    check(d->d_lru_node.linked, "zero-count hashed dentry enters lru");
    check(g_dcache.lru.is_linked(*d), "lru is_linked(dentry)");
    check_u64(g_dcache.nr_entries, 1, "lru move keeps nr_entries");

    // 未入哈希的临时 dentry：归零即释放，不进 LRU、不动 nr_entries
    const size_t lru_before = g_dcache.lru.size();
    dentry_t* tmp = vfs_dentry_alloc(sb, root, "t", 1);
    check(tmp != nullptr, "dput: temp dentry alloc");
    check_u64(g_dcache.nr_entries, 1, "temp dentry not hashed");
    dput(tmp);
    check_u64((uint64_t)g_dcache.lru.size(), (uint64_t)lru_before,
              "temp dentry free does not grow lru");
    check_u64(g_dcache.nr_entries, 1, "temp dentry free keeps nr_entries");

    // 收尾：dput(root) 后 drain 才摘得动（根仍被 d 的父引用钉着）。
    // 注意返回计数只含 drain 自己摘的：根的 d_count 会因 d 释放而级联归零，
    // 由 dput 当场摘链释放（未入哈希），不在 drain 的计数里。
    child_ino->i_nlink = 0;
    root_ino->i_nlink = 0;
    dput(root);
    check(dcache_drain_sb(sb) >= 1, "drain_sb drains the cached child dentry");
    check_u64(g_dcache.nr_entries, 0, "dput teardown: nr_entries == 0");
    check(g_dcache.lru.empty(), "dput teardown: lru empty");
    check(sb->s_dentries.empty(), "dput teardown: s_dentries empty");
    inode_hash_drain_sb(sb);
    check(sb->s_inodes.empty(), "dput teardown: s_inodes empty");
    vfs_sb_free(sb);
}

// ── 10b. 同键唯一性：d_add 冲突复用 canonical / 负项转正 / 不同 inode ──
// 回归 9B-1 dcache 生命周期：并发 shared lookup miss 不能再为同一
// (sb, parent, name) 发布第二条 dentry/alias。
static void test_dcache_unique_add()
{
    superblock_t* sb = make_sb(0x4445ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "unique: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    inode_t* ino1 = vfs_inode_alloc(sb);
    check(ino1 != nullptr, "unique: ino1 alloc");
    if (!ino1) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    ino1->i_ino = 2;
    ino1->i_nlink = 1;

    dentry_t* d1 = vfs_dentry_alloc(sb, root, "dup", 3);
    check(d1 != nullptr, "unique: d1 alloc");
    if (!d1) {
        ino1->i_nlink = 0;
        vfs_inode_put(ino1);
        root_ino->i_nlink = 0;
        teardown(sb, root);
        return;
    }
    dentry_t* c1 = d_add(d1, ino1);
    check(c1 == d1, "unique: first d_add returns candidate");
    check_u64(g_dcache.nr_entries, 1, "unique: nr_entries == 1");
    check_u64(ino1->i_count, 1, "unique: first ino ref owned by dentry");
    check_u64((uint64_t)ino1->i_dentry_aliases.size(), 1, "unique: alias == 1");

    // 并发读者同 inode：模拟 backend lookup 返回额外 ref，再 d_add 同键。
    vfs_inode_get(ino1);   // backend lookup ref
    check_u64(ino1->i_count, 2, "unique: lookup ref taken");
    dentry_t* d2 = vfs_dentry_alloc(sb, root, "dup", 3);
    check(d2 != nullptr, "unique: d2 alloc");
    if (d2) {
        dentry_t* c2 = d_add(d2, ino1);
        check(c2 == d1, "unique: duplicate d_add returns canonical");
        check(!d2->d_hash_node.linked && !d2->d_sb_node.linked,
              "unique: losing candidate not linked");
        check_u64(ino1->i_count, 1, "unique: duplicate got ref released");
        check_u64((uint64_t)ino1->i_dentry_aliases.size(), 1,
                  "unique: alias remains 1");
        check_u64(d1->d_count, 2, "unique: canonical +1 caller ref");
        dput(d2);
        dput(c2);
        check_u64(d1->d_count, 1, "unique: canonical ref released");
        check_u64(g_dcache.nr_entries, 1, "unique: nr_entries stays 1");
    }

    // canonical 在 LRU（d_count 0）时再来 duplicate：应摘 LRU 并返回引用。
    dput(d1);
    check(g_dcache.lru.is_linked(*d1), "unique: canonical in lru at count 0");
    vfs_inode_get(ino1);
    dentry_t* d3 = vfs_dentry_alloc(sb, root, "dup", 3);
    check(d3 != nullptr, "unique: d3 alloc");
    if (d3) {
        dentry_t* c3 = d_add(d3, ino1);
        check(c3 == d1, "unique: lru canonical reused");
        check(!g_dcache.lru.is_linked(*d1),
              "unique: reused canonical removed from lru");
        check_u64(d1->d_count, 1, "unique: reused canonical holds caller ref");
        check_u64(ino1->i_count, 1, "unique: reuse dropped extra ino ref");
        dput(d3);
        dput(c3);
        check_u64(d1->d_count, 0, "unique: reused canonical back to 0");
    }

    // 同 key 不同 inode：保留已有正项，释放/销毁新 ino（不生成第二条 alias）。
    const int destroyed_before = g_destroyed;
    inode_t* ino2 = vfs_inode_alloc(sb);
    check(ino2 != nullptr, "unique: ino2 alloc");
    if (ino2) {
        ino2->i_ino = 3;
        ino2->i_nlink = 0;   // 丢弃最后一个引用即销毁
        dentry_t* d4 = vfs_dentry_alloc(sb, root, "dup", 3);
        check(d4 != nullptr, "unique: d4 alloc");
        if (d4) {
            dentry_t* c4 = d_add(d4, ino2);
            check(c4 == d1, "unique: different-inode conflict keeps canonical");
            check(!d4->d_hash_node.linked, "unique: different-inode candidate unlinked");
            check_u64((uint64_t)g_destroyed, (uint64_t)(destroyed_before + 1),
                      "unique: conflicting new inode released/destroyed");
            dput(d4);
            dput(c4);
        }
    }
    check_u64(ino1->i_count, 1, "unique: canonical inode ref unchanged");
    check_u64((uint64_t)ino1->i_dentry_aliases.size(), 1,
              "unique: alias still 1 after conflicts");
    check_u64(g_dcache.nr_entries, 1, "unique: nr_entries still 1");

    dentry_t* hit = d_lookup(sb, root, "dup", 3);
    check(hit == d1, "unique: lookup resolves single canonical");
    if (hit) {
        d_drop(d1);
        check_u64(ino1->i_count, 0, "unique: d_drop drops canonical inode ref");
        dput(hit);
    }
    check(d_lookup(sb, root, "dup", 3) == nullptr, "unique: dropped key miss");

    vfs_inode_get(ino1);
    ino1->i_nlink = 0;
    vfs_inode_put(ino1);
    check_u64((uint64_t)g_destroyed, (uint64_t)(destroyed_before + 2),
              "unique: canonical inode destroyed after unlink");

    // 负项重复 + 负项→正项升级
    dentry_t* n1 = vfs_dentry_alloc(sb, root, "neg", 3);
    check(n1 != nullptr, "unique: n1 alloc");
    if (n1) {
        dentry_t* cn1 = d_add(n1, nullptr);
        check(cn1 == n1, "unique: negative first add");
        check_u64(g_dcache.nr_entries, 1, "unique: negative nr_entries == 1");
        dentry_t* n2 = vfs_dentry_alloc(sb, root, "neg", 3);
        if (n2) {
            dentry_t* cn2 = d_add(n2, nullptr);
            check(cn2 == n1, "unique: duplicate negative reuses canonical");
            check(!n2->d_hash_node.linked, "unique: duplicate negative unlinked");
            check_u64(n1->d_count, 2, "unique: negative canonical +1 ref");
            dput(n2);
            dput(cn2);
        }
        inode_t* ino3 = vfs_inode_alloc(sb);
        if (ino3) {
            ino3->i_ino = 12;
            ino3->i_nlink = 1;
            dentry_t* n3 = vfs_dentry_alloc(sb, root, "neg", 3);
            if (n3) {
                dentry_t* cn3 = d_add(n3, ino3);
                check(cn3 == n1, "unique: negative->positive reuses canonical");
                check(!n3->d_hash_node.linked, "unique: upgrade candidate unlinked");
                check(n1->d_inode == ino3, "unique: canonical upgraded to positive");
                check((n1->d_flags & (DCACHE_NEGATIVE | DCACHE_NEW)) == 0,
                      "unique: upgraded flags clear NEG/NEW");
                check_u64(ino3->i_count, 1, "unique: ino3 owned by upgraded dentry");
                check_u64((uint64_t)ino3->i_dentry_aliases.size(), 1,
                          "unique: upgraded alias == 1");
                check_u64(g_dcache.nr_entries, 1, "unique: upgrade keeps nr_entries 1");
                dput(n3);
                dput(cn3);
            }
            d_drop(n1);
            check_u64(ino3->i_count, 0, "unique: upgrade drop drops ino ref");
            vfs_inode_get(ino3);
            ino3->i_nlink = 0;
            vfs_inode_put(ino3);
            check_u64((uint64_t)g_destroyed, (uint64_t)(destroyed_before + 3),
                      "unique: ino3 destroyed after unlink");
        }
        dput(n1);
    }
    check(d_lookup(sb, root, "neg", 3) == nullptr, "unique: negative dropped");

    root_ino->i_nlink = 0;
    teardown(sb, root);
    check_u64(g_dcache.nr_entries, 0, "unique teardown: nr_entries == 0");
}

// ── 10c. 并发同键 d_add：只发布 1 条正项/负项，alias/inode 计数正确 ──
static void test_dcache_unique_concurrent()
{
    superblock_t* sb = make_sb(0x4446ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "unique_mt: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    const int mt_destroyed_before = g_destroyed;
    inode_t* target = vfs_inode_alloc(sb);
    check(target != nullptr, "unique_mt: target ino alloc");
    if (!target) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    target->i_ino = 5;
    target->i_nlink = 1;

    static const char* const names[] = {"m0", "m1", "m2"};
    constexpr int kThreads = 4;
    constexpr int kIters = 500;
    std::atomic<int> bad{0};
    std::thread th[kThreads];
    for (int t = 0; t < kThreads; ++t) {
        th[t] = std::thread([&, t]() {
            for (int i = 0; i < kIters; ++i) {
                const char* nm = names[(i + t) % 3];
                vfs_inode_get(target);   // 模拟 backend lookup 返回额外引用
                dentry_t* cand = vfs_dentry_alloc(sb, root, nm, 2);
                if (!cand) {
                    bad.fetch_add(1, std::memory_order_relaxed);
                    vfs_inode_put(target);
                    continue;
                }
                dentry_t* canon = d_add(cand, target);
                if (!canon) {
                    bad.fetch_add(1, std::memory_order_relaxed);
                    dput(cand);
                    continue;
                }
                if (canon != cand) dput(cand);
                if (canon->d_inode != target) bad.fetch_add(1, std::memory_order_relaxed);
                if (canon->d_name_len != 2) bad.fetch_add(1, std::memory_order_relaxed);
                dput(canon);
                if ((i & 31) == 0) std::this_thread::yield();
            }
        });
    }
    for (int t = 0; t < kThreads; ++t) th[t].join();

    check(bad.load() == 0, "unique_mt: all d_add returned valid canonical");
    check_u64(g_dcache.nr_entries, 3, "unique_mt: exactly 3 keys published");
    check_u64((uint64_t)target->i_dentry_aliases.size(), 3,
              "unique_mt: exactly 3 aliases (1 per key)");
    check_u64(target->i_count, 4, "unique_mt: initial ref + 3 dentry refs");

    for (int k = 0; k < 3; ++k) {
        dentry_t* hit = d_lookup(sb, root, names[k], 2);
        check(hit != nullptr, "unique_mt: key lookup hit");
        if (hit) {
            check(hit->d_inode == target, "unique_mt: hit points target ino");
            d_drop(hit);
            dput(hit);
        }
    }
    check_u64(g_dcache.nr_entries, 0, "unique_mt: dropped all keys");
    check_u64(target->i_count, 1, "unique_mt: dentry refs released");
    target->i_nlink = 0;
    vfs_inode_put(target);   /* 释放测试持有的初始引用 */
    check_u64((uint64_t)g_destroyed, (uint64_t)(mt_destroyed_before + 1),
              "unique_mt: target destroyed after unlink");

    // 负项并发：同样只保留每个 key 的一条负项
    superblock_t* sb2 = make_sb(0x4447ull);
    inode_t* root2_ino = nullptr;
    dentry_t* root2 = make_root(sb2, &root2_ino);
    check(root2 != nullptr, "unique_mt_neg: root");
    if (root2) {
        static const char* const nnames[] = {"n0", "n1"};
        std::atomic<int> badneg{0};
        std::thread th2[kThreads];
        for (int t = 0; t < kThreads; ++t) {
            th2[t] = std::thread([&, t]() {
                for (int i = 0; i < kIters; ++i) {
                    const char* nm = nnames[(i + t) & 1];
                    dentry_t* cand = vfs_dentry_alloc(sb2, root2, nm, 2);
                    if (!cand) {
                        badneg.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    dentry_t* canon = d_add(cand, nullptr);
                    if (!canon || canon->d_inode != nullptr) {
                        badneg.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (canon != cand) dput(cand);
                    if (canon) dput(canon);
                    if ((i & 31) == 0) std::this_thread::yield();
                }
            });
        }
        for (int t = 0; t < kThreads; ++t) th2[t].join();
        check(badneg.load() == 0, "unique_mt_neg: canonical negative valid");
        check_u64(g_dcache.nr_entries, 2, "unique_mt_neg: exactly 2 negative keys");
        for (int k = 0; k < 2; ++k) {
            dentry_t* hit = d_lookup(sb2, root2, nnames[k], 2);
            check(hit != nullptr, "unique_mt_neg: negative lookup hit");
            if (hit) {
                check(hit->d_inode == nullptr, "unique_mt_neg: hit negative");
                d_drop(hit);
                dput(hit);
            }
        }
        check_u64(g_dcache.nr_entries, 0, "unique_mt_neg: drained negative keys");
        root2_ino->i_nlink = 0;
        teardown(sb2, root2);
    }
    root_ino->i_nlink = 0;
    teardown(sb, root);
}

// ── 10d. dput 归零后取得 dcache->lock 前被 d_lookup 复活：不得入 LRU ──
// 用公开 g_dcache.lock 构造确定性交错：A 减到 0 阻塞等 dcache.lock；
// 主线程持 dcache.lock 模拟 d_lookup 把 d_count 0→1；释放后 A 必须复核
// d_count!=0 并放弃入 LRU/摘链。
static void test_dcache_dput_revive_race()
{
    superblock_t* sb = make_sb(0x4448ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "dput_race: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "dput_race: ino alloc");
    if (!ino) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    ino->i_ino = 7;
    ino->i_nlink = 1;

    dentry_t* d = vfs_dentry_alloc(sb, root, "rv", 2);
    check(d != nullptr, "dput_race: dentry alloc");
    if (!d) {
        ino->i_nlink = 0;
        vfs_inode_put(ino);
        root_ino->i_nlink = 0;
        teardown(sb, root);
        return;
    }
    d_add(d, ino);
    check_u64(d->d_count, 1, "dput_race: initial d_count 1");

    std::atomic<bool> dec_seen{false};
    std::thread t([&]() { dput(d); });

    {
        spinlock_interrupt_about_guard g(g_dcache.lock);
        for (int i = 0; i < 20000000 && !dec_seen.load(); ++i) {
            spinlock_interrupt_about_guard dg(d->d_lock);
            if (d->d_count == 0) dec_seen.store(true);
        }
        // 仍持 g_dcache.lock：模拟并发 d_lookup 在 dput 释放 d_lock 后
        // 先拿到锁把引用 0→1（与真实 d_lookup 的 d_lock 内 ++d_count 等价）。
        {
            spinlock_interrupt_about_guard dg(d->d_lock);
            if (d->d_count == 0) ++d->d_count;
        }
    }
    t.join();

    check(dec_seen.load(), "dput_race: dput decremented to 0 before lock wait");
    check_u64(d->d_count, 1, "dput_race: simulated lookup revived count to 1");
    check(!g_dcache.lru.is_linked(*d),
          "dput_race: revived dentry must not enter lru");
    check(d->d_hash_node.linked, "dput_race: revived dentry still hashed");

    // 正常放掉复活引用：入 LRU；再 lookup/drop 清理
    dput(d);
    check(g_dcache.lru.is_linked(*d), "dput_race: zero-count dentry enters lru");
    dentry_t* hit = d_lookup(sb, root, "rv", 2);
    check(hit == d, "dput_race: lookup after lru revival hits");
    d_drop(d);
    if (hit) dput(hit);
    check(d_lookup(sb, root, "rv", 2) == nullptr, "dput_race: dropped key miss");
    check_u64(ino->i_count, 0, "dput_race: inode ref dropped by d_drop");
    vfs_inode_get(ino);
    ino->i_nlink = 0;
    vfs_inode_put(ino);

    root_ino->i_nlink = 0;
    teardown(sb, root);
    check_u64(g_dcache.nr_entries, 0, "dput_race teardown: nr_entries == 0");
}

// ── 11. inode_hash：add / find / remove / drain_sb ──
static void test_inode_hash()
{
    superblock_t* sb = make_sb(0x5555ull);
    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "inode_hash: inode alloc");
    if (!ino) { vfs_sb_free(sb); return; }
    ino->i_ino = 42;
    ino->i_nlink = 1;

    inode_hash_add(ino);
    check_u64(g_inode_hash.nr_inodes, 1, "inode_hash_add -> nr_inodes == 1");
    check_u64(sb->s_inodes.size(), 1, "inode_hash_add links sb->s_inodes");

    inode_hash_add(ino);   // 幂等
    check_u64(g_inode_hash.nr_inodes, 1, "inode_hash_add is idempotent");
    check_u64(sb->s_inodes.size(), 1, "s_inodes not duplicated");

    inode_t* found = inode_hash_find(sb, 42);
    check(found == ino, "inode_hash_find returns same pointer");
    check_u64(ino->i_count, 2, "find +1 ref");
    if (found) vfs_inode_put(found);
    check_u64(ino->i_count, 1, "release find ref");

    check(inode_hash_find(sb, 43) == nullptr, "find other ino -> nullptr");

    superblock_t* sb2 = make_sb(0x6666ull);
    check(inode_hash_find(sb2, 42) == nullptr, "find same ino other sb -> nullptr");
    vfs_sb_free(sb2);

    check(inode_hash_remove(ino), "inode_hash_remove returns true");
    check_u64(g_inode_hash.nr_inodes, 0, "remove -> nr_inodes == 0");
    check(sb->s_inodes.empty(), "remove unlinks sb->s_inodes");
    check(inode_hash_find(sb, 42) == nullptr, "removed inode -> find miss");
    check(!inode_hash_remove(ino), "second remove returns false");

    inode_hash_add(ino);
    check_u64((uint64_t)inode_hash_drain_sb(sb), 1, "inode_hash_drain_sb removes one");
    check_u64(g_inode_hash.nr_inodes, 0, "drain_sb -> nr_inodes == 0");
    check(sb->s_inodes.empty(), "drain_sb empties sb->s_inodes");

    ino->i_nlink = 0;
    vfs_inode_put(ino);   // 销毁（未挂表也安全）
    vfs_sb_free(sb);
}

// ── 12. 两张表 + sb 两条拥有链一起收尾（防泄漏）──
static void test_drain_both_tables()
{
    superblock_t* sb = make_sb(0x7777ull);
    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);
    check(root != nullptr, "drain: root dentry");
    if (!root) { vfs_sb_free(sb); return; }

    inode_t* child_ino = vfs_inode_alloc(sb);
    check(child_ino != nullptr, "drain: child inode alloc");
    if (!child_ino) { root_ino->i_nlink = 0; teardown(sb, root); return; }
    child_ino->i_ino = 2;
    child_ino->i_nlink = 1;

    dentry_t* d = vfs_dentry_alloc(sb, root, "a", 1);
    check(d != nullptr, "drain: child dentry alloc");
    if (!d) {
        child_ino->i_nlink = 0;
        vfs_inode_put(child_ino);
        root_ino->i_nlink = 0;
        teardown(sb, root);
        return;
    }
    d_add(d, child_ino);

    // 一个仍存活的 inode：走 inode_hash_drain_sb（不随 dentry 销毁）
    inode_t* extra = vfs_inode_alloc(sb);
    check(extra != nullptr, "drain: extra inode alloc");
    if (extra) {
        extra->i_ino = 9;
        extra->i_nlink = 1;
        inode_hash_add(extra);
        check_u64(g_inode_hash.nr_inodes, 1, "drain: extra inode registered");
        check_u64(sb->s_inodes.size(), 1, "drain: sb->s_inodes has extra");
    }

    // 模拟：子项已被 unlink，两个 inode 都是「最后一次 put 就销毁」
    child_ino->i_nlink = 0;
    root_ino->i_nlink = 0;
    dput(d);       // 进 LRU
    dput(root);    // 放掉本测试持有的根引用

    check(dcache_drain_sb(sb) >= 1, "dcache_drain_sb drains the cached child");
    check_u64(g_dcache.nr_entries, 0, "dcache drained: nr_entries == 0");
    check(g_dcache.lru.empty(), "dcache drained: lru empty");
    check(sb->s_dentries.empty(), "dcache drained: s_dentries empty");

    check_u64((uint64_t)inode_hash_drain_sb(sb), 1,
              "inode_hash_drain_sb removes the surviving inode");
    check_u64(g_inode_hash.nr_inodes, 0, "inode_hash drained: nr_inodes == 0");
    check(sb->s_inodes.empty(), "inode_hash drained: s_inodes empty");

    if (extra) {
        extra->i_nlink = 0;
        vfs_inode_put(extra);
    }
    vfs_sb_free(sb);
}

// ═══════════════════ M1-3 追加：vfs_view / vfsmount / path ═══════════════
//
// 覆盖：view_create 初值 + 全局表 init 幂等 + view_id 单调；
//       根挂载成功（dev 分配 / sb 引用 / mnt_root 额引用）；
//       重复挂载 EBUSY、非根路径 EOPNOTSUPP、非法入参 EINVAL；
//       path_get/path_put 双向计数；find_mount 对根挂载按 dentry 查为 null；
//       umount 的 BUSY / 释放顺序（根 dentry 引用先放、drain 才摘得掉）；
//       double umount EINVAL；view 的 get/put 往返与「mounts 非空则保留」。
//
// 引用账（本测试刻意与 brief 对齐）：
//   · sb->s_root 的钉引用与 mount 的 mnt_root 引用是两个；
//   · 根 dentry 分配时 d_count=1（测试持有）→ dget 作 sb 钉引用（2）→
//     dput 放掉测试那份（1）→ mount 再 dget（2）；
//   · umount 各放一次，最后 drain 时根 dentry 引用已是 0。
static void test_view_mount()
{
    const int E_INVAL = -static_cast<int>(EINVAL_V);
    const int E_BUSY  = -static_cast<int>(EBUSY_V);
    const int E_NOSUP = -static_cast<int>(EOPNOTSUPP_V);

    // ── 1. view_create 初值 ──
    // dcache/inode_hash 在前面的用例里已 init(16)；create 再调 init(256) 必须幂等。
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "view_create non-null");
    if (!view) return;
    check(view->root == nullptr, "view.root == nullptr");
    check(view->mounts.empty(), "view.mounts empty");
    check_u64(view->refcount, 1, "view.refcount == 1");
    check_u64(view->flags, 0, "view.flags == 0");
    check_u64(g_dcache.bucket_count, 16, "view_create dcache_init idempotent");
    check_u64(g_inode_hash.bucket_count, 16, "view_create inode_hash_init idempotent");

    vfs_view_t* view2 = vfs_view_create();
    check(view2 != nullptr, "second view_create non-null");
    if (view2) {
        check(view2->view_id != view->view_id, "view_id distinct across views");
        check(view2->view_id > view->view_id, "view_id globally monotonic");
    }

    // ── 2. fake sb + 根 dentry（= brief 的 step 2）──
    superblock_t* sb = vfs_sb_alloc(&g_fake_ops, 0x74706d66ull, 255);
    check(sb != nullptr, "mount test sb alloc");
    if (!sb) { vfs_view_put(view); if (view2) vfs_view_put(view2); return; }

    inode_t* root_ino = nullptr;
    dentry_t* root = make_root(sb, &root_ino);   // i_ino=1, i_nlink=1, d_add
    check(root != nullptr && root_ino != nullptr, "mount test root dentry");
    if (!root || !root_ino) {
        vfs_sb_free(sb);
        vfs_view_put(view);
        if (view2) vfs_view_put(view2);
        return;
    }

    sb->s_root = root;
    dget(root);      // sb 的钉引用（+1）
    dput(root);      // 放掉测试自己那一份（-1）；此后 root 由 sb 钉住
    check_u64(root->d_count, 1, "root pinned by sb only before mount");

    // ── 非法入参（在成功挂载之前，view2 还是空 view）──
    vfsmount_t* bad = reinterpret_cast<vfsmount_t*>(0x1);
    check(vfs_mount(nullptr, "/", sb, &bad) == E_INVAL, "mount null view -> EINVAL");
    check(bad == nullptr, "mount failure clears *out");
    check(vfs_mount(view2, "/", nullptr, &bad) == E_INVAL, "mount null sb -> EINVAL");
    superblock_t* sb_noroot = vfs_sb_alloc(&g_fake_ops, 0x746e726full, 255);
    check(vfs_mount(view2, "/", sb_noroot, &bad) == E_INVAL,
          "mount sb without s_root -> EINVAL");
    vfs_sb_free(sb_noroot);
    /* view2 没有根：非根路径挂载先按 no-root 返回 ENOENT（M2-4a 起子挂载
     * 需要先有 view 根；EOPNOTSUPP 已是旧口径）。 */
    check(vfs_mount(view2, "/sub", sb, &bad) == -static_cast<int>(ENOENT_V),
          "mount non-root path without view root -> ENOENT");
    check(sb->s_mount_count == 0, "rejected mounts do not take sb ref");

    // ── 3. 根挂载成功 ──
    vfsmount_t* mnt = nullptr;
    check(vfs_mount(view, "/", sb, &mnt) == 0, "vfs_mount / -> 0");
    check(mnt != nullptr, "mount returns vfsmount");
    if (!mnt) {
        root_ino->i_nlink = 0;
        dput(sb->s_root);
        dcache_drain_sb(sb);
        vfs_sb_free(sb);
        vfs_view_put(view);
        if (view2) vfs_view_put(view2);
        return;
    }
    check(view->root == mnt, "view.root == mount");
    check_u64(view->mounts.size(), 1, "view.mounts.size() == 1");
    check(mnt->mnt_view_node.linked, "mount node linked into view->mounts");
    check(mnt->mnt_root == sb->s_root, "mnt_root == sb->s_root");
    check(mnt->mnt_sb == sb, "mnt_sb == sb");
    check(mnt->mnt_view == view, "mnt_view == view");
    check(mnt->mnt_parent == nullptr, "root mount has no parent");
    check(mnt->mnt_mountpoint == nullptr, "root mount has no mountpoint dentry");
    check_u64(mnt->mnt_count, 1, "root mount mnt_count == 1 (view)");
    check_u64(mnt->mnt_flags, 0, "root mount mnt_flags == 0");
    check(sb->s_dev != 0, "sb.s_dev allocated at mount");
    check_u64(sb->s_mount_count, 1, "sb.s_mount_count == 1");
    check_u64(root->d_count, 2, "root dentry: sb pin + mount ref");

    // ── 4. 同一 view 再挂 → EBUSY，且不消费 sb 引用 ──
    vfsmount_t* mnt2 = reinterpret_cast<vfsmount_t*>(0x1);
    check(vfs_mount(view, nullptr, sb, &mnt2) == E_BUSY, "second mount -> EBUSY");
    check(mnt2 == nullptr, "EBUSY mount clears *out");
    check_u64(sb->s_mount_count, 1, "EBUSY mount does not take sb ref");
    check_u64(view->mounts.size(), 1, "EBUSY mount does not link");

    // ── 5. path_get / path_put 计数 ──
    path_t p{ mnt, sb->s_root };
    path_get(p);
    check_u64(mnt->mnt_count, 2, "path_get: mnt_count == 2");
    check_u64(sb->s_root->d_count, 3, "path_get: root d_count +1");
    path_put(p);
    check_u64(mnt->mnt_count, 1, "path_put: mnt_count back to 1");
    check_u64(sb->s_root->d_count, 2, "path_put: root d_count back to 2");
    check(p.mnt == nullptr && p.dentry == nullptr, "path_put clears the handle");

    // ── 6. find_mount：根挂载的 mnt_mountpoint 为 null ──
    check(vfs_view_find_mount(view, sb->s_root) == nullptr,
          "find_mount(root dentry) == nullptr (root mount has null mountpoint)");
    check(vfs_view_find_mount(view2, sb->s_root) == nullptr,
          "find_mount on empty view -> nullptr");
    check(vfs_view_find_mount(nullptr, sb->s_root) == nullptr,
          "find_mount(null view) -> nullptr");

    // 外来 view 不能 umount 本 view 的 mount
    if (view2) {
        check(vfs_umount(view2, mnt) == E_INVAL, "umount foreign view -> EINVAL");
    }

    // ── 7. path 引用未放 → umount EBUSY；放掉后成功 ──
    path_t q{ mnt, sb->s_root };
    path_get(q);
    check(vfs_umount(view, mnt) == E_BUSY, "umount with path ref -> EBUSY");
    check(view->root == mnt, "EBUSY umount leaves root intact");
    path_put(q);

    // 根 inode 的 nlink 归零：umount 放掉最后一份 dentry 引用时真正销毁，
    // 宿主用例里不留下「nlink!=0 所以只归零不销毁」的泄漏。
    root_ino->i_nlink = 0;
    const int destroyed_before = g_destroyed;

    check(vfs_umount(view, mnt) == 0, "umount -> 0");
    check(view->root == nullptr, "umount clears view.root");
    check(view->mounts.empty(), "umount empties view.mounts");
    check_u64(g_dcache.nr_entries, 0, "umount drains dcache (nr_entries == 0)");
    check_u64(g_inode_hash.nr_inodes, 0, "umount drains inode_hash (nr_inodes == 0)");
    check_u64((uint64_t)g_destroyed, (uint64_t)(destroyed_before + 1),
              "root inode destroyed by umount (fake destroy_inode)");
    // sb 已被 vfs_sb_free 释放：此后不得再解引用 sb / root。

    // ── 8. 参数防御（不再对已释放的 mnt 做二次 umount）──
    // 成功 umount 后 mnt 已被 delete，复用该裸指针是调用方 UB，不作为契约测试。
    // 这里只测「空指针」这一可判定的入口防御。
    check(vfs_umount(view, nullptr) == E_INVAL, "umount null mnt -> EINVAL");
    check(vfs_umount(nullptr, nullptr) == E_INVAL, "umount null view -> EINVAL");

    // ── 9. view 释放 + refcount 往返 ──
    vfs_view_put(view);   // mounts 空 → delete

    vfs_view_t* v3 = vfs_view_create();
    check(v3 != nullptr, "empty view re-create");
    if (v3) {
        vfs_view_get(v3);
        check_u64(v3->refcount, 2, "view refcount 1 -> 2 after get");
        vfs_view_put(v3);
        check_u64(v3->refcount, 1, "view refcount 2 -> 1 after put");
        vfs_view_put(v3);   // 归零且 mounts 空 → delete
    }

    // ── 10. 违约路径：mounts 非空时 view_put 不 delete（对象保留）──
    // 用另一个 sb 造一次根挂载，put 掉 view 的最后引用后仍要能 umount。
    vfs_view_t* v4 = vfs_view_create();
    superblock_t* sb4 = vfs_sb_alloc(&g_fake_ops, 0x76346d6eull, 255);
    inode_t* root4_ino = nullptr;
    dentry_t* root4 = sb4 ? make_root(sb4, &root4_ino) : nullptr;
    if (v4 && sb4 && root4 && root4_ino) {
        sb4->s_root = root4;
        dget(root4);
        dput(root4);

        vfsmount_t* m4 = nullptr;
        check(vfs_mount(v4, "/", sb4, &m4) == 0, "violation case: mount ok");
        if (m4) {
            vfs_view_put(v4);   // refcount 0，但 mounts 非空 → 保留
            check_u64(v4->refcount, 0, "violation: view refcount == 0");
            check_u64(v4->mounts.size(), 1, "violation: view kept alive with mounts");
            root4_ino->i_nlink = 0;
            check(vfs_umount(v4, m4) == 0, "violation: mount still umountable");
            // v4 到此仍泄漏（refcount 已 0，无入口再 put）；只验证语义不崩。
        }
    } else {
        check(false, "violation case: fixture build");
        if (sb4) vfs_sb_free(sb4);
    }

    if (view2) vfs_view_put(view2);
}

// ═══════════════════ M3-1 追加：每进程 fd 树（vfs/fd_table）═══════════════
//
// 形状：process::fds = rb_map<uint32_t, file_t*>，键 = fd（0..255），值 = file_t*。
// 引用账（D11）：
//   · alloc 成功 → 表项**接管**调用方手里的 1 个引用（不额外 get）；
//   · get 成功   → 额外取 1 个临时引用，由调用方 vfs_file_put；
//   · close      → 摘表项后在锁外放掉表项那一份。
// 因此凡是 close 之后还要看 f_count 的用例，测试先自己 vfs_file_get 一份
// 「观察引用」，避免对已释放的 file_t 解引用。

// 一个 (sb, inode, file) 三件套。file 已对 inode 取过强引用，
// make 之后测试手里**不再**持有 inode 引用（只有 file 那一份）。
struct fd_fixture {
    superblock_t* sb  = nullptr;
    inode_t*      ino = nullptr;
    file_t*       f   = nullptr;
};

static fd_fixture make_fd_fixture(uint64_t magic)
{
    fd_fixture x;
    x.sb = make_sb(magic);
    if (!x.sb) return x;
    x.ino = vfs_inode_alloc(x.sb);
    if (!x.ino) return x;
    x.ino->i_nlink = 1;
    x.f = vfs_file_alloc(x.ino, 0, nullptr);
    if (!x.f) return x;
    vfs_inode_put(x.ino);   // 放掉分配时的引用，inode 只由 file 持有（count == 1）
    return x;
}

// 收尾前提：所有 file 已释放（f_count 归零），inode count == 0。
// 模拟「unlink 完成后的最后一次 put」把 inode 真正销毁，宿主里不留泄漏。
static void drop_fd_fixture(fd_fixture& x)
{
    if (!x.sb) return;
    if (x.ino) {
        vfs_inode_get(x.ino);
        x.ino->i_nlink = 0;
        vfs_inode_put(x.ino);
    }
    vfs_sb_free(x.sb);
    x.sb = nullptr;
}

// ── 13. 空表 + 入参防御 ──
static void test_fd_table_empty()
{
    const int E_INVAL = -static_cast<int>(EINVAL_V);
    const int E_BADF  = -static_cast<int>(EBADF_V);

    process* p = new process{};
    check(p->fds.empty(), "fd empty table: fds.empty()");

    file_t* got = reinterpret_cast<file_t*>(0x1);
    check(vfs_fd_get(p, 3, &got) == E_BADF, "fd_get(empty, 3) -> EBADF");
    check(got == reinterpret_cast<file_t*>(0x1), "fd_get failure leaves *out untouched");
    check(vfs_fd_close(p, 3) == E_BADF, "fd_close(empty, 3) -> EBADF");

    // D-3 起 0/1/2 也是普通表项：空表上它们「不存在」，所以仍是 EBADF，
    // 但语义是「表项缺失」而不是「保留给 console」。
    check(vfs_fd_get(p, 0, &got) == E_BADF, "fd_get(empty, 0) -> EBADF");
    check(vfs_fd_get(p, 2, &got) == E_BADF, "fd_get(empty, 2) -> EBADF");
    check(vfs_fd_close(p, 1) == E_BADF, "fd_close(empty, 1) -> EBADF");

    int fd = -1;
    check(vfs_fd_alloc(nullptr, nullptr, &fd) == E_INVAL, "fd_alloc(null process) -> EINVAL");
    fd_fixture x = make_fd_fixture(0x66660001ull);
    check(x.f != nullptr, "fd empty: fixture file");
    check(vfs_fd_alloc(p, nullptr, &fd) == E_INVAL, "fd_alloc(null file) -> EINVAL");
    check(vfs_fd_alloc(p, x.f, nullptr) == E_INVAL, "fd_alloc(null out) -> EINVAL");
    check(p->fds.empty(), "fd alloc failures leave the table empty");

    check(vfs_fd_get(nullptr, 3, &got) == E_INVAL, "fd_get(null process) -> EINVAL");
    check(vfs_fd_close(nullptr, 3) == E_INVAL, "fd_close(null process) -> EINVAL");
    check_u64(vfs_fd_close_all(nullptr), 0, "fd_close_all(null process) -> 0");
    check_u64(vfs_fd_close_all(p), 0, "fd_close_all(empty) -> 0");

    // fixture 的 file 从未进表：由测试自己放
    vfs_file_put(x.f);
    drop_fd_fixture(x);
    delete p;
}

// ── 14. 最小空位分配 / close 后 fd 复用 ──
static void test_fd_table_alloc()
{
    process* p = new process{};

    fd_fixture a = make_fd_fixture(0x66660002ull);
    fd_fixture b = make_fd_fixture(0x66660003ull);
    fd_fixture c = make_fd_fixture(0x66660004ull);
    fd_fixture d = make_fd_fixture(0x66660005ull);
    check(a.f && b.f && c.f && d.f, "fd alloc: four fixtures");

    int fda = -1, fdb = -1, fdc = -1, fdd = -1;
    check(vfs_fd_alloc(p, a.f, &fda) == 0, "fd alloc first -> 0");
    check(fda == 0, "fd alloc first -> fd 0");
    check_u64(a.f->f_count, 1, "alloc takes over the caller's reference (no extra get)");
    check(vfs_fd_alloc(p, b.f, &fdb) == 0 && fdb == 1, "fd alloc second -> fd 1");
    check(vfs_fd_alloc(p, c.f, &fdc) == 0 && fdc == 2, "fd alloc third -> fd 2");
    check_u64(p->fds.size(), 3, "fd alloc: table holds 3 entries");
    check(p->fds.contains(0) && p->fds.contains(1) && p->fds.contains(2),
          "fd alloc: keys 0/1/2 present");

    check(vfs_fd_close(p, 1) == 0, "fd close(1) -> 0");
    check_u64(p->fds.size(), 2, "fd close: table holds 2 entries");
    check(!p->fds.contains(1), "fd close: key 1 removed");

    check(vfs_fd_alloc(p, d.f, &fdd) == 0, "fd alloc after close -> 0");
    check(fdd == 1, "fd alloc reuses the smallest free fd (1)");
    check_u64(p->fds.size(), 3, "fd alloc reuse: table holds 3 entries");

    check_u64(vfs_fd_close_all(p), 3, "fd close_all -> 3");
    check(p->fds.empty(), "fd close_all empties the tree");

    drop_fd_fixture(a);
    drop_fd_fixture(b);
    drop_fd_fixture(c);
    drop_fd_fixture(d);
    delete p;
}

// ── 15. fd 数暂定无限（2026-12-14）：300 个表项 / 最小空位回填 / close_all 排空 ──
// 设计方口径：`process::fds` 不设每进程 fd 上限，只剩「fd 用 int 传递」的 2^31
// 物理边界；所以**常规路径不存在「表满 → EMFILE」**——旧测试按 256 槽判满是
// 过期口径（0.2.0.1 的 0..255 已由 0.2.0.2 取消）。
static void test_fd_table_unbounded()
{
    constexpr uint32_t kWant = 300;      // 故意越过旧 256 上限
    process* p = new process{};

    // 300 个表项共享同一个 inode（file 仍是 300 个独立对象）。
    superblock_t* sb = make_sb(0x66660006ull);
    inode_t* ino = sb ? vfs_inode_alloc(sb) : nullptr;
    check(sb != nullptr && ino != nullptr, "fd unbounded: shared inode fixture");
    if (!sb || !ino) { vfs_sb_free(sb); delete p; return; }
    ino->i_nlink = 1;

    file_t* files[kWant] = {};
    int alloc_fail = 0;
    for (uint32_t i = 0; i < kWant; ++i) {
        file_t* f = vfs_file_alloc(ino, 0, nullptr);
        if (!f) { ++alloc_fail; break; }
        vfs_file_get(f);   // 测试自留一份观察引用（表项 close 后仍可读 f_count）
        int fd = -1;
        if (vfs_fd_alloc(p, f, &fd) != 0 || fd != static_cast<int>(VFS_FD_FIRST + i)) {
            vfs_file_put(f);
            vfs_file_put(f);
            ++alloc_fail;
            break;
        }
        files[i] = f;
    }
    check(alloc_fail == 0, "fd unbounded: 300 sequential allocs succeed (no 256 cap)");
    check_u64(p->fds.size(), kWant, "fd unbounded: table holds all 300 entries");

    // 最小空位优先：关掉 1 与 299，接着两次分配必须回到 1、再回到 299。
    check(vfs_fd_close(p, 1) == 0, "fd unbounded: close(fd 1)");
    check(vfs_fd_close(p, static_cast<int>(kWant - 1)) == 0, "fd unbounded: close(fd 299)");
    check_u64(p->fds.size(), kWant - 2, "fd unbounded: two entries removed");

    // 回填时各再借一份引用给表项，观察引用留在测试手里（否则 file 会被提前销毁）。
    int re1 = -1, re2 = -1;
    vfs_file_get(files[1]);
    check(vfs_fd_alloc(p, files[1], &re1) == 0 && re1 == 1,
          "fd unbounded: lowest gap reused first (fd 1)");
    vfs_file_get(files[kWant - 1]);
    check(vfs_fd_alloc(p, files[kWant - 1], &re2) == 0 &&
              re2 == static_cast<int>(kWant - 1),
          "fd unbounded: next gap after that (fd 299)");
    check_u64(p->fds.size(), kWant, "fd unbounded: table back to 300 entries");

    check_u64(vfs_fd_close_all(p), kWant, "fd unbounded: close_all closes all 300");
    check(p->fds.empty(), "fd unbounded: close_all empties the tree");
    check_u64(p->fds.size(), 0, "fd unbounded: size() == 0 after close_all");

    int refs_left = 0;
    for (uint32_t i = 0; i < kWant; ++i) {
        if (files[i] == nullptr) continue;
        if (files[i]->f_count != 1) ++refs_left;   // 表项那一份已放掉，只剩测试那份
    }
    check(refs_left == 0, "fd unbounded: every file back to the test's single ref");
    for (uint32_t i = 0; i < kWant; ++i) {
        if (files[i] != nullptr) vfs_file_put(files[i]);
    }

    ino->i_nlink = 0;
    vfs_inode_put(ino);    // 测试自己的 inode 引用（file 引用已全部归还）
    vfs_sb_free(sb);
    delete p;
}

// ── 16. 两个表项共享同一个 file_t（D11 的核心动机）──
static void test_fd_table_share()
{
    process* p = new process{};
    fd_fixture x = make_fd_fixture(0x66660007ull);
    check(x.f != nullptr, "fd share: fixture file");
    if (!x.f) { drop_fd_fixture(x); delete p; return; }

    check_u64(x.f->f_count, 1, "fd share: file starts with 1 ref");

    vfs_file_get(x.f);                       // 测试自留观察引用 -> 2
    int fd1 = -1, fd2 = -1;
    check(vfs_fd_alloc(p, x.f, &fd1) == 0 && fd1 == 0,
          "fd share: first entry -> fd 0 (takes over one ref)");
    check_u64(x.f->f_count, 2, "fd share: count == 2 (table 1 + test observer)");

    vfs_file_get(x.f);                       // 再借一份交给第二个表项
    check(vfs_fd_alloc(p, x.f, &fd2) == 0 && fd2 == 1,
          "fd share: second entry -> fd 1 (same file_t)");
    check_u64(x.f->f_count, 3, "fd share: count == 3 (two entries + observer)");

    file_t** slot3 = p->fds.find(0);
    file_t** slot4 = p->fds.find(1);
    check(slot3 != nullptr && slot4 != nullptr && *slot3 == *slot4,
          "fd share: both entries point at the same file_t");

    check(vfs_fd_close(p, 0) == 0, "fd share: close(0) -> 0");
    check_u64(x.f->f_count, 2, "fd share: close one only drops 1 ref");
    check_u64(p->fds.size(), 1, "fd share: one entry left");

    check(vfs_fd_close(p, 1) == 0, "fd share: close(1) -> 0");
    check_u64(x.f->f_count, 1, "fd share: second close leaves only the observer");
    check(p->fds.empty(), "fd share: table empty");

    vfs_file_put(x.f);      // 放掉观察引用 -> 0，file 释放（此后不再解引用 x.f）
    drop_fd_fixture(x);
    delete p;
}

// ── 17. fd_get 的临时引用 ──
static void test_fd_table_get()
{
    const int E_BADF = -static_cast<int>(EBADF_V);

    process* p = new process{};
    fd_fixture x = make_fd_fixture(0x66660008ull);
    check(x.f != nullptr, "fd get: fixture file");
    if (!x.f) { drop_fd_fixture(x); delete p; return; }

    int fd = -1;
    check(vfs_fd_alloc(p, x.f, &fd) == 0 && fd == 0, "fd get: alloc -> fd 0");
    check_u64(x.f->f_count, 1, "fd get: count == 1 before get");

    file_t* got = nullptr;
    check(vfs_fd_get(p, fd, &got) == 0, "fd get: -> 0");
    check(got == x.f, "fd get: returns the table's file_t");
    check_u64(x.f->f_count, 2, "fd get: takes a temporary reference");

    vfs_file_put(got);
    check_u64(x.f->f_count, 1, "fd get: caller's put restores the count");

    check(vfs_fd_get(p, 256, &got) == E_BADF, "fd get: fd == 256 -> EBADF");
    check(vfs_fd_close(p, 256) == E_BADF, "fd close: fd == 256 -> EBADF");
    check(vfs_fd_get(p, -1, &got) == E_BADF, "fd get: negative fd -> EBADF");

    check_u64(vfs_fd_close_all(p), 1, "fd get: close_all -> 1");
    check(p->fds.empty(), "fd get: close_all empties the tree");

    drop_fd_fixture(x);
    delete p;
}

// ── 18. 0.2.2 第 3 步：mmap 纯校验 helper（文件 fd/prot/flags/offset/访问模式）──
static void test_mmap_validate()
{
    using namespace usys_mmap;
    args a{};
    plan p{};

    auto rc_of = [&](void) -> int64_t { return validate_args(a, &p); };

    a = args{};
    a.length = 4096;
    a.prot = USER_PROT_READ;
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS;
    a.fd = static_cast<uint64_t>(-1LL);
    a.offset = 0;
    check(rc_of() == 0, "mmapv: anon private valid -> 0");
    check(!p.file_backed && p.npages == 1 && p.bytes == 4096,
          "mmapv: anon plan fields");

    a.length = 0;
    check(rc_of() == -EINVAL_V, "mmapv: length==0 -> EINVAL");
    a.length = ~0ull;
    check(rc_of() == -ENOMEM_V, "mmapv: length overflow -> ENOMEM");
    a.length = 4096;
    a.prot = 0x8;
    check(rc_of() == -EINVAL_V, "mmapv: unknown prot -> EINVAL");
    a.prot = USER_PROT_READ;
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | 0x100;
    check(rc_of() == -EINVAL_V, "mmapv: unknown flags -> EINVAL");
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS;
    a.offset = 1;
    check(rc_of() == -EINVAL_V, "mmapv: unaligned offset -> EINVAL");
    a.offset = 0;
    a.fd = 3;
    check(rc_of() == -EINVAL_V, "mmapv: anon fd != -1 -> EINVAL");
    a.fd = static_cast<uint64_t>(-1LL);
    a.offset = 4096;
    check(rc_of() == -EINVAL_V, "mmapv: anon offset != 0 -> EINVAL");
    a.offset = 0;
    a.flags = USER_MAP_SHARED | USER_MAP_ANONYMOUS;
    check(rc_of() == -EOPNOTSUPP_V, "mmapv: shared anon -> EOPNOTSUPP");
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS | USER_MAP_FIXED;
    check(rc_of() == -EOPNOTSUPP_V, "mmapv: fixed anon -> EOPNOTSUPP");
    a.flags = USER_MAP_PRIVATE | USER_MAP_SHARED;
    check(rc_of() == -EINVAL_V, "mmapv: both private/shared -> EINVAL");
    a.flags = 0;
    check(rc_of() == -EINVAL_V, "mmapv: neither private/shared -> EINVAL");

    /* 文件 MAP_PRIVATE：允许 fd>=0 与 offset 页对齐；bad fd 基础校验 EBADF */
    a.flags = USER_MAP_PRIVATE;
    a.fd = 3;
    a.offset = 4096;
    check(rc_of() == 0, "mmapv: file private fd=3 off=4096 valid");
    check(p.file_backed && p.fd == 3 && p.offset == 4096,
          "mmapv: file plan marks file_backed/fd/offset");
    a.fd = static_cast<uint64_t>(-1LL);
    check(rc_of() == -EBADF_V, "mmapv: file private fd=-1 -> EBADF");
    a.fd = static_cast<uint64_t>(-2LL);
    check(rc_of() == -EBADF_V, "mmapv: file private fd=-2 -> EBADF");
    a.fd = 0x80000000ull;
    check(rc_of() == -EBADF_V, "mmapv: file fd out of int range -> EBADF");
    a.fd = 3;
    a.offset = 4097;
    check(rc_of() == -EINVAL_V, "mmapv: file offset unaligned -> EINVAL");
    a.offset = 0;
    a.flags = USER_MAP_PRIVATE | USER_MAP_FIXED;
    check(rc_of() == -EOPNOTSUPP_V, "mmapv: file fixed -> EOPNOTSUPP");
    /* 0.2.2 第四阶段：文件 MAP_SHARED 允许；shared 标志进 plan。 */
    a.flags = USER_MAP_SHARED;
    a.fd = 3;
    a.offset = 4096;
    check(rc_of() == 0, "mmapv: file shared fd=3 off=4096 valid");
    check(p.file_backed && p.shared && p.fd == 3 && p.offset == 4096,
          "mmapv: file shared plan marks file_backed/shared/fd/offset");
    a.fd = static_cast<uint64_t>(-1LL);
    check(rc_of() == -EBADF_V, "mmapv: file shared fd=-1 -> EBADF");
    a.fd = 3;
    a.offset = 4097;
    check(rc_of() == -EINVAL_V, "mmapv: file shared offset unaligned -> EINVAL");
    a.offset = 0;
    a.flags = USER_MAP_SHARED | USER_MAP_FIXED;
    check(rc_of() == -EOPNOTSUPP_V, "mmapv: file shared fixed -> EOPNOTSUPP");

    /* hint addr */
    a.flags = USER_MAP_PRIVATE | USER_MAP_ANONYMOUS;
    a.fd = static_cast<uint64_t>(-1LL);
    a.addr = 1;
    check(rc_of() == -EINVAL_V, "mmapv: hint unaligned -> EINVAL");
    a.addr = 0x0000800000000000ull;
    check(rc_of() == -ENOMEM_V, "mmapv: hint crosses user half -> ENOMEM");

    /* check_file：类型 + 打开模式 */
    const uint32_t reg = static_cast<uint32_t>(S_IFREG) | 0644u;
    const uint32_t dir = static_cast<uint32_t>(S_IFDIR) | 0755u;
    const uint32_t chr = static_cast<uint32_t>(S_IFCHR) | 0666u;
    check(check_file(reg, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) == 0,
          "mmapv file: REG O_RDONLY PROT_READ -> 0");
    check(check_file(reg, O_RDONLY, USER_MAP_PRIVATE,
                     USER_PROT_READ | USER_PROT_WRITE) == 0,
          "mmapv file: REG O_RDONLY MAP_PRIVATE PROT_WRITE -> 0 (Linux)");
    check(check_file(reg, O_WRONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -EACCES_V,
          "mmapv file: REG O_WRONLY PROT_READ -> EACCES");
    check(check_file(reg, O_RDONLY, USER_MAP_SHARED, USER_PROT_WRITE) ==
              -EACCES_V,
          "mmapv file: REG O_RDONLY MAP_SHARED PROT_WRITE -> EACCES");
    check(check_file(reg, O_RDWR, USER_MAP_SHARED, USER_PROT_WRITE) == 0,
          "mmapv file: REG O_RDWR MAP_SHARED PROT_WRITE -> 0");
    check(check_file(dir, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -EINVAL_V,
          "mmapv file: DIR -> EINVAL");
    check(check_file(chr, O_RDONLY, USER_MAP_PRIVATE, USER_PROT_READ) ==
              -ENODEV_V,
          "mmapv file: CHR -> ENODEV");
}

int main()
{
    test_layout();
    test_superblock();
    test_inode_alloc_put();
    test_h2_inode_dual_ref_destroy();
    test_inode_refcount_roundtrip();
    test_dentry();
    test_file();
    test_dcache_init();
    test_dcache_lookup();
    test_dcache_drop();
    test_dput_zero();
    test_dcache_unique_add();
    test_dcache_unique_concurrent();
    test_dcache_dput_revive_race();
    test_inode_hash();
    test_drain_both_tables();
    test_view_mount();
    test_fd_table_empty();
    test_fd_table_alloc();
    test_fd_table_unbounded();
    test_fd_table_share();
    test_fd_table_get();
    test_mmap_validate();

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##VFS_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
