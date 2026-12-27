/* ════════════════════════════════════════════════════════════════════════
 * user/usys_mm.cpp — mmap / mprotect / munmap / brk 系统调用业务体
 *
 * 从 syscall.cpp 拆出：只含内存映射与 brk 的实现，不含入口/表/其他域。
 * 参数为普通类型化标量，由 syscall.cpp 的架构薄包装从用户帧解出；
 * 返回值由 syscall.cpp 统一写回用户帧（本文件全部是返回型调用）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>
#include <cerrno>

#include "abi/usercall_abi.h"
#include "log/printk.h"
#include "util/lock.h"
#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "memory/AddresSpace.h"
#include "ummu/ummu.h"
#include "user/mmap_validate.h"
#include "user/usys_ops.h"
#include "vfs/fd_table.h"
#include "vfs/file.h"
#include "vfs/inode.h"
#include "vfs/private_file.h"
#include "vfs/open.h"
#include "vfs/writeback.h"

namespace usys_mm {

constexpr uint64_t PAGE_SIZE_4K   = 0x1000ull;
constexpr uint64_t PAGE_MASK_4K   = PAGE_SIZE_4K - 1;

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
    bool shared_file_writeable = false;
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

/* 宿主先完整构造，随后由 mmap_reserve_va 在同一个 vm 写临界区内完成
 * interval + binding + fault 发布；因此不会发布半成品 VMA。 */
struct mmap_host {
    content_host_t* host = nullptr;
    private_file_t* private_host = nullptr;
    bool have_create_ref = false;
    uint64_t host_off = 0;
};

int64_t mmap_prepare_host(const mmap_plan& plan, inode_t* src_inode,
                          uint64_t file_bytes, mmap_host* out)
{
    if (out == nullptr) return -ENOMEM;
    *out = mmap_host{};

    const int init_rc = ummu_init();
    if (init_rc < 0) {
        pr_err("[usys] mmap: ummu_init failed rc=%d -> ENOMEM\n", init_rc);
        return -ENOMEM;
    }

    if (plan.core.file_backed) {
        if (src_inode == nullptr) return -ENOMEM;
        if (plan.core.shared) {
            out->host = &src_inode->host;
            out->host_off = plan.core.offset;
        } else {
            content_host_t* h = nullptr;
            const int pfrc = vfs_private_file_create(
                src_inode, {plan.core.offset, file_bytes, plan.bytes},
                PRIVATE_FILE_USER_MAP, &h);
            if (pfrc < 0 || h == nullptr) {
                pr_warn("[usys] mmap: private_file create failed rc=%d off=0x%llx "
                        "file_bytes=0x%llx pages=%llu -> ENOMEM\n", pfrc,
                        (unsigned long long)plan.core.offset,
                        (unsigned long long)file_bytes,
                        (unsigned long long)plan.npages);
                return -ENOMEM;
            }
            out->host = h;
            out->private_host = reinterpret_cast<private_file_t*>(h);
            out->have_create_ref = true;
        }
    } else {
        content_host_t* h = nullptr;
        const int zrc = ummu_host_zero_create(plan.bytes, &h);
        if (zrc < 0 || h == nullptr) {
            pr_warn("[usys] mmap: zero host alloc failed rc=%d (%llu pages) -> ENOMEM\n",
                    zrc, (unsigned long long)plan.npages);
            return -ENOMEM;
        }
        out->host = h;
        out->have_create_ref = true;
    }
    return 0;
}

void mmap_drop_create_ref(mmap_host* host)
{
    if (host == nullptr || !host->have_create_ref || host->host == nullptr)
        return;
    (void)ummu_host_put(host->host);
    host->have_create_ref = false;
}

/* VA 分配、interval 构造、binding 和 fault handler 发布必须在一个 vm 写锁
 * 临界区内完成。alloc_available_space 不自带锁，不能把 reserve/install 拆开，
 * 否则并发 munmap 或缺页会看到空 binding 的 interval。 */
int64_t mmap_reserve_va(process* p, const mmap_plan& plan,
                        content_host_t* host,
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
                } else {
                    iv->shared_file = plan.core.file_backed && plan.core.shared;
                    iv->shared_file_writeable = plan.shared_file_writeable;
                    const uint64_t host_off =
                        (plan.core.file_backed && plan.core.shared)
                            ? plan.core.offset : 0;
                    if (host == nullptr ||
                        ummu_bind(iv, host, vbase, plan.bytes, host_off) < 0) {
                        (void)p->vm->erase_interval(*iv);
                        (void)ummu_interval_destroy(iv);
                        iv = nullptr;
                    } else {
                        iv->fault = ummu_fault_default;
                    }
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
                     const mmap_plan& plan, mmap_host* prepared)
{
    if (prepared == nullptr || prepared->host == nullptr) {
        destroy_mmap_interval(p, iv);
        return -ENOMEM;
    }

    /* mmap_reserve_va 已在 vm 写锁内完成 bind 和 fault 发布。预映射需要
     * 遍历 interval 的 binding；为避免与并发 mprotect 的 split 形成新的裸
     * binding 窗口，本次发布路径交给统一缺页 handler 按需装页。 */
    mmap_drop_create_ref(prepared);
    return (int64_t)vbase;
}

int64_t do_mmap(process* p, uint64_t addr, uint64_t length, uint64_t prot,
                uint64_t flags, uint64_t fd, uint64_t offset)
{
    const mmap_args a{addr, length, prot, flags, fd, offset};

    mmap_plan plan;
    int64_t rc = mmap_check(a, &plan);
    if (rc < 0) return rc;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] mmap: process has no vm/as\n");
        return -ENOMEM;
    }

    if (plan.core.file_backed) {
        /* fd 表解析 + inode/打开模式校验。临时引用在预映射之后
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

        const uint32_t accmode = file->f_flags & O_ACCMODE;
        plan.shared_file_writeable =
            accmode == O_WRONLY || accmode == O_RDWR;
        mmap_host prepared{};
        rc = mmap_prepare_host(plan, inode, file_bytes, &prepared);
        if (rc < 0) {
            vfs_file_put(file);
            return rc;
        }

        vaddr_t vbase = 0;
        ummu_interval_t* iv = nullptr;
        rc = mmap_reserve_va(p, plan, prepared.host, &vbase, &iv);
        if (rc < 0) {
            mmap_drop_create_ref(&prepared);
            vfs_file_put(file);
            return rc;
        }

        rc = mmap_install(p, iv, vbase, plan, &prepared);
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

    mmap_host prepared{};
    rc = mmap_prepare_host(plan, nullptr, 0, &prepared);
    if (rc < 0) return rc;

    vaddr_t vbase = 0;
    ummu_interval_t* iv = nullptr;
    rc = mmap_reserve_va(p, plan, prepared.host, &vbase, &iv);
    if (rc < 0) {
        mmap_drop_create_ref(&prepared);
        return rc;
    }

    rc = mmap_install(p, iv, vbase, plan, &prepared);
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

int64_t do_mprotect(process* p, uint64_t addr, uint64_t length, uint64_t prot)
{
    const uint64_t prot_bits = prot &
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

            if (newprot.is_writeable && !iv->prot.is_writeable &&
                iv->shared_file && !iv->shared_file_writeable) {
                pr_warn("[usys] mprotect: read-only MAP_SHARED file -> EACCES\n");
                return -EACCES;
            }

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
 *   ① 在 vm 写锁内标记 dying 并 erase，封住新的缺页并移交 teardown 所有权；
 *   ② 锁外等待已有补页租约结束；
 *   ③ 撤 D 的 PTE + invlpg，再 unbind/sweep/destroy D。
 *
 * 锁：split / erase / unbind 在 vm 写锁内；PTE 撤除必须在放掉 vm 锁之后做，
 * 两段式（LockDiscipline：AS.lock 是叶锁，不得与 vm.lock 嵌套）。
 * ════════════════════════════════════════════════════════════════════════ */

/* 一次 munmap 最多切出多少个待删区间。超过则整笔 -ENOMEM（改元数据之前判定）。 */
constexpr uint32_t MAX_MUNMAP_RANGES = 32;

int64_t do_munmap(process* p, uint64_t addr, uint64_t length)
{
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

        /* ── 第二遍：切分、标记并收集 D ──
         * D 在同一个 vm 写临界区内出表。标记 + erase 是 teardown 所有权的
         * 一次性交接，后来的 munmap 只能看到空洞，不能重复 unbind。 */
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

        for (uint32_t i = 0; i < ndoomed; ++i) {
            ummu_interval_mark_dying(doomed[i]);
            if (!p->vm->erase_interval(*doomed[i])) {
                pr_err("[usys] munmap: interval erase lost vbase=0x%llx\n",
                       (unsigned long long)doomed[i]->vbase);
            }
        }
    }

    /* ── ① 等待已经开始的补页离开锁外阶段。── */
    for (uint32_t i = 0; i < ndoomed; ++i)
        ummu_interval_wait_quiescent(doomed[i]);

    /* ── ② 撤 PTE（放掉 vm 锁；AS 叶锁）── */
    for (uint32_t i = 0; i < ndoomed; ++i) {
        unmap_interval_ptes(p->as, doomed[i], doomed[i]->vbase, doomed[i]->vend);
    }

    /* ── ③ 元数据：interval 已在上面的临界区出表，锁外做 unbind/sweep/destroy ──
     * WP9B-2：teardown_sweep 的 sweep 是 O(N) 但可能覆盖整段共享 proxy 的
     * 大量页；绝不能放在 vm 写锁（IF=0 irq-save）临界区内，否则同核无法
     * 递送 IPI_RETURNABLE，跨核 TLB shootdown 会拖到 deadline panic。
     * interval 从 vm 表摘除后不再有新的查找者持有它；teardown_sweep 内部
     * 对每个宿主取临时引用保活，锁外执行的并发语义见 ummu.h 契约。 */
    for (uint32_t i = 0; i < ndoomed; ++i) {
        if (ummu_interval_teardown_sweep(doomed[i]) < 0) {
            pr_err("[usys] munmap: teardown_sweep failed\n");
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
                        /* R1：几何变更在 host.lock 内更新并递增 bind_id。 */
                        if (ummu_binding_resize(b, newbytes) == 0) {
                            extended = true;
                        } else {
                            top->vend = old_vend;
                        }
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

        /* 与 munmap 同一所有权协议：先在写锁内封口并出表，不能先清 PTE
         * 再出表，否则新的 user_mem 补页可能在清表后迟到安装。 */
        for (uint32_t i = 0; i < ndoomed; ++i) {
            ummu_interval_mark_dying(doomed[i]);
            if (!p->vm->erase_interval(*doomed[i])) {
                pr_err("[usys] brk shrink: interval erase lost vbase=0x%llx\n",
                       (unsigned long long)doomed[i]->vbase);
            }
        }
    }

    /* ① 等待在飞补页，再撤 PTE（锁外，AS 叶锁）。 */
    for (uint32_t i = 0; i < ndoomed; ++i)
        ummu_interval_wait_quiescent(doomed[i]);
    for (uint32_t i = 0; i < ndoomed; ++i) {
        unmap_interval_ptes(p->as, doomed[i], doomed[i]->vbase, doomed[i]->vend);
    }

    /* ② interval 已出表，锁外 teardown。 */
    for (uint32_t i = 0; i < ndoomed; ++i) {
        if (ummu_interval_teardown_sweep(doomed[i]) < 0) {
            pr_err("[usys] brk shrink: teardown_sweep failed\n");
        }
    }

    p->brk = addr;
    pr_info("[usys] brk shrink old_vend=0x%llx need=0x%llx brk=0x%llx segs=%u -> 0\n",
            (unsigned long long)old_vend, (unsigned long long)need_vend,
            (unsigned long long)addr, (unsigned)ndoomed);
    return (int64_t)addr;
}

int64_t do_brk(process* p, uint64_t addr)
{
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


} // namespace usys_mm
