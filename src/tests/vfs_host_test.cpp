// vfs_host_test.cpp — VFS 对象骨架 + 全局 dcache / inode_hash 宿主单测
//
// 被测：../vfs/{object,dcache,inode_hash}.cpp + ../include/vfs/*.h
//       —— 与 kernel.elf 同一份代码。
//   覆盖：宿主偏移纪律（content_host_t 在 inode_t 偏移 0、内联 tree 紧随）、
//         superblock 初值、inode 分配/引用计数/destroy_inode 触发条件、
//         dentry 名字副本与父强引用、file 对 inode 的强引用与原子计数；
//         M1-2：dcache_init/inode_hash_init 幂等、d_lookup（正项/负项/跨 sb）、
//         d_add/d_drop、dput 归零进 LRU、inode_hash 增删查与两张表的 drain_sb。
//
// 只 include vfs/vfs.h + 三个标准头；假 super_ops 由本 TU 提供，
// 不需要任何后端实现（与 M2 的 tmpfs 解耦）。
//
// 失败打 `##VFS_UNIT_FAIL## <label>`；全过打 `##VFS_UNIT_PASS##` 并退出 0。
#include "vfs/vfs.h"

#include <cstddef>
#include <cstdio>
#include <cstring>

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
    check(ino->host.klass == VFS_HOST_KLASS_INODE, "inode.host.klass == INODE");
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
    check_u64(f->f_handle, 0, "file.f_handle == 0 (M3 分配)");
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

int main()
{
    test_layout();
    test_superblock();
    test_inode_alloc_put();
    test_inode_refcount_roundtrip();
    test_dentry();
    test_file();
    test_dcache_init();
    test_dcache_lookup();
    test_dcache_drop();
    test_dput_zero();
    test_inode_hash();
    test_drain_both_tables();

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##VFS_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
