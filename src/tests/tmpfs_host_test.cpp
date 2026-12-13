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
#include "vfs/vfs.h"
#include "abi/usercall_abi.h"

#include <cstdio>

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

int main()
{
    const int E_INVAL = e(EINVAL_V);
    const int E_EXIST = e(EEXIST_V);
    const int E_NTOOLONG = e(ENAMETOOLONG_V);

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

    // ── 7. umount：先放 nlink，再卸 ──
    root->i_nlink = 0;
    a->i_nlink = 0;
    b->i_nlink = 0;

    check(vfs_umount(view, mnt) == 0, "umount -> 0");
    check(view->root == nullptr, "umount clears view.root");
    check(view->mounts.empty(), "umount empties view.mounts");
    check_u64(g_dcache.nr_entries, 0, "umount: g_dcache.nr_entries == 0");
    check_u64(g_inode_hash.nr_inodes, 0, "umount: g_inode_hash.nr_inodes == 0");

    // 根 inode 随 dentry 释放；a/b 由本测试持有的最后一个引用释放。
    vfs_inode_put(a);
    vfs_inode_put(b);

    // ── 8. view 收尾 ──
    vfs_view_put(view);

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##TMPFS_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
