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
#include "abi/usercall_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

/* ── M2-2b：页数据面的 4 个 OS 钩子（宿主桩）──
 * pages.cpp 只依赖这 4 个符号；宿主不链 pages_kernel.cpp。
 * 帧 = malloc(4096)，paddr 就是指针值；g_frames_outstanding 用于泄漏断言。 */
static int g_frames_outstanding = 0;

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
}

extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}

extern "C" uint64_t tmpfs_time_us()
{
    return 1234567;   /* 固定时基：1.234567 s，便于断言秒字段 == 1 */
}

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
    check(iop->mknod == nullptr && iop->symlink == nullptr &&
              iop->rename == nullptr && iop->link == nullptr &&
              iop->readlink == nullptr && iop->fallocate == nullptr &&
              iop->getdents == nullptr && iop->stat == nullptr,
          "inode_ops: M4/M5/M6 members still null");
    check(tmpfs_file_ops()->read != nullptr && tmpfs_file_ops()->write != nullptr,
          "file_ops: read/write filled (M2-2b)");
    check(iop->truncate == tmpfs_truncate,
          "inode_ops.truncate == tmpfs_truncate (M2-2b)");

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
        const uint32_t before = a_new->i_count;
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

    // ── 15. view 收尾 ──
    vfs_view_put(view);

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##TMPFS_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
