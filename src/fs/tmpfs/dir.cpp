/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/dir.cpp — tmpfs 目录真相（M2-1 / 0.2.0）
 *
 * 目录 = 一棵名字红黑树（by_name）+ 一条创建序侵入链（by_off）：
 *   · find 只查名字树，返回裸指针（不取引用）；
 *   · add 校验名字 → 分配条目 + 名字副本 → 取目标 inode 引用 → 双链插入；
 *     d_off 从 3 起单调，失败不消耗号；
 *   · del 摘双链、放 target 引用、释放名字与条目，i_size 随 nr_entries 回落。
 *
 * `dir->i_size` = 条目数（不是字节数，§3.3 语义 3）。计数改写持 `i_lock`，
 * 锁内只改计数，不分配、不释放。
 *
 * M2-1 不处理 "." / ".."（M5 的 getdents 按 d_off=1/2 合成），
 * 不打印、不睡眠、不取 s_vfs_lock（M2-3 再加）。
 *
 * M5-2 追加 `tmpfs_getdents`：只填内核 staging，不推进 f_pos（归 vfs_getdents），
 * `.` / `..` 按 parent_ino 合成，真实条目沿 by_off 从 `d_off > f_pos` 起。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / new[] 声明（内核由 out_surfaces 提供） */

#include "fs/tmpfs/tmpfs_dir.h"
#include "fs/tmpfs/tmpfs_inode.h"

#include "vfs/superblock.h"     /* sb->s_max_name_len（名字上限是后端能力） */
#include "vfs/file.h"           /* file_t::f_pos / f_lock（getdents 快照） */
#include "abi/usercall_abi.h"   /* EINVAL_V / ENOTDIR_V / ENOENT_V / EEXIST_V /
                                 * ENAMETOOLONG_V / ENOMEM_V / DT_DIR /
                                 * sparrow_linux_dirent64 */
#include "util/lock.h"          /* spinlock_interrupt_about_guard（i_lock） */

/* wheels.asm 提供的 GPR-only memcpy/memcmp（宿主测试链接到 libc 同名符号）。 */
extern "C" void* memcpy(void* dst, const void* src, size_t n);
extern "C" int   memcmp(const void* a, const void* b, size_t n);

/* ══════════════════════════════ 名字比较 ═════════════════════════════ */

int tmpfs_dirent_name_cmp(const tmpfs_dirent_t& a, const tmpfs_dirent_t& b)
{
    const size_t na = a.name_len;
    const size_t nb = b.name_len;
    const size_t n  = (na < nb) ? na : nb;

    if (n != 0) {
        const int c = memcmp(a.name, b.name, n);
        if (c != 0) return c;
    }
    if (na < nb) return -1;
    if (na > nb) return 1;
    return 0;
}

/* ════════════════════════════════ find ═══════════════════════════════ */

tmpfs_dirent_t* tmpfs_dir_find(inode_t* dir, const char* name, uint16_t name_len)
{
    if (!dir || !dir->i_sb || !name || name_len == 0) return nullptr;
    if (name_len > dir->i_sb->s_max_name_len) return nullptr;

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return nullptr;

    /* 探针只借用调用者的名字缓冲：cmp 只读 name/name_len，不接管所有权。 */
    tmpfs_dirent_t probe{};
    probe.name     = const_cast<char*>(name);
    probe.name_len = name_len;

    return t->u.dir.by_name.find(probe);
}

/* ════════════════════════════════ add ════════════════════════════════ */

/* ══════════════════════════ rename 三段式（M4-3）══════════════════════ */

int tmpfs_dir_prepare(inode_t* target, const char* name, uint16_t name_len,
                      tmpfs_dirent_t** out)
{
    if (out) *out = nullptr;
    if (!target || !name || name_len == 0 || !out) {
        return -static_cast<int>(EINVAL_V);
    }

    tmpfs_dirent_t* de = new tmpfs_dirent_t{};
    if (!de) return -static_cast<int>(ENOMEM_V);

    de->name = new char[static_cast<size_t>(name_len) + 1u];
    if (!de->name) {
        delete de;
        return -static_cast<int>(ENOMEM_V);
    }
    memcpy(de->name, name, name_len);
    de->name[name_len] = '\0';
    de->name_len = name_len;
    de->target   = target;
    vfs_inode_get(target);   /* 条目对目标的强引用 */

    *out = de;
    return 0;
}

int tmpfs_dir_commit(inode_t* dir, tmpfs_dirent_t* de)
{
    if (!dir || !dir->i_sb || !de || !de->name || de->name_len == 0 ||
        !de->target) {
        return -static_cast<int>(EINVAL_V);
    }

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return -static_cast<int>(ENOTDIR_V);
    if (de->name_len > dir->i_sb->s_max_name_len) {
        return -static_cast<int>(ENAMETOOLONG_V);
    }

    /* 键唯一：同名已存在就不插入（不消耗 d_off）。 */
    if (tmpfs_dir_find(dir, de->name, de->name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }
    if (de->by_name.queued || de->by_off.linked) {
        return -static_cast<int>(EINVAL_V);   /* 逻辑错误：条目已在索引里 */
    }

    de->d_off = t->u.dir.next_off;

    /* 两条索引：先名字树，再创建序链；insert 不分配，失败只可能来自逻辑错误。 */
    if (!t->u.dir.by_name.insert(*de)) {
        return -static_cast<int>(ENOMEM_V);
    }
    if (!t->u.dir.by_off.push_back(*de)) {
        t->u.dir.by_name.erase(*de);
        return -static_cast<int>(ENOMEM_V);
    }
    ++t->u.dir.next_off;

    {
        spinlock_interrupt_about_guard g(dir->i_lock);
        dir->i_size = ++t->u.dir.nr_entries;
    }
    return 0;
}

void tmpfs_dir_discard(tmpfs_dirent_t* de)
{
    if (!de) return;

    inode_t* target = de->target;
    de->target = nullptr;
    if (target) vfs_inode_put(target);

    delete[] de->name;
    de->name = nullptr;
    delete de;
}

int tmpfs_dir_rename_take(inode_t* dir, tmpfs_dirent_t* de,
                          char* new_name, uint16_t new_len)
{
    if (!dir || !dir->i_sb || !de || !new_name || new_len == 0) {
        return -static_cast<int>(EINVAL_V);
    }

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return -static_cast<int>(ENOTDIR_V);
    if (new_len > dir->i_sb->s_max_name_len) {
        return -static_cast<int>(ENAMETOOLONG_V);
    }
    if (!t->u.dir.by_name.is_queued(de->by_name)) {
        return -static_cast<int>(ENOENT_V);
    }

    /* 新名字已存在（且不是它自己）→ 树不动，名字仍归调用者。 */
    tmpfs_dirent_t* hit = tmpfs_dir_find(dir, new_name, new_len);
    if (hit != nullptr && hit != de) return -static_cast<int>(EEXIST_V);

    /* 原位改键：先摘名字树，再换名字 / 长度，最后按新键插回。
     * by_off 与 d_off 一概不碰（创建序与 cookie 位置保持稳定）。 */
    t->u.dir.by_name.erase(*de);

    char*    old_name = de->name;
    uint16_t old_len  = de->name_len;
    de->name     = new_name;
    de->name_len = new_len;

    if (!t->u.dir.by_name.insert(*de)) {
        /* 理论上不可达（已判重）；回滚到旧键。新名字仍归调用者。 */
        de->name     = old_name;
        de->name_len = old_len;
        t->u.dir.by_name.insert(*de);
        return -static_cast<int>(EINVAL_V);
    }

    delete[] old_name;   /* 成功后才接管并释放旧名字 */
    return 0;
}

/* ════════════════════════════════ add ════════════════════════════════ */

int tmpfs_dir_add(inode_t* dir, inode_t* target, const char* name,
                  uint16_t name_len, tmpfs_dirent_t** out)
{
    if (out) *out = nullptr;
    if (!dir || !dir->i_sb || !target || !name || name_len == 0) {
        return -static_cast<int>(EINVAL_V);
    }
    if (name_len > dir->i_sb->s_max_name_len) {
        return -static_cast<int>(ENAMETOOLONG_V);
    }

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return -static_cast<int>(ENOTDIR_V);

    /* 行为与 M2-1 一致：先查重（不分配、不消耗 d_off），再走三段式。 */
    if (tmpfs_dir_find(dir, name, name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }

    tmpfs_dirent_t* de = nullptr;
    int ret = tmpfs_dir_prepare(target, name, name_len, &de);
    if (ret != 0) return ret;

    ret = tmpfs_dir_commit(dir, de);
    if (ret != 0) {
        tmpfs_dir_discard(de);
        return ret;
    }

    if (out) *out = de;
    return 0;
}

/* ════════════════════════════════ del ════════════════════════════════ */

int tmpfs_dir_del(inode_t* dir, tmpfs_dirent_t* de)
{    if (!dir || !de) return -static_cast<int>(EINVAL_V);

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return -static_cast<int>(ENOTDIR_V);

    /* 已摘过（幂等保护）：按名字树节点位判，避免二次 erase 后还去放引用。 */
    if (!t->u.dir.by_name.is_queued(de->by_name)) {
        return -static_cast<int>(ENOENT_V);
    }

    t->u.dir.by_name.erase(*de);
    t->u.dir.by_off.erase(*de);

    {
        spinlock_interrupt_about_guard g(dir->i_lock);
        if (t->u.dir.nr_entries > 0) --t->u.dir.nr_entries;
        dir->i_size = t->u.dir.nr_entries;
    }

    /* 锁外释放：条目对目标的引用、名字副本、条目自身。 */
    inode_t* target = de->target;
    de->target = nullptr;
    if (target) vfs_inode_put(target);

    delete[] de->name;
    de->name = nullptr;
    delete de;
    return 0;
}

/* ═══════════════════════════ 整目录销毁 ══════════════════════════════ */

void tmpfs_dir_destroy_all(inode_t* dir)
{
    if (!dir) return;

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return;

    /* 按创建序链逐个摘：pop_front 只摘链，条目内存仍由我们释放。
     * 目标 inode 的引用在这里放掉；条目本身不再回到任何索引。 */
    tmpfs_dirent_t* de = nullptr;
    while ((de = t->u.dir.by_off.pop_front()) != nullptr) {
        t->u.dir.by_name.erase(*de);

        inode_t* target = de->target;
        de->target = nullptr;
        if (target) vfs_inode_put(target);

        delete[] de->name;
        de->name = nullptr;
        delete de;
    }

    t->u.dir.nr_entries = 0;
    dir->i_size = 0;   /* 调用点是 inode 销毁前，无并发读者，不再取 i_lock */
}

/* ═══════════════════════════ getdents64 ══════════════════════════════ */

namespace {

/* 写一条 linux_dirent64 到 staging：
 *   · 头 19 B（d_ino/d_off/d_reclen/d_type）+ 名字 + NUL，按 8 字节对齐；
 *   · 名字上限不假设 255（name_len 由条目真相给，uint16_t）；
 *   · 放不下返回 false，**不写半个条目**（written 不变）。 */
bool put_dirent(void* kbuf, uint32_t cap, uint32_t& written,
                uint64_t ino, int64_t off, uint8_t type,
                const char* name, uint16_t name_len)
{
    const uint32_t hdr  = static_cast<uint32_t>(
        offsetof(sparrow_linux_dirent64, d_name));          /* 19 */
    const uint32_t need = hdr + static_cast<uint32_t>(name_len) + 1u;
    const uint32_t reclen = (need + 7u) & ~7u;               /* 8 字节对齐 */

    if (reclen > cap - written) return false;   /* written <= cap 恒成立 */

    uint8_t* base = static_cast<uint8_t*>(kbuf) + written;
    sparrow_linux_dirent64* de =
        reinterpret_cast<sparrow_linux_dirent64*>(base);
    de->d_ino    = ino;
    de->d_off    = off;
    de->d_reclen = static_cast<uint16_t>(reclen);
    de->d_type   = type;

    char* dst = reinterpret_cast<char*>(base + hdr);
    memcpy(dst, name, name_len);
    dst[name_len] = '\0';
    /* 尾部 padding 归零：用户按 d_reclen 读，残留栈/堆数据不可见。 */
    __builtin_memset(dst + name_len + 1, 0,
                     static_cast<size_t>(reclen - need));

    written += reclen;
    return true;
}

} // namespace

int tmpfs_getdents(inode_t* dir, file_t* file, void* kbuf, uint32_t cap)
{
    if (!dir || !file || !kbuf) return -static_cast<int>(EINVAL_V);
    if (!dir->i_sb) return -static_cast<int>(EINVAL_V);

    tmpfs_inode_t* t = tmpfs_i(dir);
    if (t->k != tmpfs_inode_t::kind::dir) return -static_cast<int>(ENOTDIR_V);

    /* f_pos 只取快照：推进归 vfs_getdents（§3.9 的 f_pos 唯一推进点）。 */
    uint64_t pos = 0;
    {
        spinlock_interrupt_about_guard g(file->f_lock);
        pos = file->f_pos;
    }

    uint32_t written = 0;

    /* `.` 与 `..`：cookie 固定 1 / 2，d_ino 分本目录 / parent_ino。 */
    if (pos < 1u) {
        if (!put_dirent(kbuf, cap, written, dir->i_ino, 1,
                        DT_DIR, ".", 1)) {
            return -static_cast<int>(EINVAL_V);
        }
    }
    if (pos < 2u) {
        if (!put_dirent(kbuf, cap, written, t->u.dir.parent_ino, 2,
                        DT_DIR, "..", 2)) {
            /* `.` 已放进去：按「已写部分后放不下 → 返回已写字节」口径。 */
            return written > 0 ? static_cast<int>(written)
                               : -static_cast<int>(EINVAL_V);
        }
    }

    /* 真实条目：按创建序链，从第一个 d_off > pos 起。pos >= 3 时跳过前缀。 */
    for (tmpfs_dirent_t& de : t->u.dir.by_off) {
        if (de.d_off <= pos) continue;

        inode_t* target = de.target;
        if (!target) continue;   /* 逻辑错误防御：脏条目不该出现 */

        const uint8_t dtype =
            static_cast<uint8_t>((target->i_mode & S_IFMT) >> 12);
        if (!put_dirent(kbuf, cap, written, target->i_ino,
                        static_cast<int64_t>(de.d_off), dtype,
                        de.name, de.name_len)) {
            if (written > 0) return static_cast<int>(written);
            return -static_cast<int>(EINVAL_V);   /* 一条都放不下 */
        }
    }

    return static_cast<int>(written);
}
