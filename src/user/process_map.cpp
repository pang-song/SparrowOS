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

#include "arch/x86_64/cpuid_intel.h"   // cpuid_tmp（RDRAND 能力探测）

#include "log/printk.h"
#include "user/uproc.h"
#include "user/user_mem.h"             // write_span / read_span（目标 AS 页写入）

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

KURD_t process_map_stack(process* p, uint64_t* vma_top)
{
    if (p == nullptr || p->vm == nullptr || p->as == nullptr || vma_top == nullptr)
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

    /* 只建 VMA / 宿主并返回栈区间顶端（独占边界）；不写任何字节，也不设
     * rsp。初始栈内容与 rsp 由 process_build_initial_stack 决定。 */
    *vma_top = vbase + USER_STACK_SZ;
    pr_info("[uproc] stack vbase=0x%llx vma_top=0x%llx max_pages=%llu lazy=1\n",
            static_cast<unsigned long long>(vbase),
            static_cast<unsigned long long>(*vma_top),
            static_cast<unsigned long long>(USER_STACK_PGS));
    return uproc::ok(uproc::ev::STACK);
}

/* ════════════════════════════════════════════════════════════════════════
 * D2（2026-12-18）：Linux x86_64 初始栈契约（argv + envp + auxv）
 *
 * 依据：Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md §6
 *       Docs/SparrowOS_user_call/initial_stack_auxv_study_draft.md §3–§7
 *
 * 整套流程分两段：
 *   1. 纯算术布局（不碰用户栈页）：校验上限 → 从 vma_top 向下排字符串区
 *      → AT_RANDOM（16 对齐）→ auxv → envp[]+NULL → argv[]+NULL → argc，
 *      最后 rsp 向下取整到 16 字节对齐；auxv 紧贴 envp NULL 之上（libc 用
 *      envp + envc + 1 直接定位 auxv，中间不能留空洞）。
 *   2. 写页与自检：经 user_mem::write_span 按页触发 anon 宿主懒补页
 *      （chunk_load_or_found → ummu_chunk_map → PHYACC_VA 写），只触及
 *      [rsp, vma_top) 覆盖的栈顶页；写完后用 read_span 回读自检。
 *
 * 失败回滚：任何一步失败都返回错误 KURD，调用方走统一的
 * process_release_resources；已预置的栈顶页随栈 anon 宿主 refcount 归零释放。
 * ════════════════════════════════════════════════════════════════════════ */

namespace {

constexpr uint64_t INIT_RANDOM_BYTES  = 16;
constexpr char     INIT_PLATFORM_STR[] = "x86_64";
constexpr uint32_t INIT_PLATFORM_LEN  = sizeof(INIT_PLATFORM_STR);  /* 含 NUL = 7 */
constexpr uint64_t INIT_AT_PAGESZ     = 4096;
constexpr uint64_t INIT_AT_CLKTCK     = 100;

/* auxv 词表条数（§6.2 的 18 项 + AT_NULL 结束项）。 */
constexpr uint32_t INIT_AUXV_COUNT = 19;

struct init_auxv_entry {
    uint64_t type;
    uint64_t val;
};

/* 进程创建期间的全局序号（仅作无 RDRAND 时的熵混合输入之一）。 */
uint64_t g_init_stack_rng_seq = 0;

/* AT_RANDOM 混合函数（与 splitmix64 同族；非密码学强度，0.1 单用户可接受）。 */
uint64_t init_mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

/* GPR-only 有序 TSC 读取（lfence; rdtsc，禁止向量/FPU 指令）。 */
uint64_t init_tsc_ordered()
{
    uint32_t lo = 0, hi = 0;
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

/* CPUID.01H:ECX[30] = RDRAND。 */
bool init_cpu_has_rdrand()
{
    cpuid_tmp cp(1, 0);
    return (cp.ecx & (1u << 30)) != 0;
}

/* RDRAND 单次 64 位；CF=0（硬件熵暂不可用）时有限重试，最终失败交回 TSC 回退。
 * rdrand 只写通用寄存器，满足 kernel 的 -mgeneral-regs-only 纪律。 */
bool init_rdrand64(uint64_t* out)
{
    for (uint32_t i = 0; i < 8; ++i) {
        uint64_t v = 0;
        uint64_t ok = 0;
        asm volatile("rdrand %0\n\tsetc %b1"
                     : "=r"(v), "=r"(ok)
                     :
                     : "cc");
        if ((ok & 0xFFu) != 0) {
            *out = v;
            return true;
        }
    }
    return false;
}

/* 16 字节随机副本：RDRAND（可用时）⊕ 有序 TSC ⊕ pid ⊕ 单调序号，再经
 * splitmix64 扩散。无 RDRAND 时自动回退到 TSC + pid + 序号混合（同一进程
 * 必不相同、连续创建可区分）。 */
void init_fill_random16(process* p, uint64_t out[2])
{
    const bool have_rdrand = init_cpu_has_rdrand();
    uint64_t h0 = 0, h1 = 0;
    if (have_rdrand) {
        (void)init_rdrand64(&h0);
        (void)init_rdrand64(&h1);
    }
    const uint64_t t0 = init_tsc_ordered();
    const uint64_t t1 = init_tsc_ordered();
    const uint64_t seq =
        __atomic_fetch_add(&g_init_stack_rng_seq, 1ull, __ATOMIC_RELAXED);
    const uint64_t pid = (p != nullptr) ? p->pid : 0;

    out[0] = init_mix64(t0 ^ h0 ^ init_mix64(pid ^ (seq << 1) ^
                                            0x243f6a8885a308d3ull));
    out[1] = init_mix64(t1 ^ h1 ^ init_mix64(pid ^ ((seq << 1) | 1ull) ^
                                            0x13198a2e03707344ull));
    if ((out[0] | out[1]) == 0) {
        out[1] = 0x9e3779b97f4a7c15ull;   /* 防病态全零 canary */
    }
}

/* 校验 C 字符串长度（含 NUL）≤ 256 B；不越界扫描超过上限。 */
bool init_str_len(const char* s, uint32_t* out_len)
{
    if (s == nullptr || out_len == nullptr) return false;
    for (uint32_t i = 0; i < INIT_STACK_MAX_STRING_BYTES; ++i) {
        if (s[i] == '\0') {
            *out_len = i + 1;
            return true;
        }
    }
    return false;
}

bool init_same_string(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr) return false;
    for (uint32_t i = 0; i < INIT_STACK_MAX_STRING_BYTES; ++i) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') return true;
    }
    return false;
}

bool init_in_stack(uint64_t addr, uint64_t lo, uint64_t hi)
{
    return addr >= lo && addr < hi;
}

KURD_t init_write_bytes(process* p, uint64_t va, const void* src, uint64_t n)
{
    if (n == 0) return uproc::ok(uproc::ev::STACK);
    KURD_t k = user_mem::write_span(p, va, src, n);
    if (error_kurd(k)) {
        pr_err("[uproc] init_stack write va=0x%llx bytes=%llu failed raw=0x%llx\n",
               static_cast<unsigned long long>(va),
               static_cast<unsigned long long>(n),
               static_cast<unsigned long long>(kurd_get_raw(k)));
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    return uproc::ok(uproc::ev::STACK);
}

bool init_read_bytes(process* p, uint64_t va, void* dst, uint64_t n)
{
    return !error_kurd(user_mem::read_span(p, va, dst, n));
}

}  // namespace

KURD_t process_build_initial_stack(process* p, const elf_image* img,
                                   const initial_stack_spec& spec,
                                   uint64_t* rsp_out)
{
    if (p == nullptr || img == nullptr || rsp_out == nullptr ||
        spec.path == nullptr) {
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
    }
    if (p->stack_vbase == 0 || p->stack_pages == 0) {
        pr_err("[uproc] init_stack: stack VMA not mapped\n");
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
    }
    const uint64_t vma_base = p->stack_vbase;
    const uint64_t vma_top  = vma_base + p->stack_pages * PAGE_SIZE_4K;

    /* ── 1. 校验 path / argv / envp 上限与长度（写任何用户栈页之前）── */
    uint32_t path_len = 0;
    if (!init_str_len(spec.path, &path_len)) {
        pr_err("[uproc] init_stack: path string too long (>%u)\n",
               static_cast<unsigned>(INIT_STACK_MAX_STRING_BYTES));
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
    }

    uint32_t argc = 0;
    const char* argv_src[INIT_STACK_MAX_ARGV];
    uint32_t argv_len[INIT_STACK_MAX_ARGV];
    if (spec.argv != nullptr && spec.argc > 0) {
        if (spec.argc > INIT_STACK_MAX_ARGV) {
            pr_err("[uproc] init_stack: argc=%u exceeds max %u\n",
                   static_cast<unsigned>(spec.argc),
                   static_cast<unsigned>(INIT_STACK_MAX_ARGV));
            return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
        }
        argc = spec.argc;
        for (uint32_t i = 0; i < argc; ++i) {
            argv_src[i] = spec.argv[i];
            if (!init_str_len(argv_src[i], &argv_len[i])) {
                pr_err("[uproc] init_stack: argv[%u] null/too long\n",
                       static_cast<unsigned>(i));
                return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
            }
        }
    } else {
        /* 无显式 args：Linux 惯例 argc=1、argv[0]=path。 */
        argc = 1;
        argv_src[0] = spec.path;
        argv_len[0] = path_len;
    }

    uint32_t envc = 0;
    const char* envp_src[INIT_STACK_MAX_ENVP];
    uint32_t envp_len[INIT_STACK_MAX_ENVP];
    if (spec.envp != nullptr && spec.envc > 0) {
        if (spec.envc > INIT_STACK_MAX_ENVP) {
            pr_err("[uproc] init_stack: envc=%u exceeds max %u\n",
                   static_cast<unsigned>(spec.envc),
                   static_cast<unsigned>(INIT_STACK_MAX_ENVP));
            return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
        }
        envc = spec.envc;
        for (uint32_t i = 0; i < envc; ++i) {
            envp_src[i] = spec.envp[i];
            if (!init_str_len(envp_src[i], &envp_len[i])) {
                pr_err("[uproc] init_stack: envp[%u] null/too long\n",
                       static_cast<unsigned>(i));
                return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
            }
        }
    }

    /* argv 与 envp 共享总字节预算 ≤ 16 KiB（含 NUL）。 */
    uint64_t str_budget = 0;
    for (uint32_t i = 0; i < argc; ++i) str_budget += argv_len[i];
    for (uint32_t i = 0; i < envc; ++i) str_budget += envp_len[i];
    if (str_budget > INIT_STACK_ARG_ENV_BUDGET) {
        pr_err("[uproc] init_stack: argv+envp bytes=%llu exceeds budget %llu\n",
               static_cast<unsigned long long>(str_budget),
               static_cast<unsigned long long>(INIT_STACK_ARG_ENV_BUDGET));
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }

    /* ── 2. 纯算术布局（从 vma_top 向下退；尚不写栈页）── */
    uint64_t sp = vma_top;
    auto reserve_down = [&](uint64_t n, uint64_t* out) -> bool {
        if (n == 0 || n > sp - vma_base) return false;
        sp -= n;
        if (out != nullptr) *out = sp;
        return true;
    };

    /* AT_EXECFN 与 argv[0] 同串时复用同一份栈上副本。 */
    const bool execfn_reuse = (argc > 0 && init_same_string(spec.path, argv_src[0]));
    uint64_t path_addr = 0;
    if (!execfn_reuse) {
        if (!reserve_down(path_len, &path_addr)) {
            pr_err("[uproc] init_stack: path does not fit stack VMA\n");
            return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
        }
    }

    uint64_t argv_addr[INIT_STACK_MAX_ARGV];
    for (uint32_t i = 0; i < argc; ++i) {
        if (!reserve_down(argv_len[i], &argv_addr[i])) {
            pr_err("[uproc] init_stack: argv strings do not fit stack VMA\n");
            return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
        }
    }

    uint64_t envp_addr[INIT_STACK_MAX_ENVP];
    for (uint32_t i = 0; i < envc; ++i) {
        if (!reserve_down(envp_len[i], &envp_addr[i])) {
            pr_err("[uproc] init_stack: envp strings do not fit stack VMA\n");
            return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
        }
    }

    uint64_t platform_addr = 0;
    if (!reserve_down(INIT_PLATFORM_LEN, &platform_addr)) {
        pr_err("[uproc] init_stack: platform string does not fit stack VMA\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }

    if (execfn_reuse) path_addr = argv_addr[0];

    /* AT_RANDOM：向下取整到 16 字节对齐。 */
    if (sp < vma_base + INIT_RANDOM_BYTES) {
        pr_err("[uproc] init_stack: no room for AT_RANDOM\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    const uint64_t random_addr = (sp - INIT_RANDOM_BYTES) & ~15ull;
    if (random_addr < vma_base) {
        pr_err("[uproc] init_stack: AT_RANDOM crosses stack base\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }

    /* 低位块：argc + argv[] + NULL + envp[] + NULL，紧接着 auxv[]（含
     * AT_NULL）。auxv 必须直接贴在 envp NULL 之后，不留对齐空洞。 */
    const uint64_t block_bytes = 8ull * (static_cast<uint64_t>(argc) + envc + 3ull);
    const uint64_t auxv_bytes  = static_cast<uint64_t>(INIT_AUXV_COUNT) * 16ull;
    const uint64_t low_bytes   = block_bytes + auxv_bytes;
    if (low_bytes > random_addr - vma_base) {
        pr_err("[uproc] init_stack: low block does not fit stack VMA\n");
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    const uint64_t rsp = (random_addr - low_bytes) & ~15ull;
    if (rsp < vma_base || (rsp & 15ull) != 0) {
        pr_err("[uproc] init_stack: bad rsp=0x%llx\n",
               static_cast<unsigned long long>(rsp));
        return uproc::fail(uproc::ENOMEM, uproc::ev::STACK);
    }
    const uint64_t auxv_addr = rsp + block_bytes;
    if (auxv_addr + auxv_bytes > random_addr) {   /* 防御：对齐下取整后仍成立 */
        pr_err("[uproc] init_stack: layout overlap auxv/random\n");
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
    }

    /* ── 3. 生成随机副本与辅助向量内容（纯内存，不碰用户栈）── */
    uint64_t random16[INIT_RANDOM_BYTES / sizeof(uint64_t)];
    init_fill_random16(p, random16);

    init_auxv_entry aux[INIT_AUXV_COUNT];
    uint32_t ai = 0;
    aux[ai++] = {AT_PHDR,     img->phdr_addr};
    aux[ai++] = {AT_PHENT,    static_cast<uint64_t>(img->e_phentsize)};
    aux[ai++] = {AT_PHNUM,    static_cast<uint64_t>(img->e_phnum)};
    aux[ai++] = {AT_PAGESZ,   INIT_AT_PAGESZ};
    aux[ai++] = {AT_BASE,     0};
    aux[ai++] = {AT_FLAGS,    0};
    aux[ai++] = {AT_ENTRY,    img->entry};
    aux[ai++] = {AT_UID,      0};
    aux[ai++] = {AT_EUID,     0};
    aux[ai++] = {AT_GID,      0};
    aux[ai++] = {AT_EGID,     0};
    aux[ai++] = {AT_PLATFORM, platform_addr};
    aux[ai++] = {AT_HWCAP,    0};
    aux[ai++] = {AT_CLKTCK,   INIT_AT_CLKTCK};
    aux[ai++] = {AT_SECURE,   0};
    aux[ai++] = {AT_RANDOM,   random_addr};
    aux[ai++] = {AT_HWCAP2,   0};
    aux[ai++] = {AT_EXECFN,   path_addr};
    aux[ai++] = {AT_NULL,     0};
    if (ai != INIT_AUXV_COUNT) {
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
    }

    uint64_t block[1 + INIT_STACK_MAX_ARGV + 1 + INIT_STACK_MAX_ENVP + 1];
    uint32_t bi = 0;
    block[bi++] = argc;
    for (uint32_t i = 0; i < argc; ++i) block[bi++] = argv_addr[i];
    block[bi++] = 0;
    for (uint32_t i = 0; i < envc; ++i) block[bi++] = envp_addr[i];
    block[bi++] = 0;
    if (static_cast<uint64_t>(bi) * 8ull != block_bytes) {
        return uproc::fail(uproc::EINVAL, uproc::ev::STACK);
    }

    /* ── 4. 写入目标进程栈（只触及 [rsp, vma_top) 覆盖的栈顶页）── */
    KURD_t wk{};
    if (!execfn_reuse) {
        wk = init_write_bytes(p, path_addr, spec.path, path_len);
        if (error_kurd(wk)) return wk;
    }
    for (uint32_t i = 0; i < argc; ++i) {
        wk = init_write_bytes(p, argv_addr[i], argv_src[i], argv_len[i]);
        if (error_kurd(wk)) return wk;
    }
    for (uint32_t i = 0; i < envc; ++i) {
        wk = init_write_bytes(p, envp_addr[i], envp_src[i], envp_len[i]);
        if (error_kurd(wk)) return wk;
    }
    wk = init_write_bytes(p, platform_addr, INIT_PLATFORM_STR, INIT_PLATFORM_LEN);
    if (error_kurd(wk)) return wk;
    wk = init_write_bytes(p, random_addr, random16, INIT_RANDOM_BYTES);
    if (error_kurd(wk)) return wk;
    wk = init_write_bytes(p, auxv_addr, aux, auxv_bytes);
    if (error_kurd(wk)) return wk;
    wk = init_write_bytes(p, rsp, block, block_bytes);
    if (error_kurd(wk)) return wk;

    /* ── 5. 回读自检（study draft §6.3 不变量）── */
    auto self_fail = [](const char* why) -> KURD_t {
        pr_err("[uproc] init_stack self-check failed: %s\n", why);
        return uproc::fail(uproc::EFAULT, uproc::ev::STACK);
    };

    if ((rsp & 15ull) != 0) return self_fail("rsp % 16 != 0");
    if (!init_in_stack(rsp, vma_base, vma_top)) return self_fail("rsp outside VMA");

    uint64_t argc_read = 0;
    if (!init_read_bytes(p, rsp, &argc_read, sizeof(argc_read)))
        return self_fail("read argc");
    if (argc_read != argc) return self_fail("argc mismatch");

    const uint64_t argv_base = rsp + 8;
    for (uint32_t i = 0; i < argc; ++i) {
        uint64_t ptr = 0;
        if (!init_read_bytes(p, argv_base + static_cast<uint64_t>(i) * 8ull,
                             &ptr, sizeof(ptr)))
            return self_fail("read argv slot");
        if (!init_in_stack(ptr, rsp, vma_top))
            return self_fail("argv pointer outside stack");
        if (ptr != argv_addr[i]) return self_fail("argv pointer mismatch");
    }
    uint64_t argv_null = 1;
    if (!init_read_bytes(p, argv_base + static_cast<uint64_t>(argc) * 8ull,
                         &argv_null, sizeof(argv_null)) ||
        argv_null != 0)
        return self_fail("argv NULL missing");

    const uint64_t envp_base = rsp + 8ull * (static_cast<uint64_t>(argc) + 2ull);
    for (uint32_t i = 0; i < envc; ++i) {
        uint64_t ptr = 0;
        if (!init_read_bytes(p, envp_base + static_cast<uint64_t>(i) * 8ull,
                             &ptr, sizeof(ptr)))
            return self_fail("read envp slot");
        if (!init_in_stack(ptr, rsp, vma_top))
            return self_fail("envp pointer outside stack");
        if (ptr != envp_addr[i]) return self_fail("envp pointer mismatch");
    }
    uint64_t envp_null = 1;
    if (!init_read_bytes(p, envp_base + static_cast<uint64_t>(envc) * 8ull,
                         &envp_null, sizeof(envp_null)) ||
        envp_null != 0)
        return self_fail("envp NULL missing");

    /* 回读 auxv（就地复用 aux 局部缓冲）：确认 AT_NULL 在表内、表项地址
     * 型值落在栈内、关键项齐全。 */
    if (!init_read_bytes(p, auxv_addr, aux, auxv_bytes))
        return self_fail("read auxv");
    bool saw_null = false;
    bool saw_phdr = false, saw_phent = false, saw_phnum = false;
    bool saw_pagesz = false, saw_entry = false, saw_random = false;
    bool saw_execfn = false, saw_platform = false;
    for (uint32_t i = 0; i < INIT_AUXV_COUNT; ++i) {
        const uint64_t t = aux[i].type;
        const uint64_t v = aux[i].val;
        if (t == AT_NULL) {
            if (i != INIT_AUXV_COUNT - 1) return self_fail("AT_NULL not last");
            saw_null = true;
            break;
        }
        if (t == AT_PHDR) { saw_phdr = true; if (v != img->phdr_addr) return self_fail("AT_PHDR mismatch"); }
        if (t == AT_PHENT) { saw_phent = true; if (v != sizeof(Elf64_Phdr)) return self_fail("AT_PHENT mismatch"); }
        if (t == AT_PHNUM) { saw_phnum = true; if (v != img->e_phnum) return self_fail("AT_PHNUM mismatch"); }
        if (t == AT_PAGESZ) { saw_pagesz = true; if (v != INIT_AT_PAGESZ) return self_fail("AT_PAGESZ mismatch"); }
        if (t == AT_ENTRY) { saw_entry = true; if (v != img->entry) return self_fail("AT_ENTRY mismatch"); }
        if (t == AT_RANDOM) {
            saw_random = true;
            if (!init_in_stack(v, rsp, vma_top) || (v & 15ull) != 0)
                return self_fail("AT_RANDOM pointer bad");
            if (v != random_addr) return self_fail("AT_RANDOM mismatch");
        }
        if (t == AT_EXECFN) {
            saw_execfn = true;
            if (!init_in_stack(v, rsp, vma_top))
                return self_fail("AT_EXECFN outside stack");
        }
        if (t == AT_PLATFORM) {
            saw_platform = true;
            if (!init_in_stack(v, rsp, vma_top))
                return self_fail("AT_PLATFORM outside stack");
        }
    }
    if (!saw_null || !saw_phdr || !saw_phent || !saw_phnum || !saw_pagesz ||
        !saw_entry || !saw_random || !saw_execfn || !saw_platform) {
        return self_fail("required auxv entry missing");
    }

    *rsp_out = rsp;
    pr_notice("[uproc] init_stack pid=%llu rsp=0x%llx vma_top=0x%llx "
              "argc=%u envc=%u auxv=%u top_bytes=%llu\n",
              static_cast<unsigned long long>(p->pid),
              static_cast<unsigned long long>(rsp),
              static_cast<unsigned long long>(vma_top),
              static_cast<unsigned>(argc),
              static_cast<unsigned>(envc),
              static_cast<unsigned>(INIT_AUXV_COUNT),
              static_cast<unsigned long long>(vma_top - rsp));
    return uproc::ok(uproc::ev::STACK);
}
