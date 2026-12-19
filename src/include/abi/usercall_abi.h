#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * abi/usercall_abi.h — SparrowOS usercall ABI 契约（v0.0.0）
 *
 * 这是**内核与用户空间之间唯一的 ABI 头**：
 *   · 内核侧：src/user/syscall.cpp / src/include/user/syscall.h 只从本文件取常量；
 *   · 用户侧：userland/0.0/ 的 runtime 只从本文件取常量；
 *   · 本文件必须保持 freestanding-safe：只依赖 <stdint.h>，不引任何内核头。
 *
 * 任何调用号 / class / errno / mmap 常量 / 结构体布局的变化，都先改本文件，
 * 再同步两端；版本语义见 Docs/SparrowOS_user_call/uabi_versioning_draft.md。
 *
 * 调用号分区与命名（宪法 §9）：
 *   · nr <= 0x1000 为刻意 Linux x86_64 兼容区，常量一律命名 LINUX_NR_<NAME>，
 *     编号必须取 Linux 原值；
 *   · nr > 0x1000 为 SparrowOS 私有新造调用区，常量一律命名 SPARROW_NR_<NAME>。
 *
 * 0.2.2.5（patch 内兼容增补，不动 major）追加：mknod(133)/msync(26)/
 * ioctl(16) 调用号（均 class 1 SHADOW）、S_ISBLK 判定、MAP_NORESERVE、
 * MS_* 与 BLKSSZGET/BLKGETSIZE64 常量；见 uabi_versioning_draft §5.2。
 *
 * 0.2.0 起本文件同时承载 **VFS UABI**：sparrow_stat / sparrow_statfs /
 * sparrow_linux_dirent64 三个字节布局契约，外加 O_* / AT_* / S_IF* / DT_* 常量，
 * 布局与取值一律按 Linux x86_64 锚定（vfs_0_2_0_tmpfs_struct_draft.md §5.2）。
 * 0.2.0.0 只冻结结构体与常量；**调用号在 0.2.0.1 追加**
 * （vfs_0_2_0_wbs_draft.md §0.5 D7 → vfs_0.2.0.1_vfs_usercall.md §3，
 * 六个 nr 见本文件末尾「0.2.0.1 VFS syscall 号」段）。
 *
 * rax 编码（int 227 入口）：
 *     rax[63:0] = 完整调用号 nr（不携带 class 位）
 * 调用类型由本文件末尾的 rodata 调用类型表按 nr 索引绑定（每个 nr 唯一 class）；
 * 表项 uint8_t：bits[1:0]=class、bits[7:2] 保留全 0，未使用槽位填 3（RSVD）。
 * 参数：SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9；返回：rax（非负 / -errno）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

/* ── class 取值（direct_syscall_abi_draft.md §1.1；表项 bits[1:0]）── */
inline constexpr uint64_t SPARROW_SC_FAST   = 0;   // 特权上下文有界快路径
inline constexpr uint64_t SPARROW_SC_SHADOW = 1;   // 特权影子上下文（v0.0.0 暂不切）
inline constexpr uint64_t SPARROW_SC_BLOCK  = 2;   // 直接调度器操作（exit / yield / sleep）
inline constexpr uint64_t SPARROW_SC_RSVD   = 3;   // 保留 → -ENOSYS

/* ── 0.1 write（class 1 SHADOW，见
 *    Docs/SparrowOS_user_call/console_ring_0_1_draft.md）
 *
 * 参数：rdi = fd（1=stdout / 2=stderr），rsi = 用户缓冲 VA，rdx = 字节数。
 * 返回：接受的字节数（可能 < rdx = short write）/ -EBADF / -EFAULT。
 * 编号沿用 Linux x86_64（1）。 */
inline constexpr uint64_t LINUX_NR_WRITE    = 1;  // class 1 SHADOW

/* ── v0.0.0 调用号（已实现；编号沿用 Linux x86_64）── */
inline constexpr uint64_t LINUX_NR_MMAP     = 9;  // class 1 SHADOW
inline constexpr uint64_t LINUX_NR_MPROTECT = 10; // class 1 SHADOW（0.0.2 预留）
inline constexpr uint64_t LINUX_NR_MUNMAP   = 11; // class 1 SHADOW
inline constexpr uint64_t LINUX_NR_BRK      = 12; // class 1 SHADOW（0.0.2 预留）
inline constexpr uint64_t LINUX_NR_NANOSLEEP = 35; // class 2 BLOCK
inline constexpr uint64_t LINUX_NR_EXIT     = 60; // class 2 BLOCK
/* ── 0.1 exit_group（class 2 BLOCK，见 console_ring_0_1_draft.md §8/§16）
 *
 * 单进程 / 单线程模型下与 exit(60) 语义相同：都复用 do_exit。
 * 编号沿用 Linux x86_64（231）；真实 musl 程序用它收尾。 */
inline constexpr uint64_t LINUX_NR_EXIT_GROUP = 231; // class 2 BLOCK

/* ── 0.1 thread_spawn（class 1 SHADOW，nr 0x1020，见
 *    Docs/SparrowOS_user_call/spawn_thread_process_draft.md §2/§3）
 *
 * 参数：rdi = const struct sparrow_thread_ctx*，rsi = flags。
 * 返回：新线程 tid（>0）/ -errno。
 * FPU 不在结构里：新线程首次触碰 FPU 由内核交付「架构复位态」（§4）。 */
inline constexpr uint64_t SPARROW_NR_THREAD_SPAWN = 0x1020; // class 1 SHADOW

inline constexpr uint32_t SPARROW_SPAWN_DETACHED = 0x1u;
/* 0x2 = 入队后立刻启动：内核把新线程挂上目标核 ready_queue 之后，对那颗核补一发
 * 定向 resched IPI，让它从 idle/hlt 或长任务里立刻进调度器。
 * 缺省（0）= 只入队，等目标核下一个调度点认领 —— 与 0.1 之前的行为一致。
 * 与落点正交：线程仍发布到 launch_pid（mask==0 时 CPU0；mask!=0 时掩码内
 * 当前核或最低置位核），本标志只改"是否马上叫醒"。
 * 版本归属：patch 级增补（新 flag，既有语义不变）。 */
inline constexpr uint32_t SPARROW_SPAWN_IMMEDIATE = 0x2u;

/* ── futex 0.1（私有段，见 Docs/SparrowOS_user_call/futex_0_1_draft.md）──
 *
 * futex_wait（class 2 BLOCK，nr 0x1002）：
 *   rdi = uaddr（u64；必须 8 字节对齐）
 *   rsi = expected（u64；锁内与 *uaddr 比较）
 *   rdx = wake_off（相对微秒；0 = 无限阻塞）
 * futex_wake（class 1 SHADOW，nr 0x1003）：
 *   rdi = uaddr，rsi = n（~0ull = 全部）
 */
inline constexpr uint64_t SPARROW_NR_FUTEX_WAIT = 0x1002;  // class 2 BLOCK
inline constexpr uint64_t SPARROW_NR_FUTEX_WAKE = 0x1003;  // class 1 SHADOW

/* 线程创建上下文。字段只追加不改；reserved 必须为 0。
 * rflags 不在 ABI：入口恒为 0x202。
 * fs_base / gs_base：0 合法；非 0 必须在 user canonical 区。
 * clear_child_tid：0 = 无；v1 无 futex 时仅「退出时写 0」，不做唤醒。
 * cpu_mask：创建期 CPU 亲和掩码（位 i = 允许 CPU i；0 = 不限制，不继承
 *           leader 掩码）；高位出 [0, logical_processor_count) → -EINVAL。
 *           追加在末尾（偏移 168），字段只追加不改；reserved 仍必须为 0。 */
struct sparrow_thread_ctx {
    uint64_t rip;
    uint64_t rsp;
    uint64_t fs_base;
    uint64_t gs_base;
    uint64_t clear_child_tid;
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint32_t flags;
    uint32_t reserved;
    uint64_t cpu_mask;
};
static_assert(sizeof(sparrow_thread_ctx) == 22 * sizeof(uint64_t),
              "sparrow_thread_ctx layout is ABI");
static_assert(__builtin_offsetof(sparrow_thread_ctx, cpu_mask) == 168,
              "sparrow_thread_ctx.cpu_mask offset is ABI");

/* ── 0.1 TLS：arch_prctl（class 0 FAST，见
 *    Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §6）
 *
 * 参数：rdi = code，rsi = arg（SET_* 是 base 值；GET_* 是用户 u64 指针）。
 * 返回：0 / -EINVAL（code 不支持 / base 非规范）/ -EFAULT（GET_* 指针不可写）。
 * 编号沿用 Linux x86_64（158），但**只实现 FS/GS 四个 code**：
 * ARCH_SET_CPUID 明确不支持（-EINVAL），其余 code 一律 -EINVAL。 */
inline constexpr uint64_t LINUX_NR_ARCH_PRCTL = 158; // class 0 FAST

inline constexpr uint64_t SPARROW_ARCH_SET_GS   = 0x1001;
inline constexpr uint64_t SPARROW_ARCH_SET_FS   = 0x1002;
inline constexpr uint64_t SPARROW_ARCH_GET_FS   = 0x1003;
inline constexpr uint64_t SPARROW_ARCH_GET_GS   = 0x1004;
inline constexpr uint64_t SPARROW_ARCH_SET_CPUID = 0x1011;  // 不支持 → -EINVAL

/* ── v0.0.0.1 nanosleep（class 2 BLOCK，见
 *    Docs/SparrowOS_user_call/nanosleep_v0.0.0.1_draft.md）
 *
 * 参数：rdi = **相对纳秒**（单个 64 位标量；不读用户内存，不传 timespec 指针）。
 * 返回：0 = 睡满醒来；-EINVAL = 超上限。
 * 上限 1 小时：v0.0.0.1 的 deadline 直接加在 uint64 µs 上，只是防呆，
 * 不是 POSIX 语义的一部分。 */
inline constexpr uint64_t SPARROW_NANOSLEEP_MAX_NS =
    3600ull * 1000ull * 1000ull * 1000ull;
inline constexpr uint64_t SPARROW_NS_PER_US = 1000ull;

/* ── errno（照抄 asm-generic/errno-base.h + errno.h）── */
inline constexpr int64_t EINVAL_V      = 22;
inline constexpr int64_t EFAULT_V      = 14;
inline constexpr int64_t EBADF_V       = 9;
inline constexpr int64_t EAGAIN_V      = 11;
inline constexpr int64_t ENOMEM_V      = 12;
inline constexpr int64_t EOPNOTSUPP_V  = 95;
inline constexpr int64_t ENOSYS_V      = 38;
inline constexpr int64_t ETIMEDOUT_V   = 110;

/* ── VFS errno（0.2.0 冻结，见 vfs_0_2_0_tmpfs_struct_draft.md §5.1/§5.2）
 *
 * 数值 = Linux x86_64 原值；进程返回值仍是「负数 = -errno」，
 * 用户侧按 -ret 取本表比对。新增调用只允许在末尾追加，不复用已有数值。 */
inline constexpr int64_t EPERM_V        = 1;
inline constexpr int64_t ENOENT_V       = 2;
inline constexpr int64_t EINTR_V        = 4;
inline constexpr int64_t EIO_V          = 5;
inline constexpr int64_t ENXIO_V        = 6;
inline constexpr int64_t ENOEXEC_V      = 8;
inline constexpr int64_t EACCES_V       = 13;
inline constexpr int64_t EBUSY_V        = 16;
inline constexpr int64_t EEXIST_V       = 17;
inline constexpr int64_t EXDEV_V        = 18;
inline constexpr int64_t ENODEV_V       = 19;
inline constexpr int64_t ENOTDIR_V      = 20;
inline constexpr int64_t EISDIR_V       = 21;
inline constexpr int64_t ENFILE_V       = 23;
inline constexpr int64_t EMFILE_V       = 24;
inline constexpr int64_t ENOTTY_V       = 25;
inline constexpr int64_t EFBIG_V        = 27;
inline constexpr int64_t ENOSPC_V       = 28;
inline constexpr int64_t EROFS_V        = 30;
inline constexpr int64_t EMLINK_V       = 31;
inline constexpr int64_t EPIPE_V        = 32;
inline constexpr int64_t ERANGE_V       = 34;
inline constexpr int64_t ENAMETOOLONG_V = 36;
inline constexpr int64_t ENOTEMPTY_V    = 39;
inline constexpr int64_t ELOOP_V        = 40;
inline constexpr int64_t EOVERFLOW_V    = 75;

/* ── mmap 用户态常量（Linux 值）── */
inline constexpr uint64_t USER_PROT_NONE  = 0x0;
inline constexpr uint64_t USER_PROT_READ  = 0x1;
inline constexpr uint64_t USER_PROT_WRITE = 0x2;
inline constexpr uint64_t USER_PROT_EXEC  = 0x4;

inline constexpr uint64_t USER_MAP_SHARED    = 0x01;
inline constexpr uint64_t USER_MAP_PRIVATE   = 0x02;
inline constexpr uint64_t USER_MAP_FIXED     = 0x10;
inline constexpr uint64_t USER_MAP_ANONYMOUS = 0x20;
/* 0.2.2.5 兼容增补（Linux 值 0x4000）：无 overcommit 记账，接受但无实际操作。 */
inline constexpr uint64_t USER_MAP_NORESERVE = 0x4000;

/* ── msync flags（Linux 值，0.2.2.5 S3）── */
inline constexpr uint64_t MS_ASYNC      = 1;
inline constexpr uint64_t MS_INVALIDATE = 2;
inline constexpr uint64_t MS_SYNC       = 4;

/* ── 块设备 ioctl 白名单命令（Linux x86_64 值，0.2.2.5 D0-3）──
 * BLKSSZGET    = _IO(0x12,104)          = 0x1268 -> int lbs
 * BLKGETSIZE64 = _IOR(0x12,114,size_t)  = 0x80081272 -> uint64 capacity_bytes */
inline constexpr uint32_t BLKSSZGET    = 0x1268u;
inline constexpr uint32_t BLKGETSIZE64 = 0x80081272u;

/* ── 基本页大小（v0.0.0 只用 4K）── */
inline constexpr uint64_t SPARROW_PAGE_SIZE = 4096ULL;
inline constexpr uint64_t SPARROW_PAGE_MASK = SPARROW_PAGE_SIZE - 1;

/* ── 编码后的入口 rax（用户 shim 直接用）── */

/* ════════════════════════════════════════════════════════════════════════
 * VFS UABI（0.2.0 冻结）：三个结构体 + 常量表
 *
 * 冻结依据：Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md §5.2
 *   「布局在 abi/usercall_abi.h 冻结（struct stat 按 Linux x86_64 字节布局）」。
 * 版本语义：Docs/SparrowOS_user_call/uabi_versioning_draft.md §1 ——
 *   结构体字节布局、flag 取值、errno 数值都是**用户可见契约**；改动其中之一
 *   即破坏性变更（要么换 major，要么新开调用号）。本段只冻结「长什么样」。
 * 本段**不含任何 syscall 调用号**：0.2.0.0 不接新 syscall（wbs §0.5 D7），
 *   nr 在 0.2.0.1 另行追加。
 * ════════════════════════════════════════════════════════════════════════ */

/* offsetof 走编译器内建，好让本头只依赖 <stdint.h>（引 <stddef.h> 同样合法，
 * 但契约头保持最小依赖：GCC / clang 都认 __builtin_offsetof）。 */
#define SPARROW_ABI_OFFSETOF(type, member) __builtin_offsetof(type, member)

/* ── 时间戳：与 Linux x86_64 struct timespec 同布局（两个有符号 64 位）──
 * 只在 st_atim/st_mtim/st_ctim 里出现；秒/纳秒都按用户可见字节布局冻结。 */
struct sparrow_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
static_assert(sizeof(sparrow_timespec) == 16, "sparrow_timespec layout is ABI");

/* ── fstat 的 struct stat：Linux x86_64 字节布局 ──
 * 这是 UABI 契约，不是内核内部结构：内核只负责按此布局往用户缓冲写。
 * 字段顺序/宽度/__pad0/__unused 全部与 glibc x86_64 对齐，
 * 布局改动按 uabi_versioning_draft.md §1 属破坏性变更。 */
struct sparrow_stat {
    uint64_t          st_dev;
    uint64_t          st_ino;
    uint64_t          st_nlink;
    uint32_t          st_mode;
    uint32_t          st_uid;
    uint32_t          st_gid;
    uint32_t          __pad0;
    uint64_t          st_rdev;
    int64_t           st_size;
    int64_t           st_blksize;
    int64_t           st_blocks;
    sparrow_timespec  st_atim;
    sparrow_timespec  st_mtim;
    sparrow_timespec  st_ctim;
    int64_t           __unused[3];
};
static_assert(sizeof(sparrow_stat) == 144, "sparrow_stat layout is ABI");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_dev)     == 0,   "st_dev 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_ino)     == 8,   "st_ino 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_nlink)   == 16,  "st_nlink 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_mode)    == 24,  "st_mode 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_uid)     == 28,  "st_uid 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_gid)     == 32,  "st_gid 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_rdev)    == 40,  "st_rdev 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_size)    == 48,  "st_size 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_blksize) == 56,  "st_blksize 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_blocks)  == 64,  "st_blocks 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_atim)    == 72,  "st_atim 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_mtim)    == 88,  "st_mtim 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_stat, st_ctim)    == 104, "st_ctim 偏移漂移");

/* ── statfs 的 struct statfs：Linux x86_64 字节布局 ──
 * f_fsid 是两个 int32（__fsid_t），不是单个 64 位值——即使内核把 s_dev
 * 直接塞进去，用户侧仍按两个 int32 读，布局不得改成 int64。 */
struct sparrow_statfs {
    int64_t  f_type;
    int64_t  f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    struct {
        int32_t val[2];
    }        f_fsid;
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
};
static_assert(sizeof(sparrow_statfs) == 120, "sparrow_statfs layout is ABI");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_type)    == 0,  "f_type 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_bsize)   == 8,  "f_bsize 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_blocks)  == 16, "f_blocks 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_bfree)   == 24, "f_bfree 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_bavail)  == 32, "f_bavail 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_files)   == 40, "f_files 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_ffree)   == 48, "f_ffree 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_fsid)    == 56, "f_fsid 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_namelen) == 64, "f_namelen 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_frsize)  == 72, "f_frsize 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_flags)   == 80, "f_flags 偏移漂移");
static_assert(SPARROW_ABI_OFFSETOF(sparrow_statfs, f_spare)   == 88, "f_spare 偏移漂移");

/* ── getdents64 的条目头：Linux x86_64 struct linux_dirent64 ──
 * d_name 是**柔性尾数组**，不是定长 1 字节：真实条目长度 = d_reclen，
 * 名字区实际可用 d_reclen - offsetof(d_name)。拷贝条目时按 d_reclen 走，
 * 绝不按 sizeof(sparrow_linux_dirent64) 只搬 24 字节。
 * 名字不保证 NUL 结尾，读名字请用 d_reclen 算长度。 */
struct sparrow_linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[1];
};
static_assert(SPARROW_ABI_OFFSETOF(sparrow_linux_dirent64, d_name) == 19,
              "d_name 偏移漂移");
static_assert(sizeof(sparrow_linux_dirent64) == 24,
              "sparrow_linux_dirent64 头 19 B + 对齐到 24 B（软尾数组只占位）");

/* ── 文件类型 / 权限位（Linux x86_64 原值）── */
inline constexpr uint32_t S_IFMT   = 0170000;
inline constexpr uint32_t S_IFSOCK = 0140000;
inline constexpr uint32_t S_IFLNK  = 0120000;
inline constexpr uint32_t S_IFREG  = 0100000;
inline constexpr uint32_t S_IFBLK  = 0060000;
inline constexpr uint32_t S_IFDIR  = 0040000;
inline constexpr uint32_t S_IFCHR  = 0020000;
inline constexpr uint32_t S_IFIFO  = 0010000;

inline constexpr uint32_t S_ISUID = 0004000;
inline constexpr uint32_t S_ISGID = 0002000;
inline constexpr uint32_t S_ISVTX = 0001000;

inline constexpr uint32_t S_IRWXU = 00700;
inline constexpr uint32_t S_IRUSR = 00400;
inline constexpr uint32_t S_IWUSR = 00200;
inline constexpr uint32_t S_IXUSR = 00100;

inline constexpr uint32_t S_IRWXG = 00070;
inline constexpr uint32_t S_IRGRP = 00040;
inline constexpr uint32_t S_IWGRP = 00020;
inline constexpr uint32_t S_IXGRP = 00010;

inline constexpr uint32_t S_IRWXO = 00007;
inline constexpr uint32_t S_IROTH = 00004;
inline constexpr uint32_t S_IWOTH = 00002;
inline constexpr uint32_t S_IXOTH = 00001;

/* 类型判据只加 VFS 真会用到的几个（0.2.0 的 openat/getdents64/link 判定 +
 * 0.2.2.5 的 S_IFBLK 打开/mmap 判定）；不做 S_ISCHR 这类无调用接口投资。 */
inline constexpr bool SPARROW_S_ISDIR(uint32_t mode) { return (mode & S_IFMT) == S_IFDIR; }
inline constexpr bool SPARROW_S_ISREG(uint32_t mode) { return (mode & S_IFMT) == S_IFREG; }
inline constexpr bool SPARROW_S_ISLNK(uint32_t mode) { return (mode & S_IFMT) == S_IFLNK; }
/* 0.2.2.5：S_IFBLK 节点/打开/mmap 判定辅助（不新增 syscall）。 */
inline constexpr bool SPARROW_S_ISBLK(uint32_t mode) { return (mode & S_IFMT) == S_IFBLK; }

/* ── openat flags（Linux x86_64 原值；白名单见 struct 草案 §5.2）──
 * 0.2.0 支持 O_RDONLY/O_WRONLY/O_RDWR/O_CREAT/O_EXCL/O_TRUNC/O_APPEND/
 * O_DIRECTORY/O_NOFOLLOW/O_CLOEXEC；其余（O_TMPFILE/O_DIRECT/O_PATH）要能
 * **认得出来并给 -EOPNOTSUPP**，所以值也必须稳在 ABI 里。 */
inline constexpr uint32_t O_ACCMODE   = 0003;      /* 0x3 */
inline constexpr uint32_t O_RDONLY    = 0000;      /* 0x0 */
inline constexpr uint32_t O_WRONLY    = 0001;      /* 0x1 */
inline constexpr uint32_t O_RDWR      = 0002;      /* 0x2 */
inline constexpr uint32_t O_CREAT     = 00100;     /* 0x40 */
inline constexpr uint32_t O_EXCL      = 00200;     /* 0x80 */
inline constexpr uint32_t O_NOCTTY    = 00400;     /* 0x100 */
inline constexpr uint32_t O_TRUNC     = 01000;     /* 0x200 */
inline constexpr uint32_t O_APPEND    = 02000;     /* 0x400 */
inline constexpr uint32_t O_NONBLOCK  = 04000;     /* 0x800 */
inline constexpr uint32_t O_DIRECT    = 040000;    /* 0x4000（0.2.0 不实现）*/
inline constexpr uint32_t O_DIRECTORY = 0200000;   /* 0x10000 */
inline constexpr uint32_t O_NOFOLLOW  = 0400000;   /* 0x20000 */
inline constexpr uint32_t O_CLOEXEC   = 02000000;  /* 0x80000 */
inline constexpr uint32_t O_PATH      = 010000000; /* 0x200000（0.2.0 不实现）*/
/* __O_TMPFILE = 0x400000；O_TMPFILE = __O_TMPFILE | O_DIRECTORY */
inline constexpr uint32_t O_TMPFILE   = 020200000; /* 0x410000（0.2.0 不实现）*/

/* ── *at 家族（openat / newfstatat / unlinkat 等）── */
inline constexpr int64_t  AT_FDCWD            = -100;   /* 相对 cwd 的哨兵 */
inline constexpr uint32_t AT_SYMLINK_NOFOLLOW = 0x100;
inline constexpr uint32_t AT_REMOVEDIR        = 0x200;
inline constexpr uint32_t AT_NO_AUTOMOUNT     = 0x800;
inline constexpr uint32_t AT_EMPTY_PATH       = 0x1000;

/* ── rename 的 flags：0.2.0 只支持 0 与 RENAME_NOREPLACE ── */
inline constexpr uint32_t RENAME_NOREPLACE = 1;
inline constexpr uint32_t RENAME_EXCHANGE  = 2;
inline constexpr uint32_t RENAME_WHITEOUT  = 4;

/* ── fallocate 的 mode：0.2.0 只支持 0 / KEEP_SIZE / PUNCH_HOLE|KEEP_SIZE ── */
inline constexpr uint32_t FALLOC_FL_KEEP_SIZE      = 1;
inline constexpr uint32_t FALLOC_FL_PUNCH_HOLE     = 2;
inline constexpr uint32_t FALLOC_FL_COLLAPSE_RANGE = 8;
inline constexpr uint32_t FALLOC_FL_ZERO_RANGE     = 0x10;
inline constexpr uint32_t FALLOC_FL_INSERT_RANGE   = 0x20;

/* ── lseek 的 whence ── */
inline constexpr int32_t SEEK_SET = 0;
inline constexpr int32_t SEEK_CUR = 1;
inline constexpr int32_t SEEK_END = 2;

/* ── getdents64 的 d_type（= i_mode >> 12；未识别类型给 DT_UNKNOWN）──
 * 注意 DT_* 与 S_IF* 数值不同：DT_* 是「去掉 0 高位的类型号」。 */
inline constexpr uint8_t DT_UNKNOWN = 0;
inline constexpr uint8_t DT_FIFO    = 1;
inline constexpr uint8_t DT_CHR     = 2;
inline constexpr uint8_t DT_DIR     = 4;
inline constexpr uint8_t DT_BLK     = 6;
inline constexpr uint8_t DT_REG     = 8;
inline constexpr uint8_t DT_LNK     = 10;
inline constexpr uint8_t DT_SOCK    = 12;

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.0.1 VFS syscall 号（六个最小接线；全部 class 1 SHADOW）
 *
 * 契约：Docs/vfs/vfs_0.2.0.1_vfs_usercall.md §3。
 * 编号沿用 Linux x86_64（write 已在上面登记）；**只追加、不复用**。
 *
 * 参数一律走本项目 SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9 —— 不是 Linux 的
 * r10 第四参。每个调用的寄存器含义见各自注释。
 *
 * 为什么全 class 1：VFS 路径会拿 `kmutex` / `krwlock` / `i_rwsem`，
 * 必须跑在 priv_stack 影子体（IF=1）里，不能在 int 227 的 IF=0 直通段执行。
 * ════════════════════════════════════════════════════════════════════════ */

/* read(fd, buf, len)：rdi=fd(>=3), rsi=用户 buf VA, rdx=len。 */
inline constexpr uint64_t LINUX_NR_READ   = 0;    // class 1 SHADOW
/* close(fd)：rdi=fd(>=3)。 */
inline constexpr uint64_t LINUX_NR_CLOSE  = 3;    // class 1 SHADOW
/* fstat(fd, statbuf)：rdi=fd(>=3), rsi=用户 sparrow_stat*。 */
inline constexpr uint64_t LINUX_NR_FSTAT  = 5;    // class 1 SHADOW
/* lseek(fd, off, whence)：rdi=fd(>=3), rsi=off(int64 有符号), rdx=whence。 */
inline constexpr uint64_t LINUX_NR_LSEEK  = 8;    // class 1 SHADOW
/* openat(dirfd, path, flags, mode)：rdi=dirfd(只认 AT_FDCWD),
 * rsi=用户路径 VA（绝对路径）, rdx=flags, rcx=mode。 */
inline constexpr uint64_t LINUX_NR_OPENAT = 257;  // class 1 SHADOW
/* ioctl(fd, cmd, arg)：rdi=fd(>=3), rsi=cmd(低 32 位), rdx=arg（用户指针）。
 * 0.2.2.5 接线（S3）：class 1 SHADOW（VFS/块设备可能睡眠）。
 * 白名单命令只由具体后端 f_op->ioctl 判定；未知/无回调 -> -ENOTTY。 */
inline constexpr uint64_t LINUX_NR_IOCTL  = 16;   // class 1 SHADOW


/* ── 0.2.0.x D-1：进程 cwd（class 1 SHADOW；只追加、不复用）──
 * chdir(path)  ：rdi=用户路径 VA（绝对或相对 cwd）。
 * getcwd(buf, size)：rdi=用户 buf VA, rsi=size；成功返回含 NUL 的字节数。 */
inline constexpr uint64_t LINUX_NR_CHDIR  = 80;   // class 1 SHADOW
inline constexpr uint64_t LINUX_NR_GETCWD = 79;   // class 1 SHADOW


/* ════════════════════════════════════════════════════════════════════════
 * 0.2.0.2 VFS syscall 号（16 个；**全部 class 1 SHADOW**）
 *
 * 契约：Docs/vfs/vfs_0.2.0.2_usercall_draft.md §3/§4/§7 J1。
 * 编号沿用 Linux x86_64；**只追加、不复用**。
 *
 * class 统一 1 SHADOW（决议 D-d）：RavenFS 的 dir/inode 元数据操作要失效
 * dcache + 落盘，可能阻塞；VFS 会拿 kmutex/krwlock/i_rwsem，class 2 BLOCK
 * 分支跑在 int 227 的 IF=0 临界区会违反锁纪律 §3.3。不为纯内存 tmpfs 单独
 * 开 class 0 直通（除非将来测量证明是瓶颈）。
 *
 * **0.2.0.2 不做权限检查（allow-all，决议 D-a）**：mode/uid/gid 只落字段、
 * 不参与任何判定；目录写权限 / sticky bit / O_CREAT 权限位判定全部不做。
 * 本批**不产生权限契约**，权限补课批次再补。
 *
 * 参数一律走本项目 SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9（不是 Linux 的
 * r10 第四参）；返回 rax = 非负 / -errno。寄存器含义见各自注释行。
 * ════════════════════════════════════════════════════════════════════════ */

/* read/write 的偏移版（不推进 f_pos）：rdi=fd(>=3), rsi=用户 buf VA,
 * rdx=count, rcx=off(int64, 有符号；负 → -EINVAL)。 */
inline constexpr uint64_t LINUX_NR_PREAD      = 17;   // class 1 SHADOW
inline constexpr uint64_t LINUX_NR_PWRITE     = 18;   // class 1 SHADOW
/* fsync(fd)：rdi=fd(>=3)；tmpfs 恒 0。 */
inline constexpr uint64_t LINUX_NR_FSYNC      = 74;   // class 1 SHADOW
/* msync(addr, length, flags)：rdi=addr, rsi=length, rdx=flags。
 * 0.2.2.5 新增（S3）：class 1 SHADOW（回写要等块 I/O，必须 IF=1 线程态；
 * 覆盖旧版 BLOCK 建议，见 vfs_0.2.2.5_bdev_inode_draft.md §0.4）。 */
inline constexpr uint64_t LINUX_NR_MSYNC      = 26;   // class 1 SHADOW
/* truncate(path, len)：rdi=用户路径 VA, rsi=新长度。 */
inline constexpr uint64_t LINUX_NR_TRUNCATE   = 76;   // class 1 SHADOW
/* ftruncate(fd, len)：rdi=fd(>=3), rsi=新长度。 */
inline constexpr uint64_t LINUX_NR_FTRUNCATE  = 77;   // class 1 SHADOW
/* rename(oldpath, newpath)：rdi=老路径 VA, rsi=新路径 VA。 */
inline constexpr uint64_t LINUX_NR_RENAME     = 82;   // class 1 SHADOW
/* mkdir(path, mode)：rdi=用户路径 VA, rsi=mode（不判权限）。 */
/* mknod(path, mode, dev)：rdi=用户路径 VA, rsi=mode, rdx=dev（32-bit
 * new_encode_dev 风格；超 32 位 -EINVAL）。0.2.2.5 接线（S3），class 1
 * SHADOW（open 时按 i_rdev 解析 bdev inode，VFS 路径可睡眠）。 */
inline constexpr uint64_t LINUX_NR_MKDIR      = 83;   // class 1 SHADOW
inline constexpr uint64_t LINUX_NR_MKNOD      = 133;  // class 1 SHADOW
/* rmdir(path)：rdi=用户路径 VA。 */
inline constexpr uint64_t LINUX_NR_RMDIR      = 84;   // class 1 SHADOW
/* link(oldpath, newpath)：rdi=老路径 VA, rsi=新路径 VA。 */
inline constexpr uint64_t LINUX_NR_LINK       = 86;   // class 1 SHADOW
/* unlink(path)：rdi=用户路径 VA。 */
inline constexpr uint64_t LINUX_NR_UNLINK     = 87;   // class 1 SHADOW
/* symlink(target, linkpath)：rdi=目标串 VA, rsi=链接路径 VA（顺序同 Linux）。 */
inline constexpr uint64_t LINUX_NR_SYMLINK    = 88;   // class 1 SHADOW
/* readlink(path, buf, bufsiz)：rdi=路径 VA, rsi=用户 buf VA, rdx=bufsiz；
 * 返回目标字节数（不追加 NUL）。 */
inline constexpr uint64_t LINUX_NR_READLINK   = 89;   // class 1 SHADOW
/* statfs(path, buf)：rdi=用户路径 VA, rsi=用户 sparrow_statfs*。 */
inline constexpr uint64_t LINUX_NR_STATFS     = 137;  // class 1 SHADOW
/* getdents64(fd, buf, count)：rdi=fd(>=3), rsi=用户 buf VA, rdx=count；
 * 返回写入字节数。 */
inline constexpr uint64_t LINUX_NR_GETDENTS64 = 217;  // class 1 SHADOW
/* fallocate(fd, mode, off, len)：rdi=fd(>=3), rsi=mode, rdx=off, rcx=len。 */
inline constexpr uint64_t LINUX_NR_FALLOCATE  = 285;  // class 1 SHADOW
/* newfstatat(dirfd, path, buf, flags)：rdi=dirfd(AT_FDCWD 或有效 fd),
 * rsi=用户路径 VA, rdx=用户 sparrow_stat*, rcx=flags（白名单见 D-f）。 */
inline constexpr uint64_t LINUX_NR_NEWFSTATAT = 262;  // class 1 SHADOW

/* ════════════════════════════════════════════════════════════════════════
 * rodata 调用类型表（2026-12-19 ABI 重整）
 *
 * 契约：Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md
 *   · 索引 = 调用号 nr（不做偏移/压缩）；表长固定 8 KiB（0x2000 项，0..0x1FFF）；
 *     越界 nr 一律 -ENOSYS（查询 helper 返回 RSVD，调用方不得越界读表）。
 *   · 表项 uint8_t：bits[1:0] = class（SPARROW_SC_*）；bits[7:2] 保留，当前恒 0。
 *   · 未使用槽位填 SPARROW_SC_RSVD(3) 作保护性哨兵（不能落成默认 0 FAST）。
 *   · inline constexpr 共享：内核只读引用（落 .rodata），用户侧只做编译期断言。
 * ════════════════════════════════════════════════════════════════════════ */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000;  /* 8 KiB */

/* GCC 的 C++ 前端不允许 constexpr lambda 直接返回局部数组（0918e3b2 同款坑），
 * 用只含数组的平凡结构包一层：内存布局仍是 rodata 里 0x2000 字节数组，
 * 下标写法 SPARROW_SYSCALL_CLASS_TABLE[nr] 不变。 */
struct sparrow_syscall_class_table_t {
    uint8_t entry[SPARROW_SYSCALL_CLASS_TABLE_SIZE];
    constexpr uint8_t operator[](uint64_t nr) const { return entry[nr]; }
};

inline constexpr sparrow_syscall_class_table_t SPARROW_SYSCALL_CLASS_TABLE = [] {
    sparrow_syscall_class_table_t t{};
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i)
        t.entry[i] = static_cast<uint8_t>(SPARROW_SC_RSVD);   /* 未使用槽位保护性哨兵 */

    /* Linux x86_64 兼容区 [0, 0x1000] */
    t.entry[LINUX_NR_READ]         = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_WRITE]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_CLOSE]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FSTAT]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_LSEEK]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MMAP]         = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MPROTECT]     = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MUNMAP]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_BRK]          = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_IOCTL]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_PREAD]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_PWRITE]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MSYNC]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FSYNC]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_TRUNCATE]     = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FTRUNCATE]    = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_GETCWD]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_CHDIR]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_RENAME]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MKDIR]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MKNOD]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_RMDIR]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_LINK]         = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_UNLINK]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_SYMLINK]      = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_READLINK]     = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_STATFS]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_GETDENTS64]   = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_OPENAT]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_NEWFSTATAT]   = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FALLOCATE]    = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_ARCH_PRCTL]   = static_cast<uint8_t>(SPARROW_SC_FAST);
    t.entry[LINUX_NR_NANOSLEEP]    = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[LINUX_NR_EXIT]         = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[LINUX_NR_EXIT_GROUP]   = static_cast<uint8_t>(SPARROW_SC_BLOCK);

    /* SparrowOS 私有区 (0x1000, 0x1FFF] */
    t.entry[SPARROW_NR_FUTEX_WAIT]  = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[SPARROW_NR_FUTEX_WAKE]  = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[SPARROW_NR_THREAD_SPAWN] = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    return t;
}();

/* 读侧：越界 nr 安全 fail-closed 为 RSVD，不做越界读表。 */
inline constexpr uint8_t sparrow_syscall_class_table_entry(uint64_t nr)
{
    return nr < SPARROW_SYSCALL_CLASS_TABLE_SIZE
        ? SPARROW_SYSCALL_CLASS_TABLE[nr]
        : static_cast<uint8_t>(SPARROW_SC_RSVD);
}

inline constexpr uint64_t sparrow_syscall_class_of(uint64_t nr)
{
    return static_cast<uint64_t>(sparrow_syscall_class_table_entry(nr) & 0x3u);
}

/* 保留位 [7:2] 当前必须全 0（编译期强制）。 */
constexpr bool sparrow_syscall_class_table_reserved_zero()
{
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i) {
        if ((SPARROW_SYSCALL_CLASS_TABLE[i] & 0xFCu) != 0) return false;
    }
    return true;
}
static_assert(sparrow_syscall_class_table_reserved_zero(),
              "syscall class table bits[7:2] must stay zero");
