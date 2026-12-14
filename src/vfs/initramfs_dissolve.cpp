/* ────────────────────────────────────────────────────────────────────────
 * vfs/initramfs_dissolve.cpp — VFS 0.2.1 B3：initramfs v2 溶解进 tmpfs 根
 *
 * 流程（Docs/SparrowOS_user_call/vfs_0.2.1_dissolve_prepare.md §5 B3）：
 *   1) 读 `initramfs movable` 资产（base_ppn + 真实 file_size），镜像 VA 用
 *      唯一一次 PHYACC_VA(base_ppn << 12) 得到（后续只在同址空间做指针
 *      算术，不再二次套 PHYACC_VA）；
 *   2) initramfs_validate() 重新全量校验，只接受 V2；失败打印
 *      initramfs_last_error() 并返回 -EINVAL；
 *   3) 预算预检（建任何节点之前）：遍历树统计非跳过文件/目录数与数据页数
 *      （ceil(file_size/4096)），对照 kshell_view limits：所需 inode =
 *      已有根 1 + 新目录 + 新文件 + 3 个 stdio 安全余量；数据页只计非跳过
 *      文件（stdio 为空文件占 0 页）。不足打印 need/limit 并返回 -ENOSPC，
 *      不留半棵树；
 *   4) 第二次遍历建树：目录 vfs_mkdir、普通文件 vfs_open(O_CREAT|O_TRUNC)
 *      + 循环 vfs_write 直到写全、空文件只建不写；mode 取镜像 inode 低 12
 *      位（保留 setuid/setgid/sticky）；uid/gid 非零时经 vfs_set_owner 落值；
 *      命中的不溶解路径精确跳过（不建、不占预算）；
 *   5) 日志：`[vfs] initramfs dissolved: files=... dirs=... skipped=...
 *      bytes=...`。
 *
 * 安全边界：目录遍历为显式栈（深度上限 kMaxDissolveDepth），路径缓冲
 * 按 VFS_PATH_MAX 上限守卫，名字按 TMPFS_MAX_NAME_LEN 上限守卫；超限返回
 * -ENAMETOOLONG 而不是栈溢出/越界。所有失败路径立刻返回负 -errno 并打印
 * 具体原因；调用方（kernel_start）fail-closed 直接 halt，半棵树不会被任何
 * 运行期消费者观察到。
 *
 * 不涉及锁改动：只通过 VFS 语义层（vfs_mkdir/vfs_open/vfs_write/
 * vfs_set_owner）访问 tmpfs，内部锁序沿用既有纪律。
 *
 * B4：同文件末尾的 initramfs_release() 在溶解成功后归还原始镜像物理页
 * （按 Phase 2.5 登记口径计算页对齐区间，经 FreePagesAllocator::free_range
 * 归还 BCB + 同步页状态账本为 free）。成功后 initramfs movable 资产静态条目
 * 变为 boot-only / dangling after B4 release，运行期不得再读。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/initramfs_dissolve.h"

#include <new>

#include "init/initramfs_lookup.h"       /* initramfs_validate / last_error / v2 view */
#include "initramfs/fs_format_v2.h"      /* inode/dentry v1 布局 */
#include "boot/asset_view.h"             /* asset_find / asset_view_entry */
#include "abi/asset_names.h"             /* asset_names::initramfs */
#include "abi/boot.h"                    /* movable_file_entry_t */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "memory/FreePagesAllocator.h"   /* B4：FreePagesAllocator::free_range */
#include "memory/page_frame_state_mgr.h" /* B4：释放前页状态核对 */
#include "vfs/view.h"                    /* vfs_view_t */
#include "vfs/open.h"                    /* vfs_open/vfs_mkdir/vfs_write/vfs_set_owner */
#include "vfs/file.h"                    /* file_t / vfs_file_put */
#include "vfs/path.h"                    /* VFS_PATH_MAX */
#include "fs/tmpfs/tmpfs.h"              /* TMPFS_MAX_NAME_LEN / TMPFS_PAGE_SIZE */
#include "vfs/kshell_view.h"             /* vfs_kshell_view_limits */
#include "abi/usercall_abi.h"            /* O_* / E*_V / S_IF* */
#include "log/init_printk.h"             /* init_printk：boot 期环+UART(随 log.uart) */

namespace {

/* 显式栈深度上限：足够覆盖真实 initramfs（深度 ~3），同时把栈帧固定得
 * 很小，绝不随镜像里的畸形深树无限递归。 */
constexpr uint32_t kMaxDissolveDepth = 128;

/* 单次写入上限：避免把超大 len 直接交给 vfs_write 的 int64_t 返回口径，
 * 也便于短写循环推进偏移。 */
constexpr uint64_t kWriteChunk = 64u * 1024u;

struct dissolve_stats {
    uint64_t files;
    uint64_t dirs;
    uint64_t skipped;
    uint64_t bytes;
    uint64_t data_pages;
};

struct walk_frame {
    uint64_t inode_index;
    uint64_t next_child;
    uint32_t path_len;
};

/* 饱和加：溢出返回 false（调用方按 -EOVERFLOW 失败）。 */
bool add_sat_u64(uint64_t a, uint64_t b, uint64_t* out)
{
    if (b > ~static_cast<uint64_t>(0) - a) return false;
    *out = a + b;
    return true;
}

/* 名字长度：v2 校验已保证 NUL 在 name 段内且 <=255；这里仍按 tmpfs 上限
 * 守卫，返回 false 表示超限/空名（调用方按 -ENAMETOOLONG 失败）。 */
bool name_len_checked(const char* name, uint32_t* out_len)
{
    uint32_t len = 0;
    while (name[len] != '\0') {
        if (len >= TMPFS_MAX_NAME_LEN) return false;
        ++len;
    }
    if (len == 0) return false;
    *out_len = len;
    return true;
}

/* 在 path[0..parent_len) 的父目录路径后拼上 "/name"（父路径为 "/" 时直接
 * 拼 "name" 不重复斜杠），结果写入 path。返回 false = 超过 VFS_PATH_MAX。 */
bool build_child_path(char* path, uint32_t parent_len, const char* name,
                      uint32_t name_len, uint32_t* out_len)
{
    uint32_t pos = parent_len;
    const bool parent_is_root = (parent_len == 1 && path[0] == '/');

    if (!parent_is_root) {
        if (pos + 1 >= VFS_PATH_MAX) return false;
        path[pos++] = '/';
    }
    if (pos + name_len >= VFS_PATH_MAX) return false;
    for (uint32_t i = 0; i < name_len; ++i) path[pos + i] = name[i];
    pos += name_len;
    path[pos] = '\0';
    *out_len = pos;
    return true;
}

/* 文件内容写入：vfs_write 可能短写；循环到 size 全部写完。空文件不写。
 * 任一步失败返回负 -errno（或 -EIO 表示 0 进展）。 */
int write_file_contents(file_t* f, const uint8_t* data, uint64_t size)
{
    uint64_t done = 0;
    while (done < size) {
        uint64_t chunk = size - done;
        if (chunk > kWriteChunk) chunk = kWriteChunk;
        const int64_t n = vfs_write(f, data + done, chunk);
        if (n < 0) return static_cast<int>(n);
        if (n == 0) return -static_cast<int>(EIO_V);
        done += static_cast<uint64_t>(n);
    }
    return 0;
}

/* meta 落值：uid/gid 非零才走 vfs_set_owner（当前配置恒 0）；mode 由
 * create/mkdir 的 mode 参数直接落进 inode（低 12 位权限）。 */
int apply_owner(vfs_view_t* view, const char* path,
                const initramfs_inode_v1& ino)
{
    if (ino.uid == 0 && ino.gid == 0) return 0;
    return vfs_set_owner(view, nullptr, path, ino.uid, ino.gid);
}

/* 预检统计：与建树遍历同一套路径拼接/深度守卫，但只计数。 */
int scan_tree(const initramfs_v2_view& v2, char* path,
              dissolve_stats* st)
{
    walk_frame frames[kMaxDissolveDepth]{};
    uint32_t depth = 1;
    frames[0].inode_index = 0;
    frames[0].next_child  = 0;
    frames[0].path_len    = 1;
    path[0] = '/';
    path[1] = '\0';

    while (depth > 0) {
        walk_frame& fr = frames[depth - 1];
        const initramfs_inode_v1& dir = v2.inodes[fr.inode_index];
        if (fr.next_child >= dir.child_count) {
            path[fr.path_len] = '\0';
            --depth;
            continue;
        }

        const initramfs_dentry_v1& de =
            v2.dentries[dir.child_first + fr.next_child++];
        const initramfs_inode_v1& ino = v2.inodes[de.inode_index];
        const char* name = initramfs_v2_dentry_name(v2, de);

        uint32_t name_len = 0;
        if (!name_len_checked(name, &name_len)) {
            init_printk("[vfs] initramfs dissolve: invalid/too-long name\n");
            return -static_cast<int>(ENAMETOOLONG_V);
        }

        const uint32_t parent_len = fr.path_len;
        uint32_t child_len = 0;
        if (!build_child_path(path, parent_len, name, name_len, &child_len)) {
            init_printk("[vfs] initramfs dissolve: path exceeds VFS_PATH_MAX\n");
            return -static_cast<int>(ENAMETOOLONG_V);
        }

        if (SPARROW_S_ISDIR(ino.mode)) {
            if (!add_sat_u64(st->dirs, 1, &st->dirs)) {
                init_printk("[vfs] initramfs dissolve: dir count overflow\n");
                return -static_cast<int>(EOVERFLOW_V);
            }
            if (depth >= kMaxDissolveDepth) {
                init_printk("[vfs] initramfs dissolve: tree depth exceeds %u\n",
                       static_cast<unsigned>(kMaxDissolveDepth));
                return -static_cast<int>(ENAMETOOLONG_V);
            }
            frames[depth].inode_index = de.inode_index;
            frames[depth].next_child  = 0;
            frames[depth].path_len    = child_len;
            ++depth;
            continue;
        }

        /* REG：命中硬编码不溶解名单 → 不创建、不计预算。 */
        if (initramfs_path_is_no_dissolve(path)) {
            ++st->skipped;
            path[parent_len] = '\0';
            continue;
        }

        const uint64_t pages =
            (ino.size + TMPFS_PAGE_SIZE - 1) / TMPFS_PAGE_SIZE;
        if (!add_sat_u64(st->files, 1, &st->files) ||
            !add_sat_u64(st->bytes, ino.size, &st->bytes) ||
            !add_sat_u64(st->data_pages, pages, &st->data_pages)) {
            init_printk("[vfs] initramfs dissolve: file/page count overflow\n");
            return -static_cast<int>(EOVERFLOW_V);
        }
        path[parent_len] = '\0';
    }
    return 0;
}

/* 建树：与 scan_tree 同序遍历；按镜像 inode 建目录 / 文件。 */
int create_tree(vfs_view_t* view, const initramfs_v2_view& v2, char* path,
                dissolve_stats* st)
{
    walk_frame frames[kMaxDissolveDepth]{};
    uint32_t depth = 1;
    frames[0].inode_index = 0;
    frames[0].next_child  = 0;
    frames[0].path_len    = 1;
    path[0] = '/';
    path[1] = '\0';

    while (depth > 0) {
        walk_frame& fr = frames[depth - 1];
        const initramfs_inode_v1& dir = v2.inodes[fr.inode_index];
        if (fr.next_child >= dir.child_count) {
            path[fr.path_len] = '\0';
            --depth;
            continue;
        }

        const initramfs_dentry_v1& de =
            v2.dentries[dir.child_first + fr.next_child++];
        const initramfs_inode_v1& ino = v2.inodes[de.inode_index];
        const char* name = initramfs_v2_dentry_name(v2, de);

        uint32_t name_len = 0;
        if (!name_len_checked(name, &name_len)) {
            init_printk("[vfs] initramfs dissolve: invalid/too-long name\n");
            return -static_cast<int>(ENAMETOOLONG_V);
        }
        const uint32_t parent_len = fr.path_len;
        uint32_t child_len = 0;
        if (!build_child_path(path, parent_len, name, name_len, &child_len)) {
            init_printk("[vfs] initramfs dissolve: path exceeds VFS_PATH_MAX\n");
            return -static_cast<int>(ENAMETOOLONG_V);
        }

        const uint32_t perm = ino.mode & INITRAMFS_V1_PERM_MASK;

        if (SPARROW_S_ISDIR(ino.mode)) {
            int rc = vfs_mkdir(view, nullptr, path, perm);
            if (rc != 0) {
                init_printk("[vfs] initramfs dissolve: mkdir %s failed rc=%d\n",
                       path, rc);
                return rc;
            }
            rc = apply_owner(view, path, ino);
            if (rc != 0) {
                init_printk("[vfs] initramfs dissolve: chown %s failed rc=%d\n",
                       path, rc);
                return rc;
            }
            if (!add_sat_u64(st->dirs, 1, &st->dirs)) {
                init_printk("[vfs] initramfs dissolve: dir count overflow\n");
                return -static_cast<int>(EOVERFLOW_V);
            }
            if (depth >= kMaxDissolveDepth) {
                init_printk("[vfs] initramfs dissolve: tree depth exceeds %u\n",
                       static_cast<unsigned>(kMaxDissolveDepth));
                return -static_cast<int>(ENAMETOOLONG_V);
            }
            frames[depth].inode_index = de.inode_index;
            frames[depth].next_child  = 0;
            frames[depth].path_len    = child_len;
            ++depth;
            continue;
        }

        if (initramfs_path_is_no_dissolve(path)) {
            ++st->skipped;
            path[parent_len] = '\0';
            continue;
        }

        file_t* f = nullptr;
        int rc = vfs_open(view, nullptr, path,
                          O_WRONLY | O_CREAT | O_TRUNC, perm, &f);
        if (rc != 0) {
            init_printk("[vfs] initramfs dissolve: create %s failed rc=%d\n",
                   path, rc);
            return rc;
        }
        rc = apply_owner(view, path, ino);
        if (rc != 0) {
            vfs_file_put(f);
            init_printk("[vfs] initramfs dissolve: chown %s failed rc=%d\n",
                   path, rc);
            return rc;
        }

        const uint8_t* data = v2.image_base + ino.data_off;
        rc = write_file_contents(f, data, ino.size);
        vfs_file_put(f);
        if (rc != 0) {
            init_printk("[vfs] initramfs dissolve: write %s (%llu bytes) failed rc=%d\n",
                   path, static_cast<unsigned long long>(ino.size), rc);
            return rc;
        }

        if (!add_sat_u64(st->files, 1, &st->files) ||
            !add_sat_u64(st->bytes, ino.size, &st->bytes)) {
            init_printk("[vfs] initramfs dissolve: file/byte count overflow\n");
            return -static_cast<int>(EOVERFLOW_V);
        }
        path[parent_len] = '\0';
    }
    return 0;
}

}  // namespace

int initramfs_dissolve(vfs_view_t* view)
{
    if (view == nullptr || view->root == nullptr) {
        init_printk("[vfs] initramfs dissolve: view/root is null\n");
        return -static_cast<int>(EINVAL_V);
    }

    /* 1) 读 movable 资产：base_ppn / 真实 file_size（非页对齐） */
    const asset_view_entry* e = asset_find(asset_names::initramfs);
    if (e == nullptr || e->data == nullptr ||
        e->kind != ASSET_KIND_MOVABLE_FILE ||
        e->desc_size != sizeof(movable_file_entry_t)) {
        init_printk("[vfs] initramfs dissolve: initramfs asset missing/invalid\n");
        return -static_cast<int>(EINVAL_V);
    }
    const movable_file_entry_t file =
        *static_cast<const movable_file_entry_t*>(e->data);
    if (file.base_ppn == 0 ||
        file.base_ppn > (~static_cast<uint64_t>(0) >> 12)) {
        init_printk("[vfs] initramfs dissolve: invalid base_ppn=0x%llx\n",
               static_cast<unsigned long long>(file.base_ppn));
        return -static_cast<int>(EINVAL_V);
    }
    if (file.size < sizeof(initramfs_header_v1)) {
        init_printk("[vfs] initramfs dissolve: image size %llu too small\n",
               static_cast<unsigned long long>(file.size));
        return -static_cast<int>(EINVAL_V);
    }

    const uint64_t base_pa = file.base_ppn << 12;
    const uint8_t* img =
        reinterpret_cast<const uint8_t*>(PHYACC_VA(base_pa));

    /* 2) 入口重新全量校验，只接受 V2（不跳过非法结构检查） */
    initramfs_format_t fmt = INITRAMFS_FMT_V0;
    initramfs_v2_view v2{};
    if (!initramfs_validate(img, file.size, &fmt, &v2)) {
        init_printk("[vfs] initramfs dissolve: validate failed: %s\n",
               initramfs_last_error());
        return -static_cast<int>(EINVAL_V);
    }
    if (fmt != INITRAMFS_FMT_V2 || v2.header == nullptr ||
        v2.inodes == nullptr || v2.dentries == nullptr ||
        v2.image_base != img || v2.loaded_bytes != file.size) {
        init_printk("[vfs] initramfs dissolve: validate rejected non-v2 image\n");
        return -static_cast<int>(EINVAL_V);
    }

    /* 根 inode 元数据与 tmpfs 固定根（DIR|0755, uid=0, gid=0）对齐检查：
     * 不一致只记日志，不失败（根由 mount_tmpfs 建好，无法改其创建参数）。 */
    const initramfs_inode_v1& root_ino = v2.inodes[0];
    const uint32_t root_perm = root_ino.mode & INITRAMFS_V1_PERM_MASK;
    if (root_perm != 0755u || root_ino.uid != 0 || root_ino.gid != 0) {
        init_printk("[vfs] initramfs dissolve: root image mode=%04o uid=%u gid=%u "
                "differs from tmpfs root 0755 0:0 (kept tmpfs root)\n",
                static_cast<unsigned>(root_perm),
                static_cast<unsigned>(root_ino.uid),
                static_cast<unsigned>(root_ino.gid));
    }

    /* 3) 预算预检（建任何节点之前）：路径缓冲一次分配（VFS_PATH_MAX）。 */
    uint64_t max_pages = 0;
    uint64_t max_inodes = 0;
    if (!vfs_kshell_view_limits(&max_pages, &max_inodes)) {
        init_printk("[vfs] initramfs dissolve: kshell_view limits unavailable\n");
        return -static_cast<int>(EINVAL_V);
    }

    char* path = new char[VFS_PATH_MAX];
    if (path == nullptr) {
        init_printk("[vfs] initramfs dissolve: path buffer alloc failed\n");
        return -static_cast<int>(ENOMEM_V);
    }

    dissolve_stats plan{};
    int rc = scan_tree(v2, path, &plan);
    if (rc != 0) {
        delete[] path;
        return rc;
    }

    /* inode 需求：已有根 1 + 新目录 + 新文件 + 3 个 stdio 文件安全余量
     * （stdio 在溶解后创建：/stdin.txt /stdout.txt /stderr.txt）。
     * 数据页：仅非跳过文件 ceil(size/4096)；stdio 是空文件，占 0 页。 */
    uint64_t need_inodes = 1;
    if (!add_sat_u64(need_inodes, plan.dirs, &need_inodes) ||
        !add_sat_u64(need_inodes, plan.files, &need_inodes) ||
        !add_sat_u64(need_inodes, 3, &need_inodes)) {
        init_printk("[vfs] initramfs dissolve: budget overflow\n");
        delete[] path;
        return -static_cast<int>(EOVERFLOW_V);
    }
    if (need_inodes > max_inodes || plan.data_pages > max_pages) {
        init_printk("[vfs] initramfs dissolve: budget insufficient "
               "inodes_need=%llu inodes_limit=%llu "
               "pages_need=%llu pages_limit=%llu\n",
               static_cast<unsigned long long>(need_inodes),
               static_cast<unsigned long long>(max_inodes),
               static_cast<unsigned long long>(plan.data_pages),
               static_cast<unsigned long long>(max_pages));
        delete[] path;
        return -static_cast<int>(ENOSPC_V);
    }

    /* 4) 建树（同一套遍历；失败立即返回负 -errno，由调用方 halt） */
    dissolve_stats done{};
    rc = create_tree(view, v2, path, &done);
    delete[] path;
    if (rc != 0) return rc;

    /* 5) 成功日志（含预算读数，方便串口/环验证） */
    init_printk("[vfs] initramfs dissolved: files=%llu dirs=%llu skipped=%llu "
              "bytes=%llu (inodes=%llu/%llu pages=%llu/%llu)\n",
              static_cast<unsigned long long>(done.files),
              static_cast<unsigned long long>(done.dirs),
              static_cast<unsigned long long>(done.skipped),
              static_cast<unsigned long long>(done.bytes),
              static_cast<unsigned long long>(need_inodes),
              static_cast<unsigned long long>(max_inodes),
              static_cast<unsigned long long>(plan.data_pages),
              static_cast<unsigned long long>(max_pages));
    return 0;
}

/* ── B4：归还原始 initramfs 页 ────────────────────────────────────────────
 * 释放范围必须与 init Phase 2.5 initramfs_mark_used() 登记口径一致：
 *   base_pa   = asset.base_ppn << 12（页对齐）
 *   ramfs_size= align_up(asset.size, 4096)          // 真实 file_size 向上取整
 *   ramfs_lo  = align_down(base_pa, 4096)
 *   ramfs_hi  = align_up(base_pa + ramfs_size, 4096)
 * 不能用真实 file_size 直接算释放长度；不能只 state_set(free)（BCB 会分叉）。
 * 失败返回负 -errno 并打印具体 base/len/期望/实际与原因，由调用方 fail-closed。
 * 成功后 initramfs movable 资产静态条目仍留在 asset view，但其所指物理页
 * 已归还 = dangling after B4 release，任何后续读取都是 use-after-free。 */
int initramfs_release()
{
    const asset_view_entry* e = asset_find(asset_names::initramfs);
    if (e == nullptr || e->data == nullptr ||
        e->kind != ASSET_KIND_MOVABLE_FILE ||
        e->desc_size != sizeof(movable_file_entry_t)) {
        init_printk("[vfs] initramfs release failed: movable asset missing/invalid\n");
        return -static_cast<int>(EINVAL_V);
    }
    const movable_file_entry_t file =
        *static_cast<const movable_file_entry_t*>(e->data);
    if (file.base_ppn == 0 ||
        file.base_ppn > (~static_cast<uint64_t>(0) >> 12)) {
        init_printk("[vfs] initramfs release failed: invalid base_ppn=0x%llx\n",
                    static_cast<unsigned long long>(file.base_ppn));
        return -static_cast<int>(EINVAL_V);
    }
    if (file.size == 0) {
        init_printk("[vfs] initramfs release failed: empty asset size\n");
        return -static_cast<int>(EINVAL_V);
    }

    constexpr uint64_t kPage = 4096;
    if (file.size > ~static_cast<uint64_t>(0) - (kPage - 1)) {
        init_printk("[vfs] initramfs release failed: size overflow size=0x%llx\n",
                    static_cast<unsigned long long>(file.size));
        return -static_cast<int>(EOVERFLOW_V);
    }
    const uint64_t base_pa = file.base_ppn << 12;
    const uint64_t ramfs_size = (file.size + (kPage - 1)) & ~(kPage - 1);
    if (base_pa > ~static_cast<uint64_t>(0) - ramfs_size) {
        init_printk("[vfs] initramfs release failed: end address overflow "
                    "base=0x%llx ramfs_size=0x%llx\n",
                    static_cast<unsigned long long>(base_pa),
                    static_cast<unsigned long long>(ramfs_size));
        return -static_cast<int>(EOVERFLOW_V);
    }
    const uint64_t img_end = base_pa + ramfs_size;
    if (img_end > ~static_cast<uint64_t>(0) - (kPage - 1)) {
        init_printk("[vfs] initramfs release failed: align_up overflow\n");
        return -static_cast<int>(EOVERFLOW_V);
    }
    const uint64_t ramfs_lo = base_pa & ~(kPage - 1);
    const uint64_t ramfs_hi = (img_end + (kPage - 1)) & ~(kPage - 1);
    if (ramfs_hi <= ramfs_lo) {
        init_printk("[vfs] initramfs release failed: empty page range\n");
        return -static_cast<int>(EINVAL_V);
    }
    const uint64_t len = ramfs_hi - ramfs_lo;
    const uint64_t pages = len >> 12;

    /* 释放前核对账本：initramfs 页必须在 Phase 2.5 登记为 kernel_file_property
     * 且此后未被其他路径改写。不符则打印具体期望/实际与首处不符页，不静默泄漏。 */
    if (!page_frame_state_mgr::kind_check(
            ramfs_lo, pages, page_state_t::kernel_file_property)) {
        phyaddr_t bad_pa = ramfs_lo;
        uint32_t actual = 0xFFFFFFFFu;
        bool query_ok = true;
        for (uint64_t p = 0; p < pages; ++p) {
            page_state_t st{};
            const uint64_t pa = ramfs_lo + (p << 12);
            if (page_frame_state_mgr::state_query(pa, &st) != 0) {
                bad_pa = pa; query_ok = false; break;
            }
            if (st != page_state_t::kernel_file_property) {
                bad_pa = pa; actual = static_cast<uint32_t>(st); break;
            }
        }
        init_printk("[vfs] initramfs release failed: page state mismatch "
                    "base=0x%llx len=0x%llx pages=%llu expected=%u actual=%u "
                    "at_pa=0x%llx%s\n",
                    static_cast<unsigned long long>(ramfs_lo),
                    static_cast<unsigned long long>(len),
                    static_cast<unsigned long long>(pages),
                    static_cast<unsigned>(page_state_t::kernel_file_property),
                    static_cast<unsigned>(actual),
                    static_cast<unsigned long long>(bad_pa),
                    query_ok ? "" : " (state_query failed)");
        return -static_cast<int>(EIO_V);
    }

    const uint64_t free_pages_before =
        FreePagesAllocator::get_free_bytes() >> 12;
    const KURD_t fk = FreePagesAllocator::free_range(
        ramfs_lo, len, page_state_t::kernel_file_property);
    if (error_kurd(fk)) {
        init_printk("[vfs] initramfs release failed: base=0x%llx len=0x%llx "
                    "pages=%llu kurd=0x%llx\n",
                    static_cast<unsigned long long>(ramfs_lo),
                    static_cast<unsigned long long>(len),
                    static_cast<unsigned long long>(pages),
                    static_cast<unsigned long long>(kurd_get_raw(fk)));
        return -static_cast<int>(EIO_V);
    }
    const uint64_t free_pages_after =
        FreePagesAllocator::get_free_bytes() >> 12;
    if (free_pages_after < free_pages_before ||
        free_pages_after - free_pages_before != pages) {
        init_printk("[vfs] initramfs release failed: free_pages mismatch "
                    "base=0x%llx pages=%llu free_pages=%llu->%llu "
                    "(delta=%llu expected=%llu)\n",
                    static_cast<unsigned long long>(ramfs_lo),
                    static_cast<unsigned long long>(pages),
                    static_cast<unsigned long long>(free_pages_before),
                    static_cast<unsigned long long>(free_pages_after),
                    static_cast<unsigned long long>(
                        free_pages_after >= free_pages_before
                            ? free_pages_after - free_pages_before : 0),
                    static_cast<unsigned long long>(pages));
        return -static_cast<int>(EIO_V);
    }

    init_printk("[vfs] initramfs released: pa=0x%llx pages=%llu bytes=%llu "
                "free_pages=%llu->%llu\n",
                static_cast<unsigned long long>(ramfs_lo),
                static_cast<unsigned long long>(pages),
                static_cast<unsigned long long>(len),
                static_cast<unsigned long long>(free_pages_before),
                static_cast<unsigned long long>(free_pages_after));
    return 0;
}
