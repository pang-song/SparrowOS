// vfs_host_test.cpp — VFS 对象骨架（M1-1）宿主单测
//
// 被测：../vfs/object.cpp + ../include/vfs/*.h —— 与 kernel.elf 同一份代码。
//   覆盖：宿主偏移纪律（content_host_t 在 inode_t 偏移 0、内联 tree 紧随）、
//         superblock 初值、inode 分配/引用计数/destroy_inode 触发条件、
//         dentry 名字副本与父强引用、file 对 inode 的强引用与原子计数。
//
// 只 include vfs/vfs.h + 三个标准头；假 super_ops 由本 TU 提供，
// 不需要任何后端实现（与 M1-2 的 tmpfs 解耦）。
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

int main()
{
    test_layout();
    test_superblock();
    test_inode_alloc_put();
    test_inode_refcount_roundtrip();
    test_dentry();
    test_file();

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##VFS_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
