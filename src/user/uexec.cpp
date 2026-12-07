/* ════════════════════════════════════════════════════════════════════════
 * user/uexec.cpp — v0.0.0 用户 ELF 加载器 + kshell `uexec` 后端（WP4）
 *
 * 依据：
 *   Docs/SparrowOS_user_call/v0.0.0_implementation_plan_draft.md  §WP4
 *   Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md
 *   Docs/SparrowOS_user_call/process_pcb_draft.md
 *   Docs/SparrowOS_user_call/user_process_exit_reap_draft.md
 *
 * 流程（与 ABI draft §4.2 对齐）：
 *   1. asset table → initramfs_lookup(path)
 *   2. FPA exact 解包镜像 + PHYACC_VA memcpy
 *   3. 运行期严格 ELF 校验（文件不可信）
 *   4. 建 PCB / task / AddressSpace / process_vm_table
 *   5. 逐 PT_LOAD：interval → blob proxy / anon proxy → bind → insert → 逐页 PTE
 *   6. 16 KiB 用户栈：独立 interval + 唯一 anon proxy，4 页 eager
 *   7. user_task_init / user_task_launch
 *   8. kthread_sleep_hres 轮询 → zombie_observe →（DEAD）release_user_process
 *
 * 纪律：
 *   · 零 STL / 零全局构造；非平凡对象 new T{}，POD 值初始化。
 *   · KURD 失败表达：本文件暂用 module_code::USER_KERNEL_ABI + errno 作为
 *     reason（2=ENOENT / 8=ENOEXEC / 12=ENOMEM / 16=EBUSY ...）。拓扑待设计方
 *     正式编排；此处不散落别模块枚举。
 *   · 锁序：process_vm_table.lock > mem_access_proxy_t.lock；proxy.pages 的
 *     insert/clear 一律在 spinlock_interrupt_about_guard 内（IF=0 受控例外）。
 *   · 日志只在未持锁时写 out。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/uexec.h"

#include <stdint.h>
#include <elf.h>

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/per_processor_scheduler.h"

#include "ummu/ummu.h"

#include "memory/AddresSpace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/all_pages_arr.h"          // __wrapped_pgs_vfree
#include "memory/kpoolmemmgr.h"           // ::operator new / delete

#include "boot/asset_table.h"
#include "abi/asset_names.h"
#include "abi/boot.h"                      // movable_file_entry_t
#include "init/initramfs_lookup.h"
#include "initramfs/fs_format.h"

#include "arch/x86_64/cpuid_intel.h"       // fast_get_processor_id
#include "arch/x86_64/Interrupt_system/exc_stats.h"  // vector_name
#include "ktime.h"                          // 观察窗口 / after_us 计时

#include "log/printk.h"
#include "log/exec_log_slice.h"

namespace {

constexpr uint64_t PAGE_SIZE_4K   = 0x1000ull;
constexpr uint64_t PAGE_MASK_4K   = PAGE_SIZE_4K - 1;
constexpr uint64_t USER_STACK_PGS = 4;
constexpr uint64_t USER_STACK_SZ  = USER_STACK_PGS * PAGE_SIZE_4K;
constexpr uint32_t CHUNK_BATCH    = 32;
constexpr uint32_t MAX_LOAD_SEGS  = 32;
constexpr uint32_t MAX_PHNUM      = 4096;
constexpr uint64_t MAX_IMAGE_BYTES = 1ull << 30;   // 1 GiB 上限，防荒谬输入

/* errno 值（v0.0.0 只用这几个；asm-generic/errno*.h） */
constexpr uint16_t UEXEC_ENOENT   = 2;
constexpr uint16_t UEXEC_ESRCH    = 3;
constexpr uint16_t UEXEC_EIO      = 5;
constexpr uint16_t UEXEC_ENOEXEC  = 8;
constexpr uint16_t UEXEC_ENOMEM   = 12;
constexpr uint16_t UEXEC_EINVAL   = 22;
constexpr uint16_t UEXEC_EBUSY    = 16;

/* 本文件自用事件码（与 errno 的 reason 组成可检索的 KURD） */
namespace uexec_ev {
constexpr uint8_t LOOKUP  = 1;
constexpr uint8_t IMAGE   = 2;
constexpr uint8_t ELF     = 3;
constexpr uint8_t PROCESS = 4;
constexpr uint8_t VMA     = 5;
constexpr uint8_t STACK   = 6;
constexpr uint8_t LAUNCH  = 7;
constexpr uint8_t RUN     = 8;
constexpr uint8_t REAP    = 9;
}  // namespace uexec_ev

KURD_t uexec_mk(uint16_t result, uint16_t reason, uint8_t ev, uint8_t level)
{
    /* 简化 7 参构造：result, reason, module_code, mod_loc, event, level, domain */
    return KURD_t(result, reason, module_code::USER_KERNEL_ABI, 0,
                  ev, level, err_domain::USER);
}

KURD_t uexec_fail(uint16_t reason, uint8_t ev)
{
    return uexec_mk(result_code::FAIL, reason, ev, level_code::ERROR);
}

KURD_t uexec_ok(uint8_t ev)
{
    return uexec_mk(result_code::SUCCESS, 0, ev, level_code::INFO);
}

const char* uexec_errno_name(uint16_t reason)
{
    switch (reason) {
    case UEXEC_ENOENT:  return "ENOENT";
    case UEXEC_ESRCH:   return "ESRCH";
    case UEXEC_EIO:     return "EIO";
    case UEXEC_ENOEXEC: return "ENOEXEC";
    case UEXEC_ENOMEM:  return "ENOMEM";
    case UEXEC_EBUSY:   return "EBUSY";
    case UEXEC_EINVAL:  return "EINVAL";
    default:            return "E?";
    }
}

/* PT_LOAD 的权限 / 值快照（校验阶段产出，加载阶段直接使用）。 */
struct load_seg {
    uint64_t vaddr;
    uint64_t vend;
    uint64_t offset;
    uint64_t filesz;
    uint64_t memsz;
    uint32_t flags;   // PF_R / PF_W / PF_X
};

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

/* ── 严格 ELF 校验（运行期，不信任文件）─────────────────────────────────
 * 返回 SUCCESS 或 reason=ENOEXEC 的失败 KURD；*why 指向失败原因字面量。 */
KURD_t validate_strict_elf(const uint8_t* img, uint64_t size,
                           load_seg* segs, uint32_t& nload,
                           uint64_t& entry, const char** why)
{
    nload = 0;
    entry = 0;
    if (why) *why = nullptr;

    auto reject = [why](const char* w) -> KURD_t {
        if (why) *why = w;
        return uexec_fail(UEXEC_ENOEXEC, uexec_ev::ELF);
    };

    if (img == nullptr) return reject("image pointer is null");
    if (size < sizeof(Elf64_Ehdr)) return reject("file smaller than Elf64_Ehdr");

    const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(img);
    if (eh->e_ident[EI_MAG0] != ELFMAG0 ||
        eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 ||
        eh->e_ident[EI_MAG3] != ELFMAG3) {
        return reject("bad ELF magic");
    }
    if (eh->e_ident[EI_CLASS] != ELFCLASS64) return reject("not ELF64");
    if (eh->e_ident[EI_DATA] != ELFDATA2LSB) return reject("not little-endian");
    if (eh->e_type != ET_EXEC) return reject("e_type != ET_EXEC");
    if (eh->e_machine != EM_X86_64) return reject("e_machine != EM_X86_64");

    if (eh->e_phentsize != sizeof(Elf64_Phdr)) return reject("bad e_phentsize");
    if (eh->e_phnum == 0) return reject("e_phnum == 0");
    if (eh->e_phnum > MAX_PHNUM) return reject("e_phnum too large");

    if (eh->e_phoff > size) return reject("e_phoff out of file");
    const uint64_t ph_bytes =
        static_cast<uint64_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
    if (ph_bytes > size - eh->e_phoff) return reject("program header table out of file");

    const uint64_t ph_tbl = static_cast<uint64_t>(eh->e_phoff);

    for (uint32_t i = 0; i < static_cast<uint32_t>(eh->e_phnum); ++i) {
        const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
            img + ph_tbl + static_cast<uint64_t>(i) * sizeof(Elf64_Phdr));

        if (ph->p_type == PT_INTERP) return reject("PT_INTERP forbidden");

        if (ph->p_type != PT_LOAD) continue;   // PT_NOTE / others ignored

        if (nload >= MAX_LOAD_SEGS) return reject("too many PT_LOAD segments");

        if ((ph->p_offset  & PAGE_MASK_4K) != 0) return reject("p_offset not 4K aligned");
        if ((ph->p_vaddr   & PAGE_MASK_4K) != 0) return reject("p_vaddr not 4K aligned");
        if ((ph->p_filesz  & PAGE_MASK_4K) != 0) return reject("p_filesz not 4K aligned");
        if ((ph->p_memsz   & PAGE_MASK_4K) != 0) return reject("p_memsz not 4K aligned");
        if (ph->p_memsz == 0) return reject("p_memsz == 0");
        if (ph->p_memsz < ph->p_filesz) return reject("p_memsz < p_filesz");

        if (ph->p_offset > size) return reject("p_offset beyond file");
        if (ph->p_filesz > size - ph->p_offset) return reject("p_offset + p_filesz beyond file");

        /* 用户低半区 + 无 64 位溢出（用 TOP 相减同时完成溢出判定）。 */
        if (ph->p_vaddr < USER_VA_ARENA_BOTTOM) return reject("p_vaddr below user arena");
        if (ph->p_vaddr >= USER_VA_ARENA_TOP) return reject("p_vaddr above user half");
        if (ph->p_memsz > USER_VA_ARENA_TOP - ph->p_vaddr)
            return reject("p_vaddr + p_memsz crosses user half");

        /* p_align：0/1 = 无对齐要求；否则必须是 >=4K 的 2 的幂。 */
        if (ph->p_align != 0 && ph->p_align != 1) {
            if (ph->p_align < PAGE_SIZE_4K ||
                (ph->p_align & (ph->p_align - 1)) != 0) {
                return reject("p_align not a >=4K power of two");
            }
        }

        /* W^X：拒绝同时可写 + 可执行。 */
        if ((ph->p_flags & PF_W) && (ph->p_flags & PF_X))
            return reject("p_flags W+X rejected (W^X)");

        load_seg& s = segs[nload++];
        s.vaddr  = ph->p_vaddr;
        s.vend   = ph->p_vaddr + ph->p_memsz;
        s.offset = ph->p_offset;
        s.filesz = ph->p_filesz;
        s.memsz  = ph->p_memsz;
        s.flags  = ph->p_flags;
    }

    if (nload == 0) return reject("no PT_LOAD segment");

    /* 两两不重叠。 */
    for (uint32_t i = 0; i < nload; ++i) {
        for (uint32_t j = i + 1; j < nload; ++j) {
            if (segs[i].vaddr < segs[j].vend && segs[j].vaddr < segs[i].vend)
                return reject("PT_LOAD intervals overlap");
        }
    }

    /* e_entry 必须落在某个可执行 LOAD 内。 */
    entry = static_cast<uint64_t>(eh->e_entry);
    bool entry_ok = false;
    for (uint32_t i = 0; i < nload; ++i) {
        if ((segs[i].flags & PF_X) && entry >= segs[i].vaddr && entry < segs[i].vend) {
            entry_ok = true;
            break;
        }
    }
    if (!entry_ok) return reject("e_entry not inside an executable PT_LOAD");

    return uexec_ok(uexec_ev::ELF);
}

/* ── proxy.pages 助手 ─────────────────────────────────────────────────── */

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

/* 撤掉一段 interval 已建立的全部 PTE（回滚用；与 reap 的 unmap 同口径）。
 * 逐绑定遍历 proxy.pages：blob 页靠 loader 手工填充，anon 页由创建时填充。 */
void unmap_interval_pages(AddressSpace* as, ummu_interval_t* iv)
{
    if (as == nullptr || iv == nullptr) return;
    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        proxy_node_t* node = &*it;
        mem_access_proxy_t* px = node->proxy;
        if (px == nullptr) continue;

        spinlock_interrupt_about_guard g(px->lock);
        for (auto cit = px->pages.begin(); cit != px->pages.end(); ++cit) {
            const in_window_chunk& c = *cit;
            if (c.state != UMMU_CHUNK_RESIDENT || c.real_address == 0) continue;

            vm_interval di{};
            di.vpn    = (node->vbase + node->proxy_off + c.in_window_off) >> 12;
            di.ppn    = c.real_address >> 12;
            di.npages = 1;
            di.access = iv->prot;
            (void)as->disable_low_half_vm_interval(di);
        }
    }
}

/* ── 全量回滚（逆序）：VMA → AS → vm → image → uctx/priv_stack/task → PCB ──
 * 仅用于「任务尚未成功 launch（或 launch 失败）」的路径；正常 exit 后由
 * release_user_process 负责。 */
void rollback_user_process(process* p)
{
    if (p == nullptr) return;

    /* 1. 逐段 interval：撤 PTE → unbind → 还 anon 页 → destroy interval。 */
    if (p->vm != nullptr) {
        for (;;) {
            ummu_interval_t* iv = nullptr;
            {
                spinrwlock_interrupt_about_write_guard g(p->vm->lock);
                iv = p->vm->pop_first_interval();
            }
            if (iv == nullptr) break;
            unmap_interval_pages(p->as, iv);
            KURD_t tk{};
            (void)ummu_interval_teardown(iv, tk);
        }
    }

    /* 2. AddressSpace（PTE 页已由 disable 归还）。 */
    if (p->as != nullptr) {
        delete p->as;
        p->as = nullptr;
    }

    /* 3. VMA 表本体。 */
    if (p->vm != nullptr) {
        delete p->vm;
        p->vm = nullptr;
    }

    /* 4. 解包镜像（FPA exact，配对 exact free）。 */
    if (p->image_pbase != 0) {
        (void)FreePagesAllocator::free(p->image_pbase, p->image_pages * PAGE_SIZE_4K,
                                       /*exact=*/true);
        p->image_pbase = 0;
    }

    /* 5. 用户上下文 / 内核栈 / task 节点。 */
    task* t = p->main_task;
    if (t != nullptr) {
        const uint64_t tid = t->get_tid();
        if (t->uctx != nullptr) {
            delete t->uctx;
            t->uctx = nullptr;
        }
        if (t->priv_stack_base != 0) {
            (void)__wrapped_pgs_vfree(reinterpret_cast<void*>(t->priv_stack_base),
                                      t->priv_stack_pages);
            t->priv_stack_base = 0;
            t->priv_stack_pages = 0;
        }
        (void)task_pool::release(tid);   // ~task 释放 name
        p->main_task = nullptr;
    }

    /* 6. PCB 最后。 */
    delete p;
}

/* ── 单个 PT_LOAD：interval / proxy 切分 + 插入 + 逐页 PTE ───────────── */
KURD_t load_segment(process* p, const load_seg& s, phyaddr_t image_pbase,
                    exec_log_slice& out)
{
    const uint64_t npages = s.memsz >> 12;
    const pgaccess prot = prot_from_flags(s.flags);

    out.print(klog::level::INFO,
              "[uexec] load vaddr=0x%llx off=0x%llx filesz=0x%llx memsz=0x%llx "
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
        out.print(klog::level::ERROR, "[uexec] interval_create failed vaddr=0x%llx\n",
                  static_cast<unsigned long long>(s.vaddr));
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
    }
    iv->owner_slot = p->vm;

    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        if (!p->vm->insert_interval(*iv)) {
            (void)ummu_interval_destroy(iv, k);
            out.print(klog::level::ERROR,
                      "[uexec] interval overlap/insert failed vaddr=0x%llx\n",
                      static_cast<unsigned long long>(s.vaddr));
            return uexec_fail(UEXEC_ENOEXEC, uexec_ev::VMA);
        }
    }

    /* 前段：文件页（blob proxy 背衬 = image 内 [offset, offset+filesz)）。 */
    if (s.filesz > 0) {
        const phyaddr_t blob_pbase = image_pbase + s.offset;
        mem_access_proxy_t* blob = ummu_proxy_blob_create(blob_pbase, s.filesz, k);
        if (blob == nullptr) {
            out.print(klog::level::ERROR, "[uexec] blob proxy create failed\n");
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
        if (!fill_blob_pages(blob, blob_pbase, s.filesz)) {
            (void)ummu_proxy_destroy(blob, k);
            out.print(klog::level::ERROR, "[uexec] blob pages fill failed\n");
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
        if (error_kurd(ummu_bind(iv, blob, s.vaddr, s.filesz, k))) {
            (void)ummu_proxy_destroy(blob, k);
            out.print(klog::level::ERROR, "[uexec] blob bind failed vaddr=0x%llx\n",
                      static_cast<unsigned long long>(s.vaddr));
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
        out.print(klog::level::INFO,
                  "[uexec]   file proxy pbase=0x%llx vbase=0x%llx bytes=0x%llx pages=%llu\n",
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
            out.print(klog::level::ERROR, "[uexec] anon proxy create failed pages=%llu\n",
                      static_cast<unsigned long long>(anon_bytes >> 12));
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
        if (error_kurd(ummu_bind(iv, anon, s.vaddr + s.filesz, anon_bytes, k))) {
            (void)ummu_proxy_destroy(anon, k);
            out.print(klog::level::ERROR,
                      "[uexec] anon bind failed vbase=0x%llx bytes=0x%llx\n",
                      static_cast<unsigned long long>(s.vaddr + s.filesz),
                      static_cast<unsigned long long>(anon_bytes));
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
        out.print(klog::level::INFO,
                  "[uexec]   anon proxy vbase=0x%llx bytes=0x%llx pages=%llu\n",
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
            out.print(klog::level::ERROR,
                      "[uexec] map file page failed va=0x%llx ppn=0x%llx\n",
                      static_cast<unsigned long long>(mi.vpn << 12),
                      static_cast<unsigned long long>(mi.ppn));
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
    }

    /* 匿名页逐页 PTE。 */
    if (anon != nullptr) {
        const uint64_t mapped = map_anon_pages(p->as, s.vaddr + s.filesz, anon,
                                               anon_bytes >> 12, prot);
        if (mapped != (anon_bytes >> 12)) {
            out.print(klog::level::ERROR,
                      "[uexec] map anon pages %llu/%llu failed\n",
                      static_cast<unsigned long long>(mapped),
                      static_cast<unsigned long long>(anon_bytes >> 12));
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::VMA);
        }
    }

    return uexec_ok(uexec_ev::VMA);
}

/* ── 16 KiB 用户栈：独立 interval + 唯一 anon proxy，4 页 eager ──────── */
KURD_t setup_user_stack(process* p, vaddr_t& stack_top, exec_log_slice& out)
{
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
        out.print(klog::level::ERROR, "[uexec] stack: no VA hole for 16K\n");
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::STACK);
    }

    p->stack_vbase = vbase;
    p->stack_pages = USER_STACK_PGS;

    mem_access_proxy_t* anon = ummu_proxy_anon_create(USER_STACK_PGS, k);
    if (anon == nullptr) {
        out.print(klog::level::ERROR, "[uexec] stack: anon proxy create failed\n");
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::STACK);
    }
    if (error_kurd(ummu_bind(iv, anon, vbase, USER_STACK_SZ, k))) {
        (void)ummu_proxy_destroy(anon, k);
        out.print(klog::level::ERROR, "[uexec] stack: bind failed vbase=0x%llx\n",
                  static_cast<unsigned long long>(vbase));
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::STACK);
    }

    const uint64_t mapped = map_anon_pages(p->as, vbase, anon, USER_STACK_PGS, prot);
    if (mapped != USER_STACK_PGS) {
        out.print(klog::level::ERROR, "[uexec] stack: mapped %llu/%llu pages\n",
                  static_cast<unsigned long long>(mapped),
                  static_cast<unsigned long long>(USER_STACK_PGS));
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::STACK);
    }

    stack_top = vbase + USER_STACK_SZ - 16;   // 16 字节对齐
    out.print(klog::level::INFO,
              "[uexec] stack vbase=0x%llx top=0x%llx pages=%llu\n",
              static_cast<unsigned long long>(vbase),
              static_cast<unsigned long long>(stack_top),
              static_cast<unsigned long long>(USER_STACK_PGS));
    return uexec_ok(uexec_ev::STACK);
}

/* task 名 "uexec:<path 截断>"（最多 63 字符 + NUL）。 */
void build_task_name(const char* path, char* out, uint32_t cap)
{
    const char prefix[] = "uexec:";
    uint32_t n = 0;
    for (uint32_t i = 0; prefix[i] != '\0' && n + 1 < cap; ++i) out[n++] = prefix[i];
    if (path != nullptr) {
        for (uint32_t i = 0; path[i] != '\0' && n + 1 < cap; ++i) out[n++] = path[i];
    }
    out[n] = '\0';
}

const char* task_event_name(uint8_t e)
{
    switch (e) {
    case task::event_type_t::init:        return "init";
    case task::event_type_t::run_kthread: return "run_kthread";
    case task::event_type_t::run_uthread: return "run_uthread";
    case task::event_type_t::run_vCPU:    return "run_vCPU";
    case task::event_type_t::offline:     return "offline";
    case task::event_type_t::sleep:       return "sleep";
    case task::event_type_t::wait_io:     return "wait_io";
    case task::event_type_t::wait_other:  return "wait_other";
    case task::event_type_t::wait_mutex:  return "wait_mutex";
    default:                              return "?";
    }
}

const char* termination_kind_name(uint8_t kind)
{
    switch (kind) {
    case (uint8_t)termination_kind_t::running: return "running";
    case (uint8_t)termination_kind_t::exited:  return "exited";
    case (uint8_t)termination_kind_t::fault:   return "fault";
    default:                                   return "?";
    }
}

/* PCB 的终止原因：exit 正常退出 vs ring3 异常斩杀（含向量/错误码/现场）。
 * 必须在 release_user_process 之前调用。 */
void print_termination(exec_log_slice& out, uint64_t tid, const process* p)
{
    if (p == nullptr) return;
    const termination_record_t& r = p->termination;

    if (r.kind == (uint8_t)termination_kind_t::fault) {
        out.print(klog::level::NOTICE,
                  "[uexec] termination tid=%llu kind=fault vec=%u(%s) err=0x%x "
                  "addr=0x%llx rip=0x%llx status=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned>(r.vector),
                  excstats::vector_name(r.vector),
                  static_cast<unsigned>(r.errcode),
                  static_cast<unsigned long long>(r.address),
                  static_cast<unsigned long long>(r.rip),
                  static_cast<unsigned long long>(p->exit_status));
        return;
    }

    out.print(klog::level::NOTICE,
              "[uexec] termination tid=%llu kind=%s status=%llu\n",
              static_cast<unsigned long long>(tid),
              termination_kind_name(r.kind),
              static_cast<unsigned long long>(p->exit_status));
}

/* 收尸前打印 task 时间桶：用户程序「跑了多久、睡了几次、各占多少」。
 * 必须在 release_user_process 之前调用 —— 之后 task 节点就没了。
 * 当前事件那段尚未结算（task_event_shift 在切换点才结算），以 cur= 单列。 */
void print_task_time_bank(exec_log_slice& out, uint64_t tid)
{
    task_time_bank_t bank{};
    KURD_t bk = task_pool::time_bank(tid, &bank);
    if (error_kurd(bk)) {
        out.print(klog::level::WARNING,
                  "[uexec] time_bank unavailable tid=%llu raw=0x%llx\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(kurd_get_raw(bk)));
        return;
    }

    char buf[256];
    uint32_t n = 0;
    buf[0] = '\0';
    for (uint32_t i = 0; i < (uint32_t)task::event_type_COUNT; ++i) {
        if (bank.time_us[i] == 0 && bank.counters[i] == 0) continue;
        if (n + 1 >= sizeof(buf)) break;
        n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n),
                             " %s=%lluus/%llu",
                             task_event_name((uint8_t)i),
                             static_cast<unsigned long long>(bank.time_us[i]),
                             static_cast<unsigned long long>(bank.counters[i]));
    }

    out.print(klog::level::NOTICE,
              "[uexec] time_bank tid=%llu%s cur=%s+%lluus\n",
              static_cast<unsigned long long>(tid), buf,
              task_event_name(bank.current_event),
              static_cast<unsigned long long>(bank.current_elapsed_us));
}

}  // namespace

/* ════════════════════════════════════════════════════════════════════════
 * user_uexec_run — v0.0.0 唯一用户程序启动路径
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t user_uexec_run(const char* path, uint64_t timeout_us, exec_log_slice& out)
{
    if (path == nullptr || path[0] != '/') {
        out.print(klog::level::ERROR, "[uexec] path must be absolute (/...)\n");
        return uexec_fail(UEXEC_EINVAL, uexec_ev::LOOKUP);
    }

    /* ummu 池是全局一次性资源（首次 ummu_init 会 FPA exact 一大块）。
     * 先做一次，让「FPA 页数 before/after」只反映本次进程的泄漏。 */
    {
        KURD_t irc{};
        (void)ummu_init(irc);
        if (error_kurd(irc)) {
            out.print(klog::level::ERROR, "[uexec] ummu_init failed\n");
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
        }
    }
    const uint64_t fpa_pages_before = FreePagesAllocator::get_free_bytes() >> 12;

    /* ── 1. initramfs asset → initramfs_lookup ── */
    if (g_asset_table == nullptr) {
        out.print(klog::level::ERROR, "[uexec] asset table unavailable\n");
        return uexec_fail(UEXEC_ENOENT, uexec_ev::LOOKUP);
    }
    const asset_table_entry* e = g_asset_table->read(asset_names::initramfs);
    if (e == nullptr || e->data == nullptr ||
        e->desc_size != sizeof(movable_file_entry_t)) {
        out.print(klog::level::ERROR, "[uexec] initramfs asset missing/invalid\n");
        return uexec_fail(UEXEC_ENOENT, uexec_ev::LOOKUP);
    }
    const movable_file_entry_t file =
        *static_cast<const movable_file_entry_t*>(e->data);
    if (file.base_ppn == 0 || file.size == 0) {
        out.print(klog::level::ERROR, "[uexec] initramfs descriptor empty\n");
        return uexec_fail(UEXEC_ENOENT, uexec_ev::LOOKUP);
    }
    const uint64_t hdr_pa = static_cast<uint64_t>(file.base_ppn) << 12;
    const initramfs_header* hdr = reinterpret_cast<const initramfs_header*>(
        static_cast<uintptr_t>(PHYACC_VA(hdr_pa)));

    uint64_t file_size = 0;
    const uint64_t src = initramfs_lookup(hdr, path, &file_size);
    if (src == 0 || file_size == 0) {
        out.print(klog::level::ERROR, "[uexec] %s not found in initramfs\n", path);
        return uexec_fail(UEXEC_ENOENT, uexec_ev::LOOKUP);
    }
    if (file_size > MAX_IMAGE_BYTES) {
        out.print(klog::level::ERROR, "[uexec] %s too large (%llu bytes)\n", path,
                  static_cast<unsigned long long>(file_size));
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::IMAGE);
    }
    out.print(klog::level::INFO, "[uexec] path=%s bytes=%llu\n", path,
              static_cast<unsigned long long>(file_size));

    /* ── 2. FPA exact 解包镜像 + PHYACC_VA 拷贝 ── */
    const uint64_t image_pages = (file_size + PAGE_MASK_4K) >> 12;
    if (image_pages == 0) {
        out.print(klog::level::ERROR, "[uexec] empty image\n");
        return uexec_fail(UEXEC_ENOEXEC, uexec_ev::IMAGE);
    }

    KURD_t ak{};
    const phyaddr_t image_pbase = FreePagesAllocator::alloc(
        file_size, BUDDY_ALLOC_EXACT, page_state_t::user_file, ak);
    if (image_pbase == 0 || image_pbase == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(ak)) {
        out.print(klog::level::ERROR, "[uexec] image alloc failed (%llu pages)\n",
                  static_cast<unsigned long long>(image_pages));
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::IMAGE);
    }
    __builtin_memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(PHYACC_VA(image_pbase))),
                     reinterpret_cast<const void*>(static_cast<uintptr_t>(src)),
                     file_size);
    out.print(klog::level::INFO,
              "[uexec] image pbase=0x%llx pages=%llu\n",
              static_cast<unsigned long long>(image_pbase),
              static_cast<unsigned long long>(image_pages));

    /* ── 3. 严格 ELF 校验（在镜像副本上做） ── */
    const uint8_t* img = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(image_pbase)));
    load_seg segs[MAX_LOAD_SEGS];
    uint32_t nload = 0;
    uint64_t entry = 0;
    const char* why = nullptr;
    KURD_t vk = validate_strict_elf(img, file_size, segs, nload, entry, &why);
    if (error_kurd(vk)) {
        out.print(klog::level::ERROR,
                  "[uexec] strict ELF reject: %s (-ENOEXEC)\n",
                  why != nullptr ? why : "(unknown)");
        (void)FreePagesAllocator::free(image_pbase, image_pages * PAGE_SIZE_4K,
                                       /*exact=*/true);
        return vk;
    }
    out.print(klog::level::INFO,
              "[uexec] ELF ok: loads=%u entry=0x%llx\n",
              static_cast<unsigned>(nload),
              static_cast<unsigned long long>(entry));

    /* ── 4. PCB / task / AddressSpace / VMA 表 ── */
    process* p = new process{};
    if (p == nullptr) {
        (void)FreePagesAllocator::free(image_pbase, image_pages * PAGE_SIZE_4K, true);
        out.print(klog::level::ERROR, "[uexec] process alloc failed\n");
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
    }
    p->image_pbase = image_pbase;
    p->image_size  = file_size;
    p->image_pages = image_pages;

    char task_name[64];
    build_task_name(path, task_name, sizeof(task_name));
    p->main_task = task::basic_constructor(task_name);
    if (p->main_task == nullptr) {
        out.print(klog::level::ERROR, "[uexec] task alloc failed\n");
        rollback_user_process(p);
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
    }
    p->pid = p->main_task->get_tid();

    p->as = new AddressSpace{};
    if (p->as == nullptr) {
        out.print(klog::level::ERROR, "[uexec] AddressSpace alloc failed\n");
        rollback_user_process(p);
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
    }
    KURD_t sk = p->as->second_stage_init();
    if (error_kurd(sk)) {
        out.print(klog::level::ERROR, "[uexec] AddressSpace second_stage_init failed\n");
        rollback_user_process(p);
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
    }

    p->vm = new process_vm_table{};
    if (p->vm == nullptr) {
        out.print(klog::level::ERROR, "[uexec] process_vm_table alloc failed\n");
        rollback_user_process(p);
        return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
    }
    p->vm->address_space = p->as;

    {
        KURD_t umk{};
        (void)ummu_init(umk);
        if (error_kurd(umk)) {
            out.print(klog::level::ERROR, "[uexec] ummu_init (process) failed\n");
            rollback_user_process(p);
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::PROCESS);
        }
    }
    out.print(klog::level::INFO,
              "[uexec] pid=%llu as=%p vm=%p\n",
              static_cast<unsigned long long>(p->pid),
              static_cast<void*>(p->as), static_cast<void*>(p->vm));

    /* ── 5. 逐 PT_LOAD：interval/proxy 切分 + 逐页映射 ── */
    for (uint32_t i = 0; i < nload; ++i) {
        KURD_t lk = load_segment(p, segs[i], image_pbase, out);
        if (error_kurd(lk)) {
            out.print(klog::level::ERROR,
                      "[uexec] load segment[%u] failed -> rollback\n",
                      static_cast<unsigned>(i));
            rollback_user_process(p);
            return lk;
        }
    }

    /* ── 6. 16 KiB 用户栈 ── */
    vaddr_t stack_top = 0;
    {
        KURD_t stk = setup_user_stack(p, stack_top, out);
        if (error_kurd(stk)) {
            out.print(klog::level::ERROR, "[uexec] user stack setup failed -> rollback\n");
            rollback_user_process(p);
            return stk;
        }
    }

    /* ── 7. 入口：user_task_init / user_task_launch ── */
    {
        KURD_t uk = user_task_init(p->main_task, p, entry, stack_top);
        if (error_kurd(uk)) {
            out.print(klog::level::ERROR,
                      "[uexec] user_task_init failed raw=0x%llx\n",
                      static_cast<unsigned long long>(kurd_get_raw(uk)));
            rollback_user_process(p);
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::LAUNCH);
        }
    }

    const uint64_t tid = p->main_task->get_tid();
    const uint32_t cpu = fast_get_processor_id();
    {
        KURD_t lk = user_task_launch(p->main_task, cpu);
        if (error_kurd(lk)) {
            out.print(klog::level::ERROR,
                      "[uexec] user_task_launch failed cpu=%u raw=0x%llx\n",
                      static_cast<unsigned>(cpu),
                      static_cast<unsigned long long>(kurd_get_raw(lk)));
            rollback_user_process(p);
            return uexec_fail(UEXEC_ENOMEM, uexec_ev::LAUNCH);
        }
    }
    out.print(klog::level::NOTICE,
              "[uexec] launched tid=%llu cpu=%u entry=0x%llx rsp=0x%llx\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned>(cpu),
              static_cast<unsigned long long>(entry),
              static_cast<unsigned long long>(stack_top));

    /* ── 8. 观察窗口（轮询）→ zombie_observe → reap ──
     * timeout_us 现在是**上限**而不是固定睡眠：进程提前变 zombie 就立刻收尸。
     * 于是 after_us 能反映用户程序自身的运行/睡眠时长 —— v0.0.0.1 的
     * nanosleep 验收就靠它把「真的睡满了」变成串口可见的证据。 */
    const uint64_t t_launch = ktime::get_microsecond_stamp();
    constexpr uint64_t POLL_US = 2000;

    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    uint64_t code = INVALID_TID;
    for (;;) {
        code = zombie_observe(tid, &zr);
        if (zr != ZOMBIE_ALIVE) break;
        const uint64_t now = ktime::get_microsecond_stamp();
        if (now - t_launch >= timeout_us) break;
        kthread_sleep_hres(POLL_US);
    }
    const uint64_t after_us = ktime::get_microsecond_stamp() - t_launch;

    if (zr == ZOMBIE_DEAD) {
        out.print(klog::level::NOTICE,
                  "[uexec] tid=%llu state=zombie exit=%llu after_us=%llu\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(after_us));

        /* 运行凭证：run_uthread / sleep / offline 的累计时长与切换次数。
         * 必须在 reap 之前读，reap 会把 task 节点从池里摘掉。 */
        print_task_time_bank(out, tid);

        /* 终止原因：exited（exit nr=60）还是 fault（ring3 异常斩杀）。
         * 同样是 PCB 权威字段，必须在 release_user_process 之前读。 */
        print_termination(out, tid, p);

        ckurd raw = release_user_process(tid);
        KURD_t rk = raw_analyze(raw);
        const uint64_t fpa_pages_after = FreePagesAllocator::get_free_bytes() >> 12;

        if (error_kurd(rk)) {
            out.print(klog::level::ERROR,
                      "[uexec] release_user_process failed raw=0x%llx "
                      "fpa=%llu->%llu\n",
                      static_cast<unsigned long long>(raw),
                      static_cast<unsigned long long>(fpa_pages_before),
                      static_cast<unsigned long long>(fpa_pages_after));
            return uexec_fail(UEXEC_EIO, uexec_ev::REAP);
        }

        out.print(klog::level::NOTICE,
                  "[uexec] reaped tid=%llu exit=%llu fpa_pages=%llu->%llu "
                  "delta=%lld\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(code),
                  static_cast<unsigned long long>(fpa_pages_before),
                  static_cast<unsigned long long>(fpa_pages_after),
                  static_cast<long long>(fpa_pages_after) -
                      static_cast<long long>(fpa_pages_before));
        return uexec_ok(uexec_ev::RUN);
    }

    if (zr == ZOMBIE_ALIVE) {
        /* M0 的 while(1) 自旋程序会走到这里。不做危险 kill（没有强制退出路径），
         * 只留证并返回失败；任务与资源原样保留，待设计方决定强制 exit 方案。 */
        out.print(klog::level::WARNING,
                  "[uexec] WARN tid=%llu still alive after %llu us "
                  "(no force-kill in v0.0.0; resources not reaped)\n",
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned long long>(after_us));
        return uexec_fail(UEXEC_EBUSY, uexec_ev::RUN);
    }

    out.print(klog::level::ERROR,
              "[uexec] tid=%llu zombie_observe: TID_NOT_FOUND\n",
              static_cast<unsigned long long>(tid));
    return uexec_fail(UEXEC_ESRCH, uexec_ev::RUN);
}
