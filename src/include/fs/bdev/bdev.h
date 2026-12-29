#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * fs/bdev/bdev.h — VFS 全局块设备表 + 共享 bdev inode（0.2.2.5 S2）
 *
 * 契约来源：Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md
 *   §0.1 D0-3/D0-4/D0-5、§1.2、§2.1/§2.1.1/§2.2/§2.3/§2.5、§3.1/§3.2/§3.3。
 *
 * 本切片（S2）只提供「bdev 宿主 / 宿主 ops / file_ops / 注册表 / 宿主单测」：
 *   · 不接 syscall、不改 vfs_open、不改 VFS syscall 分发（S3 负责）；
 *   · 0.2.2.5 只做整盘 bdev 静态登记（NVMe 生命周期与 GPT 分区节点由 S4）；
 *   · 完整设备注册表 / 发现 / 命名 / 生命周期归属留待 0.2.7。
 *
 * 核心口径：
 *   1) 全局 bdev 表用侵入链 bdev_entry_t（堆分配、注册后地址固定，不放入可
 *      扩容数组）；条目内嵌整盘 kblk::block_device whole 值窗口（值类型不
 *      嵌链节点）。表锁 g_bdev_table_lock 为短 IF=0 自旋锁（leaf），保护表链
 *      + 导出 gendisk 链 + bdevfs sb 发布，**绝不与 host.lock 嵌套**。
 *   2) dev_t 采用 Linux 32-bit new_encode_dev/new_decode_dev 拆位：
 *      major 固定为 BDEV_MAJOR = 259（Linux 动态块 major，0.2.2.5 冻结）；
 *      minor 在 bdev_register 时单调分配并冻结进 entry（只增不回收，回收/
 *      分区 minor 规划留 0.2.7）。绝不用链位置/下标/entry 指针编码。
 *      st_rdev / mknod dev / 节点 i_rdev / fstat.st_rdev 共用同一编码。
 *   3) bdev inode 复用 inode_t（host 在偏移 0，host.klass = CONTENT_BLOCK），
 *      由伪 bdevfs superblock 拥有（不挂用户 view/路径解析），提供稳定 s_dev
 *      与 destroy_inode 回调宿主；表持一个引用 + i_nlink=1。
 *   4) LBS 校验：limits.logical_block_size 必须 <=4096 且 4096 % lbs == 0
 *      （512/1024/2048/4096）；否则 bdev_register 失败返回 -EOPNOTSUPP，
 *      不静默按 4K 混用。
 *   5) pin/unpin：注册时保存最小回调（可空安全）；bdev inode 创建（register）
 *      时调用 pin，inode 销毁（unregister 触发的 destroy_inode）时 unpin。
 *      不做通用设备所有权模型。
 *   6) file_ops.ioctl 白名单仅 BLKSSZGET（_IO(0x12,104) → int lbs）与
 *      BLKGETSIZE64（_IOR(0x12,114,size_t) → uint64 capacity_bytes）；其它
 *      cmd（含旧 BLKGETSIZE/BLKPBSZGET/BLKRRPART/NVMe passthrough）一律
 *      -ENOTTY（D0-3）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "block_device.hpp"             /* kblk::gendisk / block_device */
#include "lib/Ktemplats.h"              /* ListIntrusive / Node */
#include "util/lock.h"                  /* spinlock_cpp_t */
#include "vfs/inode.h"                  /* inode_t / inode_ops / file_ops */
#include "vfs/vfs_types.h"

/* 全局 bdev 表锁（定义在 bdev_registry.cpp）。短 IF=0 叶锁，保护表链/导出链/
 * 伪 bdevfs sb 发布指针以及 bdev_entry_t 的 swap_storage/swapoff_busy；临界区
 * 不调 kblk/不分配/不取 window_lock/host.lock，见 Docs/LockDiscipline.md。 */
class swap_storage_t;
extern spinlock_cpp_t g_bdev_table_lock;

/* ── dev_t 编码（Linux 32-bit new_encode_dev 风格，0.2.2.5 冻结）──
 *   encode: (minor & 0xff) | ((major & 0xfff) << 8) | ((minor & 0xfff00) << 12)
 *   decode: major = (dev >> 8) & 0xfff
 *           minor = (dev & 0xff) | ((dev >> 12) & 0xfff00)
 * 259 = Linux 常用动态块 major（BLOCK_EXT_MAJOR），0.2.2.5 作为唯一 BDEV_MAJOR。 */
inline constexpr uint32_t BDEV_MAJOR      = 259u;
inline constexpr uint32_t BDEV_MINOR_BITS = 20u;
inline constexpr uint32_t BDEV_MINOR_MASK = (1u << BDEV_MINOR_BITS) - 1u; /* 0xfffff */

inline constexpr uint32_t bdev_encode_dev(uint32_t major, uint32_t minor)
{
    return ((minor & 0xffu) |
            ((major & 0xfffu) << 8) |
            (((minor & BDEV_MINOR_MASK) & ~0xffu) << 12));
}
inline constexpr uint32_t bdev_decode_major(uint32_t dev)
{
    return (dev >> 8) & 0xfffu;
}
inline constexpr uint32_t bdev_decode_minor(uint32_t dev)
{
    return ((dev & 0xffu) | ((dev >> 12) & 0xfff00u)) & BDEV_MINOR_MASK;
}
inline constexpr uint32_t bdev_make_rdev(uint32_t minor)
{
    return bdev_encode_dev(BDEV_MAJOR, minor);
}

/* ── ioctl cmd 常量（Linux x86_64 值，0.2.2.5 冻结）── */
inline constexpr uint32_t BDEV_IOCTL_BLKSSZGET =
    (0x12u << 8) | 104u; /* _IO(0x12,104) = 0x1268 */
inline constexpr uint32_t BDEV_IOCTL_BLKGETSIZE64 =
    (2u << 30) | (8u << 16) | (0x12u << 8) | 114u; /* 0x80081272 */

inline constexpr uint32_t BDEV_NAME_MAX = 64u;
inline constexpr uint32_t BDEV_INODE_DEFAULT_PERM = 0660u;

/* ── 最小 pin/unpin 回调（注册时保存；可全空）──
 * pin 返回 false 表示当前不能钉住（如控制器 offline）→ bdev_register 失败
 * 且不留下表项/不调用 unpin；成功注册后 bdev inode 销毁时恰好 unpin 一次。 */
using bdev_pin_fn_t   = bool (*)(void* ctx);
using bdev_unpin_fn_t = void (*)(void* ctx);

struct bdev_pin_ops {
    bdev_pin_fn_t   pin   = nullptr;
    bdev_unpin_fn_t unpin = nullptr;
    void*           ctx   = nullptr;
};

struct bdev_entry_t;

/* ── bdev 表条目（地址注册后固定，堆分配，不搬移）── */
struct bdev_entry_t {
    Ktemplats::ListIntrusiveNode all_link{}; /* 全局 bdev 表侵入链节点 */
    uint32_t rdev = 0;                       /* 注册时冻结的 dev_t 编码 */
    uint32_t minor = 0;                      /* 单调分配的 minor（冻结） */
    uint32_t lbs = 0;                        /* logical_block_size（已校验） */
    uint32_t _pad = 0;
    uint64_t capacity_bytes = 0;             /* capacity_lbas * lbs */
    kblk::gendisk* disk = nullptr;
    kblk::block_device whole{};              /* 整盘窗口（值类型；不嵌链节点） */
    inode_t* bdev_inode = nullptr;           /* 共享 bdev inode（表持一个引用） */
    bdev_pin_ops pin_ops{};                  /* 最小 pin/unpin 回调 */
    bool pinned = false;                     /* pin 回调已成功调用、待 unpin */
    bool unregistering = false;              /* 摘链中标记（lookup 跳过） */
    bool swapoff_busy = false;               /* swapoff 进行中认领（g_bdev_table_lock 保护） */
    char name[BDEV_NAME_MAX] = {};           /* 稳定名字存储（whole.name_ 指向此） */
    /* 0.2.3 swapoff：本窗口当前启用的 swap 实例（bdev 回调拥有；成功 swapoff
     * 后清空并 delete）。指针读写只在 g_bdev_table_lock 短临界区内（不得持该
     * 锁调 engine/I/O/睡眠）；bdev_unregister busy 判据包含它。 */
    swap_storage_t* swap_storage = nullptr;
};

struct bdev_list_hooks {
    static Ktemplats::ListIntrusiveNode& node(bdev_entry_t& e) { return e.all_link; }
    static bdev_entry_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<bdev_entry_t*>(
            reinterpret_cast<char*>(&x) - offsetof(bdev_entry_t, all_link));
    }
};

/* ── bdev inode 容器：inode_t 在偏移 0，私有字段仅反指 entry ── */
struct bdev_inode_t {
    inode_t inode;              /* ⚠️ 偏移 0（content_host_t 也在 inode 偏移 0） */
    bdev_entry_t* entry = nullptr;
};

static_assert(offsetof(bdev_inode_t, inode) == 0,
              "bdev_inode_t 必须以 inode_t 为首成员（偏移 0）");
static_assert(offsetof(inode_t, host) == 0,
              "content_host_t 必须是 inode_t 的首成员");

inline bdev_inode_t* bdev_i(inode_t* ino)
{
    return reinterpret_cast<bdev_inode_t*>(ino);
}
inline const bdev_inode_t* bdev_i(const inode_t* ino)
{
    return reinterpret_cast<const bdev_inode_t*>(ino);
}

/* ── 最小只读观测计数器（B-H12；S4 kshell bdevstat 读取）── */
struct bdev_stats_t {
    uint64_t registered_devices = 0;  /* 当前表内条目数（查询快照） */
    uint64_t dirty_chunks = 0;        /* 当前所有 bdev host 树 kDirty chunk 数 */
    uint64_t load_requests = 0;       /* bdev chunk_load_or_found 有效请求数 */
    uint64_t cache_hits = 0;          /* 快路径 resident 命中数 */
    uint64_t cache_misses = 0;        /* 成功填充并插入的新页数（miss） */
    uint64_t readpage_requests = 0;   /* 实际发起 kblk readpage 次数 */
    uint64_t readpage_failures = 0;   /* kblk readpage 失败次数 */
    uint64_t writeback_attempts = 0;  /* ops->sync 调用次数（含失败） */
    uint64_t writeback_pages = 0;     /* 成功写回的 4K 页数 */
    uint64_t writeback_bytes = 0;     /* 成功写回的字节数（按实际 LBA 覆盖） */
    uint64_t writeback_failures = 0;  /* ops->sync 失败次数 */
    uint64_t fsync_calls = 0;         /* bdev fsync 回调次数 */
    uint64_t release_calls = 0;       /* bdev release 回调次数 */
    uint64_t msync_calls = 0;         /* S3 接 msync 时调用 bdev_stats_note_msync() */
    uint64_t evict_attempts = 0;      /* bdev evict 回调有效调用次数 */
    uint64_t evict_failures = 0;      /* bdev evict 失败次数 */
};

/* ── 注册表 API ── */
/* 注册整盘 bdev：校验 disk/name/LBS/capacity，分配并冻结 minor/rdev，
 * 创建伪 bdevfs 共享 bdev inode（并调用 pin 回调），成功后把 entry 挂表、
 * 把 disk 挂导出 gendisk 链，*out_rdev（若非空）= rdev（失败时清 0）。
 * 返回：
 *   0          成功
 *   -EINVAL    disk/name 为空、name 越界、容量 0 或窗口越界/乘法溢出
 *   -EOPNOTSUPP LBS 不支持（非 512/1024/2048/4096）或窗口打开失败
 *   -EEXIST    同一 gendisk 的同一窗口已登记
 *   -ENOSPC    minor 分配耗尽（不可通过重试恢复）
 *   -ENOMEM    对象/inode 分配或发布失败
 *   -EBUSY     pin 回调拒绝（控制器 offline 等）；retryable，可稍后再试
 *   -EIO       并发登记竞态或入链失败
 * 失败副作用：无（不留下任何表项/链节点/inode/pin）。 */
int bdev_register(kblk::gendisk* disk, const char* name,
                  const bdev_pin_ops* pin_ops, uint32_t* out_rdev);
int bdev_register(kblk::gendisk* disk, const char* name, uint32_t* out_rdev);
inline int bdev_register(kblk::gendisk* disk, const char* name,
                         bdev_pin_fn_t pin_fn, bdev_unpin_fn_t unpin_fn,
                         void* pin_ctx, uint32_t* out_rdev)
{
    bdev_pin_ops ops{};
    ops.pin = pin_fn;
    ops.unpin = unpin_fn;
    ops.ctx = pin_ctx;
    return bdev_register(disk, name, &ops, out_rdev);
}

/* 分区/窗口 bdev 注册（0.2.2.5 S4 最小扩展）：
 * 在已有 kblk::gendisk 坐标系上开 [start_lba, start_lba+nr_lbas) 窗口，
 * 建独立 bdev_entry_t（独立 rdev/minor、内嵌窗口、name 稳定存储）。
 * pin_ops 与整盘注册同语义（每个 entry 各 pin/unpin 一次）；LBS 仍从
 * disk->get_limits().logical_block_size 取并做 <=4096 && 4096 % lbs == 0
 * 校验；capacity_bytes = nr_lbas * lbs。同一 disk 可同时挂整盘与多个分区
 * entry（同一窗口/完整整盘重复注册 → -EEXIST，见 bdev_register 契约）；
 * 导出 gendisk 链每个 disk 只出现一次。
 * 返回：同 bdev_register（0 / -EINVAL / -EOPNOTSUPP / -EEXIST / -ENOSPC /
 * -ENOMEM / -EBUSY / -EIO；失败无任何残留、*out_rdev 清 0）。 */
int bdev_register_window(kblk::gendisk* disk, uint64_t start_lba,
                         uint64_t nr_lbas, const char* name,
                         const bdev_pin_ops* pin_ops, uint32_t* out_rdev);
int bdev_register_window(kblk::gendisk* disk, uint64_t start_lba,
                         uint64_t nr_lbas, const char* name,
                         uint32_t* out_rdev);
inline int bdev_register_window(kblk::gendisk* disk, uint64_t start_lba,
                                uint64_t nr_lbas, const char* name,
                                bdev_pin_fn_t pin_fn,
                                bdev_unpin_fn_t unpin_fn,
                                void* pin_ctx, uint32_t* out_rdev)
{
    bdev_pin_ops ops{};
    ops.pin = pin_fn;
    ops.unpin = unpin_fn;
    ops.ctx = pin_ctx;
    return bdev_register_window(disk, start_lba, nr_lbas, name, &ops,
                                out_rdev);
}

/* 注销（测试收尾/设备拆除前最小实现）：
 *   成功 0；未登记 -ENOENT；仍有额外 inode 引用（统一计数 i_count != 1，含
 *   UMMU binding）/ 存在 dirty chunk 时返回 -EBUSY 且不改任何状态。
 * 成功时摘 bdev 表链与导出 gendisk 链（若该 gendisk 无其他表项），释放表持有
 * 的 bdev inode 引用（触发 destroy_inode：回收干净页缓存帧 + unpin + delete），
 * 再释放 entry。 */
int bdev_unregister(uint32_t rdev);

/* 设备拆除前的最小批量摘除（S4 offline/shutdown 用）：把 disk 上当前所有
 * bdev entry 逐个 bdev_unregister；任一 busy（有额外引用/host 绑定/脏页）→
 * 该条保留并返回首个负 errno，已成功的条目不回滚（调用方应按拒绝处理）。
 * 全部成功返回 0。 */
int bdev_unregister_disk(kblk::gendisk* disk);

/* 按 rdev 查表并返回带一个引用的共享 bdev inode（调用者负责 vfs_inode_put）。
 * 未登记/非法 rdev → -ENODEV；参数空 → -EINVAL。 */
int bdev_lookup_inode(uint32_t rdev, inode_t** out);

/* 按 mknod 节点 inode 的 i_rdev 解析到共享 bdev inode 并以 bdev_inode->i_fop
 * 分配 file（S3 vfs_open 调用）。O_TRUNC → -EINVAL；未登记 → -ENODEV；
 * 成功 *out 带一个 file 引用（调用者负责 vfs_file_put/vfs_fd 关闭）。 */
int bdev_open_node(inode_t* node_inode, uint32_t flags, file_t** out);

/* 能力表 / 数据面入口（S3 可直接取用；inode 自身 i_op/i_fop 也指向它们）。 */
const inode_ops* bdev_inode_ops();
const file_ops*  bdev_file_ops();
const content_host_ops* bdev_host_ops();

/* 显式偏移页缓存读/写（fops read/write 与测试共用；同样遵守 §2.5 边界：
 * read 起点 ≥ capacity → 0、跨末尾短读；write 起点 ≥ capacity → -ENOSPC、
 * 跨末尾短写；部分页写为 read-modify-write；写后置 kDirty 不立即回写）。 */
int64_t bdev_read(inode_t* ino, uint64_t off, void* kbuf, uint64_t len);
int64_t bdev_write(inode_t* ino, uint64_t off, const void* kbuf, uint64_t len);

/* 导出 gendisk 链枚举（D0-4）：count 返回当前导出数；snapshot 在表锁内复制
 * 最多 cap 个借用指针（不取引用；调用方按单线程静态登记口径使用）。 */
uint32_t bdev_exported_disk_count();
uint32_t bdev_snapshot_exported_disks(kblk::gendisk** out, uint32_t cap);

/* 只读观测计数器（B-H12）。get 填充快照并即时统计 dirty_chunks；
 * reset 清零操作计数（minor/device 表不重置）；note_msync 供 S3 msync 计数。 */
void bdev_get_stats(bdev_stats_t* out);
void bdev_stats_reset();
void bdev_stats_note_msync();

/* S4 启动夹具：kthread_ymir NORMAL 路径在 nvme_parallel_init_all() 之后调用。
 * 扫描 live NVMe 控制器（READY）→ 每个 NS 整盘 bdev_register（pin/unpin 接
 * 控制器 try_pin_fs/unpin_fs）→ kblk::gpt 解析有效分区 → open_window 注册
 * 独立分区 entry → VFS 建 /dev/nvmexny 与 /dev/nvmexnypz 节点（S_IFBLK|0660）。
 * 无 NVMe/无分区安全 no-op；任何错误只打日志不 PANIC。仅静态建节点。 */
void bdev_create_dev_nodes();
