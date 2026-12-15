/* ════════════════════════════════════════════════════════════════════════
 * user/process_map.cpp — 用户地址空间铺设（PT_LOAD 三宿主 + 用户栈）
 *
 * 拆分来源：process_create.cpp（2026-12-08）。
 * PT_LOAD 文件部分统一走 private_file_t（PRIVATE）：
 *   · 只读文件段：文件部分整段一个 private_file_t（含 partial 尾页），
 *     纯 BSS 尾巴仍绑 pure_mem_t；
 *   · 可写文件段：整段一个 private_file_t；
 *   · 纯 BSS：单窗口 pure_mem_t；
 * 装载期在绑定后对 private_file_t 文件整页做预先保护性映射：源 inode 已
 * 驻留页建立只读 BORROWED alias（即便 VMA 可写也先只读罩，写时走 CoW），
 * 非驻留/partial 页留给 #PF 懒加载。不分配新帧、不读盘、不触发源页 miss。
 * 只依赖 PCB 的 as / vm / image_inode 字段；失败返回 KURD，资源由统一
 * teardown 收。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/process_map.h"

#include <stdint.h>
#include <elf.h>

#include "Scheduler/process.h"

#include "ummu/ummu.h"

#include "memory/AddresSpace.h"

#include "vfs/inode.h"                 // inode_t / inode host
#include "vfs/private_file.h"          // vfs_private_file_create

#include "log/printk.h"
#include "user/uproc.h"

namespace {

constexpr uint64_t PAGE_SIZE_4K   = 0x1000ull;
constexpr uint64_t PAGE_MASK_4K   = PAGE_SIZE_4K - 1;
/* 用户栈区间上限：8 MiB（2048 × 4K）。这是 VMA 的尺寸，不是驻留页数——
 * 页由 #PF 懒补（见 process_map_stack）。 */
constexpr uint64_t USER_STACK_PGS = 2048;
constexpr uint64_t USER_STACK_SZ  = USER_STACK_PGS * PAGE_SIZE_4K;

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

/* bind 一个「装载期创建的宿主」：成功后放弃创建引用（绑定引用由 ummu_bind
 * +1）；失败先 ummu_host_put 放弃创建引用再返回错误（不泄漏）。 */
KURD_t bind_created_host(ummu_interval_t* iv, content_host_t* h,
                         uint64_t vbase, uint64_t bytes, uint64_t host_off,
                         const char* what)
{
    KURD_t k{};
    if (error_kurd(ummu_bind(iv, h, vbase, bytes, host_off, k))) {
        KURD_t dk{};
        (void)ummu_host_put(h, dk);     /* 放弃创建引用 */
        pr_err("[uproc] %s bind failed vbase=0x%llx bytes=0x%llx\n", what,
               static_cast<unsigned long long>(vbase),
               static_cast<unsigned long long>(bytes));
        return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
    }
    {
        KURD_t dk{};
        (void)ummu_host_put(h, dk);     /* bind 成功：放弃创建引用 */
    }
    return uproc::ok(uproc::ev::VMA);
}

/* ── 单个 PT_LOAD：interval / 宿主窗口切分 + 绑定 + 预先保护性映射 ────────
 *
 * 宽松 ABI（只要求 congruence：p_offset ≡ p_vaddr (mod 4K)，见 elf_image.cpp）：
 * 段首可以落在页中间，delta = p_vaddr & 0xFFF。映射从页边界开始，
 * 文件偏移同步回退 delta（Linux elf_map 的 off = p_offset - delta）：
 *
 *   delta      = p_vaddr & 0xFFF
 *   map_start  = p_vaddr - delta                  VMA / 绑定基址（页对齐）
 *   map_off    = p_offset - delta                 该页在文件里的偏移（页对齐）
 *   span_file  = delta + filesz                  （filesz==0 时视为 0）
 *   full_file  = span_file & ~0xFFF              整页文件部分（字节数）
 *   partial    = span_file - full_file           文件尾不足一页（0..4095）
 *   pages      = ceil((delta + memsz) / 4K)      区间总页数
 *
 * 按 PF_W 分类（文件部分一律 PRIVATE）：
 *   · 纯 BSS（filesz==0）：单窗口 → pure_mem_t（ANON 零页）；
 *   · 只读文件段（!PF_W，span_file>0）：
 *       ① [map_start, +used)  → private_file_t（file_bytes=span_file，
 *          整页文件部分优先借源页只读罩，partial 页懒播种且页尾零）
 *       ② [..used, +seg_bytes) → pure_mem_t（ANON 零页，若还有 BSS 尾巴）
 *   · 可写文件段（PF_W）：整段一个窗口 → private_file_t（[0,span_file) 播种自源
 *     inode，其余零页；写只进私有 chunk，绝不回写源 inode）。
 *
 * 文件段绑定成功后立即做预先保护性映射（vfs_private_premap_resident）：
 * 仅映射源 inode 现成 RESIDENT 且整页有效的文件页；PTE 一律只读（可写段
 * 的写由 #PF 走 CoW），partial/非驻留页跳过留给 #PF。best-effort，不使
 * 装载失败。所有绑定成功后挂 iv->fault = ummu_fault_default。
 * 失败路径：已绑定的宿主由调用方统一 process_release_resources teardown 收；
 * 本函数只负责把「尚未绑定成功的创建引用」put 掉。 */
KURD_t map_one_segment(process* p, const load_seg& s, inode_t* image_inode)
{
    const uint64_t delta      = s.vaddr & PAGE_MASK_4K;
    const uint64_t map_start  = s.vaddr - delta;
    const uint64_t map_off    = s.offset - delta;   /* congruence ⇒ 不下溢 */
    const uint64_t span_file  = (s.filesz == 0) ? 0 : delta + s.filesz;
    const uint64_t full_file  = span_file & ~PAGE_MASK_4K;
    const uint64_t partial    = span_file - full_file;
    const uint64_t pages      = (delta + s.memsz + PAGE_MASK_4K) >> 12;
    const uint64_t seg_bytes  = pages * PAGE_SIZE_4K;
    const pgaccess prot = prot_from_flags(s.flags);

    pr_info("[uproc] load vaddr=0x%llx off=0x%llx filesz=0x%llx memsz=0x%llx "
            "flags=%c%c%c delta=0x%llx map=0x%llx pages=%llu lazy=1\n",
            static_cast<unsigned long long>(s.vaddr),
            static_cast<unsigned long long>(s.offset),
            static_cast<unsigned long long>(s.filesz),
            static_cast<unsigned long long>(s.memsz),
            (s.flags & PF_R) ? 'R' : '-',
            (s.flags & PF_W) ? 'W' : '-',
            (s.flags & PF_X) ? 'X' : '-',
            static_cast<unsigned long long>(delta),
            static_cast<unsigned long long>(map_start),
            static_cast<unsigned long long>(pages));

    if (span_file > 0 && image_inode == nullptr) {
        pr_err("[uproc] file-backed segment without image inode\n");
        return uproc::fail(uproc::EINVAL, uproc::ev::VMA);
    }

    KURD_t k{};
    ummu_interval_t* iv = ummu_interval_create(map_start, pages, prot, k);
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

    private_file_t* premap_pf = nullptr;
    uint64_t premap_bytes = 0;

    if (s.filesz == 0) {
        /* 纯 BSS：单窗口纯匿名懒零页。 */
        content_host_t* hz = ummu_host_zero_create(seg_bytes, k);
        if (hz == nullptr) {
            pr_err("[uproc] bss zero host create failed bytes=0x%llx\n",
                   static_cast<unsigned long long>(seg_bytes));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        KURD_t r = bind_created_host(iv, hz, map_start, seg_bytes, 0,
                                     "zero(bss)");
        if (error_kurd(r)) return r;
        pr_info("[uproc]   host=zero(bss) vbase=0x%llx bytes=0x%llx pages=%llu\n",
                static_cast<unsigned long long>(map_start),
                static_cast<unsigned long long>(seg_bytes),
                static_cast<unsigned long long>(seg_bytes >> 12));
    } else if ((s.flags & PF_W) == 0) {
        /* ── 只读文件段：文件部分 private_file_t + 纯 BSS 尾巴 zero ── */
        const uint64_t used =
            full_file + ((partial > 0) ? PAGE_SIZE_4K : 0);
        content_host_t* hp = vfs_private_file_create(
            image_inode, map_off, span_file, used,
            PRIVATE_FILE_ELF_TAIL, k);
        if (hp == nullptr) {
            pr_err("[uproc] private_file(ro) create failed bytes=0x%llx\n",
                   static_cast<unsigned long long>(used));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        KURD_t r = bind_created_host(iv, hp, map_start, used, 0,
                                     "private_file(ro)");
        if (error_kurd(r)) return r;
        premap_pf = reinterpret_cast<private_file_t*>(hp);
        premap_bytes = used;
        pr_info("[uproc]   host=private_file(ro) vbase=0x%llx bytes=0x%llx "
                "src_off=0x%llx file_bytes=0x%llx pages=%llu\n",
                static_cast<unsigned long long>(map_start),
                static_cast<unsigned long long>(used),
                static_cast<unsigned long long>(map_off),
                static_cast<unsigned long long>(span_file),
                static_cast<unsigned long long>(used >> 12));

        if (seg_bytes > used) {
            const uint64_t tail_bytes = seg_bytes - used;
            content_host_t* hz = ummu_host_zero_create(tail_bytes, k);
            if (hz == nullptr) {
                pr_err("[uproc] ro tail zero host create failed bytes=0x%llx\n",
                       static_cast<unsigned long long>(tail_bytes));
                return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
            }
            KURD_t zr = bind_created_host(iv, hz, map_start + used, tail_bytes,
                                          0, "zero(ro-tail)");
            if (error_kurd(zr)) return zr;
            pr_info("[uproc]   host=zero(ro-tail) vbase=0x%llx bytes=0x%llx "
                    "pages=%llu\n",
                    static_cast<unsigned long long>(map_start + used),
                    static_cast<unsigned long long>(tail_bytes),
                    static_cast<unsigned long long>(tail_bytes >> 12));
        }
    } else {
        /* ── 可写文件段：整段一个 private_file_t 窗口 ── */
        content_host_t* hp = vfs_private_file_create(
            image_inode, map_off, span_file, seg_bytes,
            PRIVATE_FILE_ELF_TAIL, k);
        if (hp == nullptr) {
            pr_err("[uproc] private_file(rw) create failed bytes=0x%llx\n",
                   static_cast<unsigned long long>(seg_bytes));
            return uproc::fail(uproc::ENOMEM, uproc::ev::VMA);
        }
        KURD_t r = bind_created_host(iv, hp, map_start, seg_bytes, 0,
                                     "private_file(rw)");
        if (error_kurd(r)) return r;
        premap_pf = reinterpret_cast<private_file_t*>(hp);
        premap_bytes = seg_bytes;
        pr_info("[uproc]   host=private_file(rw) vbase=0x%llx bytes=0x%llx "
                "src_off=0x%llx file_bytes=0x%llx pages=%llu\n",
                static_cast<unsigned long long>(map_start),
                static_cast<unsigned long long>(seg_bytes),
                static_cast<unsigned long long>(map_off),
                static_cast<unsigned long long>(span_file),
                static_cast<unsigned long long>(pages));
    }

    /* 文件部分预先保护性映射：源 inode 现成 RESIDENT 的整页文件页直接
     * 只读罩到本段 VA（可写 VMA 亦先只读罩，写走 CoW）；partial/非驻留
     * 页留给 #PF。best-effort：单页失败不回滚装载。 */
    if (premap_pf != nullptr) {
        (void)vfs_private_premap_resident(premap_pf, p->as, map_start,
                                          premap_bytes, iv->vend, prot);
    }

    /* 全部绑定成功后才挂 handler：半成品 interval 不带可执行策略。 */
    iv->fault = ummu_fault_default;
    return uproc::ok(uproc::ev::VMA);
}

}  // namespace

KURD_t process_map_segments(process* p, const load_seg* segs, uint32_t nload,
                            inode_t* image_inode)
{
    if (p == nullptr || p->vm == nullptr || p->as == nullptr || segs == nullptr)
        return uproc::fail(uproc::EINVAL, uproc::ev::VMA);

    for (uint32_t i = 0; i < nload; ++i) {
        KURD_t lk = map_one_segment(p, segs[i], image_inode);
        if (error_kurd(lk)) {
            pr_err("[uproc] load segment[%u] failed -> rollback\n",
                   static_cast<unsigned>(i));
            return lk;
        }
    }

    /* ── 设定 brk 起点（ummu_proxy_binding_draft.md §15.3）──
     * start_brk = align_up(整页映射后最高的 PT_LOAD 末尾)，终生不变；
     * 初始不建 heap interval，brk(0) 直接返回这个值。
     *
     * 用与 map_one_segment 相同的页对齐公式（delta 吸收 + pages*4K），
     * 而不是原始 p_vaddr+p_memsz：heap 必须从「VMA 实际映射上界」开始，
     * 否则会和段尾不足一页的 anon 边界页重叠。 */
    uint64_t max_vend = 0;
    for (uint32_t i = 0; i < nload; ++i) {
        const uint64_t delta = segs[i].vaddr & PAGE_MASK_4K;
        const uint64_t pages = (delta + segs[i].memsz + PAGE_MASK_4K) >> 12;
        const uint64_t vend  = (segs[i].vaddr - delta) + pages * PAGE_SIZE_4K;
        if (vend > max_vend) max_vend = vend;
    }
    if (max_vend == 0) {
        /* 无 PT_LOAD 的极端镜像：退到用户 VA 窗底部，至少让 brk 有一个合法基址。 */
        max_vend = USER_VA_ARENA_BOTTOM;
    }
    p->start_brk = (max_vend + PAGE_MASK_4K) & ~PAGE_MASK_4K;
    p->brk       = p->start_brk;

    pr_info("[uproc] brk start=0x%llx (max PT_LOAD vend=0x%llx)\n",
            static_cast<unsigned long long>(p->start_brk),
            static_cast<unsigned long long>(max_vend));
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

    /* ── 栈放在用户 VA 窗口顶部（0.0.2 起）──
     * 原因：brk 从 PT_LOAD 末尾（start_brk）向上长，而 alloc_available_space 也
     * 只向上吞；若栈仍按「最高 interval 之后」分配，就会正好压在 start_brk 上，
     * brk 首次跨页增长立即撞栈。把 8 MiB 栈固定到窗口顶端，低地址留给 brk /
     * mmap 的空洞分配，两者互不干扰（mmap 从窗口底部重扫时落到 PT_LOAD 之下）。
     * 栈自身仍是懒分配，VA 落点对用户不可见（ustack 只认「当前 RSP 往下」）。 */
    vbase = USER_VA_ARENA_TOP - USER_STACK_SZ;

    /* insert 仍是「建 interval + 插入」同一临界区（alloc 不自带锁的旧约束在这里
     * 退化为固定地址，但保持同样的一次性插入语义）。 */
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        iv = ummu_interval_create(vbase, USER_STACK_PGS, prot, k);
        if (iv != nullptr) {
            iv->owner_slot = p->vm;
            if (!p->vm->insert_interval(*iv)) {
                (void)ummu_interval_destroy(iv, k);
                iv = nullptr;
            }
        }
    }
    if (iv == nullptr) {
        pr_err("[uproc] stack: fixed-top interval create/insert failed\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }

    p->stack_vbase = vbase;
    p->stack_pages = USER_STACK_PGS;   // 区间上限页数，不是已驻留页数

    /* 懒分配：host 只登记窗口（window_size = 8 MiB），不建 chunk、不占物理页；
     * 物理页在 #PF 路径由 host.ops->chunk_load_or_found 按需补。 */
    content_host_t* hz = ummu_host_zero_create(USER_STACK_SZ, k);
    if (hz == nullptr) {
        pr_err("[uproc] stack: zero host create failed\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    if (error_kurd(ummu_bind(iv, hz, vbase, USER_STACK_SZ, 0, k))) {
        KURD_t dk{};
        (void)ummu_host_put(hz, dk);          /* 放弃创建引用 */
        pr_err("[uproc] stack: bind failed vbase=0x%llx\n",
               static_cast<unsigned long long>(vbase));
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    {
        KURD_t dk{};
        (void)ummu_host_put(hz, dk);          /* bind 成功：放弃创建引用 */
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
