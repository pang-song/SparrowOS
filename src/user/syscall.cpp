/* ════════════════════════════════════════════════════════════════════════
 * user/syscall.cpp — v0.0.0 直接系统调用 dispatcher + mmap / munmap / exit
 *
 * 入口：int 227（IDT DPL=3）→ vec_demux → user_abi_cpp_enter()：本文件。
 * ABI：见 src/include/user/syscall.h 与
 *      Docs/SparrowOS_user_call/{direct_syscall_abi,mmap_munmap_exit_v0.0.0}_draft.md
 *
 * ── v0.0.0 的执行路径简化（临时，别当最终语义）──────────────────────────
 * int 227 从 TSS.rsp0 进入，IF=0。本版**不做 priv_stack 影子上下文切换**：
 *   · class 0/1：直接在 rsp0 上同步跑完（mmap 只建区间 + 懒 proxy +
 *     缺页 handler，物理页与 PTE 由 #PF 路径按页补）；
 *   · class 2：exit 直接调调度器切走，永不返回；nanosleep（v0.0.0.1）
 *     把用户帧留在 uctx 里 blocked，醒来由 sched() 从 uctx iret 回 ring3。
 * 0.0.1 / 0.1 的 SHADOW 代再补 priv_stack + IF=1 可抢占语义；那时 dispatcher
 * 的「保存帧 → 切影子」骨架不变，只在这里多一步竖直切换。
 *
 * 因此本文件里所有「分配 / 页表写」都发生在 IF=0 的 rsp0 上：
 *   · 页表页分配（AddressSpace::enable_* 内部）走 FPA，自身有关中断保护；
 *   · ummu/proxy 池与 interval 的 new 走 kpoolmemmgr，均为短临界区；
 *   · v0.0.0 单用户线程，不存在与另一个用户线程并发改同一 vm 的情况。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/syscall.h"

#include <stdint.h>
#include <cerrno>

#include "user/group_terminate.h"             // 组终止（exit_group / fault 共享核心）
#include "Scheduler/kill_waiter.h"            // 死亡唤醒：单等待者（terminate §7.4）

#include "log/printk.h"
#include "boot/panic_v2.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/cpuid_intel.h"          // read_gs_u64
#include "Scheduler/task.h"                   // task / u_ctx_t / task_lock
#include "Scheduler/task_pool.h"              // 两阶段提交（thread_spawn）
#include "Scheduler/kthread_abi.h"            // user_task_sleep_hres（class-2 睡眠）
#include "Scheduler/futex.h"                  // futex_wait / futex_wake
#include "Scheduler/process.h"                // process PCB
#include "Scheduler/per_processor_scheduler.h" // next_task_with_routine
#include "memory/AddresSpace.h"               // AddressSpace + gKernelSpace
#include "ummu/ummu.h"                        // interval / proxy / bind
#include "ktime.h"                            // 睡眠日志时间戳（只读）
#include "user/user_obs.h"                    // 每任务 syscall 观测账本
#include "user/user_mem.h"                    // ARCH_GET_* 写用户指针（0.1）
#include "user/mmap_validate.h"                // mmap 纯参数/文件模式校验（宿主可测）
#include "user/cpu_mask.h"                     // 创建期 CPU 掩码校验/落点（宿主可测）
#include "vfs/fd_table.h"                     // 每进程 fd 红黑树（0.2.0.1，M3-1）
#include "vfs/file.h"                         // vfs_file_get / vfs_file_put
#include "vfs/inode.h"                        // S1：vfs_inode_premap_resident
#include "vfs/private_file.h"                 // 0.2.2：文件 MAP_PRIVATE 绑 private_file_t
#include "vfs/open.h"                         // vfs_open / read / write / lseek / fstat / stat / statfs / fsync / ioctl
#include "vfs/writeback.h"                    // S3：vfs_host_msync_range / vfs_host_note_writable_range
#include "fs/bdev/bdev.h"                     // S3：bdev_stats_note_msync
#include "user/msync_validate.h"              // S3：msync 参数/覆盖纯校验（宿主可测）
#include "vfs/readdir.h"                      // vfs_getdents（0.2.0.2 J4）
#include "vfs/cwd.h"                          // vfs_chdir / vfs_getcwd（D-1）
#include "vfs/namespace.h"                    // vfs_mkdir / rmdir / unlink / rename / link / symlink / readlink
#include "memory/all_pages_arr.h"             // stack_alloc（每线程内核栈）
#include "arch/x86_64/abi/msr_offsets_definitions.h"  // IA32_FS_BASE / KERNEL_GS_BASE
#include "arch/x86_64/cpuid_intel.h"          // rdmsr / wrmsr_func
#include "arch/x86_64/Interrupt_system/loacl_processor.h"  // K_cs_idx / K_ds_ss_idx
#include "Scheduler/scheduler_types.h"        // INIT_DEFAULT_RFLAGS
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"  // fred_support_catch_bit
#include "util/OS_utils.h"                    // format_num_to_buffer（线程命名）
#include "Scheduler/sleep_sync.h"             // S3：i_rwsem guard（msync 写独占）

/* priv shadow 的 asm 降落地（arch/x86_64/Interrupts/user_syscall_shadow_entry.asm）。 */
extern "C" char user_syscall_shadow_entry;


namespace {

constexpr uint64_t PAGE_SIZE_4K   = 0x1000ull;
constexpr uint64_t PAGE_MASK_4K   = PAGE_SIZE_4K - 1;

/* ════════════════════════════════════════════════════════════════════════
 * 内核私有 rodata 调用类型表（唯一数据结构，仅本文件 dispatcher/shadow 门消费）
 *
 * 契约：Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md
 *   · 索引 = 调用号 nr（不做偏移/压缩）；表长固定 8 KiB（0x2000 项，0..0x1FFF）；
 *     越界 nr 一律 -ENOSYS（查询 helper 返回 RSVD，不越界读表）。
 *   · 表项 uint8_t：bits[1:0] = class（SPARROW_SC_*）；bits[7:2] 保留，当前恒 0。
 *   · 未使用槽位填 SPARROW_SC_RSVD(3) 保护性哨兵（不能落成默认 0 FAST）。
 *   · 表不在 abi/usercall_abi.h 暴露；用户侧只使用纯 nr 常量，不查表。
 * ════════════════════════════════════════════════════════════════════════ */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000;  /* 8 KiB */

/* GCC 的 C++ 前端不允许 constexpr lambda 直接返回局部数组，用只含数组的
 * 平凡结构包一层；内存布局仍是 rodata 里 0x2000 字节数组。 */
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
    t.entry[SPARROW_NR_FUTEX_WAIT]   = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[SPARROW_NR_FUTEX_WAKE]   = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[SPARROW_NR_THREAD_SPAWN] = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    return t;
}();

/* 仅本文件消费：越界 nr 安全 fail-closed 为 RSVD，不做越界读表。 */
inline constexpr uint64_t syscall_class_of(uint64_t nr)
{
    if (nr >= SPARROW_SYSCALL_CLASS_TABLE_SIZE) return SPARROW_SC_RSVD;
    return static_cast<uint64_t>(SPARROW_SYSCALL_CLASS_TABLE[nr] & 0x3u);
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
struct syscall_entry_t{
    /* 表对象本身 constexpr（落 .rodata）；成员不写 const 以便 constexpr lambda
     * 先整体填空洞再逐项覆盖。direct_fun_entry 故意用 vaddr_t 存裸入口，
     * 消费时按 handler 签名 reinterpret_cast。 */
    vaddr_t direct_fun_entry;//系统调用的裸函数入口，故意选这个就是为了重解释成各种参数格式
    const char*name;
};
/* PROT_* → pgaccess：用户页（is_kernel=0）、非 global、WB。
 * 注意 pgaccess 是位域结构体，逐字段赋值，不做 memset（宪法 §3.4）。 */
pgaccess prot_to_pgaccess(uint64_t prot)
{
    pgaccess a{};
    a.is_kernel      = 0;
    a.is_writeable   = (prot & USER_PROT_WRITE) ? 1 : 0;
    a.is_readable    = (prot & USER_PROT_READ)  ? 1 : 0;
    a.is_executable  = (prot & USER_PROT_EXEC)  ? 1 : 0;
    a.is_global      = 0;
    a.cache_strategy = WB;
    return a;
}

/* 用户默认 RW 页属性（heap 段）：用户页、可读写、不可执行、非 global、WB。 */
pgaccess user_rw_pgaccess()
{
    pgaccess a{};
    a.is_kernel      = 0;
    a.is_writeable   = 1;
    a.is_readable    = 1;
    a.is_executable  = 0;
    a.is_global      = 0;
    a.cache_strategy = WB;
    return a;
}

/* 撤掉 interval 内落在 [from, to) 的逐页 PTE（部分 munmap / brk 收缩用）。
 *
 * 统一走 ummu_interval_unmap_range：按 binding/chunk 几何清所有 klass 的
 * PTE，读 AddressSpace 实际清除计数扣 chunk.map_count，并失效 TLB；
 * 本函数不再在 syscall 层重复拼几何。失败只告警、继续（teardown 仍会
 * 释放物理页与 interval）。 */
void unmap_interval_ptes(AddressSpace* as, ummu_interval_t* iv,
                         uint64_t from, uint64_t to)
{
    if (as == nullptr || iv == nullptr) return;

    ummu_unmap_result res{};
    const int k = ummu_interval_unmap_range(as, iv, from, to, &res);
    if (k < 0) {
        pr_warn("[usys] unmap: disable PTE failed rc=%d cleared=%llu\n", k,
                static_cast<unsigned long long>(res.pte_cleared));
    }
}

/* mmap 的失败回滚：先出 VMA 表，再 ummu_interval_teardown
 * （unbind → destroy proxy（anon 页 exact free）→ destroy interval）。
 *
 * 「bind 还没成功」也用本函数：此时 bindings 为空（ummu_bind 内部要么完整
 * 挂链、要么整体回滚），teardown 只销毁 interval；若 proxy 已创建但未绑定，
 * 由调用方在调本函数后单独 ummu_proxy_put 放弃创建引用（teardown 看不到它）。
 * 懒分配成功后还没有任何 PTE，因此失败路径不需要撤页表。 */
void destroy_mmap_interval(process* p, ummu_interval_t* iv)
{
    if (iv == nullptr) return;
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        (void)p->vm->erase_interval(*iv);
    }
    const int k = ummu_interval_teardown(iv);
    if (k < 0) {
        pr_err("[usys] mmap rollback: interval teardown failed rc=%d\n", k);
    }
}

/* ════════════════════════════════════════════════════════════════════════
 * mmap — nr=9 / class=1
 *
 * v0.0.0 只支持 MAP_PRIVATE|MAP_ANONYMOUS, fd=-1, offset=0；
 * 返回页对齐 vbase。物理页**懒分配**：本调用只建 VA 区间 + 懒 anon proxy
 * + 绑定 + 挂 ummu_fault_default，不分配物理页、不写 PTE；第一次触碰时由
 * #PF handler 按页 fetch + 映射。
 *
 * 失败 = 全有或全无：
 *   · VA 先占住（vm 写锁内 alloc + insert），防并发重复分配；
 *   · ummu_init / 懒 proxy 建立 / 绑定任一步失败 → 出表、teardown、还 proxy。
 * 绑定成功后不再有可失败的步骤，直接返回 vbase。
 *
 * 2026-12-08 拆分：参数校验 / VA 占位 / 安装三段独立，do_mmap 只做编排。
 * ════════════════════════════════════════════════════════════════════════ */

using mmap_args = usys_mmap::args;

struct mmap_plan {
    usys_mmap::plan core;
    uint64_t npages = 0;
    uint64_t bytes  = 0;
    pgaccess prot{};
};

/* 参数校验（纯逻辑在 user/mmap_validate.h，宿主可测）。
 * 成功返回 0 并填 plan；失败返回负 errno。 */
int64_t mmap_check(const mmap_args& a, mmap_plan* plan)
{
    int64_t rc = usys_mmap::validate_args(a, &plan->core);
    if (rc < 0) {
        pr_warn("[usys] mmap: bad args len=0x%llx prot=0x%llx flags=0x%llx "
                "fd=%lld offset=0x%llx -> %lld\n",
                (unsigned long long)a.length, (unsigned long long)a.prot,
                (unsigned long long)a.flags,
                (long long)(int64_t)a.fd,
                (unsigned long long)a.offset, (long long)rc);
        return rc;
    }
    plan->npages = plan->core.npages;
    plan->bytes  = plan->core.bytes;
    plan->prot   = prot_to_pgaccess(plan->core.prot_bits);
    return 0;
}

/* VA 先占住：alloc + 建 interval + 插入，同一个 vm 写临界区。
 * alloc_available_space 不自带锁，必须与 insert_interval 原子完成，
 * 否则两次 mmap 会拿到同一段空洞。 */
int64_t mmap_reserve_va(process* p, const mmap_plan& plan,
                        vaddr_t* vbase_out, ummu_interval_t** iv_out)
{
    vaddr_t vbase = 0;
    ummu_interval_t* iv = nullptr;
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        vbase = p->vm->alloc_available_space(plan.bytes, PAGE_SIZE_4K);
        if (vbase != 0) {
            const int ck = ummu_interval_create(vbase, plan.npages, plan.prot, &iv);
            if (ck < 0) {
                iv = nullptr;
            } else if (iv != nullptr) {
                iv->owner_slot = p->vm;
                if (!p->vm->insert_interval(*iv)) {
                    (void)ummu_interval_destroy(iv);
                    iv = nullptr;
                }
            }
        }
    }
    if (vbase == 0 || iv == nullptr) {
        pr_warn("[usys] mmap: no VA hole for %llu pages -> ENOMEM\n",
                (unsigned long long)plan.npages);
        return -ENOMEM;
    }
    *vbase_out = vbase;
    *iv_out = iv;
    return 0;
}

/* 懒分配安装：只建 proxy + 绑定 + 挂默认缺页 handler，不分配物理页、不写 PTE。
 * 成功返回 vbase（>=0），失败返回负 errno（失败路径全部回滚到调用前）。
 *
 * host 引用归属（D4 两刀）：
 *   · anon / MAP_PRIVATE：本函数**创建**一个宿主（refcount=1 创建引用），
 *     bind 给绑定引用 +1，成功后必须 ummu_host_put 放弃创建引用；bind 失败
 *     也 put 放弃创建引用（此时 teardown 没看到它）。
 *   · 文件 MAP_SHARED：直接绑 src_inode 的 host，**没有创建引用**（host 由
 *     VFS 持有、refcount 初值 0）；ummu_bind 只做绑定引用 +1。成功/失败都
 *     绝不能 ummu_host_put —— 否则会把唯一的绑定引用扣掉（refcount 下溢或
 *     在 fd 仍打开时错误触发 release/try_destroy），映射也不再保活 inode。
 *     close/unlink 后映射存活正依赖这一个绑定引用（LF-10/11）。 */
int64_t mmap_install(process* p, ummu_interval_t* iv, vaddr_t vbase,
                     const mmap_plan& plan, inode_t* src_inode,
                     uint64_t file_bytes)
{
    const int init_rc = ummu_init();
    if (init_rc < 0) {
        pr_err("[usys] mmap: ummu_init failed rc=%d -> ENOMEM\n", init_rc);
        destroy_mmap_interval(p, iv);
        return -ENOMEM;
    }

    content_host_t* h = nullptr;
    private_file_t* private_host = nullptr;
    bool have_create_ref = false;
    uint64_t host_off = 0;
    if (plan.core.file_backed) {
        if (src_inode == nullptr) {
            pr_err("[usys] mmap: file-backed without source inode\n");
            destroy_mmap_interval(p, iv);
            return -ENOMEM;
        }
        if (plan.core.shared) {
            /* D4 第二刀：MAP_SHARED 直绑 inode 页缓存 host；host_off=offset；
             * 不建 private_file_t / 不分配宿主 / 未创建引用。 */
            h = &src_inode->host;
            host_off = plan.core.offset;
        } else {
            /* D4 第一刀：MAP_PRIVATE 绑 private_file_t 私有窗口。
             * source_off=mmap offset；file_bytes=min(bytes, i_size-offset) 快照；
             * window_bytes=bytes；host_off=0（binding VA 从 vbase 起）。 */
            const int pfrc = vfs_private_file_create(
                src_inode, {plan.core.offset, file_bytes, plan.bytes},
                PRIVATE_FILE_USER_MAP, &h);
            if (pfrc < 0 || h == nullptr) {
                pr_warn("[usys] mmap: private_file create failed rc=%d off=0x%llx "
                        "file_bytes=0x%llx pages=%llu -> ENOMEM\n", pfrc,
                        (unsigned long long)plan.core.offset,
                        (unsigned long long)file_bytes,
                        (unsigned long long)plan.npages);
                destroy_mmap_interval(p, iv);
                return -ENOMEM;
            }
            have_create_ref = true;
            private_host = reinterpret_cast<private_file_t*>(h);
        }
    } else {
        const int zrc = ummu_host_zero_create(plan.bytes, &h);
        if (zrc < 0 || h == nullptr) {
            pr_warn("[usys] mmap: zero host alloc failed rc=%d (%llu pages) -> ENOMEM\n",
                    zrc, (unsigned long long)plan.npages);
            destroy_mmap_interval(p, iv);
            return -ENOMEM;
        }
        have_create_ref = true;
    }

    const int bind_rc = ummu_bind(iv, h, vbase, plan.bytes, host_off);
    if (bind_rc < 0) {
        pr_err("[usys] mmap: bind failed rc=%d -> ENOMEM\n", bind_rc);
        destroy_mmap_interval(p, iv);   // 无绑定，teardown 只销 interval
        if (have_create_ref) {
            (void)ummu_host_put(h);    // 放弃创建引用（host 未被 teardown 看到）
        }
        return -ENOMEM;
    }
    /* bind 成功：绑定引用已 +1；只有本函数创建过宿主时才放弃创建引用。 */
    if (have_create_ref) {
        (void)ummu_host_put(h);
    }

    /* S1：MAP_SHARED 提前映射源 inode 已驻留 RESIDENT chunk（不分配/不读盘）。
     * bind 成功后、返回用户前；prot 用 interval->prot（可写共享页 RW）。
     * best-effort：失败只跳过该块，iv->fault 仍由 #PF 兜底。 */
    if (plan.core.file_backed && plan.core.shared) {
        (void)vfs_inode_premap_resident(
            {p->as, iv, h, host_off, plan.bytes, iv->vend}, iv->prot);
    } else if (private_host != nullptr) {
        /* S3b：MAP_PRIVATE（含可写 VMA）提前罩源 inode 现成 RESIDENT 整页为
         * BORROWED alias；vfs_private_premap_resident 强制 PTE 只读（即便
         * VMA prot 可写，PTE 仍 RO 罩源页，写访问由 #PF 走 CoW）。只读/
         * 可写 VMA 均可提前罩；非驻留/partial 跳过留给 #PF。best-effort：
         * 失败留给 #PF，不使 mmap 失败。 */
        (void)vfs_private_premap_resident(
            private_host, {p->as, vbase, plan.bytes, iv->vend}, iv->prot);
    }

    /* 首触由默认 handler 按页补页 + 建 PTE。 */
    iv->fault = ummu_fault_default;
    return (int64_t)vbase;
}

int64_t do_mmap(process* p, x64_standard_context_v2* frame)
{
    const mmap_args a{frame->rdi, frame->rsi, frame->rdx,
                      frame->rcx, frame->r8, frame->r9};

    mmap_plan plan;
    int64_t rc = mmap_check(a, &plan);
    if (rc < 0) return rc;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] mmap: process has no vm/as\n");
        return -ENOMEM;
    }

    if (plan.core.file_backed) {
        /* fd 表解析 + inode/打开模式校验。临时引用在 mmap_install 之后
         * 才 put（保证 private_file_create 前 inode 不会被销毁）。 */
        file_t* file = nullptr;
        const int gret = vfs_fd_get(p, plan.core.fd, &file);
        if (gret != 0) {
            pr_warn("[usys] mmap: fd=%d -> %d\n", plan.core.fd, gret);
            return gret;
        }
        inode_t* inode = file->f_inode;
        const int64_t fc = usys_mmap::check_file(
            inode != nullptr ? inode->i_mode : 0u, file->f_flags,
            a.flags, a.prot);
        if (fc < 0) {
            pr_warn("[usys] mmap: fd=%d file check mode=0%o flags=0x%x "
                    "map=0x%llx prot=0x%llx -> %lld\n",
                    plan.core.fd,
                    inode != nullptr ? (unsigned)inode->i_mode : 0u,
                    (unsigned)file->f_flags,
                    (unsigned long long)a.flags,
                    (unsigned long long)a.prot, (long long)fc);
            vfs_file_put(file);
            return fc;
        }

        /* file_bytes 快照：min(映射字节数, max(0, i_size - offset))。 */
        uint64_t isize = 0;
        {
            spinlock_interrupt_about_guard ig(inode->i_lock);
            isize = inode->i_size;
        }
        uint64_t file_bytes = 0;
        if (a.offset < isize) {
            file_bytes = isize - a.offset;
            if (file_bytes > plan.bytes) file_bytes = plan.bytes;
        }

        vaddr_t vbase = 0;
        ummu_interval_t* iv = nullptr;
        rc = mmap_reserve_va(p, plan, &vbase, &iv);
        if (rc < 0) {
            vfs_file_put(file);
            return rc;
        }

        rc = mmap_install(p, iv, vbase, plan, inode, file_bytes);
        vfs_file_put(file);          /* private_file_create 已自取 inode 引用 */
        if (rc < 0) return rc;

        pr_info("[usys] mmap file %s fd=%d len=%llu prot=0x%llx "
                "flags=0x%llx off=0x%llx file_bytes=0x%llx -> "
                "vbase=0x%llx pages=%llu\n",
                plan.core.shared ? "shared" : "private",
                plan.core.fd, (unsigned long long)a.length,
                (unsigned long long)a.prot, (unsigned long long)a.flags,
                (unsigned long long)a.offset,
                (unsigned long long)file_bytes, (unsigned long long)vbase,
                (unsigned long long)plan.npages);
        return rc;
    }

    vaddr_t vbase = 0;
    ummu_interval_t* iv = nullptr;
    rc = mmap_reserve_va(p, plan, &vbase, &iv);
    if (rc < 0) return rc;

    rc = mmap_install(p, iv, vbase, plan, nullptr, 0);
    if (rc < 0) return rc;

    pr_info("[usys] mmap len=%llu prot=0x%llx flags=0x%llx -> vbase=0x%llx pages=%llu\n",
            (unsigned long long)a.length, (unsigned long long)a.prot,
            (unsigned long long)a.flags, (unsigned long long)vbase,
            (unsigned long long)plan.npages);
    return rc;
}

/* ════════════════════════════════════════════════════════════════════════
 * mprotect — nr=10 / class=1（0.0.2）
 *
 * 参数：rdi=addr、rsi=len、rdx=prot（只取 R/W/X 三位，允许 W+X）。
 *
 * 语义（ummu_proxy_binding_draft.md §5；0.2.2 D8 起纳入文件背衬）：
 *   · addr 必须页对齐 → 否则 -EINVAL；len 向上取整，len==0 → 0；
 *   · [addr, addr+len) 必须被 VMA 完全覆盖，任一页没有 VMA → 整笔 -ENOMEM；
 *   · 文件背衬（CONTENT_INODE / CONTENT_PRIVATE_FILE）与匿名背衬同样可改；
 *     interval/binding split 由 ummu_interval_split 通用处理（host_off 平移、
 *     rmap/refcount 对称），PTE prot 由 protect_low_half_range 原位刷新；
 *   · 先整段校验（覆盖性 + 段数），再动元数据——绝不半做。
 *
 * 实现：一个 interval 一个 prot（I9），所以对每个相交 interval 用
 * ummu_interval_split 在范围端点切分，只改中间段的 prot；切分不改变 rmap
 * 覆盖集合 C，不产生/消除空洞。已驻留 PTE 由 protect_low_half_range 原位
 * 改权限位；未驻留页将来 #PF 直接用新的 interval->prot 建 PTE。
 *
 * 锁：元数据全程持 p->vm 写锁（split 会在锁内 new interval，属 §3.4.1 受控
 * 例外）；PTE 刷新必须等放掉 vm 锁后再调 AddressSpace（AS.lock 是叶锁，
 * 不得与 vm 锁嵌套，见 LockDiscipline）。
 * ════════════════════════════════════════════════════════════════════════ */

/* 一次 mprotect 最多切出多少段需要刷新的子区间。超过则整笔 -ENOMEM（在改任何
 * 元数据之前判定），避免固定数组溢出后「只刷了一半」。 */
constexpr uint32_t MAX_PROTECT_RANGES = 32;
/* S4：一次 mprotect 私有映射转可写最多涉及多少个 CONTENT_PRIVATE_FILE
 * binding 子区间（同样在改元数据之前预检）。 */
constexpr uint32_t MAX_PROTECT_PRIV_BINDINGS = 64;
/* S3：mprotect 将 bdev shared 只读段转可写时，最多涉及多少 CONTENT_BLOCK
 * binding 子区间（在改元数据之前预检；与 private 同界）。 */
constexpr uint32_t MAX_PROTECT_BLK_BINDINGS = 64;

struct protect_blk_desc {
    inode_t* ino = nullptr;
    uint64_t host_lo = 0;
    uint64_t host_hi = 0;
};

struct protect_range {
    uint64_t vpn;
    uint64_t npages;
    pgaccess prot;
};

int64_t do_mprotect(process* p, x64_standard_context_v2* frame)
{
    const uint64_t addr = frame->rdi;
    const uint64_t length = frame->rsi;
    const uint64_t prot_bits = frame->rdx &
        (USER_PROT_READ | USER_PROT_WRITE | USER_PROT_EXEC);

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] mprotect: process has no vm/as\n");
        return -EINVAL;
    }
    if ((addr & PAGE_MASK_4K) != 0) {
        pr_warn("[usys] mprotect: unaligned addr=0x%llx -> EINVAL\n",
                (unsigned long long)addr);
        return -EINVAL;
    }
    if (length == 0) return 0;                       /* no-op */

    if (length > UINT64_MAX - PAGE_MASK_4K) {
        pr_warn("[usys] mprotect: len overflow -> ENOMEM\n");
        return -ENOMEM;
    }
    const uint64_t bytes = (length + PAGE_MASK_4K) & ~PAGE_MASK_4K;
    if (addr >= USER_VA_ARENA_TOP || bytes > USER_VA_ARENA_TOP - addr) {
        pr_warn("[usys] mprotect: range crosses user half -> ENOMEM\n");
        return -ENOMEM;
    }
    const uint64_t end = addr + bytes;
    const pgaccess newprot = prot_to_pgaccess(prot_bits);

    protect_range out[MAX_PROTECT_RANGES];
    uint32_t nout = 0;
    ummu_private_bind_desc priv[MAX_PROTECT_PRIV_BINDINGS];
    uint32_t npriv = 0;
    uint8_t priv_seg[MAX_PROTECT_PRIV_BINDINGS];
    protect_blk_desc blk[MAX_PROTECT_BLK_BINDINGS];
    uint32_t nblk = 0;
    uint8_t blk_seg[MAX_PROTECT_BLK_BINDINGS];
    bool protect_blocked[MAX_PROTECT_RANGES];
    for (uint32_t i = 0; i < MAX_PROTECT_RANGES; ++i) protect_blocked[i] = false;

    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);

        /* ── 第一遍：整段覆盖性校验（不碰元数据；文件背衬同样放行）── */
        uint64_t cur = addr;
        uint32_t seg_count = 0;
        uint32_t priv_bind_upper = 0;
        uint32_t blk_bind_upper = 0;
        while (cur < end) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) {
                pr_warn("[usys] mprotect: hole at 0x%llx -> ENOMEM\n",
                        (unsigned long long)cur);
                return -ENOMEM;
            }
            const uint64_t mend = (iv->vend < end) ? iv->vend : end;

            ++seg_count;
            if (seg_count > MAX_PROTECT_RANGES) {
                pr_warn("[usys] mprotect: too many VMA segments (>%u) -> ENOMEM\n",
                        (unsigned)MAX_PROTECT_RANGES);
                return -ENOMEM;
            }
            if (newprot.is_writeable) {
                /* 细分 split 不会让单个 binding 在本次范围内产生多于 1 段
                 * 交叉子区间，故现有 binding 总数是描述符条数的上界。 */
                priv_bind_upper += static_cast<uint32_t>(iv->bindings.size());
                blk_bind_upper += static_cast<uint32_t>(iv->bindings.size());
                if (blk_bind_upper > MAX_PROTECT_BLK_BINDINGS) {
                    pr_warn("[usys] mprotect: too many bdev bindings (>%u) -> ENOMEM\n",
                            (unsigned)MAX_PROTECT_BLK_BINDINGS);
                    return -ENOMEM;
                }
                if (priv_bind_upper > MAX_PROTECT_PRIV_BINDINGS) {
                    pr_warn("[usys] mprotect: too many private bindings (>%u) -> ENOMEM\n",
                            (unsigned)MAX_PROTECT_PRIV_BINDINGS);
                    return -ENOMEM;
                }
            }
            cur = mend;
        }

        /* ── 第二遍：切分 + 改 prot + 收集刷新区间 ── */
        cur = addr;
        while (cur < end) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            /* 第一遍已保证非空；这里重查是因为前面的 split 已经改了树。 */
            if (iv == nullptr) return -ENOMEM;
            const uint64_t mend = (iv->vend < end) ? iv->vend : end;

            ummu_interval_t* mid = iv;
            if (mid->vbase < cur) {
                ummu_interval_t* right = nullptr;
                const int split_rc = ummu_interval_split(mid, cur, &right);
                if (split_rc < 0 || right == nullptr) {
                    pr_err("[usys] mprotect: split@0x%llx failed -> ENOMEM\n",
                           (unsigned long long)cur);
                    return -ENOMEM;
                }
                mid = right;
            }
            if (mid->vend > mend) {
                ummu_interval_t* right = nullptr;
                const int split_rc = ummu_interval_split(mid, mend, &right);
                if (split_rc < 0 || right == nullptr) {
                    pr_err("[usys] mprotect: split@0x%llx failed -> ENOMEM\n",
                           (unsigned long long)mend);
                    return -ENOMEM;
                }
                /* mid 保持 [cur, mend)，right 是 [mend, ...)。 */
            }
            const bool old_writable = (mid->prot.is_writeable != 0);
            mid->prot = newprot;

            const uint32_t seg = nout;
            out[nout].vpn    = cur >> 12;
            out[nout].npages = (mend - cur) >> 12;
            out[nout].prot   = newprot;
            ++nout;

            /* S4 §2.5/§4.5：私有映射改成可写时，先快照本段私有 binding 的
             * host 子区间（vm.lock 内只取 host 临时引用，不调 AS）；放锁后
             * 撤 BORROWED alias PTE，再对剩余 owned PTE 做 protect。 */
            /* S3 D0-1：bdev shared 只读→可写时快照 CONTENT_BLOCK binding
             * 的 host 子区间（vm.lock 内只取 inode 引用，不调 host/AS）；
             * protect_low_half_range 成功后由 vfs_host_note_writable_range
             * 按 range 给 resident chunk 标脏。 */
            if (newprot.is_writeable && !old_writable) {
                for (auto bit = mid->bindings.begin();
                     bit != mid->bindings.end(); ++bit) {
                    binding_t& nb = *bit;
                    if (nb.host == nullptr ||
                        nb.host->klass != CONTENT_BLOCK) continue;
                    if (nb.bytes == 0) continue;
                    const uint64_t b_end = nb.vbase + nb.bytes;
                    const uint64_t lo = (nb.vbase > cur) ? nb.vbase : cur;
                    const uint64_t hi = (b_end < mend) ? b_end : mend;
                    if (hi <= lo) continue;
                    if (nblk >= MAX_PROTECT_BLK_BINDINGS) {
                        protect_blocked[seg] = true;
                        continue;
                    }
                    inode_t* ino = reinterpret_cast<inode_t*>(nb.host);
                    vfs_inode_get(ino);
                    blk[nblk].ino = ino;
                    blk[nblk].host_lo = nb.host_off + (lo - nb.vbase);
                    blk[nblk].host_hi = nb.host_off + (hi - nb.vbase);
                    blk_seg[nblk] = static_cast<uint8_t>(seg);
                    ++nblk;
                }
            }

            if (newprot.is_writeable) {
                const uint32_t remain = MAX_PROTECT_PRIV_BINDINGS - npriv;
                const int got = ummu_interval_snapshot_private_bindings(
                    mid, cur, mend, &priv[npriv], remain);
                if (got < 0 || static_cast<uint32_t>(got) > remain) {
                    pr_err("[usys] mprotect: snapshot private bindings "
                           "va=0x%llx..0x%llx failed rc=%d -> skip protect\n",
                           (unsigned long long)cur,
                           (unsigned long long)mend, got);
                    protect_blocked[seg] = true;
                } else {
                    for (int j = 0; j < got; ++j) {
                        priv_seg[npriv + static_cast<uint32_t>(j)] =
                            static_cast<uint8_t>(seg);
                    }
                    npriv += static_cast<uint32_t>(got);
                }
            }
            cur = mend;
        }
    }

    /* ── S4：放掉 vm 锁后，对每个私有 binding 子区间只撤 BORROWED PTE
     * （保留 owned 私有页，D4/§2.5）；任何一步失败则该段跳过 protect，
     * 绝不让借用 alias PTE 原地变成可写源页（写 fault 仍会走 CoW）。── */
    bool seg_unmap_failed[MAX_PROTECT_RANGES];
    for (uint32_t i = 0; i < MAX_PROTECT_RANGES; ++i) seg_unmap_failed[i] = false;
    for (uint32_t i = 0; i < npriv; ++i) {
        ummu_unmap_result ur{};
        const int uk = ummu_host_unmap_range_filtered(
            priv[i].host, priv[i].host_off_lo, priv[i].host_off_hi,
            UMMU_UNMAP_BORROWED, &ur);
        if (uk < 0) {
            const uint32_t seg = priv_seg[i];
            if (seg < MAX_PROTECT_RANGES) seg_unmap_failed[seg] = true;
            pr_err("[usys] mprotect: unmap borrowed failed seg=%u "
                   "host_off=0x%llx..0x%llx\n",
                   (unsigned)seg,
                   (unsigned long long)priv[i].host_off_lo,
                   (unsigned long long)priv[i].host_off_hi);
        }
        (void)ummu_host_put(priv[i].host);
    }

    /* ── PTE 刷新：放掉 vm 锁之后逐段调 AddressSpace（AS 叶锁，不嵌套）── */
    for (uint32_t i = 0; i < nout; ++i) {
        if (protect_blocked[i] || seg_unmap_failed[i]) continue;
        int pk = p->as->protect_low_half_range(out[i].vpn, out[i].npages,
                                               out[i].prot);
        if (pk < 0) {
            /* 元数据已是新 prot；这里只影响「已驻留页的即时权限」，未驻留页
             * 将来 #PF 会用新 prot。大页命中的话这里会失败，0.0.2 的懒分配
             * 全是 4K 页，正常不会走到。 */
            pr_err("[usys] mprotect: protect_low_half_range failed "
                   "vpn=0x%llx npages=%llu\n",
                   (unsigned long long)out[i].vpn,
                   (unsigned long long)out[i].npages);
            continue;
        }
        /* S3：本段 protect 成功且是 bdev shared 只读→可写，按 host 区间给
         * resident chunk 调 note_writable_map 标脏（D0-1 首次可写路径）。 */
        for (uint32_t j = 0; j < nblk; ++j) {
            if (blk_seg[j] != static_cast<uint8_t>(i)) continue;
            if (blk[j].ino != nullptr) {
                vfs_host_note_writable_range(&blk[j].ino->host,
                                             blk[j].host_lo,
                                             blk[j].host_hi);
            }
        }
    }
    /* 归还 mprotect 期间临时持有的 bdev inode 引用（含被 blocked/失败的段）。 */
    for (uint32_t j = 0; j < nblk; ++j) {
        if (blk[j].ino != nullptr) vfs_inode_put(blk[j].ino);
    }

    pr_info("[usys] mprotect addr=0x%llx len=%llu prot=0x%llx segs=%u -> 0\n",
            (unsigned long long)addr, (unsigned long long)length,
            (unsigned long long)prot_bits, (unsigned)nout);
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * munmap — nr=11 / class=1（0.0.2 支持部分 unmap）
 *
 * 参数：rdi=addr、rsi=len；addr 页对齐，len 向上取整，len==0 → 0。
 *
 * 语义（草案 §6）：
 *   · 支持在区间中间挖洞：对每个相交 interval，用 ummu_interval_split 切出
 *     待删区间 D；
 *   · 未映射的洞不报错（Linux 语义），跳过即可；
 *   · 文件背衬（CONTENT_INODE / CONTENT_PRIVATE_FILE）与匿名背衬同等处理：
 *     PTE 统一经 ummu_interval_unmap_range 撤除 + TLB 失效；teardown_sweep
 *     对存活宿主做空洞 sweep（inode 页缓存保留、private_file 孤儿私有页回收）。
 *
 * 顺序（禁止颠倒，否则留下指向已释放物理页的 PTE）：
 *   ① 撤 D 的 PTE + invlpg（锁外，AS 叶锁）
 *   ② erase D + unbind + 对仍存活的共享 proxy sweep + destroy D（vm 写锁）
 *
 * 锁：split / erase / unbind 在 vm 写锁内；PTE 撤除必须在放掉 vm 锁之后做，
 * 两段式（LockDiscipline：AS.lock 是叶锁，不得与 vm.lock 嵌套）。
 * ════════════════════════════════════════════════════════════════════════ */

/* 一次 munmap 最多切出多少个待删区间。超过则整笔 -ENOMEM（改元数据之前判定）。 */
constexpr uint32_t MAX_MUNMAP_RANGES = 32;

int64_t do_munmap(process* p, x64_standard_context_v2* frame)
{
    const uint64_t addr   = frame->rdi;
    const uint64_t length = frame->rsi;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] munmap: process has no vm/as\n");
        return -EINVAL;
    }
    if ((addr & PAGE_MASK_4K) != 0) {
        pr_warn("[usys] munmap: unaligned addr=0x%llx -> EINVAL\n",
                (unsigned long long)addr);
        return -EINVAL;
    }
    if (length == 0) return 0;                       /* no-op */
    if (length > UINT64_MAX - PAGE_MASK_4K) {
        pr_warn("[usys] munmap: len overflow -> ENOMEM\n");
        return -ENOMEM;
    }
    const uint64_t bytes = (length + PAGE_MASK_4K) & ~PAGE_MASK_4K;
    if (addr >= USER_VA_ARENA_TOP || bytes > USER_VA_ARENA_TOP - addr) {
        pr_warn("[usys] munmap: range crosses user half -> EINVAL\n");
        return -EINVAL;
    }
    const uint64_t end = addr + bytes;

    ummu_interval_t* doomed[MAX_MUNMAP_RANGES];
    uint32_t ndoomed = 0;

    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);

        /* ── 第一遍：只做段数预检（文件背衬与匿名背衬同等处理）──
         * 空洞跳过；段数超限在改任何元数据之前整笔 -ENOMEM。 */
        uint64_t cur = addr;
        uint32_t seg_count = 0;
        while (cur < end) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) {
                ummu_interval_t* next = p->vm->find_first_at_or_after(cur);
                if (next == nullptr || next->vbase >= end) break;
                cur = next->vbase;                   /* 跨过空洞 */
                continue;
            }
            const uint64_t dend = (iv->vend < end) ? iv->vend : end;

            ++seg_count;
            if (seg_count > MAX_MUNMAP_RANGES) {
                pr_warn("[usys] munmap: too many VMA segments (>%u) -> ENOMEM\n",
                        (unsigned)MAX_MUNMAP_RANGES);
                return -ENOMEM;
            }
            cur = dend;
        }

        /* ── 第二遍：切分并收集 D ──
         * D 保留在树里，等 PTE 撤完再出表；单用户线程 0.0.x 不会有人并发访问。 */
        cur = addr;
        while (cur < end) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) {
                ummu_interval_t* next = p->vm->find_first_at_or_after(cur);
                if (next == nullptr || next->vbase >= end) break;
                cur = next->vbase;
                continue;
            }
            const uint64_t dend = (iv->vend < end) ? iv->vend : end;

            ummu_interval_t* mid = iv;
            if (mid->vbase < cur) {
                ummu_interval_t* right = nullptr;
                const int split_rc = ummu_interval_split(mid, cur, &right);
                if (split_rc < 0 || right == nullptr) {
                    pr_err("[usys] munmap: split@0x%llx failed -> ENOMEM\n",
                           (unsigned long long)cur);
                    return -ENOMEM;
                }
                mid = right;
            }
            if (mid->vend > dend) {
                ummu_interval_t* right = nullptr;
                const int split_rc = ummu_interval_split(mid, dend, &right);
                if (split_rc < 0 || right == nullptr) {
                    pr_err("[usys] munmap: split@0x%llx failed -> ENOMEM\n",
                           (unsigned long long)dend);
                    return -ENOMEM;
                }
            }
            doomed[ndoomed++] = mid;
            cur = dend;
        }
    }

    /* ── ① 撤 PTE（放掉 vm 锁；AS 叶锁）── */
    for (uint32_t i = 0; i < ndoomed; ++i) {
        unmap_interval_ptes(p->as, doomed[i], doomed[i]->vbase, doomed[i]->vend);
    }

    /* ── ② 元数据：出表 → unbind → 存活 proxy sweep → destroy D ── */
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        for (uint32_t i = 0; i < ndoomed; ++i) {
            (void)p->vm->erase_interval(*doomed[i]);
                        if (ummu_interval_teardown_sweep(doomed[i]) < 0) {
                pr_err("[usys] munmap: teardown_sweep failed\n");
            }
        }
    }

    pr_info("[usys] munmap addr=0x%llx len=%llu pages=%llu segs=%u -> 0\n",
            (unsigned long long)addr, (unsigned long long)length,
            (unsigned long long)(bytes >> 12), (unsigned)ndoomed);
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * brk — nr=12 / class=1（0.0.2）
 *
 * 参数：rdi=addr（新的绝对 program break；0 = 查询）。返回新 brk / -errno。
 *
 * 三层窗口（草案 §15）：用户可见 process.brk 精确到字节；heap VMA 的 vend 与
 * 顶 binding.bytes 按页对齐；懒 anon proxy 的 window_size 一次到顶、永不改。
 *
 * 增长：
 *   · 页内增长（align_up 不变）只改 process.brk；
 *   · 顶段存在且 prot 是默认 RW → 原地扩 vend 与该段顶部 binding.bytes；
 *   · 否则（堆空 / 顶段被 mprotect 改过权限）→ 在 [old_vend, need_vend)
 *     新建 RW interval + 新懒 proxy（window_size = TOP - old_vend）；
 *   · 不建任何 PTE：首次访问才 #PF → fetch_page。
 *
 * 收缩：
 *   · 先撤 [need_vend, old_vend) 的 PTE，再改/删 VMA 与 binding，最后对存活
 *     proxy sweep 释放孤儿页；缩回 start_brk 后堆为空，再增长按新建路径重建，
 *     旧内容不保留（Linux shrink 语义）。
 *
 * 锁：元数据在 vm 写锁内；PTE 撤除在放锁后做（两段式）。
 * ════════════════════════════════════════════════════════════════════════ */

int64_t brk_grow(process* p, uint64_t addr, uint64_t old_vend, uint64_t need_vend)
{
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);

        /* 与后邻 VMA 冲突？[old_vend, need_vend) 里只要有一页落在别的 interval
         * 上就 -ENOMEM。
         *   · find_by_vaddr(old_vend)：抓「起点 < old_vend、跨过 old_vend」的
         *     interval，以及恰好从 old_vend 起始的相邻段；
         *   · find_first_at_or_after(old_vend) 的 vbase < need_vend：抓起点落在
         *     增长窗口内部、且不与 need_vend-1 同页的 interval（只探测末端会漏）。
         * 单点探测 find_by_vaddr(need_vend-1) 不足以覆盖中间空洞后的区间。 */
        if (p->vm->find_by_vaddr(old_vend) != nullptr) {
            pr_warn("[usys] brk: grow to 0x%llx hits VMA at old_vend -> ENOMEM\n",
                    (unsigned long long)need_vend);
            return -ENOMEM;
        }
        {
            ummu_interval_t* next = p->vm->find_first_at_or_after(old_vend);
            if (next != nullptr && next->vbase < need_vend) {
                pr_warn("[usys] brk: grow to 0x%llx overlaps VMA at 0x%llx -> ENOMEM\n",
                        (unsigned long long)need_vend,
                        (unsigned long long)next->vbase);
                return -ENOMEM;
            }
        }

        /* 找当前 heap 顶段：old_brk-1 所在的 interval，且其 vend 必须等于
         * 当前页对齐上界、且起点不低于 start_brk（防止误认别的映射）。 */
        ummu_interval_t* top = nullptr;
        if (old_vend > p->start_brk) {
            top = p->vm->find_by_vaddr(old_vend - 1);
            if (top != nullptr &&
                (top->vend != old_vend || top->vbase < p->start_brk)) {
                top = nullptr;
            }
        }

        bool extended = false;
        if (top != nullptr) {
            const bool heap_rw = (top->prot.is_writeable != 0) &&
                                 (top->prot.is_readable != 0) &&
                                 (top->prot.is_executable == 0);
            if (heap_rw) {
                binding_t* b = top->find_binding(old_vend - 1);
                if (b != nullptr && b->host != nullptr) {
                    const uint64_t newbytes = need_vend - b->vbase;
                    if (b->host_off <= b->host->window_size &&
                        newbytes <= b->host->window_size - b->host_off) {
                        top->vend = need_vend;      /* H2 */
                        b->bytes  = newbytes;       /* H3 */
                        extended  = true;
                    }
                }
            }
        }

        if (!extended) {
            /* 堆空 / 顶段非 RW：新建一段 RW，并给它一个新的懒 anon proxy。
             * 不复用旧 proxy 的窗口（任务口径：window_size = TOP - old_vend，
             * host_off = 0），旧窗口留给旧段继续持有。 */
            const uint64_t span = need_vend - old_vend;
            ummu_interval_t* niv = nullptr;
            const int icrc = ummu_interval_create(
                old_vend, span >> 12, user_rw_pgaccess(), &niv);
            if (icrc < 0 || niv == nullptr) {
                pr_err("[usys] brk: interval_create failed rc=%d -> ENOMEM\n", icrc);
                return -ENOMEM;
            }
            niv->owner_slot = p->vm;
            if (!p->vm->insert_interval(*niv)) {
                (void)ummu_interval_destroy(niv);
                pr_err("[usys] brk: interval insert failed -> ENOMEM\n");
                return -ENOMEM;
            }

            const uint64_t win = USER_VA_ARENA_TOP - old_vend;
            content_host_t* hz = nullptr;
            const int zrc = ummu_host_zero_create(win, &hz);
            if (zrc < 0 || hz == nullptr) {
                (void)p->vm->erase_interval(*niv);
                (void)ummu_interval_destroy(niv);
                pr_err("[usys] brk: zero host create failed rc=%d -> ENOMEM\n", zrc);
                return -ENOMEM;
            }
            const int brc = ummu_bind(niv, hz, old_vend, span, 0);
            if (brc < 0) {
                (void)ummu_host_put(hz);
                (void)p->vm->erase_interval(*niv);
                (void)ummu_interval_destroy(niv);
                pr_err("[usys] brk: bind failed rc=%d -> ENOMEM\n", brc);
                return -ENOMEM;
            }
            /* bind 成功：绑定引用已在 ummu_bind 内 +1，放弃创建引用。 */
            (void)ummu_host_put(hz);
            niv->fault = ummu_fault_default;
        }

        p->brk = addr;
    }

    pr_info("[usys] brk grow old_vend=0x%llx need=0x%llx brk=0x%llx -> 0\n",
            (unsigned long long)old_vend, (unsigned long long)need_vend,
            (unsigned long long)addr);
    return (int64_t)addr;
}

int64_t brk_shrink(process* p, uint64_t addr, uint64_t old_vend, uint64_t need_vend)
{
    ummu_interval_t* doomed[MAX_MUNMAP_RANGES];
    uint32_t ndoomed = 0;

    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);

        /* 从 need_vend 向上收集 [need_vend, old_vend) 内的 interval。
         * need_vend 可能落在某个 interval 中间（mprotect 切出的顶段）→ 先切开；
         * 若某 interval 越过 old_vend（防御，正常 heap 顶段止于 old_vend）→
         * 在 old_vend 处切开，只删逻辑上属于堆的部分。 */
        uint64_t cur = need_vend;
        while (cur < old_vend) {
            ummu_interval_t* iv = p->vm->find_first_at_or_after(cur);
            if (iv == nullptr || iv->vbase >= old_vend) break;

            if (iv->vbase < need_vend) {
                ummu_interval_t* right = nullptr;
                const int split_rc = ummu_interval_split(iv, need_vend, &right);
                if (split_rc < 0 || right == nullptr) {
                    pr_err("[usys] brk shrink: split@0x%llx failed -> ENOMEM\n",
                           (unsigned long long)need_vend);
                    return -ENOMEM;
                }
                iv = right;
            }
            if (iv->vend > old_vend) {
                ummu_interval_t* right = nullptr;
                const int split_rc = ummu_interval_split(iv, old_vend, &right);
                if (split_rc < 0 || right == nullptr) {
                    pr_err("[usys] brk shrink: split@0x%llx failed -> ENOMEM\n",
                           (unsigned long long)old_vend);
                    return -ENOMEM;
                }
            }
            if (ndoomed >= MAX_MUNMAP_RANGES) {
                pr_warn("[usys] brk shrink: too many segments (>%u) -> ENOMEM\n",
                        (unsigned)MAX_MUNMAP_RANGES);
                return -ENOMEM;
            }
            doomed[ndoomed++] = iv;
            cur = iv->vend;
        }
    }

    /* ① 先撤 PTE（锁外，AS 叶锁）。 */
    for (uint32_t i = 0; i < ndoomed; ++i) {
        unmap_interval_ptes(p->as, doomed[i], doomed[i]->vbase, doomed[i]->vend);
    }

    /* ② 出表 → unbind → 存活 proxy sweep → destroy。 */
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        for (uint32_t i = 0; i < ndoomed; ++i) {
            (void)p->vm->erase_interval(*doomed[i]);
                        if (ummu_interval_teardown_sweep(doomed[i]) < 0) {
                pr_err("[usys] brk shrink: teardown_sweep failed\n");
            }
        }
    }

    p->brk = addr;
    pr_info("[usys] brk shrink old_vend=0x%llx need=0x%llx brk=0x%llx segs=%u -> 0\n",
            (unsigned long long)old_vend, (unsigned long long)need_vend,
            (unsigned long long)addr, (unsigned)ndoomed);
    return (int64_t)addr;
}

int64_t do_brk(process* p, x64_standard_context_v2* frame)
{
    const uint64_t addr = frame->rdi;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] brk: process has no vm/as\n");
        return -ENOMEM;
    }
    if (addr == 0) return (int64_t)p->brk;          /* 查询 */
    if (addr < p->start_brk || addr >= USER_VA_ARENA_TOP) {
        pr_warn("[usys] brk: addr=0x%llx out of [0x%llx, TOP) -> ENOMEM\n",
                (unsigned long long)addr,
                (unsigned long long)p->start_brk);
        return -ENOMEM;
    }

    const uint64_t old_brk  = p->brk;
    const uint64_t old_vend = (old_brk + PAGE_MASK_4K) & ~PAGE_MASK_4K;
    const uint64_t need_vend = (addr + PAGE_MASK_4K) & ~PAGE_MASK_4K;

    /* 页内抬升/回落（含 addr == old_brk）：只改精确 break，不动 VMA/binding。 */
    if (need_vend == old_vend) {
        p->brk = addr;
        return (int64_t)addr;
    }
    if (need_vend > old_vend) return brk_grow(p, addr, old_vend, need_vend);
    return brk_shrink(p, addr, old_vend, need_vend);
}

/* ════════════════════════════════════════════════════════════════════════
 * exit — nr=60 / class=2（0.1 线程语义，T1）
 *
 * 只退**调用线程**：
 *   · 记录本线程退出码；clear_child_tid 只写 0（T1 无 futex，不唤醒）；
 *   · 本线程置 zombie；
 *   · 原子递减 process->thread_count；**只有减到 0 的那个线程**才写
 *     process->exit_status / termination 并置 process zombie；
 *   · 释放本线程的 AddressSpace 引用；切走。
 *
 * 不释放 AddressSpace / 页表 / 内核栈 / TCB：它们由收尸者
 * release_user_process 在整组线程离核后统一处理（线程跑在自己的内核栈上，
 * 不能自己释放自己）。
 * 本函数永不返回：切走后若调度器返回则是内核 bug → panic。
 * ════════════════════════════════════════════════════════════════════════ */
[[noreturn]] void do_thread_exit(task* t, process* p, x64_standard_context_v2* frame,
                                 uint64_t status)
{
    /* 退出码：本线程 + 已保存的用户上下文副本（收尸/诊断读）。 */
    t->exit_status       = status;
    t->priv_ctx.rdi      = status;
    if (t->uctx != nullptr) t->uctx->xtd_ctx.rdi = status;

    /* clear_child_tid：写 0 后 futex_wake(addr, 1)（0.1 v1 join）。
     * 写失败（页面不可写）不影响线程退出——join 侧最多轮询超时。
     * 本函数在带 clear_child_tid 的普通 exit 路径上由 priv shadow（IF=1）调用；
     * 组终止路径同样已在 priv_stack。 */
    if (t->clear_child_tid != 0) {
        const int mk = user_mem::write_u64(p, t->clear_child_tid, 0);
        if (mk < 0) {
            pr_warn("[usys] exit tid=%llu clear_child_tid=0x%llx write failed\n",
                    (unsigned long long)t->get_tid(),
                    (unsigned long long)t->clear_child_tid);
        } else {
            (void)futex_wake_internal(p, t->clear_child_tid, 1);
        }
    }

    bool ok = false;
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        ok = t->set_zombie();
    }
    if (!ok) {
        panic_v2(frame, "user syscall exit: set_zombie() rejected state");
    }

    /* 死亡统一出口：唤醒「杀了等它死」的等待者（task_lock 已释放）。 */
    kill_waiter_on_death(t);

    /* 进程级判定：thread_count 原子递减，归零者唯一宣布 process zombie。
     * zombie 标志由 threads_lock 保护；thread_count 本身用原子，读侧
     * （thread_spawn 拒绝 / zombie_observe）不需要 seq 一致。 */
    bool last = false;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        const uint32_t rem = __atomic_sub_fetch(&p->thread_count, 1u,
                                                __ATOMIC_ACQ_REL);
        if (rem == 0) {
            /* 进程终止码已被权威终止者（exit_group / fault）钉死时，最后一个
             * 线程只置 zombie，不覆盖 exit_status / termination（§7.2 的闸）。 */
            if (!p->termination_locked) {
                p->exit_status      = status;
                p->termination.kind = (uint8_t)termination_kind_t::exited;
            }
            p->zombie = true;
            last = true;
        }
    }

    /* 释放本线程的 AS 引用（最后一个线程退出后 refcount 归零，但真正 delete
     * 仍留给 reaper；先退出的线程绝不能析构别的核还在用的 AS）。 */
    if (t->uctx != nullptr && t->uctx->as_ref_held) {
        t->uctx->as_ref_held = false;
        t->uctx->as->put_ref();
    }

    if (last) {
        pr_info("[usys] exit tid=%llu pid=%llu status=%llu -> last thread, process zombie\n",
                (unsigned long long)t->get_tid(),
                (unsigned long long)p->pid,
                (unsigned long long)status);
    } else {
        pr_info("[usys] exit tid=%llu pid=%llu status=%llu -> thread zombie (count=%u)\n",
                (unsigned long long)t->get_tid(),
                (unsigned long long)p->pid,
                (unsigned long long)status,
                (unsigned)__atomic_load_n(&p->thread_count, __ATOMIC_ACQUIRE));
    }

    get_self_scheduler()->next_task_with_routine();

    /* 走到这里说明调度器在当前栈上返回了（v0.0.0 不应发生：
     * 切走路径会换栈/换帧）。不能 iretq 回用户态继续跑一个 zombie。 */
    panic_v2(frame, "user syscall exit: scheduler returned to exit path");
}

/* exit_group — nr=231 / class=2：组终止（同组所有线程一起死）。
 *
 * 与 ring3 致命 fault 共用 do_group_terminate（见 user/group_terminate.h 与
 * user_terminate_signal_draft.md §7），但**不在 int-227 直通栈上广播**：
 * 本入口运行在每核 TSS.rsp0 共享栈、IF=0；广播要跨核摘兄弟的 deadline 节点
 * （returnable IPI 要求 IF=1），而一旦在此栈上开中断被抢占，保存现场会因
 * rsp 不在任务 priv_stack 而触发 kthread_common_save OOR（2026-12-10 TCG
 * 间歇性 panic 的根因）。
 *
 * 因此这里只做「登记自发起状态 + 落 priv shadow」：与 fault 同一条跳板，
 * 由 group_terminate_main 在 priv_stack（IF=1、可安全抢占）上发起广播。 */
[[noreturn]] void do_exit_group(task* t, process* p, x64_standard_context_v2* frame,
                                uint64_t status)
{
    (void)frame;
    (void)p;
    t->self_exit_status  = status;
    t->self_exit_pending = true;

    user_prepare_group_terminate_redirect(t);
    asm volatile("cli" ::: "memory");   // 切栈前关中断（原子加载桩内亦有 cli 兜底）
    t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry

    panic_v2(frame, "exit_group shadow atomic_load returned (status=%llu)",
             (unsigned long long)status);
}

/* 兼容包装：旧调用点仍写 do_exit，语义 = 线程退出。
 *
 * 带 clear_child_tid 的普通 exit 必须落到 priv shadow（IF=1）才能安全
 * `timer_cancel_sync`（join 等待者可能带 futex 超时）。没有 clear_child_tid
 * 时保持原直通路径，零额外代价。 */
[[noreturn]] void do_exit(task* t, process* p, x64_standard_context_v2* frame,
                          uint64_t status)
{
    if (t->clear_child_tid != 0) {
        t->self_thread_exit_status  = status;
        t->self_thread_exit_pending = true;
        user_prepare_thread_exit_redirect(t);
        asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
        t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry
        panic_v2(frame, "thread_exit shadow atomic_load returned (status=%llu)",
                 (unsigned long long)status);
    }
    do_thread_exit(t, p, frame, status);
}

/* ════════════════════════════════════════════════════════════════════════
 * nanosleep — nr=35 / class=2（v0.0.0.1）
 *
 * 参数：rdi = 相对纳秒（标量，不读用户内存；见 usercall_abi.h 头注）。
 * 返回：0 = 睡满醒来；> SPARROW_NANOSLEEP_MAX_NS → -EINVAL。
 *
 * 执行：dispatcher 已把用户帧存进 uctx 并置 choose=u_ctx；这里只把返回值
 * 写进 frame->rax，再由 user_task_sleep_hres 置 blocked + 挂 deadline 队列
 * 并切走。到点由时钟 ISR 唤醒，sched() 按 choose==u_ctx 从 uctx iret 回
 * 用户态 —— 那就是 int 227 的返回现场，rax 是这里写下的 0。
 *
 * 为什么不直接调 kthread_sleep_hres：那个入口从 context->rdi 取微秒，并把
 * 帧存进 priv_ctx；本路径必须存进 uctx（CS.RPL 分流在共享的
 * sleep_hres_commit -> kthread_common_save 内完成）。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_nanosleep(task* t, x64_standard_context_v2* frame)
{
    const uint64_t ns = frame->rdi;
    if (ns > SPARROW_NANOSLEEP_MAX_NS) {
        pr_warn("[usys] nanosleep: ns=%llu over cap=%llu -> EINVAL\n",
                (unsigned long long)ns,
                (unsigned long long)SPARROW_NANOSLEEP_MAX_NS);
        return -EINVAL;
    }

    /* 向上取整：1..999 ns 也要睡到下一个 µs，不能退化成「不睡」。 */
    const uint64_t us = (ns + (SPARROW_NS_PER_US - 1)) / SPARROW_NS_PER_US;

    /* NOTICE 级：串口只放行 NOTICE 及以上，INFO 会停在环里。
     * now/deadline 是为了事后从日志核对「确实睡满」，不依赖用户态时钟。 */
    const uint64_t now_us = ktime::get_microsecond_stamp();
    pr_notice("[usys] nanosleep tid=%llu req_us=%llu now_us=%llu deadline_us=%llu -> block\n",
              (unsigned long long)t->get_tid(), (unsigned long long)us,
              (unsigned long long)now_us, (unsigned long long)(now_us + us));

    frame->rax = 0;                       // 醒来看到的是 uctx 里这一份
    user_task_sleep_hres(t, frame, us);   // 成功路径永不返回
    return 0;                             // 不可达：仅给编译器一个出口
}

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.0.1 VFS 接线（M3-3）：openat / read / close / lseek / fstat
 *                          + write 全 fd 走 VFS（0.2.0.x D-3 起）
 *
 * 契约：Docs/vfs/vfs_0.2.0.1_vfs_usercall.md §3（语义与错误码）、
 *       §2（fd 表）、§6（明确不做）；WBS M3-3 / §13 D-3。
 *
 * 三条共同边界：
 *   · **fd 全走 VFS 表**（D-3 起 D12 废止；fd 数暂定无限，2026-12-14）：
 *     0/1/2 是进程创建时装上的普通 tmpfs 文件，`read(0)` 读到 EOF 返回 0、
 *     `close(1)` 合法，编号非法或表项不存在 → -EBADF。
 *   · **没有 view 就没有路径**：`p->view == nullptr` 时 openat → -ENOENT，
 *     不偷偷落到某个 default view（Q16 口径）。
 *   · **用户指针只经 user_mem**：坏页 / 非驻留 / 不可写 → -EFAULT，绝不在
 *     内核里替用户触发缺页（内核态 #PF 会 panic）。
 *
 * 为什么这些调用必须是 class 1 SHADOW（不能像 mmap 那样走 IF=0 直通）：
 * VFS 路径会拿 `kmutex`（fd_lock）、`krwlock`、`i_rwsem`，IF=0 下睡眠非法。
 * 它们只在 `user_syscall_shadow_main`（priv_stack、IF=1）里执行；
 * `user_syscall_dispatch` **不为**这些 nr 加直通分支，落在那里按 -ENOSYS。
 * ════════════════════════════════════════════════════════════════════════ */

/* 用户可见路径上限（含结尾 NUL）：openat 的 path 超过 1024 B 无 NUL →
 * -ENAMETOOLONG。 */
constexpr uint64_t USYS_PATH_MAX  = 1024;
/* read / write 每次搬进/搬出内核缓冲的块大小（栈上，无堆分配）。 */
constexpr uint64_t USYS_VFS_CHUNK = 1024;

/* fd 参数是否落在用户可见的 VFS 编号空间 [0, VFS_FD_LIMIT)。
 * 先在这里挡一次：uint64 → int 的窄化转换对巨值会截断成「像是个小 fd」，
 * 不能把截断后的值交给 vfs_fd_get 判。每进程 fd 数暂定无限（2026-12-14），
 * 这里只挡 int 表达不了的值与负数语义（rdi 是 uint64，负 fd 会变成巨值）。 */
inline bool vfs_fd_arg_ok(uint64_t fd)
{
    return fd < (uint64_t)VFS_FD_LIMIT;
}

/* 从用户 VA 拷 NUL 结尾路径到内核 dst（cap 字节，含 NUL）。
 *
 * 为什么按**页边界**分块而不是一次 `read_span(uva, cap)`：
 * 短路径常落在页尾（如 "/a" 后紧跟未映射页），一次性读满 cap 会把
 * 「NUL 之后的字节」也当必须可读，从而误报 -EFAULT。这里只读到
 * 「本页末尾」或「NUL」为止，两者取先到者。
 *
 * 返回：0 = 已拷入且 NUL 结尾；-EFAULT = 坏指针/坏页；-ENAMETOOLONG = cap 内无 NUL。 */
int copy_cstr_from_user(process* p, uint64_t uva, char* dst, uint64_t cap)
{
    if (p == nullptr || dst == nullptr || cap == 0) return -EFAULT;

    uint64_t done = 0;
    while (done < cap) {
        uint64_t chunk = 0x1000ull - ((uva + done) & PAGE_MASK_4K);
        if (chunk > cap - done) chunk = cap - done;

        const int k = user_mem::read_span(p, uva + done, dst + done, chunk);
        if (k < 0) return -EFAULT;

        for (uint64_t i = 0; i < chunk; ++i) {
            if (dst[done + i] == '\0') return 0;
        }
        done += chunk;
    }
    return -ENAMETOOLONG;
}

/* usys_path_base 的 view 守卫落点。两个调用点的检查顺序不同，这里显式保留：
 *   · chdir 先看 view，再拷路径（`before_copy`）；
 *   · openat 先拷路径、先打相对 cwd 的告警，再看 view（`after_copy`）。
 * 顺序不同 = 同一个坏指针 + 无 view 时先报哪一个错误；行为/错误码逐字不变。 */
enum class usys_view_gate {
    before_copy,
    after_copy,
};

/* usys_path_base — 「用户路径拷入 + 相对路径 cwd 快照 + view 守卫」的唯一实现。
 *
 * 返回 0：dst 已 NUL 结尾；相对路径时 *snap 已 path_get、*base 指向 *snap、
 *         *have_snap = true；绝对路径时 *base = nullptr、*have_snap = false
 *         （绝对路径绝不碰 cwd）。
 * 返回 <0：已按 tag 打过对应告警，调用者直接返回该 -errno。
 *
 * 锁口径（R2）：cwd_lock 内只做 path_get 快照，walk 在锁外；调用方在 walk
 * 结束、无论成败都要对 *have_snap 的 *snap 做 path_put。
 *
 * rel_log：相对路径且 cwd 为空时是否先打一条告警。openat 打（历史行为），
 * chdir 不打（其快照失败静默返回 -ENOENT）。 */
int usys_path_base(process* p, uint64_t path_uva, const char* tag,
                   char* dst, uint64_t cap, path_t* snap,
                   const path_t** base, bool* have_snap,
                   usys_view_gate gate, bool rel_log)
{
    if (gate == usys_view_gate::before_copy && p->view == nullptr) {
        pr_warn("[usys] %s: process has no view -> ENOENT\n", tag);
        return -ENOENT;
    }

    const int ck = copy_cstr_from_user(p, path_uva, dst, cap);
    if (ck < 0) {
        pr_warn("[usys] %s: bad path ptr 0x%llx -> %s\n", tag,
                (unsigned long long)path_uva,
                (ck == -EFAULT) ? "EFAULT" : "ENAMETOOLONG");
        return ck;
    }

    if (rel_log && dst[0] != '/' && p->cwd.dentry == nullptr) {
        pr_warn("[usys] %s: relative path without cwd -> ENOENT\n", tag);
        return -ENOENT;
    }

    if (gate == usys_view_gate::after_copy && p->view == nullptr) {
        pr_warn("[usys] %s: process has no view -> ENOENT\n", tag);
        return -ENOENT;
    }

    *base     = nullptr;
    *have_snap = false;
    if (dst[0] != '/') {
        /* 相对路径必须拿 cwd 的快照：另一个线程 chdir 会把旧 cwd 的引用放掉，
         * 直接传 &p->cwd 会与替换竞争（walk 中途 dentry 归零）。 */
        {
            spinlock_interrupt_about_guard g(p->cwd_lock);
            if (p->cwd.dentry != nullptr) {
                *snap = p->cwd;
                path_get(*snap);
                *have_snap = true;
            }
        }
        if (!*have_snap) return -ENOENT;
        *base = snap;
    }
    return 0;
}

/* 用户路径首字节探测：newfstatat / statfs 的「空 path」分支只看这一个字节
 * （AT_EMPTY_PATH / -ENOENT），不必把整串拷进来。返回 0 时 *empty 已填；
 * <0 = -EFAULT（坏指针/坏页，与 copy_cstr_from_user 同口径）。 */
int usys_path_is_empty(process* p, uint64_t path_uva, bool* empty)
{
    char c = 0;
    const int k = user_mem::read_span(p, path_uva, &c, 1);
    if (k < 0) return -EFAULT;
    *empty = (c == '\0');
    return 0;
}

/* ── 双路径基座（J3：rename / link / symlink）─────────────────────────
 *
 * 两个用户串各自拷进内核、各自按需取 cwd 快照。`old_is_path` / `new_is_path`
 * 为 false 的槽是「用户串但不是路径」——只有 symlink 的 target：
 *   · 不做 cwd 解析（链接内容相对**链接自身所在目录**，不是相对 cwd，
 *     见 vfs_symlink 的 target 契约）；
 *   · 不看 cwd 是否为空（无 cwd 也能建符号链接）；
 *   · view 守卫由另一槽的 `usys_path_base` 承担，这里只按同口径报坏指针/超长。
 *
 * 释放纪律（§8 R2）：两份快照都带引用，**两个出口都要放**；顺序固定
 * 「先 new 后 old」（与获取顺序相反），且调用点一律在 walk 之后、锁外调用
 * `usys_dual_release`——`cwd_lock` 内绝不 `path_put`。
 */
struct usys_dual_base {
    char          path_old[USYS_PATH_MAX];
    char          path_new[USYS_PATH_MAX];
    path_t        snap_old{};
    path_t        snap_new{};
    const path_t* base_old = nullptr;
    const path_t* base_new = nullptr;
    bool          have_old = false;
    bool          have_new = false;
};

int usys_dual_path_base(process* p, uint64_t old_uva, const char* old_tag,
                        bool old_is_path, uint64_t new_uva, const char* new_tag,
                        bool new_is_path, usys_dual_base* d)
{
    /* old 先拷：两个指针都坏时先报 oldpath，与取参顺序一致。 */
    if (old_is_path) {
        const int ck = usys_path_base(p, old_uva, old_tag, d->path_old,
                                      sizeof d->path_old, &d->snap_old,
                                      &d->base_old, &d->have_old,
                                      usys_view_gate::after_copy, true);
        if (ck < 0) return ck;
    } else {
        const int ck = copy_cstr_from_user(p, old_uva, d->path_old,
                                           sizeof d->path_old);
        if (ck < 0) {
            pr_warn("[usys] %s: bad ptr 0x%llx -> %s\n", old_tag,
                    (unsigned long long)old_uva,
                    (ck == -EFAULT) ? "EFAULT" : "ENAMETOOLONG");
            return ck;
        }
    }

    int ck;
    if (new_is_path) {
        ck = usys_path_base(p, new_uva, new_tag, d->path_new, sizeof d->path_new,
                            &d->snap_new, &d->base_new, &d->have_new,
                            usys_view_gate::after_copy, true);
    } else {
        ck = copy_cstr_from_user(p, new_uva, d->path_new, sizeof d->path_new);
        if (ck < 0) {
            pr_warn("[usys] %s: bad ptr 0x%llx -> %s\n", new_tag,
                    (unsigned long long)new_uva,
                    (ck == -EFAULT) ? "EFAULT" : "ENAMETOOLONG");
        }
    }
    if (ck < 0) {
        /* 失败出口：old 若已拿到快照，在这里放掉（锁外，单份释放）。 */
        if (d->have_old) {
            path_put(d->snap_old);
            d->have_old = false;
        }
        return ck;
    }
    return 0;
}

/* 双路径快照的统一释放点（先 new 后 old，§8 R2）。幂等：放过即清标志。 */
void usys_dual_release(usys_dual_base* d)
{
    if (d->have_new) {
        path_put(d->snap_new);
        d->have_new = false;
    }
    if (d->have_old) {
        path_put(d->snap_old);
        d->have_old = false;
    }
}

/* ── openat(2)：rdi=dirfd, rsi=用户路径, rdx=flags, rcx=mode ──
 * dirfd 只认 AT_FDCWD（真 dirfd 语义未做）；绝对路径直接 walk，
 * 相对路径从 process::cwd 解析（D14）。成功返回 fd（最小空位；0/1/2 已被
 * 标准文件占住，所以通常是 3 起）；失败 -errno。 */
int64_t do_openat(process* p, x64_standard_context_v2* frame)
{
    const int64_t  dirfd    = (int64_t)frame->rdi;
    const uint64_t path_uva = frame->rsi;
    const uint32_t flags    = (uint32_t)frame->rdx;
    const uint32_t mode     = (uint32_t)frame->rcx;

    if (dirfd != AT_FDCWD) {
        pr_warn("[usys] openat: dirfd=%lld (only AT_FDCWD) -> EINVAL\n",
                (long long)dirfd);
        return -EINVAL;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "openat", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    file_t* f = nullptr;
    const int oret = vfs_open(p->view, {base, path}, {flags, mode}, &f);
    if (have_snap) path_put(cwd_snap);
    if (oret < 0) return oret;

    /* vfs_open 给的这 1 个引用在 alloc 成功时由表项接管；
     * alloc 失败则必须由我们放掉，否则 file/inode 泄漏。 */
    int fd = -1;
    const int aret = vfs_fd_alloc(p, f, &fd);
    if (aret < 0) {
        pr_warn("[usys] openat: fd alloc failed (%d) -> release file\n", aret);
        vfs_file_put(f);
        return aret;
    }
    return fd;
}

/* ── mkdir(2)：rdi=用户路径, rsi=mode ──
 * mode 只落进 inode 权限位，**不做任何权限判定**（0.2.0.2 D-a allow-all）。
 * 绝对路径直接 walk；相对路径从 process::cwd 解析（与 openat 同口径）。
 * 成功 0，失败直接透传 vfs_mkdir 的 -errno。 */
int64_t do_mkdir(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint32_t mode     = (uint32_t)frame->rsi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "mkdir", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_mkdir(p->view, base, path, mode);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── mknod(133)：rdi=用户路径, rsi=mode, rdx=dev（0.2.2.5 S3）──
 * 路径复制/相对 cwd/view 守卫与 mkdir 同款；dev 截/验 32-bit（超范围
 * -EINVAL），按 new_encode_dev 风格原样落 i_rdev；vfs_mknod 只建节点
 * inode（S_IFBLK 不 publish content_tree），真正的设备解析在 open。 */
int64_t do_mknod(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint32_t mode     = (uint32_t)frame->rsi;
    const uint64_t dev      = frame->rdx;

    if (dev > 0xffffffffull) {
        pr_warn("[usys] mknod: dev=0x%llx > 32-bit -> EINVAL\n",
                (unsigned long long)dev);
        return -EINVAL;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "mknod", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_mknod(p->view, {base, path}, mode, (uint32_t)dev);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── rmdir(2)：rdi=用户路径 ──
 * 非目录 → -ENOTDIR、非空 → -ENOTEMPTY、名字 "." / ".." → -EINVAL（VFS 口径）。
 * 成功 0，失败直接透传 -errno。 */
int64_t do_rmdir(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "rmdir", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_rmdir(p->view, base, path);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── unlink(2)：rdi=用户路径 ──
 * 对目录 → -EISDIR、名字 "." / ".." → -EINVAL（VFS 口径）。
 * 成功 0，失败直接透传 -errno。 */
int64_t do_unlink(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "unlink", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_unlink(p->view, base, path);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── rename(2)：rdi=oldpath, rsi=newpath ──
 * rename(82) 没有 flags 参数，`RENAME_NOREPLACE` / `renameat2(316)` 不在本版
 * 面上（草案 §2 非目标），这里恒定传 0。跨 sb → -EXDEV 等语义全在 VFS 层。
 * 成功 0，失败直接透传 -errno。 */
int64_t do_rename(process* p, x64_standard_context_v2* frame)
{
    const uint64_t old_uva = frame->rdi;
    const uint64_t new_uva = frame->rsi;

    usys_dual_base d;
    const int ck = usys_dual_path_base(p, old_uva, "rename", true,
                                       new_uva, "rename", true, &d);
    if (ck < 0) return ck;

    /* 两个 base 各自独立：old 相对 old 的 cwd 快照，new 相对 new 的。
     * 同一 cwd 时就是两份等价快照，不做「同 cwd 只取一份」的优化（D-d 口径：
     * 没有测量数据不加复杂度；两份快照各 2 次原子加，可忽略）。 */
    const int ret = vfs_rename(p->view, {d.base_old, d.path_old},
                               {d.base_new, d.path_new}, 0);
    usys_dual_release(&d);
    return ret;
}

/* ── link(2)：rdi=oldpath, rsi=newpath ──
 * 源必须是已存在的非目录正项；目标最后一段必须不存在（VFS 口径）。
 * 成功 0，失败 -errno（ENOENT/EEXIST/EPERM/EMLINK/EXDEV/EINVAL/ENOMEM）。 */
int64_t do_link(process* p, x64_standard_context_v2* frame)
{
    const uint64_t old_uva = frame->rdi;
    const uint64_t new_uva = frame->rsi;

    usys_dual_base d;
    const int ck = usys_dual_path_base(p, old_uva, "link", true,
                                       new_uva, "link", true, &d);
    if (ck < 0) return ck;

    const int ret = vfs_link(p->view, {d.base_old, d.path_old},
                             {d.base_new, d.path_new});
    usys_dual_release(&d);
    return ret;
}

/* ── symlink(2)：rdi=target, rsi=linkpath（顺序与 Linux 一致）──
 * target 是**链接内容**，只拷入、不按 cwd 解析（相对 target 的基准是链接自身
 * 所在目录，由 walk 时拼）；target 不要求存在（悬空符号链接合法）。
 * linkpath 才是路径：绝对直接 walk，相对从 process::cwd 解析。
 * 成功 0，失败 -errno（EEXIST/EINVAL/ENOENT/ENAMETOOLONG/ENOMEM）。 */
int64_t do_symlink(process* p, x64_standard_context_v2* frame)
{
    const uint64_t target_uva   = frame->rdi;
    const uint64_t linkpath_uva = frame->rsi;

    usys_dual_base d;
    const int ck = usys_dual_path_base(p, target_uva, "symlink target", false,
                                       linkpath_uva, "symlink", true, &d);
    if (ck < 0) return ck;

    const int ret = vfs_symlink(p->view, d.base_new, d.path_new, d.path_old);
    usys_dual_release(&d);
    return ret;
}

/* ── readlink(2)：rdi=path, rsi=用户 buf, rdx=bufsiz ──
 * 不跟随最终符号链接；**不追加 NUL**；返回实际拷贝字节数。
 *   · bufsiz == 0 → -EINVAL（与 vfs_readlink 同口径）；
 *   · 目标超过 syscall 层上限（USYS_PATH_MAX）→ -ENAMETOOLONG，
 *     不把被截断的字节当成功交给用户（草案 §3.2「不要静默截断」）；
 *   · 用户缓冲更小时按用户自己的 bufsiz 截（Linux 口径，调用方自选的容量）；
 *   · 坏用户缓冲 → -EFAULT（内核只写已驻留页）。 */
int64_t do_readlink(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint64_t buf_uva  = frame->rsi;
    const uint64_t bufsiz   = frame->rdx;

    if (bufsiz == 0) {
        pr_warn("[usys] readlink: bufsiz=0 -> EINVAL\n");
        return -EINVAL;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "readlink", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    /* 内核 staging 与 symlink target 同界（USYS_PATH_MAX）：正常的链接目标
     * 在 symlink 创建时就被同一上限卡住，这里不会撞上；撞上说明目标来自
     * 内核侧更长的链接，宁可报 -ENAMETOOLONG 也不交半截字节。 */
    char kbuf[USYS_PATH_MAX];
    const uint64_t cap =
        (bufsiz < (uint64_t)sizeof kbuf) ? bufsiz : (uint64_t)sizeof kbuf;

    const int n = vfs_readlink(p->view, {base, path}, kbuf, (uint32_t)cap);
    if (have_snap) path_put(cwd_snap);
    if (n < 0) {
        pr_warn("[usys] readlink: vfs_readlink(%s) failed (%d)\n", path, n);
        return n;
    }

    if ((uint64_t)n == cap && bufsiz > cap) {
        pr_warn("[usys] readlink: target exceeds %llu B -> ENAMETOOLONG\n",
                (unsigned long long)cap);
        return -ENAMETOOLONG;
    }

    const int k = user_mem::write_span(p, buf_uva, kbuf, (uint64_t)n);
    if (k < 0) {
        pr_warn("[usys] readlink: bad user buf 0x%llx len=%d -> EFAULT\n",
                (unsigned long long)buf_uva, n);
        return -EFAULT;
    }
    return n;
}

/* ── chdir(80)：rdi=用户路径 VA（绝对或相对 cwd）──
 * 语义：walk（相对 base = p->cwd）且必须是目录；成功后 cwd_lock 内换出旧
 * cwd，出锁 path_put(旧)。walk / path_get / path_put 全在锁外。 */
int64_t do_chdir(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;

    char path[USYS_PATH_MAX];
    path_t base_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "chdir", path, sizeof path,
                                  &base_snap, &base, &have_snap,
                                  usys_view_gate::before_copy, false);
    if (ck < 0) return ck;

    path_t newcwd{};
    const int cret = vfs_chdir(p->view, base, path, &newcwd);
    if (have_snap) path_put(base_snap);
    if (cret < 0) return cret;

    /* 锁内只做结构体换出；newcwd 已经带好引用，直接转移给 process::cwd。 */
    path_t old{};
    {
        spinlock_interrupt_about_guard g(p->cwd_lock);
        old    = p->cwd;
        p->cwd = newcwd;
    }
    path_put(old);
    return 0;
}

/* ── getcwd(79)：rdi=用户 buf VA, rsi=size ──
 * 锁内只 path_get 快照；拼路径在锁外（vfs_getcwd），拷出后 path_put 快照。
 * 成功返回含结尾 NUL 的字节数（Linux getcwd 口径）。 */
int64_t do_getcwd(process* p, x64_standard_context_v2* frame)
{
    const uint64_t uva  = frame->rdi;
    const uint64_t size = frame->rsi;

    if (p->view == nullptr) {
        pr_warn("[usys] getcwd: process has no view -> ENOENT\n");
        return -ENOENT;
    }
    if (size == 0) return -ERANGE;

    path_t snap{};
    {
        spinlock_interrupt_about_guard g(p->cwd_lock);
        if (p->cwd.dentry != nullptr) {
            snap = p->cwd;
            path_get(snap);
        }
    }
    if (snap.dentry == nullptr) return -ENOENT;

    char kbuf[1024];
    const uint64_t cap = (size < sizeof kbuf) ? size : sizeof kbuf;
    uint64_t len = 0;
    vfs_path_buf cbuf{kbuf, cap, 0};
    const int gret = vfs_getcwd(p->view, snap, &cbuf);
    len = cbuf.len;
    path_put(snap);
    if (gret < 0) {
        pr_warn("[usys] getcwd: build path failed (%d) size=%llu\n",
                gret, (unsigned long long)size);
        return gret;
    }

    const int k = user_mem::write_span(p, uva, kbuf, len);
    if (k < 0) {
        pr_warn("[usys] getcwd: bad user buf 0x%llx len=%llu -> EFAULT\n",
                (unsigned long long)uva, (unsigned long long)len);
        return -EFAULT;
    }
    return (int64_t)len;
}

/* ── read(2)：rdi=fd, rsi=用户 buf, rdx=len ──
 * 1 KiB 内核块循环「vfs_read → write_span」；返回累计字节数。
 * 任何一步失败：已读 >0 按 short read 返回已读；否则返回该步的 -errno。
 * 0 = EOF（不是错误）。 */
int64_t do_read(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] read: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {                       /* read(fd, buf, 0) → 0，不碰用户指针 */
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        const int64_t got = vfs_read(f, kbuf, want);
        if (got < 0) {
            if (total > 0) break;         /* short read：已交付的字节优先 */
            total = got;
            break;
        }
        if (got == 0) break;              /* EOF */

        const int k = user_mem::write_span(p, uva + (uint64_t)total, kbuf,
                                        (uint64_t)got);
        if (k < 0) {
            if (total > 0) break;         /* 已拷出的字节保留 */
            pr_warn("[usys] read: bad user buf 0x%llx len=%lld -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total), (long long)got);
            total = -EFAULT;
            break;
        }

        total += got;
        if ((uint64_t)got < want) break;  /* 后端短读：EOF 或页洞边界 */
    }

    vfs_file_put(f);
    return total;
}

/* ── write(2)：rdi=fd, rsi=用户 buf, rdx=len ──
 * 与读路径同形（分块 + 已写优先的 short write），两侧都是 VFS；
 * D-3 起 0/1/2 也是普通文件，所以这里不再有「console 环」分支。 */
int64_t do_write_vfs(process* p, uint64_t fd, uint64_t uva, uint64_t len)
{
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] write: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        const int k = user_mem::read_span(p, uva + (uint64_t)total, kbuf, want);
        if (k < 0) {
            if (total > 0) break;
            pr_warn("[usys] write: bad user buf 0x%llx len=%llu -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total),
                    (unsigned long long)want);
            total = -EFAULT;
            break;
        }

        const int64_t put = vfs_write(f, kbuf, want);
        if (put < 0) {
            if (total > 0) break;
            total = put;
            break;
        }
        total += put;
        if ((uint64_t)put < want) break;  /* 后端短写：ENOSPC 等，返回已写部分 */
    }

    vfs_file_put(f);
    return total;
}

/* ── close(2)：rdi=fd ── */
int64_t do_close(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd = frame->rdi;
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] close: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    return vfs_fd_close(p, (int)fd);
}

/* ── lseek(2)：rdi=fd, rsi=off（有符号）, rdx=whence ── */
int64_t do_lseek(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd     = frame->rdi;
    const int64_t  off    = (int64_t)frame->rsi;
    const int      whence = (int)frame->rdx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] lseek: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int64_t ret = vfs_lseek(f, off, whence);
    vfs_file_put(f);
    return ret;
}

/* ── fstat(2)：rdi=fd, rsi=用户 sparrow_stat* ──
 * 结构体在内核栈上组好（144 B，ABI 冻结布局），一次 write_span 拷出。 */
int64_t do_fstat(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] fstat: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    sparrow_stat st;
    const int sret = vfs_fstat(f, &st);
    if (sret < 0) {
        vfs_file_put(f);
        return sret;
    }

    const int k = user_mem::write_span(p, uva, &st, sizeof st);
    vfs_file_put(f);
    if (k < 0) {
        pr_warn("[usys] fstat: bad user ptr 0x%llx -> EFAULT\n",
                (unsigned long long)uva);
        return -EFAULT;
    }
    return 0;
}

/* ── statfs(137)：rdi=路径 VA, rsi=用户 sparrow_statfs*（120 B）──
 * 空路径按 Linux → -ENOENT（**不**沿用 vfs_statfs 的「空串=view 根」特例：
 * syscall 层的空 path 是用户错误，不是「查根」）。非空走 usys_path_base
 * （绝对/相对 + cwd 快照 + view 守卫），vfs_statfs 填内核结构后一次拷出。 */
int64_t do_statfs(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint64_t buf_uva  = frame->rsi;

    bool empty = false;
    const int eck = usys_path_is_empty(p, path_uva, &empty);
    if (eck < 0) {
        pr_warn("[usys] statfs: bad path ptr 0x%llx -> EFAULT\n",
                (unsigned long long)path_uva);
        return eck;
    }
    if (empty) {
        pr_warn("[usys] statfs: empty path -> ENOENT\n");
        return -ENOENT;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "statfs", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    sparrow_statfs st;
    const int sret = vfs_statfs(p->view, base, path, &st);
    if (have_snap) path_put(cwd_snap);
    if (sret < 0) {
        pr_warn("[usys] statfs: vfs_statfs(%s) failed (%d)\n", path, sret);
        return sret;
    }

    const int k = user_mem::write_span(p, buf_uva, &st, sizeof st);
    if (k < 0) {
        pr_warn("[usys] statfs: bad user buf 0x%llx -> EFAULT\n",
                (unsigned long long)buf_uva);
        return -EFAULT;
    }
    return 0;
}

/* ── newfstatat(262)：rdi=dirfd, rsi=path, rdx=用户 sparrow_stat*, rcx=flags ──
 *
 * flags 白名单（§0 D-f）= AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW；
 * 白名单外（如 AT_REMOVEDIR）→ -EINVAL + 一条 warn（§8 R8：不静默吞）。
 *
 * path 空：不带 AT_EMPTY_PATH → -ENOENT；带则
 *   · dirfd == AT_FDCWD → cwd 快照（cwd_lock 内只 path_get）→ vfs_stat 空路径；
 *   · dirfd 是有效 fd   → vfs_fstat（与 do_fstat 同一条路）；越界/缺失 → -EBADF。
 * path 非空：dirfd 只认 AT_FDCWD（真 dirfd 语义 0.2 未做，与 openat 同口径）；
 *   其余 → -EINVAL + warn。路径/base 由 usys_path_base 负责。
 * 所有出口一次 write_span；坏用户缓冲 → -EFAULT。 */
int64_t do_newfstatat(process* p, x64_standard_context_v2* frame)
{
    const int64_t  dirfd    = (int64_t)frame->rdi;
    const uint64_t path_uva = frame->rsi;
    const uint64_t buf_uva  = frame->rdx;
    const uint32_t flags    = (uint32_t)frame->rcx;

    constexpr uint32_t kFlagsAllowed =
        AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW;
    if (flags & ~kFlagsAllowed) {
        pr_warn("[usys] newfstatat: unsupported flags=0x%x -> EINVAL\n",
                (unsigned)flags);
        return -EINVAL;
    }

    bool empty = false;
    const int eck = usys_path_is_empty(p, path_uva, &empty);
    if (eck < 0) {
        pr_warn("[usys] newfstatat: bad path ptr 0x%llx -> EFAULT\n",
                (unsigned long long)path_uva);
        return eck;
    }

    sparrow_stat st;
    int ret = 0;

    if (empty) {
        if ((flags & AT_EMPTY_PATH) == 0) {
            pr_warn("[usys] newfstatat: empty path without AT_EMPTY_PATH -> ENOENT\n");
            return -ENOENT;
        }

        if (dirfd == AT_FDCWD) {
            /* 空 path 在 usys_path_base 里按相对路径处理：view 守卫 + cwd
             * 快照（无 cwd → -ENOENT），正是 D-f 的 cwd 分支。 */
            char path[USYS_PATH_MAX];
            path_t snap{};
            const path_t* base = nullptr;
            bool have_snap = false;
            const int ck = usys_path_base(p, path_uva, "newfstatat", path,
                                          sizeof path, &snap, &base, &have_snap,
                                          usys_view_gate::after_copy, true);
            if (ck < 0) return ck;
            ret = vfs_stat(p->view, {base, ""}, flags, &st);
            if (have_snap) path_put(snap);
        } else {
            if (!vfs_fd_arg_ok((uint64_t)dirfd)) {
                pr_warn("[usys] newfstatat: bad dirfd=%lld -> EBADF\n",
                        (long long)dirfd);
                return -EBADF;
            }
            file_t* f = nullptr;
            const int gret = vfs_fd_get(p, (int)dirfd, &f);
            if (gret < 0) return gret;
            ret = vfs_fstat(f, &st);
            vfs_file_put(f);
        }
    } else {
        if (dirfd != AT_FDCWD) {
            pr_warn("[usys] newfstatat: dirfd=%lld (only AT_FDCWD) -> EINVAL\n",
                    (long long)dirfd);
            return -EINVAL;
        }

        char path[USYS_PATH_MAX];
        path_t snap{};
        const path_t* base = nullptr;
        bool have_snap = false;
        const int ck = usys_path_base(p, path_uva, "newfstatat", path,
                                      sizeof path, &snap, &base, &have_snap,
                                      usys_view_gate::after_copy, true);
        if (ck < 0) return ck;
        ret = vfs_stat(p->view, {base, path}, flags, &st);
        if (have_snap) path_put(snap);
    }

    if (ret < 0) {
        pr_warn("[usys] newfstatat: stat failed (%d)\n", ret);
        return ret;
    }

    const int k = user_mem::write_span(p, buf_uva, &st, sizeof st);
    if (k < 0) {
        pr_warn("[usys] newfstatat: bad user buf 0x%llx -> EFAULT\n",
                (unsigned long long)buf_uva);
        return -EFAULT;
    }
    return 0;
}

/* ── getdents64(217)：rdi=fd, rsi=用户 buf, rdx=count ──
 *
 * count < 一条 linux_dirent64 的头（19 B = offsetof(d_name)）→ -EINVAL，
 * **先于任何用户指针访问**。之后 1 KiB staging 循环 vfs_getdents：
 *   · n < 0：已交付字节 >0 → short 返回；否则返回该 -errno；
 *   · n == 0：EOF；
 *   · write_span 失败：已交付 >0 → 返回已拷字节，否则 -EFAULT；
 *   · n < want：后端缓冲放不下下一条 → 结束；下一调用靠 f_pos cookie 续读。
 * f_pos 由 vfs_getdents 推进（本层不自己改）。 */
int64_t do_getdents64(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd    = frame->rdi;
    const uint64_t uva   = frame->rsi;
    const uint64_t count = frame->rdx;

    constexpr uint64_t kDirentHdr =
        __builtin_offsetof(sparrow_linux_dirent64, d_name);   /* 19 */
    if (count < kDirentHdr) {
        pr_warn("[usys] getdents64: count=%llu < dirent header (%llu) -> EINVAL\n",
                (unsigned long long)count, (unsigned long long)kDirentHdr);
        return -EINVAL;
    }
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] getdents64: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < count) {
        uint64_t want = count - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        const int n = vfs_getdents(f, kbuf, (uint32_t)want);
        if (n < 0) {
            if (total > 0) break;         /* short：已交付的条目优先 */
            total = n;
            break;
        }
        if (n == 0) break;                /* EOF */

        const int k = user_mem::write_span(p, uva + (uint64_t)total, kbuf,
                                        (uint64_t)n);
        if (k < 0) {
            if (total > 0) break;         /* 已拷出的条目保留 */
            pr_warn("[usys] getdents64: bad user buf 0x%llx len=%d -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total), n);
            total = -EFAULT;
            break;
        }

        total += n;
        /* 后端在 want 内放不下下一条：本次到此为止，cookie 已由 vfs_getdents
         * 推到最后一条交付项，下一次调用从那里续读。 */
        if ((uint64_t)n < want) break;
    }

    vfs_file_put(f);
    return total;
}

/* ── fsync(74)：rdi=fd ──
 * tmpfs 没有 f_op->fsync → vfs_fsync 恒 0；有后端时透传返回值。 */
int64_t do_fsync(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd = frame->rdi;
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] fsync: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int ret = vfs_fsync(f);
    vfs_file_put(f);
    return ret;
}

/* ── ioctl(16)：rdi=fd, rsi=cmd（低 32 位）, rdx=arg（用户指针）──
 * 0.2.2.5 S3：class 1 SHADOW；VFS 只做 f_op->ioctl 分派，用户内存拷贝在本层。
 * 白名单命令（BLKSSZGET 4B / BLKGETSIZE64 8B）均为输出型；用 8B 内核 staging
 * 走 vfs_ioctl_kbuf，成功按 out_len write_span 写回用户（坏指针 -EFAULT）。
 * 无回调/未知 cmd 由 VFS/f_op 返回 -ENOTTY，不触碰用户缓冲。 */
int64_t do_ioctl(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint32_t cmd = (uint32_t)frame->rsi;
    const uint64_t arg = frame->rdx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] ioctl: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    uint8_t kbuf[8];
    __builtin_memset(kbuf, 0, sizeof kbuf);
    uint32_t klen = sizeof kbuf;
    if (cmd == BLKSSZGET) klen = 4;
    else if (cmd == BLKGETSIZE64) klen = 8;

    uint32_t out_len = 0;
    const vfs_ioctl_buf ib{kbuf, klen, &out_len};
    const int ret = vfs_ioctl_kbuf(f, cmd, &ib);
    vfs_file_put(f);
    if (ret < 0) return ret;
    if (out_len > klen) out_len = klen;
    if (out_len > 0) {
        const int k = user_mem::write_span(p, arg, kbuf, out_len);
        if (k < 0) {
            pr_warn("[usys] ioctl: bad user buf 0x%llx len=%u -> EFAULT\n",
                    (unsigned long long)arg, (unsigned)out_len);
            return -EFAULT;
        }
    }
    return 0;
}

/* ── msync(26)：rdi=addr, rsi=length, rdx=flags（0.2.2.5 S3）──
 * 参数：addr 页对齐、length>0、flags 白名单且必须含 MS_SYNC/MS_ASYNC
 * （MS_INVALIDATE 可组合），否则 -EINVAL；溢出/越界 -ENOMEM；整段须被已知
 * VMA 覆盖到页粒度（跨多个 VMA 合法），否则 -ENOMEM。
 * 逐 binding 处理：bdev shared host（CONTENT_BLOCK）取 inode i_rwsem 写独占
 * 后 vfs_host_msync_range（先 PTE D 扫描再回写；MS_INVALIDATE 同步成功后
 * 清 PTE + evict 干净页）；CONTENT_INODE/CONTENT_PRIVATE_FILE/CONTENT_ANON
 * 无回写 no-op。MS_ASYNC 本跳按同步完成返回 0；bdev 统计 note_msync。 */
struct msync_bdev_desc {
    inode_t* ino = nullptr;
    uint64_t host_lo = 0;
    uint64_t host_hi = 0;
};

int64_t do_msync(process* p, x64_standard_context_v2* frame)
{
    const uint64_t addr  = frame->rdi;
    const uint64_t len   = frame->rsi;
    const uint64_t flags = frame->rdx;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] msync: process has no vm/as\n");
        return -EINVAL;
    }

    uint64_t bytes = 0;
    const int64_t vret = usys_msync::validate_args(addr, len, flags, &bytes);
    if (vret < 0) {
        pr_warn("[usys] msync: bad args addr=0x%llx len=%llu flags=0x%llx -> %lld\n",
                (unsigned long long)addr, (unsigned long long)len,
                (unsigned long long)flags, (long long)vret);
        return vret;
    }
    const uint64_t end = addr + bytes;

    /* 第一遍：整段覆盖性校验 + 统计命中 bdev binding 条数（不分配/不改状态）。 */
    uint32_t need = 0;
    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        if (!usys_msync::range_covered(p->vm, addr, bytes)) {
            pr_warn("[usys] msync: range 0x%llx..0x%llx not fully mapped -> ENOMEM\n",
                    (unsigned long long)addr, (unsigned long long)end);
            return -ENOMEM;
        }
        uint64_t cur = addr;
        while (cur < end) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) return -ENOMEM;
            const uint64_t seg_end = (iv->vend < end) ? iv->vend : end;
            for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
                binding_t& b = *it;
                if (b.host == nullptr ||
                    b.host->klass != CONTENT_BLOCK) continue;
                if (b.bytes == 0) continue;
                const uint64_t b_end = b.vbase + b.bytes;
                const uint64_t lo = (b.vbase > cur) ? b.vbase : cur;
                const uint64_t hi = (b_end < seg_end) ? b_end : seg_end;
                if (hi > lo) {
                    if (need == UINT32_MAX) return -ENOMEM;
                    ++need;
                }
            }
            cur = seg_end;
        }
    }
    if (need == 0) return 0;   /* tmpfs / private / anon：no-op 成功 */

    msync_bdev_desc* descs = new msync_bdev_desc[need];
    if (descs == nullptr) return -ENOMEM;
    uint32_t nd = 0;

    /* 第二遍：vm 读锁内快照 binding 几何并取 inode 引用保活；放锁后再处理。 */
    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        uint64_t cur = addr;
        bool over = false;
        while (cur < end && !over) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) { over = true; break; }
            const uint64_t seg_end = (iv->vend < end) ? iv->vend : end;
            for (auto it = iv->bindings.begin();
                 it != iv->bindings.end() && !over; ++it) {
                binding_t& b = *it;
                if (b.host == nullptr ||
                    b.host->klass != CONTENT_BLOCK) continue;
                if (b.bytes == 0) continue;
                const uint64_t b_end = b.vbase + b.bytes;
                const uint64_t lo = (b.vbase > cur) ? b.vbase : cur;
                const uint64_t hi = (b_end < seg_end) ? b_end : seg_end;
                if (hi <= lo) continue;
                if (nd >= need) { over = true; break; }
                inode_t* ino = reinterpret_cast<inode_t*>(b.host);
                vfs_inode_get(ino);
                descs[nd].ino = ino;
                descs[nd].host_lo = b.host_off + (lo - b.vbase);
                descs[nd].host_hi = b.host_off + (hi - b.vbase);
                ++nd;
            }
            cur = seg_end;
        }
    }
    if (nd != need) {
        for (uint32_t i = 0; i < nd; ++i) vfs_inode_put(descs[i].ino);
        delete[] descs;
        return -ENOMEM;
    }

    int64_t ret = 0;
    const bool invalidate = (flags & MS_INVALIDATE) != 0;
    for (uint32_t i = 0; i < nd; ++i) {
        inode_t* ino = descs[i].ino;
        if (ino != nullptr && ino->host.klass == CONTENT_BLOCK) {
            krwlock_unique_guard wg(ino->i_rwsem);
            const int r = vfs_host_msync_range(&ino->host,
                                               descs[i].host_lo,
                                               descs[i].host_hi,
                                               invalidate);
            bdev_stats_note_msync();
            if (r < 0 && ret == 0) ret = r;
        }
    }
    for (uint32_t i = 0; i < nd; ++i) vfs_inode_put(descs[i].ino);
    delete[] descs;
    return ret;
}

/* ── truncate(76)：rdi=path, rsi=len ──
 * 路径解析与 mkdir/unlink 同口径（绝对 / 相对 cwd + view 守卫）；类型与
 * 后端能力判定全在 vfs_truncate（目录 -EISDIR / 非 REG -EINVAL）。 */
int64_t do_truncate(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint64_t len      = frame->rsi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "truncate", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_truncate(p->view, base, path, len);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── ftruncate(77)：rdi=fd, rsi=len ──
 * fd → file → inode，校验与 truncate 共享 truncate_inode（J5 refactor）。 */
int64_t do_ftruncate(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t len = frame->rsi;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] ftruncate: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int ret = vfs_ftruncate(f, len);
    vfs_file_put(f);
    return ret;
}

/* ── fallocate(285)：rdi=fd, rsi=mode, rdx=off(int64), rcx=len ──
 * off 按有符号看：负偏移 → -EINVAL（与 lseek / pread / pwrite 同口径）。
 * mode 白名单与 off+len 溢出检查在 vfs_fallocate_at（与路径版共享）。 */
int64_t do_fallocate(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd   = frame->rdi;
    const uint32_t mode = (uint32_t)frame->rsi;
    const int64_t  off  = (int64_t)frame->rdx;
    const uint64_t len  = frame->rcx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] fallocate: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    if (off < 0) {
        pr_warn("[usys] fallocate: negative off=%lld -> EINVAL\n",
                (long long)off);
        return -EINVAL;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int ret = vfs_fallocate_at(f, mode, (uint64_t)off, len);
    vfs_file_put(f);
    return ret;
}

/* ── pread(17)：rdi=fd, rsi=用户 buf, rdx=len, rcx=off(int64) ──
 * 与 do_read 同形的 1 KiB 分块 + 已交付优先的 short 返回；区别只在偏移：
 * vfs_pread 用临时 file 快照，真实 f_pos 不推进（§0 D-e / §8 R3）。
 * off < 0 → -EINVAL；off+total 越过 int64 正半区 → 已交付优先，否则 -EFBIG。 */
int64_t do_pread(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;
    const int64_t  off = (int64_t)frame->rcx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] pread: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    if (off < 0) {
        pr_warn("[usys] pread: negative off=%lld -> EINVAL\n", (long long)off);
        return -EINVAL;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {                       /* 不碰用户指针，等价于空读 */
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        /* off 已 >=0；位置不得越过 int64 正半区（否则 vfs_pread 会按负偏移拒）。 */
        if ((uint64_t)off > (uint64_t)INT64_MAX - (uint64_t)total) {
            if (total > 0) break;
            total = -EFBIG;
            break;
        }
        const uint64_t pos = (uint64_t)off + (uint64_t)total;

        const int64_t got = vfs_pread(f, kbuf, want, pos);
        if (got < 0) {
            if (total > 0) break;         /* short read：已交付的字节优先 */
            total = got;
            break;
        }
        if (got == 0) break;              /* EOF */

        const int k = user_mem::write_span(p, uva + (uint64_t)total, kbuf,
                                        (uint64_t)got);
        if (k < 0) {
            if (total > 0) break;         /* 已拷出的字节保留 */
            pr_warn("[usys] pread: bad user buf 0x%llx len=%lld -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total), (long long)got);
            total = -EFAULT;
            break;
        }

        total += got;
        if ((uint64_t)got < want) break;  /* 后端短读：EOF 或页洞边界 */
    }

    vfs_file_put(f);
    return total;
}

/* ── pwrite(18)：rdi=fd, rsi=用户 buf, rdx=len, rcx=off(int64) ──
 * 与 do_write_vfs 同形的 1 KiB 分块 + 已写优先的 short 返回；位置只由 off
 * 决定（D-g：快照清 O_APPEND，不看 f_pos / i_size），真实 f_pos 不推进。
 * off < 0 → -EINVAL；off+total 越过 int64 正半区 → 已交付优先，否则 -EFBIG。 */
int64_t do_pwrite(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;
    const int64_t  off = (int64_t)frame->rcx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] pwrite: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    if (off < 0) {
        pr_warn("[usys] pwrite: negative off=%lld -> EINVAL\n", (long long)off);
        return -EINVAL;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        if ((uint64_t)off > (uint64_t)INT64_MAX - (uint64_t)total) {
            if (total > 0) break;
            total = -EFBIG;
            break;
        }
        const uint64_t pos = (uint64_t)off + (uint64_t)total;

        const int k = user_mem::read_span(p, uva + (uint64_t)total, kbuf, want);
        if (k < 0) {
            if (total > 0) break;
            pr_warn("[usys] pwrite: bad user buf 0x%llx len=%llu -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total),
                    (unsigned long long)want);
            total = -EFAULT;
            break;
        }

        const int64_t put = vfs_pwrite(f, kbuf, want, pos);
        if (put < 0) {
            if (total > 0) break;
            total = put;
            break;
        }
        total += put;
        if ((uint64_t)put < want) break;  /* 后端短写：ENOSPC 等 */
    }

    vfs_file_put(f);
    return total;
}

/* ════════════════════════════════════════════════════════════════════════
 * write — nr=1 / class=1（0.2.0.x D-3：全 fd 走 VFS）
 *
 * 参数：rdi=fd、rsi=用户 buf VA、rdx=len。
 * 返回：实际写入的字节数（可能 short write）；fd 越界或不存在 → -EBADF；
 *       buf 坏页 / 不可读 → -EFAULT。
 *
 * **0.2.0.x D-3 / D1（2026-12-18）起 fd1/2 是普通 tmpfs 文件**：进程创建
 * 时按 leader tid 装上 `/stdout.<tid>.txt` / `/stderr.<tid>.txt`
 * （O_WRONLY|O_CREAT|O_TRUNC）。用户可见输出由 wait/logs 从这两个文件
 * dump 到 kshell 切片（见 user/proc_report.cpp）；
 * 0.1 的 out_ring 已随 0.2.0.x 补票整体删除。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_write(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;

    return do_write_vfs(p, fd, uva, len);
}

/* ════════════════════════════════════════════════════════════════════════
 * thread_spawn — nr 0x1020 / class 1 SHADOW（0.1 真内核多线程，WP2）
 *
 * 参数：rdi = const struct sparrow_thread_ctx*（用户指针），rsi = flags。
 * 返回：新线程 tid（>0）/ -errno。
 *
 * 原子创建、失败零残留：
 *   · 先把 thread_ctx 拷进内核、校验地址（canonical + 低半区 + rip/rsp 非 0；
 *     不在 syscall 里 walk 页表，首访留给 #PF）；
 *   · 每线程资源：uctx + 独立内核栈；AS/VM/镜像/输出环共享，AS 引用 +1；
 *   · task 离线构造完成后由 task_pool::commit 在池写锁内「取号 + 插入」，
 *     随后挂进 process->threads，最后 set_ready + 入目标核就绪队列
 *     （cpu_mask==0 落 CPU0；非 0 选掩码内当前核或最低置位核）；
 *   · 任一步失败：摘链、减 thread_count、put AS 引用、还内核栈、删 uctx、
 *     从池里摘节点，对外只看到一个 errno。
 *
 * FPU：xsave_area 保持 nullptr（首条 FPU 指令 #NM 懒分配，见 fpu_switch）。
 * clear_child_tid：只记录，退出时写 0（T1 不做 futex 唤醒）。
 * ════════════════════════════════════════════════════════════════════════ */

/* 用户地址只能是 4 级分页低半区（bit47=0）。与 arch_prctl 的
 * is_user_low_addr 同口径；rip/rsp 另要求非 0。 */
inline bool thread_ctx_user_addr(uint64_t v)
{
    return (v >> 47) == 0;
}

int64_t do_thread_spawn(task* cur, process* p, x64_standard_context_v2* frame)
{
    (void)cur;
    const uint64_t ctx_uva = frame->rdi;
    const uint64_t flags   = frame->rsi;

    if (p == nullptr || p->as == nullptr) {
        pr_err("[usys] thread_spawn: process has no as\n");
        return -EINVAL;
    }

    sparrow_thread_ctx sc;
    const int ck = user_mem::read_span(p, ctx_uva, &sc, sizeof sc);
    if (ck < 0) {
        pr_warn("[usys] thread_spawn: read thread_ctx @0x%llx -> EFAULT\n",
                (unsigned long long)ctx_uva);
        return -EFAULT;
    }

    /* flags / reserved：v1 认 SPAWN_DETACHED | SPAWN_IMMEDIATE。
     * 两处都接受（rsi 与结构内 flags），沿用 DETACHED 的既有口径。 */
    const uint64_t known_flags =
        (uint64_t)SPARROW_SPAWN_DETACHED | (uint64_t)SPARROW_SPAWN_IMMEDIATE;
    if ((flags & ~known_flags) != 0 ||
        (sc.flags & ~(uint32_t)known_flags) != 0 ||
        sc.reserved != 0) {
        pr_warn("[usys] thread_spawn: bad flags=0x%llx/0x%x reserved=0x%x -> EINVAL\n",
                (unsigned long long)flags, (unsigned)sc.flags,
                (unsigned)sc.reserved);
        return -EINVAL;
    }

    /* CPU 掩码：只有 [0, logical_processor_count) 位有意义（与
     * creat_kthread / creat_user_process_exec 同口径）；0 = 不限制，合法。 */
    const uint64_t valid_cpu_mask = scheduler_valid_cpu_mask();
    if (!usys_aff::mask_valid(sc.cpu_mask, valid_cpu_mask)) {
        pr_warn("[usys] thread_spawn: cpu_mask=0x%llx out of valid=0x%llx -> EINVAL\n",
                (unsigned long long)sc.cpu_mask,
                (unsigned long long)valid_cpu_mask);
        return -EINVAL;
    }

    if (sc.rip == 0 || sc.rsp == 0 ||
        !thread_ctx_user_addr(sc.rip) || !thread_ctx_user_addr(sc.rsp) ||
        (sc.fs_base != 0 && !thread_ctx_user_addr(sc.fs_base)) ||
        (sc.gs_base != 0 && !thread_ctx_user_addr(sc.gs_base)) ||
        (sc.clear_child_tid != 0 && !thread_ctx_user_addr(sc.clear_child_tid))) {
        pr_warn("[usys] thread_spawn: bad ctx rip=0x%llx rsp=0x%llx "
                "fs=0x%llx gs=0x%llx cctid=0x%llx -> EINVAL\n",
                (unsigned long long)sc.rip, (unsigned long long)sc.rsp,
                (unsigned long long)sc.fs_base, (unsigned long long)sc.gs_base,
                (unsigned long long)sc.clear_child_tid);
        return -EINVAL;
    }

    /* 进程已宣布 zombie（最后一个线程刚退出）时不允许再拉新线程。 */
    {
        bool proc_zombie = false;
        {
            spinlock_interrupt_about_guard g(p->threads_lock);
            proc_zombie = p->zombie;
        }
        if (proc_zombie) return -EINVAL;
    }

    u_ctx_t* u = new u_ctx_t{};
    if (u == nullptr) {
        pr_err("[usys] thread_spawn: uctx alloc failed -> ENOMEM\n");
        return -ENOMEM;
    }

    vaddr_t stack = 0;
    int stack_rc = stack_alloc(&stack, DEFAULT_PRIVSTACK_PGS_COUNT,
                               "uthread_priv_stack");
    if (stack_rc < 0 || stack == 0) {
        pr_err("[usys] thread_spawn: priv stack alloc failed rc=%d -> ENOMEM\n",
               stack_rc);
        delete u;
        return -ENOMEM;
    }

    /* 离线构造完整 task（tid 由 commit 在池锁内分配）。 */
    task tmp;
    char namebuf[40];
    {
        const char prefix[] = "uthread:";
        uint32_t n = 0;
        for (uint32_t i = 0; prefix[i] != '\0' && n + 1 < sizeof(namebuf); ++i)
            namebuf[n++] = prefix[i];
        n += (uint32_t)format_num_to_buffer(namebuf + n, p->pid,
                                            num_format_t::u64,
                                            numer_system_select::DEC);
        namebuf[n] = '\0';
    }
    tmp.name              = task::name_deep_copy(namebuf);
    tmp.priv_stack_base   = stack;
    tmp.priv_stack_pages  = DEFAULT_PRIVSTACK_PGS_COUNT;
    tmp.uctx              = u;
    tmp.choose            = task::ctx_choose::u_ctx;
    tmp.task_class        = task::task_class_t::user;
    tmp.clear_child_tid   = sc.clear_child_tid;
    tmp.exit_status       = 0;
    /* [affinity] 创建期写入；必须早于 task_pool::commit / user_task_launch
     * （发布后调度器只读；launch 会校验 launch_pid ∈ 掩码）。 */
    tmp.affinity          = sc.cpu_mask;

    u->as           = p->as;
    u->proc         = p;
    u->fs_base      = sc.fs_base;
    u->gs_base      = sc.gs_base;
    u->xsave_area   = nullptr;
    u->xsave_size   = 0;
    u->as_ref_held  = false;   // 挂链成功后才置 true 并 add_ref

    task_build_user_entry_frame(&tmp, &sc, fred_support_catch_bit);

    task* t = task_pool::commit(tmp);
    if (t == nullptr) {
        pr_err("[usys] thread_spawn: task_pool commit failed -> ENOMEM\n");
        /* tmp 析构负责 name；栈与 uctx 归我们。 */
        (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(stack),
                                  DEFAULT_PRIVSTACK_PGS_COUNT);
        delete u;
        return -ENOMEM;
    }
    tmp.name = nullptr;    // 名字所有权已转给池节点
    const uint64_t tid = t->get_tid();

    /* 挂进进程线程集合 + 持一份 AS 引用（同一临界区，防与 do_thread_exit
     * 的 thread_count 归零判定交错）。 */
    bool linked = false;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        if (!p->zombie) {
            p->as->add_ref();
            u->as_ref_held = true;
            t->next_thread = p->threads;
            p->threads = t;
            __atomic_add_fetch(&p->thread_count, 1u, __ATOMIC_ACQ_REL);
            linked = true;
        }
    }
    if (!linked) {
        (void)task_pool::release(tid);
        (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(stack),
                                  DEFAULT_PRIVSTACK_PGS_COUNT);
        delete u;
        return -EINVAL;
    }

    /* 启动策略：SPAWN_IMMEDIATE 要求入队后立刻踢目标核。
     * 与落点正交：只影响唤醒时机；见 Scheduler::LAUNCH_PREEMPT。 */
    const bool kick_immediate =
        (((uint32_t)flags | sc.flags) & SPARROW_SPAWN_IMMEDIATE) != 0;

    /* 初始落点：mask==0 保持旧行为 CPU0；非 0 时当前核在掩码内用当前核，
     * 否则用掩码最低置位核（保证 user_task_launch 的 launch_pid ∈ affinity）。 */
    const uint32_t current_cpu = fast_get_processor_id();
    const uint32_t launch_pid =
        usys_aff::pick_thread_launch_cpu(sc.cpu_mask, current_cpu, valid_cpu_mask);
    int lk = user_task_launch(t, launch_pid, kick_immediate);
    if (lk < 0) {
        pr_err("[usys] thread_spawn: launch failed rc=%d -> ENOMEM\n", lk);
        /* 全量回滚：摘链 → 减计数 → 还 AS 引用 → 还栈/uctx → 摘池节点。 */
        {
            spinlock_interrupt_about_guard g(p->threads_lock);
            task** pp = &p->threads;
            while (*pp != nullptr && *pp != t) pp = &(*pp)->next_thread;
            if (*pp == t) *pp = t->next_thread;
            __atomic_sub_fetch(&p->thread_count, 1u, __ATOMIC_ACQ_REL);
        }
        if (u->as_ref_held) {
            u->as_ref_held = false;
            p->as->put_ref();
        }
        (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(stack),
                                  DEFAULT_PRIVSTACK_PGS_COUNT);
        delete u;
        (void)task_pool::release(tid);
        return -ENOMEM;
    }

    pr_notice("[usys] thread_spawn tid=%llu pid=%llu rip=0x%llx rsp=0x%llx "
              "fs=0x%llx gs=0x%llx cctid=0x%llx flags=0x%llx "
              "affinity=0x%llx launch_cpu=%u\n",
              (unsigned long long)tid, (unsigned long long)p->pid,
              (unsigned long long)sc.rip, (unsigned long long)sc.rsp,
              (unsigned long long)sc.fs_base, (unsigned long long)sc.gs_base,
              (unsigned long long)sc.clear_child_tid,
              (unsigned long long)flags,
              (unsigned long long)sc.cpu_mask,
              (unsigned)launch_pid);
    return (int64_t)tid;
}

/* ════════════════════════════════════════════════════════════════════════
 * shadow handler 薄包装（统一签名）
 *
 * handler 统一成 (task*, process*, frame*) 形态，签名不同的调用（如
 * futex_wake 吃 rdi/rsi 标量）在本层转接；真正的 nr→入口映射统一落在
 * 下方 SPARROW_SYSCALL_TABLE，门与 main 都只查那张表。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t shadow_h_write(task*, process* p, x64_standard_context_v2* uf)
{ return do_write(p, uf); }
int64_t shadow_h_mmap(task*, process* p, x64_standard_context_v2* uf)
{
    /* 0.2.2：文件背衬 MAP_PRIVATE 需经 vfs_fd_get 取 fd_lock（kmutex，可睡眠），
     * 不能留在 IF=0 直通路径，故 mmap 进系统调用表并归 class 1 SHADOW（priv_stack、IF=1）。 */
    return do_mmap(p, uf);
}
int64_t shadow_h_futex_wake(task* t, process* p, x64_standard_context_v2* uf)
{ return do_futex_wake(t, p, uf->rdi, uf->rsi); }
int64_t shadow_h_mprotect(task*, process* p, x64_standard_context_v2* uf)
{
    /* mprotect 刷新 PTE 后需跨核 TLB shootdown（returnable IPI 要求线程态
     * IF=1、不持 IF=0 临界区），故迁入系统调用表（priv_stack、IF=1）。 */
    return do_mprotect(p, uf);
}
int64_t shadow_h_munmap(task*, process* p, x64_standard_context_v2* uf)
{
    /* 同 mprotect：撤 PTE 后跨核失效必须在线程态 IF=1 发 IPI/等 ACK，
     * 不能留在 int 227 的 IF=0 直通路径。 */
    return do_munmap(p, uf);
}
int64_t shadow_h_brk(task*, process* p, x64_standard_context_v2* uf)
{ return do_brk(p, uf); }
int64_t shadow_h_thread_spawn(task* t, process* p, x64_standard_context_v2* uf)
{ return do_thread_spawn(t, p, uf); }
int64_t shadow_h_read(task*, process* p, x64_standard_context_v2* uf)
{ return do_read(p, uf); }
int64_t shadow_h_close(task*, process* p, x64_standard_context_v2* uf)
{ return do_close(p, uf); }
int64_t shadow_h_lseek(task*, process* p, x64_standard_context_v2* uf)
{ return do_lseek(p, uf); }
int64_t shadow_h_fstat(task*, process* p, x64_standard_context_v2* uf)
{ return do_fstat(p, uf); }
int64_t shadow_h_openat(task*, process* p, x64_standard_context_v2* uf)
{ return do_openat(p, uf); }
int64_t shadow_h_chdir(task*, process* p, x64_standard_context_v2* uf)
{ return do_chdir(p, uf); }
int64_t shadow_h_getcwd(task*, process* p, x64_standard_context_v2* uf)
{ return do_getcwd(p, uf); }
int64_t shadow_h_mkdir(task*, process* p, x64_standard_context_v2* uf)
{ return do_mkdir(p, uf); }
int64_t shadow_h_rmdir(task*, process* p, x64_standard_context_v2* uf)
{ return do_rmdir(p, uf); }
int64_t shadow_h_unlink(task*, process* p, x64_standard_context_v2* uf)
{ return do_unlink(p, uf); }
int64_t shadow_h_rename(task*, process* p, x64_standard_context_v2* uf)
{ return do_rename(p, uf); }
int64_t shadow_h_link(task*, process* p, x64_standard_context_v2* uf)
{ return do_link(p, uf); }
int64_t shadow_h_symlink(task*, process* p, x64_standard_context_v2* uf)
{ return do_symlink(p, uf); }
int64_t shadow_h_readlink(task*, process* p, x64_standard_context_v2* uf)
{ return do_readlink(p, uf); }
int64_t shadow_h_statfs(task*, process* p, x64_standard_context_v2* uf)
{ return do_statfs(p, uf); }
int64_t shadow_h_getdents64(task*, process* p, x64_standard_context_v2* uf)
{ return do_getdents64(p, uf); }
int64_t shadow_h_newfstatat(task*, process* p, x64_standard_context_v2* uf)
{ return do_newfstatat(p, uf); }
int64_t shadow_h_fsync(task*, process* p, x64_standard_context_v2* uf)
{ return do_fsync(p, uf); }
int64_t shadow_h_mknod(task*, process* p, x64_standard_context_v2* uf)
{ return do_mknod(p, uf); }
int64_t shadow_h_ioctl(task*, process* p, x64_standard_context_v2* uf)
{ return do_ioctl(p, uf); }
int64_t shadow_h_msync(task*, process* p, x64_standard_context_v2* uf)
{ return do_msync(p, uf); }
int64_t shadow_h_truncate(task*, process* p, x64_standard_context_v2* uf)
{ return do_truncate(p, uf); }
int64_t shadow_h_ftruncate(task*, process* p, x64_standard_context_v2* uf)
{ return do_ftruncate(p, uf); }
int64_t shadow_h_fallocate(task*, process* p, x64_standard_context_v2* uf)
{ return do_fallocate(p, uf); }
int64_t shadow_h_pread(task*, process* p, x64_standard_context_v2* uf)
{ return do_pread(p, uf); }
int64_t shadow_h_pwrite(task*, process* p, x64_standard_context_v2* uf)
{ return do_pwrite(p, uf); }

/* ── 系统调用裸入口表（rodata 静态平铺，8 KiB 项，与 class 表同下标）────────
 *
 * 设计：每个已绑定 nr 在 SPARROW_SYSCALL_CLASS_TABLE 里有唯一 class，在本表
 * 里有唯一裸函数入口与诊断名；未使用槽位 direct_fun_entry=0/name=nullptr。
 * 不再用按 nr 的 switch-case 分派，查表后统一重解释成 syscall_handler_t。
 *
 * handler 签名统一为 (task*, process*, frame*) -> int64_t（与 kthread_call_table
 * 的「表内一列」同法）；签名不同的底层 do_* 由下方薄 wrapper 转接。
 * 表是私有的，仅本文件消费。
 * ════════════════════════════════════════════════════════════════════════ */
using syscall_handler_t = int64_t (*)(task*, process*, x64_standard_context_v2*);

int64_t do_arch_prctl(task*, x64_standard_context_v2*);   // 定义在下方 arch_prctl 段

int64_t fast_h_arch_prctl(task* t, process*, x64_standard_context_v2* uf)
{ return do_arch_prctl(t, uf); }

int64_t block_h_nanosleep(task* t, process*, x64_standard_context_v2* uf)
{ return do_nanosleep(t, uf); }
int64_t block_h_exit(task* t, process* p, x64_standard_context_v2* uf)
{
    do_exit(t, p, uf, uf->rdi);         // [[noreturn]]
}
int64_t block_h_exit_group(task* t, process* p, x64_standard_context_v2* uf)
{
    do_exit_group(t, p, uf, uf->rdi);   // [[noreturn]]
}
int64_t block_h_futex_wait(task* t, process*, x64_standard_context_v2* uf)
{ return do_futex_wait(t, uf, uf->rdi, uf->rsi, uf->rdx); }

struct sparrow_syscall_table_t {
    syscall_entry_t entry[SPARROW_SYSCALL_CLASS_TABLE_SIZE];
    constexpr const syscall_entry_t& operator[](uint64_t nr) const { return entry[nr]; }
};

#define SPARROW_SYS_ENTRY(nr, fn, nm) \
    t.entry[(nr)] = syscall_entry_t{ reinterpret_cast<vaddr_t>(&(fn)), (nm) }

/* GCC -mcmodel=kernel 会把 >64 KiB 的 const 对象放进 .lrodata 孤儿段（当前
 * kld.ld 不收集），显式压回 .rodata 输出段；表仍是静态只读数据。 */
inline constexpr sparrow_syscall_table_t SPARROW_SYSCALL_TABLE
    __attribute__((section(".rodata"))) = [] {
    sparrow_syscall_table_t t{};
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i) {
        t.entry[i].direct_fun_entry = 0;
        t.entry[i].name = nullptr;
    }

    /* Linux x86_64 兼容区 [0, 0x1000] */
    SPARROW_SYS_ENTRY(LINUX_NR_READ,         shadow_h_read,         "read");
    SPARROW_SYS_ENTRY(LINUX_NR_WRITE,        shadow_h_write,        "write");
    SPARROW_SYS_ENTRY(LINUX_NR_CLOSE,        shadow_h_close,        "close");
    SPARROW_SYS_ENTRY(LINUX_NR_FSTAT,        shadow_h_fstat,        "fstat");
    SPARROW_SYS_ENTRY(LINUX_NR_LSEEK,        shadow_h_lseek,        "lseek");
    SPARROW_SYS_ENTRY(LINUX_NR_MMAP,         shadow_h_mmap,         "mmap");
    SPARROW_SYS_ENTRY(LINUX_NR_MPROTECT,     shadow_h_mprotect,     "mprotect");
    SPARROW_SYS_ENTRY(LINUX_NR_MUNMAP,       shadow_h_munmap,       "munmap");
    SPARROW_SYS_ENTRY(LINUX_NR_BRK,          shadow_h_brk,          "brk");
    SPARROW_SYS_ENTRY(LINUX_NR_IOCTL,        shadow_h_ioctl,        "ioctl");
    SPARROW_SYS_ENTRY(LINUX_NR_PREAD,        shadow_h_pread,        "pread");
    SPARROW_SYS_ENTRY(LINUX_NR_PWRITE,       shadow_h_pwrite,       "pwrite");
    SPARROW_SYS_ENTRY(LINUX_NR_MSYNC,        shadow_h_msync,        "msync");
    SPARROW_SYS_ENTRY(LINUX_NR_FSYNC,        shadow_h_fsync,        "fsync");
    SPARROW_SYS_ENTRY(LINUX_NR_TRUNCATE,     shadow_h_truncate,     "truncate");
    SPARROW_SYS_ENTRY(LINUX_NR_FTRUNCATE,    shadow_h_ftruncate,    "ftruncate");
    SPARROW_SYS_ENTRY(LINUX_NR_GETCWD,       shadow_h_getcwd,       "getcwd");
    SPARROW_SYS_ENTRY(LINUX_NR_CHDIR,        shadow_h_chdir,        "chdir");
    SPARROW_SYS_ENTRY(LINUX_NR_RENAME,       shadow_h_rename,       "rename");
    SPARROW_SYS_ENTRY(LINUX_NR_MKDIR,        shadow_h_mkdir,        "mkdir");
    SPARROW_SYS_ENTRY(LINUX_NR_MKNOD,        shadow_h_mknod,        "mknod");
    SPARROW_SYS_ENTRY(LINUX_NR_RMDIR,        shadow_h_rmdir,        "rmdir");
    SPARROW_SYS_ENTRY(LINUX_NR_LINK,         shadow_h_link,         "link");
    SPARROW_SYS_ENTRY(LINUX_NR_UNLINK,       shadow_h_unlink,       "unlink");
    SPARROW_SYS_ENTRY(LINUX_NR_SYMLINK,      shadow_h_symlink,      "symlink");
    SPARROW_SYS_ENTRY(LINUX_NR_READLINK,     shadow_h_readlink,     "readlink");
    SPARROW_SYS_ENTRY(LINUX_NR_STATFS,       shadow_h_statfs,       "statfs");
    SPARROW_SYS_ENTRY(LINUX_NR_GETDENTS64,   shadow_h_getdents64,   "getdents64");
    SPARROW_SYS_ENTRY(LINUX_NR_OPENAT,       shadow_h_openat,       "openat");
    SPARROW_SYS_ENTRY(LINUX_NR_NEWFSTATAT,   shadow_h_newfstatat,   "newfstatat");
    SPARROW_SYS_ENTRY(LINUX_NR_FALLOCATE,    shadow_h_fallocate,    "fallocate");
    SPARROW_SYS_ENTRY(LINUX_NR_ARCH_PRCTL,   fast_h_arch_prctl,     "arch_prctl");
    SPARROW_SYS_ENTRY(LINUX_NR_NANOSLEEP,    block_h_nanosleep,     "nanosleep");
    SPARROW_SYS_ENTRY(LINUX_NR_EXIT,         block_h_exit,          "exit");
    SPARROW_SYS_ENTRY(LINUX_NR_EXIT_GROUP,   block_h_exit_group,    "exit_group");

    /* SparrowOS 私有区 (0x1000, 0x1FFF] */
    SPARROW_SYS_ENTRY(SPARROW_NR_FUTEX_WAIT,   block_h_futex_wait,   "futex_wait");
    SPARROW_SYS_ENTRY(SPARROW_NR_FUTEX_WAKE,   shadow_h_futex_wake,  "futex_wake");
    SPARROW_SYS_ENTRY(SPARROW_NR_THREAD_SPAWN, shadow_h_thread_spawn, "thread_spawn");
    return t;
}();

#undef SPARROW_SYS_ENTRY

inline const syscall_entry_t* syscall_entry_of(uint64_t nr)
{
    if (nr >= SPARROW_SYSCALL_CLASS_TABLE_SIZE) return nullptr;
    return &SPARROW_SYSCALL_TABLE[nr];
}

inline syscall_handler_t syscall_handler_of(uint64_t nr)
{
    const syscall_entry_t* e = syscall_entry_of(nr);
    if (e == nullptr || e->direct_fun_entry == 0) return nullptr;
    return reinterpret_cast<syscall_handler_t>(e->direct_fun_entry);
}

inline bool shadow_nr_handled(uint64_t nr)
{
    return syscall_class_of(nr) == SPARROW_SC_SHADOW && syscall_handler_of(nr) != nullptr;
}

constexpr bool sparrow_syscall_tables_consistent()
{
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i) {
        const uint8_t cls = SPARROW_SYSCALL_CLASS_TABLE[i] & 0x3u;
        const bool has_fn   = SPARROW_SYSCALL_TABLE[i].direct_fun_entry != 0;
        const bool has_name = SPARROW_SYSCALL_TABLE[i].name != nullptr;
        if (cls == SPARROW_SC_RSVD) {
            if (has_fn || has_name) return false;
        } else {
            if (!has_fn || !has_name) return false;
        }
    }
    return true;
}
static_assert(sparrow_syscall_tables_consistent(),
              "syscall class table and entry table drifted");

/* ════════════════════════════════════════════════════════════════════════
 * user_syscall_shadow_main — class 1 SHADOW 影子业务体（priv_stack 上，IF=1）
 *
 * 由 asm 胶水 user_syscall_shadow_entry 调用：rdi = task*，契约 noreturn。
 * 用户现场唯一副本在 t->uctx->xtd_ctx（try 入口已在 IF=0 临界区存好），
 * 这里只读它、最后写回 rax，绝不重新保存内核影子帧。
 *
 * M3.0 只接管 write；M3.1 放开全部 class 1；M3-3 起再加 VFS 五个
 * （read / close / lseek / fstat / openat）；D-3 起 write 全 fd 走 VFS。
 * ════════════════════════════════════════════════════════════════════════ */
[[noreturn]] void user_syscall_shadow_main(task* t)
{
    if (t == nullptr || t->uctx == nullptr) {
        panic_v2(nullptr, "shadow main: null task/uctx");
    }

    process* p = t->uctx->proc;
    if (p == nullptr) {
        panic_v2(nullptr, "shadow main: null proc (tid=%llx)",
                 (unsigned long long)t->get_tid());
    }

    x64_standard_context_v2* uf = &t->uctx->xtd_ctx;
    const uint64_t nr = uf->rax;
    obs_note_syscall(t, nr);

    int64_t ret;
    const syscall_handler_t fn =
        (syscall_class_of(nr) == SPARROW_SC_SHADOW) ? syscall_handler_of(nr) : nullptr;
    if (fn != nullptr) {
        ret = fn(t, p, uf);
    } else {
        /* 不应到达：门只放表里的 nr 进来。到达即说明入口门漏了，属内核 bug 线索。 */
        pr_warn("[usys-shadow] unexpected nr=%llu tid=%llu -> ENOSYS\n",
                (unsigned long long)nr, (unsigned long long)t->get_tid());
        ret = -ENOSYS;
    }

    uf->rax = (uint64_t)ret;
    /* syscall 返回用户前安全点：handler 已返回、其内部锁守卫全部释放。
     * 若 victim 在 shadow 内核路径中被抢占期间收到 SIGNAL_TERMINATE，sched
     * 选主不会在 choose=priv 时抽走内核栈（per_processor_scheduler 安全点门），
     * 这里补上交付：pending 时走组终止自裁，否则立即返回。 */
    user_deliver_pending(t);
    // [核弹雨修复] 进入 u_ctx 切栈前必须 IF=0：idt_style_load 会把 RSP 指向
    // u_ctx_t 槽，IF=1 时到来的 IRQ/IPI 会踩坏相邻 uctx/proc/as。iret 恢复 IF。
    asm volatile("cli" ::: "memory");
    t->choose = task::ctx_choose::u_ctx;
    t->atomic_load();   // u_ctx 分支：shift_addresSpace(user AS) + iret，不返回

    panic_v2(nullptr, "shadow main atomic_load returned (tid=%llx nr=%llu)",
             (unsigned long long)t->get_tid(), (unsigned long long)nr);
}

} // namespace

/* 全局薄包装：把 syscall.cpp 内部匿名命名空间的 do_thread_exit 暴露给
 * user/group_terminate.cpp（组终止核心）。语义与 do_thread_exit 一致。 */
[[noreturn]] void user_thread_exit(task* t, process* p, uint64_t status)
{
    do_thread_exit(t, p, nullptr, status);
}

/* ════════════════════════════════════════════════════════════════════════
 * user_syscall_shadow_try — class 1 SHADOW 入口门（M3.0 只放 write）
 *
 * 返回 false = 不走影子，调用方继续走旧直通路径；
 * 返回 true  = 已接管，**永不返回**（critical section 内配置 priv_ctx 后
 *             atomic_load() 切到 priv_stack）。
 *
 * M3.0 gate：write + futex_wake；**M3-3 起再加 read / close / lseek /
 * fstat / openat**（VFS 会睡眠拿锁，必须走影子）。0.2.2 起 **mmap** 也进
 * 影子表（文件 MAP_PRIVATE 需 vfs_fd_get 的 kmutex fd_lock）；2026-12-15
 * 起 **mprotect / munmap** 进影子表（跨核 TLB shootdown 的 returnable IPI
 * 要求线程态 IF=1 且不得持 IF=0 临界区）；class 0/2 与 class 1 的其余 nr
 * （brk / thread_spawn）保持旧直通路径。
 * ════════════════════════════════════════════════════════════════════════ */
extern "C" bool user_syscall_shadow_try(x64_standard_context_v2* frame)
{
    if (frame == nullptr) return false;

    const uint64_t nr = frame->rax;
    if (syscall_class_of(nr) != SPARROW_SC_SHADOW) return false;
    /* 门：只放系统调用表里已绑定 handler 的 class 1 nr 进来。 */
    if (!shadow_nr_handled(nr)) return false;

    /* 与 user_syscall_dispatch 同一条自证：没有 uctx/proc 就没有可托付的现场。
     * 交回旧路径，由它统一报错。 */
    const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    task* t = reinterpret_cast<task*>((uint64_t)t_raw);
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        return false;
    }
    if (t->priv_stack_base == 0 || t->priv_stack_pages == 0) return false;

    /* 临界区：int 227 entry IF=0，本核正在跑该任务，不会被调度走。
     * 只做「保存用户帧 → 配置 priv_ctx → atomic_load」，不调 sched()。 */
    asm volatile("cli" ::: "memory");   // 显式保底：临界区/切栈期间不接中断
    t->uctx->xtd_ctx = *frame;      // 用户 GPR + iret 帧的唯一副本
    ++t->obs.shadow_count;          // 观测量：本次写入影子（wait/logs obs 行可见）

    __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx);
    t->priv_ctx.rdi = (uint64_t)t;                          // 第 1 参：task*
    t->priv_ctx.rsi = (uint64_t)&user_syscall_shadow_main;  // 第 2 参：业务入口
    t->priv_ctx.core_ctx.idtctx.iret.rip =
        (uint64_t)&user_syscall_shadow_entry;
    /* 栈顶向下留 64 字节余量（asm 胶水还会压 rbp），与 #PF 路径同法。 */
    t->priv_ctx.core_ctx.idtctx.iret.rsp =
        t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 64;
    t->priv_ctx.core_ctx.idtctx.iret.cs = (uint64_t)(K_cs_idx << 3);
    t->priv_ctx.core_ctx.idtctx.iret.ss = (uint64_t)(K_ds_ss_idx << 3);
    t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;  // IF=1

    /* 取证：只在本次 boot 第一次进影子时打一条，不刷爆串口。 */
    static bool evidence_logged = false;
    if (!evidence_logged) {
        evidence_logged = true;
        pr_notice("[usys-shadow] write entered priv_stack tid=%llu\n",
                  (unsigned long long)t->get_tid());
    }

    asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
    t->choose = task::ctx_choose::priv;
    t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry

    panic_v2(frame, "shadow atomic_load returned");
}

/* ════════════════════════════════════════════════════════════════════════
 * arch_prctl — nr=158 / class=0 FAST（0.1 TLS）
 *
 * 只实现 FS/GS 四个 code；ARCH_SET_CPUID 与其余一切 code → -EINVAL。
 * 关键语义（见 tls_fs_gs_0_1_draft.md §3）：
 *   · FS：内核态 IA32_FS_BASE 就是用户的，直接 rd/wrmsr；
 *   · GS：内核态 swapgs 之后 IA32_KERNEL_GS_BASE 才是用户 base，
 *         **绝不能**碰 IA32_GS_BASE（那是内核每核 base，写坏即崩）。
 *   · SET_* 只接受低规范半区地址（bit47=0，< 0x0000800000000000）：
 *     CR4.FSGSBASE 关闭后 base 写入只有这一条内核路径，索性把用户
 *     FS/GS base 钉死在低半区，内核侧不必再考虑 base 落在内核 VA 的情形。
 * SET_* 同步 uctx 字段：任务切换不在本临界区内，立即同步可避免
 * 「刚设完就切走、切回时用旧值」的窗口（§6.2）。
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

/* 用户 FS/GS base 的合法域：4 级分页低规范半区。
 *   · bit47 == 0  ⇒ 地址落在 0x0000_0000_0000_0000 – 0x0000_7FFF_FFFF_FFFF；
 *   · 同时排除非规范值（bit47=1 但 bit63:47 不全 1）与内核高半区；
 *   · 写 MSR 前挡掉，避免 ring0 里因为非规范值吃 #GP（§6.3 / R4）。 */
inline bool is_user_low_addr(uint64_t v)
{
    return (v >> 47) == 0;
}

int64_t do_arch_prctl(task* t, x64_standard_context_v2* frame)
{
    u_ctx_t* u = t->uctx;
    process* p = u->proc;
    const uint64_t code = frame->rdi;
    const uint64_t arg  = frame->rsi;

    int64_t ret = 0;
    switch (code) {
    case SPARROW_ARCH_SET_FS:
        if (!is_user_low_addr(arg)) {
            pr_warn("[usys] arch_prctl SET_FS: not a low user addr 0x%llx -> EINVAL\n",
                    (unsigned long long)arg);
            ret = -EINVAL;
            break;
        }
        wrmsr_func(msr::syscall::IA32_FS_BASE, arg);
        u->fs_base = arg;                 // 切换恢复源（§6.2）
        break;

    case SPARROW_ARCH_SET_GS:
        if (!is_user_low_addr(arg)) {
            pr_warn("[usys] arch_prctl SET_GS: not a low user addr 0x%llx -> EINVAL\n",
                    (unsigned long long)arg);
            ret = -EINVAL;
            break;
        }
        // swapgs 之后，用户 GS base 只存在于 KERNEL_GS_BASE（§3 / R1）。
        wrmsr_func(msr::syscall::IA32_KERNEL_GS_BASE, arg);
        u->gs_base = arg;
        break;

    case SPARROW_ARCH_GET_FS: {
        const uint64_t v = rdmsr(msr::syscall::IA32_FS_BASE);
        const int k = user_mem::write_u64(p, arg, v);
        if (k < 0) {
            pr_warn("[usys] arch_prctl GET_FS: bad user ptr 0x%llx -> EFAULT\n",
                    (unsigned long long)arg);
            ret = -EFAULT;
        }
        break;
    }

    case SPARROW_ARCH_GET_GS: {
        const uint64_t v = rdmsr(msr::syscall::IA32_KERNEL_GS_BASE);
        const int k = user_mem::write_u64(p, arg, v);
        if (k < 0) {
            pr_warn("[usys] arch_prctl GET_GS: bad user ptr 0x%llx -> EFAULT\n",
                    (unsigned long long)arg);
            ret = -EFAULT;
        }
        break;
    }

    default:
        pr_warn("[usys] arch_prctl code=0x%llx unsupported -> EINVAL\n",
                (unsigned long long)code);
        ret = -EINVAL;
        break;
    }

    pr_notice("[usys] arch_prctl tid=%llu code=0x%llx arg=0x%llx ret=%lld\n",
              (unsigned long long)t->get_tid(), (unsigned long long)code,
              (unsigned long long)arg, (long long)ret);
    return ret;
}

} // namespace

/* ════════════════════════════════════════════════════════════════════════
 * dispatcher 入口
 *
 * 1. rax[63:0] 整体为调用号 nr；按 rodata 调用类型表查 class（每个 nr 绑死一个
 *    class）。越界 / 表项 class==RSVD 一律 -ENOSYS（旧 class 位编码不再解析，
 *    也不再有「调用方传错 class -> -EINVAL」）。
 * 2. 先保存 *frame 到 t->uctx->xtd_ctx 并置 choose=u_ctx（resched / exit 的
 *    基础；本版不切 priv_stack）。
 * 3. 已知 nr 按其表绑定 class 分流；结果写回 frame->rax。
 * ════════════════════════════════════════════════════════════════════════ */
extern "C" int64_t user_syscall_dispatch(x64_standard_context_v2* frame)
{
    const uint64_t nr  = frame->rax;
    const uint64_t cls = syscall_class_of(nr);

    /* 入口统一查表：越界 / 未使用槽位（RSVD）一律 fail-closed 到 -ENOSYS。 */
    if (cls == SPARROW_SC_RSVD) {
        pr_warn("[usys] ENOSYS nr=0x%llx (out-of-range or unused slot)\n",
                (unsigned long long)nr);
        const int64_t ret = -ENOSYS;
        frame->rax = (uint64_t)ret;
        return ret;
    }

    const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    task* t = reinterpret_cast<task*>((uint64_t)t_raw);

    /* 防御：int 227 理论上只有 ring3 会发（DPL=3），但内核也能执行 int。
     * 没有 uctx/proc 就没有进程地址空间可操作，宁可返回错误也不追野指针。 */
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        pr_err("[usys] int227 without user context rax=0x%llx nr=%llu class=%llu\n",
               (unsigned long long)frame->rax, (unsigned long long)nr,
               (unsigned long long)cls);
        const int64_t bad = -EINVAL;
        frame->rax = (uint64_t)bad;
        return bad;
    }

    /* 保存用户现场：这是 v0.0.1 影子切换 / resched 回写的共同锚点。 */
    t->uctx->xtd_ctx = *frame;
    t->choose = task::ctx_choose::u_ctx;
    process* p = t->uctx->proc;

    /* 观测：先记次数 + nr 位图；rdtsc 累计只覆盖会返回的调用
     * （exit / nanosleep 切走后不回来，cycles 不记）。 */
    const uint64_t obs_tsc0 = obs_rdtsc();
    obs_note_syscall(t, nr);

    int64_t ret = 0;
    if (cls == SPARROW_SC_SHADOW) {
        /* class 1 正常在影子入口已接管；能落到旧直通说明缺影子上下文，拒绝。 */
        pr_warn("[usys] SHADOW nr=%llu reached old direct dispatcher -> ENOSYS\n",
                (unsigned long long)nr);
        ret = -ENOSYS;
    } else {
        const syscall_handler_t fn = syscall_handler_of(nr);
        if (fn == nullptr) {
            pr_warn("[usys] ENOSYS nr=%llu class=%llu (no handler entry)\n",
                    (unsigned long long)nr, (unsigned long long)cls);
            ret = -ENOSYS;
        } else {
            ret = fn(t, p, frame);
        }
    }

    obs_note_syscall_cycles(t, obs_rdtsc() - obs_tsc0);
    frame->rax = (uint64_t)ret;
    return ret;
}
extern "C" void user_abi_cpp_enter(x64_standard_context_v2 *frame)
{
    // int 227 直接系统调用入口（DPL=3）。asm 侧已完成 swapgs 与 15 GPR 保存，
    // 这里拿到的是标准帧；dispatcher 把 *frame 存进当前 task 的 uctx 后按
    // rax[63:0]=完整 nr 查 rodata 调用类型表得到 class，再分派，结果写回
    // frame->rax，asm iretq 回用户。
    //
    // M3.0：class 1 SHADOW 的 write 先过影子门（切 priv_stack，IF=1）；
    // 门返回 true 时已接管且永不返回。其余（class 0/2、class 1 非 write）
    // 继续走旧直通路径，由 dispatcher 在 TSS.rsp0 上同步执行。
    if (user_syscall_shadow_try(frame)) return;
    (void)user_syscall_dispatch(frame);
}
extern "C" void user_abi_cpp_enter_v2(x64_standard_context_v2 *frame)
{
    // int 227 直接系统调用唯一入口（v2）。frame 是真实的用户态上下文：
    // class 0 的改动直接反映到用户态；class 1/2 先保存到 uctx 再切走。
    // 入口 IF=0；interrupt_guard 保持整个入口临界区 IF=0，正常返回时由
    // asm iret 用用户帧 RFLAGS 恢复用户 IF；切走路径不返回，析构不执行。
    interrupt_guard g;

    // 只允许 ring3 发 int 227；CS.RPL 非 3 说明内核自己调了 uabi，属内核 bug。
    if ((frame->core_ctx.idtctx.iret.cs & 3ull) != 3ull) {
        panic_v2(frame, "kernel call a uabi");
    }

    const uint64_t nr = frame->rax;
    const uint8_t  sc_t = static_cast<uint8_t>(syscall_class_of(nr));

    if (sc_t == SPARROW_SC_RSVD) {
        pr_warn("[usys-v2] ENOSYS nr=0x%llx (out-of-range or unused slot)\n",
                (unsigned long long)nr);
        const int64_t ret = -ENOSYS;
        frame->rax = (uint64_t)ret;
        return;
    }

    const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    task* t = reinterpret_cast<task*>((uint64_t)t_raw);
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        pr_err("[usys-v2] int227 without user context rax=0x%llx nr=%llu class=%u\n",
               (unsigned long long)frame->rax, (unsigned long long)nr,
               (unsigned)sc_t);
        const int64_t bad = -EINVAL;
        frame->rax = (uint64_t)bad;
        return;
    }
    process* p = t->uctx->proc;

    switch (sc_t) {
    case SPARROW_SC_FAST: {
        // class 0：直接在当前特权上下文调用并返回；不保存 uctx、不切影子。
        const syscall_handler_t fn = syscall_handler_of(nr);
        if (fn == nullptr) {
            pr_warn("[usys-v2] FAST nr=%llu missing entry -> ENOSYS\n",
                    (unsigned long long)nr);
            frame->rax = (uint64_t)(int64_t)-ENOSYS;
            return;
        }
        const uint64_t obs_tsc0 = obs_rdtsc();
        obs_note_syscall(t, nr);
        const int64_t ret = fn(t, p, frame);
        obs_note_syscall_cycles(t, obs_rdtsc() - obs_tsc0);
        frame->rax = (uint64_t)ret;
        return;
    }

    case SPARROW_SC_SHADOW: {
        // class 1：先保存用户现场为唯一副本，再按 nr 配好 priv_ctx，
        // 无脑 iret 落到 priv_stack 上的影子业务体（IF=1 可抢占）。
        if (!shadow_nr_handled(nr)) {
            pr_warn("[usys-v2] SHADOW nr=%llu has no shadow handler -> ENOSYS\n",
                    (unsigned long long)nr);
            const int64_t ret = -ENOSYS;
            frame->rax = (uint64_t)ret;
            return;
        }
        if (t->priv_stack_base == 0 || t->priv_stack_pages == 0) {
            panic_v2(frame, "SHADOW syscall without priv_stack (tid=%llx nr=%llu)",
                     (unsigned long long)t->get_tid(),
                     (unsigned long long)nr);
        }

        asm volatile("cli" ::: "memory");   // 临界区/切栈期间不接中断
        t->uctx->xtd_ctx = *frame;          // 用户 GPR + iret 帧的唯一副本
        t->choose = task::ctx_choose::u_ctx;
        ++t->obs.shadow_count;

        __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx);
        t->priv_ctx.rdi = (uint64_t)t;                          // 第 1 参：task*
        t->priv_ctx.rsi = (uint64_t)&user_syscall_shadow_main;  // 第 2 参：业务入口
        t->priv_ctx.core_ctx.idtctx.iret.rip =
            (uint64_t)&user_syscall_shadow_entry;
        // 栈顶向下留 64 字节余量（asm 胶水还会压 rbp），与 #PF 路径同法。
        t->priv_ctx.core_ctx.idtctx.iret.rsp =
            t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 64;
        t->priv_ctx.core_ctx.idtctx.iret.cs = (uint64_t)(K_cs_idx << 3);
        t->priv_ctx.core_ctx.idtctx.iret.ss = (uint64_t)(K_ds_ss_idx << 3);
        t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;  // IF=1

        static bool evidence_logged = false;
        if (!evidence_logged) {
            evidence_logged = true;
            pr_notice("[usys-shadow] syscall entered priv_stack tid=%llu nr=%llu\n",
                      (unsigned long long)t->get_tid(),
                      (unsigned long long)nr);
        }

        asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
        t->choose = task::ctx_choose::priv;
        t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_entry

        panic_v2(frame, "shadow atomic_load returned (tid=%llx nr=%llu)",
                 (unsigned long long)t->get_tid(), (unsigned long long)nr);
    }

    case SPARROW_SC_BLOCK: {
        // class 2：保存 uctx 后调用 noreturn 回调，回调直接操作调度器切走。
        // 回调若在阻塞前校验失败返回负 errno，则把结果写回用户帧后返回用户。
        asm volatile("cli" ::: "memory");
        t->uctx->xtd_ctx = *frame;
        t->choose = task::ctx_choose::u_ctx;

        const syscall_handler_t fn = syscall_handler_of(nr);
        if (fn == nullptr) {
            pr_warn("[usys-v2] BLOCK nr=%llu missing entry -> ENOSYS\n",
                    (unsigned long long)nr);
            t->uctx->xtd_ctx.rax = (uint64_t)(int64_t)-ENOSYS;
            frame->rax = (uint64_t)(int64_t)-ENOSYS;
            return;
        }
        const uint64_t obs_tsc0 = obs_rdtsc();
        obs_note_syscall(t, nr);
        const int64_t ret = fn(t, p, frame);

        if (ret >= 0) {
            panic_v2(frame,
                     "class 2 syscall returned without switching (tid=%llx nr=%llu ret=%lld)",
                     (unsigned long long)t->get_tid(), (unsigned long long)nr,
                     (long long)ret);
        }
        obs_note_syscall_cycles(t, obs_rdtsc() - obs_tsc0);
        t->uctx->xtd_ctx.rax = (uint64_t)ret;
        frame->rax = (uint64_t)ret;
        return;
    }

    default: {
        frame->rax = (uint64_t)(int64_t)-ENOSYS;
        return;
    }
    }
}
