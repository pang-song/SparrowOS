/* ════════════════════════════════════════════════════════════════════════
 * user/process_map.cpp — 用户地址空间铺设（PT_LOAD + 用户栈）
 *
 * 拆分来源：process_create.cpp（2026-12-08）。
 * 只依赖 PCB 的 as / vm 字段；失败返回 KURD，资源由统一 teardown 收。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/process_map.h"

#include <stdint.h>
#include <elf.h>

#include "Scheduler/process.h"

#include "ummu/ummu.h"

#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"   // phyaddr_t

#include "log/printk.h"
#include "user/uproc.h"

namespace {

constexpr uint64_t PAGE_SIZE_4K   = 0x1000ull;
constexpr uint64_t PAGE_MASK_4K   = PAGE_SIZE_4K - 1;
/* 用户栈区间上限：8 MiB（2048 × 4K）。这是 VMA 的尺寸，不是驻留页数——
 * 页由 #PF 懒补（见 process_map_stack）。 */
constexpr uint64_t USER_STACK_PGS = 2048;
constexpr uint64_t USER_STACK_SZ  = USER_STACK_PGS * PAGE_SIZE_4K;
constexpr uint32_t CHUNK_BATCH    = 32;

/* PF_* → AddressSpace 的 pgaccess（用户页、非 global、WB）。 */
pgaccess prot_from_flags(uint32_t flags)
{
    pgaccess a{};
    a.is_kernel      = 0;
    a.is_writeable   = (flags & PF_W) ? 1 : 0;
    a.is_readable    = (flags & PF_R) ? 1 : 0;
    a.is_executable  = (flags & PF_X) ? 1 : 0;
    a.is_global      = 0;
    a.cache_strategy = WB;
    return a;
}

/* blob proxy 的文件页记录：reap 的 unmap 依赖这些 chunk。 */
bool fill_blob_pages(mem_access_proxy_t* blob, phyaddr_t blob_pbase, uint64_t bytes)
{
    if (blob == nullptr || (bytes & PAGE_MASK_4K) != 0) return false;
    const uint64_t pages = bytes >> 12;

    spinlock_interrupt_about_guard g(blob->lock);
    for (uint64_t i = 0; i < pages; ++i) {
        in_window_chunk c{};
        c.in_window_off = i << 12;
        c.real_address  = blob_pbase + (i << 12);
        c.order         = 0;
        c.state         = UMMU_CHUNK_RESIDENT;
        c.map_count     = 0;
        c.pin_count     = 0;
        if (!blob->pages.insert(c)) {
            blob->pages.clear();
            return false;
        }
    }
    return true;
}

/* 持 proxy.lock 批量拷出 POD chunk；映射/页表写在锁外。 */
uint32_t proxy_read_chunks(mem_access_proxy_t* proxy, uint64_t start_idx,
                           uint32_t max_count, in_window_chunk* out)
{
    if (proxy == nullptr || max_count == 0) return 0;
    uint32_t n = 0;
    uint64_t idx = 0;
    spinlock_interrupt_about_guard g(proxy->lock);
    for (auto it = proxy->pages.begin(); it != proxy->pages.end(); ++it) {
        if (idx++ < start_idx) continue;
        out[n++] = *it;
        if (n == max_count) break;
    }
    return n;
}

/* 逐页映射 anon proxy 的页：VA = base + chunk.in_window_off，PA = real_address。 */
uint64_t map_anon_pages(AddressSpace* as, vaddr_t base,
                        mem_access_proxy_t* proxy, uint64_t npages,
                        pgaccess prot)
{
    uint64_t mapped = 0;
    while (mapped < npages) {
        const uint64_t remain = npages - mapped;
        const uint32_t want = (remain > CHUNK_BATCH) ? CHUNK_BATCH
                                                     : static_cast<uint32_t>(remain);
        in_window_chunk batch[CHUNK_BATCH];
        const uint32_t n = proxy_read_chunks(proxy, mapped, want, batch);
        if (n == 0) return mapped;   // pages 树比 window_size 小 = 元数据损坏

        for (uint32_t i = 0; i < n; ++i) {
            if (batch[i].state != UMMU_CHUNK_RESIDENT ||
                batch[i].real_address == 0) {
                return mapped;
            }
            vm_interval mi{};
            mi.vpn    = (base + batch[i].in_window_off) >> 12;
            mi.ppn    = batch[i].real_address >> 12;
            mi.npages = 1;
            mi.access = prot;
            if (error_kurd(as->enable_low_half_vm_interval(mi)))
                return mapped;
            ++mapped;
        }
    }
    return mapped;
}

/* ── 单个 PT_LOAD：interval / proxy 切分 + 插入 + 逐页 PTE ───────────── */
KURD_t map_one_segment(process* p, const load_seg& s, phyaddr_t image_pbase)
{
    const uint64_t npages = s.memsz >> 12;
    const pgaccess prot = prot_from_flags(s.flags);

    pr_info("[uproc] load vaddr=0x%llx off=0x%llx filesz=0x%llx memsz=0x%llx "
            "flags=%c%c%c pages=%llu\n",
            static_cast<unsigned long long>(s.vaddr),
            static_cast<unsigned long long>(s.offset),
            static_cast<unsigned long long>(s.filesz),
            static_cast<unsigned long long>(s.memsz),
            (s.flags & PF_R) ? 'R' : '-',
            (s.flags & PF_W) ? 'W' : '-',
            (s.flags & PF_X) ? 'X' : '-',
            static_cast<unsigned long long>(npages));

    KURD_t k{};
    ummu_interval_t* iv = ummu_interval_create(s.vaddr, npages, prot, k);
    if (iv == nullptr) {
        pr_err("[uproc] interval_create failed vaddr=0x%llx\n",
               static_cast<unsigned long long>(s.vaddr));
        return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
    }
    iv->owner_slot = p->vm;

    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        if (!p->vm->insert_interval(*iv)) {
            (void)ummu_interval_destroy(iv, k);
            pr_err("[uproc] interval overlap/insert failed vaddr=0x%llx\n",
                   static_cast<unsigned long long>(s.vaddr));
            return uproc::fail(uproc::ENOEXEC, uproc::ev::VMA);
        }
    }

    /* 前段：文件页（blob proxy 背衬 = image 内 [offset, offset+filesz)）。 */
    if (s.filesz > 0) {
        const phyaddr_t blob_pbase = image_pbase + s.offset;
        mem_access_proxy_t* blob = ummu_proxy_blob_create(blob_pbase, s.filesz, k);
        if (blob == nullptr) {
            pr_err("[uproc] blob proxy create failed\n");
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        if (!fill_blob_pages(blob, blob_pbase, s.filesz)) {
            (void)ummu_proxy_destroy(blob, k);
            pr_err("[uproc] blob pages fill failed\n");
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        if (error_kurd(ummu_bind(iv, blob, s.vaddr, s.filesz, k))) {
            (void)ummu_proxy_destroy(blob, k);
            pr_err("[uproc] blob bind failed vaddr=0x%llx\n",
                   static_cast<unsigned long long>(s.vaddr));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        pr_info("[uproc]   file proxy pbase=0x%llx vbase=0x%llx bytes=0x%llx pages=%llu\n",
                static_cast<unsigned long long>(blob_pbase),
                static_cast<unsigned long long>(s.vaddr),
                static_cast<unsigned long long>(s.filesz),
                static_cast<unsigned long long>(s.filesz >> 12));
    }

    /* 后段：匿名页（bss / 段尾）。 */
    const uint64_t anon_bytes = s.memsz - s.filesz;
    mem_access_proxy_t* anon = nullptr;
    if (anon_bytes > 0) {
        anon = ummu_proxy_anon_create(anon_bytes >> 12, k);
        if (anon == nullptr) {
            pr_err("[uproc] anon proxy create failed pages=%llu\n",
                   static_cast<unsigned long long>(anon_bytes >> 12));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        if (error_kurd(ummu_bind(iv, anon, s.vaddr + s.filesz, anon_bytes, k))) {
            (void)ummu_proxy_destroy(anon, k);
            pr_err("[uproc] anon bind failed vbase=0x%llx bytes=0x%llx\n",
                   static_cast<unsigned long long>(s.vaddr + s.filesz),
                   static_cast<unsigned long long>(anon_bytes));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        pr_info("[uproc]   anon proxy vbase=0x%llx bytes=0x%llx pages=%llu\n",
                static_cast<unsigned long long>(s.vaddr + s.filesz),
                static_cast<unsigned long long>(anon_bytes),
                static_cast<unsigned long long>(anon_bytes >> 12));
    }

    /* 文件页逐页 PTE：PA = image_pbase + p_offset + i*4K。 */
    const uint64_t file_pages = s.filesz >> 12;
    for (uint64_t i = 0; i < file_pages; ++i) {
        vm_interval mi{};
        mi.vpn    = (s.vaddr >> 12) + i;
        mi.ppn    = (image_pbase >> 12) + (s.offset >> 12) + i;
        mi.npages = 1;
        mi.access = prot;
        if (error_kurd(p->as->enable_low_half_vm_interval(mi))) {
            pr_err("[uproc] map file page failed va=0x%llx ppn=0x%llx\n",
                   static_cast<unsigned long long>(mi.vpn << 12),
                   static_cast<unsigned long long>(mi.ppn));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
    }

    /* 匿名页逐页 PTE。 */
    if (anon != nullptr) {
        const uint64_t mapped = map_anon_pages(p->as, s.vaddr + s.filesz, anon,
                                               anon_bytes >> 12, prot);
        if (mapped != (anon_bytes >> 12)) {
            pr_err("[uproc] map anon pages %llu/%llu failed\n",
                   static_cast<unsigned long long>(mapped),
                   static_cast<unsigned long long>(anon_bytes >> 12));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
    }

    return uproc::ok(uproc::ev::VMA);
}

}  // namespace

KURD_t process_map_segments(process* p, const load_seg* segs, uint32_t nload,
                            uint64_t image_pbase)
{
    if (p == nullptr || p->vm == nullptr || p->as == nullptr || segs == nullptr)
        return uproc::fail(uproc::EINVAL, uproc::ev::VMA);

    for (uint32_t i = 0; i < nload; ++i) {
        KURD_t lk = map_one_segment(p, segs[i], image_pbase);
        if (error_kurd(lk)) {
            pr_err("[uproc] load segment[%u] failed -> rollback\n",
                   static_cast<unsigned>(i));
            return lk;
        }
    }
    return uproc::ok(uproc::ev::VMA);
}

KURD_t process_map_stack(process* p, uint64_t* stack_top)
{
    if (p == nullptr || p->vm == nullptr || p->as == nullptr || stack_top == nullptr)
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);

    pgaccess prot{};
    prot.is_kernel      = 0;
    prot.is_writeable   = 1;
    prot.is_readable    = 1;
    prot.is_executable  = 0;
    prot.is_global      = 0;
    prot.cache_strategy = WB;

    KURD_t k{};
    uint64_t vbase = 0;
    ummu_interval_t* iv = nullptr;

    /* alloc 与 insert 必须在同一 vm 写临界区（alloc 不自带锁）。 */
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        vbase = p->vm->alloc_available_space(USER_STACK_SZ, PAGE_SIZE_4K);
        if (vbase != 0) {
            iv = ummu_interval_create(vbase, USER_STACK_PGS, prot, k);
            if (iv != nullptr) {
                iv->owner_slot = p->vm;
                if (!p->vm->insert_interval(*iv)) {
                    (void)ummu_interval_destroy(iv, k);
                    iv = nullptr;
                }
            }
        }
    }
    if (vbase == 0 || iv == nullptr) {
        pr_err("[uproc] stack: no VA hole for 8 MiB\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }

    p->stack_vbase = vbase;
    p->stack_pages = USER_STACK_PGS;   // 区间上限页数，不是已驻留页数

    /* 懒分配：proxy 只登记窗口（window_size = 8 MiB），不建 chunk、不占物理页；
     * 物理页在 #PF 路径由 ummu_proxy_fetch_page 按需补。 */
    mem_access_proxy_t* anon = ummu_proxy_anon_create_lazy(USER_STACK_PGS, k);
    if (anon == nullptr) {
        pr_err("[uproc] stack: anon proxy create failed\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    if (error_kurd(ummu_bind(iv, anon, vbase, USER_STACK_SZ, k))) {
        (void)ummu_proxy_destroy(anon, k);
        pr_err("[uproc] stack: bind failed vbase=0x%llx\n",
               static_cast<unsigned long long>(vbase));
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }

    /* 8 MiB VMA 从创建时即存在，页按 #PF 懒补；stack_vbase 是硬下限——
     * 往更低地址访问没有 VMA，走 PF-user 斩杀。默认 handler 覆盖整个 8 MiB
     * 区间（合法 → 补页挂 PTE；区间外 → 由 VMA 缺失先行拦截），
     * 因此不另建专用栈 handler。 */
    iv->fault = ummu_fault_default;

    *stack_top = vbase + USER_STACK_SZ - 16;   // 16 字节对齐
    pr_info("[uproc] stack vbase=0x%llx top=0x%llx max_pages=%llu lazy=1\n",
            static_cast<unsigned long long>(vbase),
            static_cast<unsigned long long>(*stack_top),
            static_cast<unsigned long long>(USER_STACK_PGS));
    return uproc::ok(uproc::ev::STACK);
}
