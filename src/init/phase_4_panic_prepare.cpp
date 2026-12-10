#include "init/panic_prepare.h"
#include "abi/asset_names.h"
#include "abi/sparrowos_vmcore.h"             // SPARROWOS_KSEG_*（bbs kimg_4_sges 下标契约）
#include "abi/panic_v2.h"
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"  // GlobalBasicGraphicInfoType（透传 payload）
#include "arch/x86_64/core_hardwares/serial_port.h"   // g_uart_base_port（loader 包字段权威值）
#include "init/init_asset_registry.h"         // g_asset_registry（kimg 资产）
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "init/page_allocator_v2.h"
#include "init/pages_alloc.h"                 // basic_allocator::get_pure_memory_view
#include "init/util/hpet_early.h"             // g_init_hpet_pa（Phase 1 已解析）
#include "init/init_xsdt.h"                   // g_init_xsdt_pbase（Phase 1a 定格）
#include "init/util/init_boot_cfg.h"          // g_init_boot_cfg_pa/size（解包区交接）
#include "init/util/boot_salt.h"              // boot_salt_current（v12 交接给 panic）
#include "unifont_embed.h"                    // UNIFONT_* 布局契约（与 panic.elf 同一份常量）
#include "util/OS_utils.h"
#include "init/util/printk.h"
#include <elf.h>
#include <stddef.h>

// 与 panic_trampoline.asm 的硬编码偏移是契约：bbs 是 4K 页，蹦床切表后从
// [rdi + PANIC_BBS_OFF_STACK_TOP] 装 rsp。布局漂了必须在编译期炸。
// v5 删掉 panic_img_paddr_access_img（8B）后整体前移，216 → 208。
static_assert(offsetof(panic_bbs_t, panic_stack_top) == 208,
              "panic_bbs_t::panic_stack_top offset changed; sync panic_trampoline.asm");
static_assert(sizeof(panic_bbs_t) <= 0x1000, "panic_bbs_t must fit one 4K page");

// ============================================================================
// phase_4_panic_prepare — panic.elf 世界预铺（MVP）
// ============================================================================
// 设计见 Docs/Panic/panic_postmortem_arch_draft.md §2 + Docs/init_init/init_v4_mmu_root_partition_draft.md §六。
// 本文件是"刻意走弯路"的落点：蹦床不靠约定符号，而是像考古一样按 section 名
// 从 kimg 里扫出来——名字本身就是契约，值得多写这几行。
//
// 顺序（不可换）：
//   A. MAXPHYADDR 闸门（>46 → fail-closed）
//   B. 蹦床页：kimg 扫 ".panic_trampoline" → 拷到 0x80000（<1MB 恒等）
//   C. panic_table（T3）+ P4：蹦床恒等页 + 物理访问窗（VA 由 dram_top 动态定）
//   D. /panic.elf 装载（PT_LOAD → panic_property 物理页 + 映射到 64TB）
//   E. bbs 4K 页（panic_bbs）：填静态字段（窗描述是 panic 世界唯一访问口径）
//   F. kernel_tmp_table 低半槽 0 补一条蹦床恒等映射（E4 起跳，别赌 loader 残留）
// ============================================================================

namespace {

phyaddr_t s_bbs_pa        = 0;
vaddr_t   s_phyacc_vbase  = 0;    // 运行期选定的物理窗 VA 基址（非恒等）

const char* const TRAMPOLINE_SECTION = ".panic_trampoline";

inline uint64_t max_phyaddr_bits()
{
    uint32_t a = 0, b = 0, c = 0, d = 0;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
    if (a < 0x80000008u) return 36;   // 保守兜底：不支持扩展叶 → 按最窄算
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000008u));
    return a & 0xFFu;
}

// ── B. 从 kimg 按 section 名扫出蹦床内容 ────────────────────────────────
loc_code_t copy_trampoline_from_kimg()
{
    const asset_entry_t* ka = g_asset_registry->read(asset_names::kimg);
    if (!ka || !ka->data) {
        init_printk("panic_prepare: kimg asset missing");
        return SRC_LOC();
    }
    const movable_file_entry_t* kf =
        reinterpret_cast<const movable_file_entry_t*>(ka->data);
    const uint8_t* elf =
        reinterpret_cast<const uint8_t*>(PHYACC_VA(kf->base_ppn << 12));

    const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(elf);
    if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
        init_printk("panic_prepare: kimg bad ELF magic");
        return SRC_LOC();
    }
    if (eh->e_shnum == 0 || eh->e_shstrndx == SHN_UNDEF) {
        init_printk("panic_prepare: kimg no section headers");
        return SRC_LOC();
    }

    const Elf64_Shdr* sh = reinterpret_cast<const Elf64_Shdr*>(elf + eh->e_shoff);
    const char* names = reinterpret_cast<const char*>(elf + sh[eh->e_shstrndx].sh_offset);

    for (Elf64_Half i = 0; i < eh->e_shnum; i++) {
        const char* sname = names + sh[i].sh_name;
        if (strcmp_in_kernel(sname, TRAMPOLINE_SECTION) != 0) continue;

        // 契约自检：链接地址 = 约定物理页；可执行；不大于一页。
        if (sh[i].sh_addr != PANIC_TRAMPOLINE_PA) {
            init_printk("panic_prepare: trampoline sh_addr=0x%lx != 0x%lx",
                        (unsigned long)sh[i].sh_addr, (unsigned long)PANIC_TRAMPOLINE_PA);
            return SRC_LOC();
        }
        if ((sh[i].sh_flags & SHF_EXECINSTR) == 0) {
            init_printk("panic_prepare: trampoline not executable");
            return SRC_LOC();
        }
        if (sh[i].sh_size == 0 || sh[i].sh_size > 0x1000) {
            init_printk("panic_prepare: trampoline size bad: 0x%lx",
                        (unsigned long)sh[i].sh_size);
            return SRC_LOC();
        }

        uint8_t* dst = reinterpret_cast<uint8_t*>(PHYACC_VA(PANIC_TRAMPOLINE_PA));
        ksetmem_8(dst, 0, 0x1000);
        memmove(dst, const_cast<uint8_t*>(elf + sh[i].sh_offset), sh[i].sh_size);
        init_printk("panic_prepare: trampoline @0x%lx size=0x%lx (from section '%s')",
                    (unsigned long)PANIC_TRAMPOLINE_PA, (unsigned long)sh[i].sh_size,
                    TRAMPOLINE_SECTION);
        return 0;
    }
    init_printk("panic_prepare: section '%s' not found in kimg", TRAMPOLINE_SECTION);
    return SRC_LOC();
}

bool panic_va_ok(vaddr_t va) { return va >= PANIC_IMG_BASE; }

// ── D. 装载 /panic.elf：PT_LOAD → physical pages + P4 map ───────────────
loc_code_t load_panic_image(mmu_partition* p4, const ctx_early_mem* em,
                            vaddr_t* entry_out, vaddr_t* stack_top_out,
                            vaddr_t* image_end_out)
{
    if (!p4 || !em || !entry_out || !stack_top_out || !image_end_out)
        return SRC_LOC();
    *image_end_out = 0;
    const initramfs_header* rh =
        reinterpret_cast<const initramfs_header*>(PHYACC_VA(em->ramfs_base));
    uint64_t fsz = 0;
    const uint64_t file_va = initramfs_lookup(rh, "/panic.elf", &fsz);
    if (file_va == 0 || fsz < sizeof(Elf64_Ehdr)) {
        init_printk("panic_prepare: /panic.elf not found in initramfs");
        return SRC_LOC();
    }

    // lookup 与 hdr 同地址空间（窗口 VA），不得再套 PHYACC_VA。
    const uint8_t* elf = reinterpret_cast<const uint8_t*>(file_va);
    const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(elf);
    if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
        init_printk("panic_prepare: /panic.elf bad ELF magic");
        return SRC_LOC();
    }
    if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0) {
        init_printk("panic_prepare: /panic.elf bad program headers");
        return SRC_LOC();
    }
    if (!panic_va_ok(eh->e_entry)) {
        init_printk("panic_prepare: entry 0x%lx below PANIC_IMG_BASE",
                    (unsigned long)eh->e_entry);
        return SRC_LOC();
    }

    const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(elf + eh->e_phoff);
    uint64_t seg_count = 0;
    vaddr_t image_end = 0;             // 映像五段的最高 VA（P4 arena 起点、日志对账用）
    for (Elf64_Half i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_memsz == 0) continue;
        if (!panic_va_ok(ph[i].p_vaddr) || (ph[i].p_vaddr & 0xFFF) != 0) {
            init_printk("panic_prepare: seg[%u] bad vaddr 0x%lx", (unsigned)i,
                        (unsigned long)ph[i].p_vaddr);
            return SRC_LOC();
        }
        if (ph[i].p_offset + ph[i].p_filesz > fsz) {
            init_printk("panic_prepare: seg[%u] beyond file", (unsigned)i);
            return SRC_LOC();
        }

        const uint64_t sz  = align_up(ph[i].p_memsz, 0x1000);
        const uint64_t npg = sz >> 12;
        const phyaddr_t pa = page_allocator_v2::free_ram_explore(npg, 12);
        if (pa == 0) {
            init_printk("panic_prepare: panic image OOM (%lu pages)", (unsigned long)npg);
            return SRC_LOC();
        }
        if (page_allocator_v2::pages_set({pa, sz}, page_state_t::panic_property) != 0) {
            init_printk("panic_prepare: panic image pages_set failed");
            return SRC_LOC();
        }
        if (ph[i].p_filesz > 0) {
            memmove(reinterpret_cast<void*>(PHYACC_VA(pa)),
                    const_cast<uint8_t*>(elf + ph[i].p_offset), ph[i].p_filesz);
        }
        if (sz > ph[i].p_filesz) {
            ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(pa + ph[i].p_filesz)), 0,
                      sz - ph[i].p_filesz);
        }

        pgaccess acc = {
            .is_kernel = 1,
            .is_writeable = (uint8_t)((ph[i].p_flags & PF_W) ? 1 : 0),
            .is_readable = 1,
            .is_executable = (uint8_t)((ph[i].p_flags & PF_X) ? 1 : 0),
            .is_global = 1,
            .cache_strategy = WB,
        };
        const vm_interval seg = { .vpn = ph[i].p_vaddr >> 12,
                                  .ppn = pa >> 12,
                                  .npages = npg,
                                  .access = acc };
        const loc_code_t rc = p4->map(seg);
        if (rc != 0) {
            init_printk("panic_prepare: seg[%u] map failed loc=0x%lx",
                        (unsigned)i, (unsigned long)rc);
            return rc;
        }
        seg_count++;
        const vaddr_t seg_end = ph[i].p_vaddr + sz;
        if (seg_end > image_end) image_end = seg_end;
        init_printk("panic_prepare: image seg[%u] v=0x%lx p=0x%lx sz=0x%lx",
                    (unsigned)i, (unsigned long)ph[i].p_vaddr, (unsigned long)pa,
                    (unsigned long)sz);
    }
    if (seg_count == 0) {
        init_printk("panic_prepare: panic image has no PT_LOAD");
        return SRC_LOC();
    }

    // 栈顶：按 section 名找 ".stack"（与蹦床同理——名字即契约）
    if (eh->e_shnum == 0 || eh->e_shstrndx == SHN_UNDEF) {
        init_printk("panic_prepare: /panic.elf no section headers");
        return SRC_LOC();
    }
    const Elf64_Shdr* sh = reinterpret_cast<const Elf64_Shdr*>(elf + eh->e_shoff);
    const char* shstr = reinterpret_cast<const char*>(elf + sh[eh->e_shstrndx].sh_offset);
    vaddr_t stack_top = 0;
    for (Elf64_Half i = 0; i < eh->e_shnum; i++) {
        const char* sname = shstr + sh[i].sh_name;
        if (strcmp_in_kernel(sname, ".stack") != 0) continue;
        if (!panic_va_ok(sh[i].sh_addr) || sh[i].sh_size == 0) {
            init_printk("panic_prepare: .stack addr/size bad");
            return SRC_LOC();
        }
        stack_top = sh[i].sh_addr + sh[i].sh_size;
        break;
    }
    if (stack_top == 0 || (stack_top & 0xFFF) != 0) {
        init_printk("panic_prepare: .stack missing or not page-aligned top");
        return SRC_LOC();
    }

    *entry_out     = eh->e_entry;
    *stack_top_out = stack_top;
    *image_end_out = image_end;
    init_printk("panic_prepare: /panic.elf entry=0x%lx stack_top=0x%lx segs=%lu",
                (unsigned long)eh->e_entry, (unsigned long)stack_top,
                (unsigned long)seg_count);
    return 0;
}

// ════════════════════════════════════════════════════════════════════════
// G. 屏幕 / 字库 / cell_matrix —— panic 世界的取证面
// ════════════════════════════════════════════════════════════════════════
// 三样都只是"尽量交接"：任何一样失败，panic.elf 仍能跳过去、串口照旧有遗言，
// 只是屏幕上少一块输出。所以这里不返回错误、不 halt，只打一行日志说明缺什么。
//
// 物理访问窗口径（v5）：
//   panic 世界**只有蹦床页**是低端恒等映射；其它一切物理访问都是
//   `window.vbase() + pa`，window = bbs->panic_img_paddr_access_window。
//   这里的每个映射都必须与这个口径逐字节一致，否则 panic.elf 第一次解引用就
//   #PF（会以 PANIC-IN-PANIC 的形式现形）。
//   窗的 VA 基址由 init 运行期决定（见 pick_pa_window_vbase），不在 ABI 写死。

// 在窗内映射 [pa, pa+bytes) → [vbase+pa, vbase+pa+bytes)；页对齐向下取整，
// 保证非页对齐的符号也能整块可读。
loc_code_t map_in_window(mmu_partition* p4, vaddr_t vbase, phyaddr_t pa,
                         uint64_t bytes, pgaccess acc, const char* what)
{
    if (p4 == nullptr || bytes == 0) return SRC_LOC();
    const phyaddr_t base = pa & ~0xFFFULL;
    const uint64_t  end  = align_up(pa + bytes, 0x1000);
    const vm_interval iv = { .vpn    = (vbase + base) >> 12,
                             .ppn    = base >> 12,
                             .npages = (end - base) >> 12,
                             .access = acc };
    const loc_code_t rc = p4->map(iv);
    if (rc != 0)
        init_printk("panic_prepare: %s window map fail loc=0x%lx", what,
                    (unsigned long)rc);
    return rc;
}

// ════════════════════════════════════════════════════════════════════════
// 物理访问窗：把「可 dump RAM」整段铺进 panic_table（VA = vbase + PA）
// ════════════════════════════════════════════════════════════════════════
// 为什么由 init 铺：panic.elf 要在崩溃现场读全量 RAM（dump / 页框账本），
// 而崩溃现场最不该做的就是"再建一遍页表"。这里一次铺好，panic 侧只读。
//
// 窗里唯一要留的洞是 **GOP framebuffer**：handover_screen 会用同一个窗口 VA
// （vbase + fb_pa）再映射一次 WC，先在这里 WB 铺上会被 KMMU 判成 VA 重叠。
// 洞不是"不可读"——WC 映射随后就位，转储照读不误。
//
// 蹦床页 PANIC_TRAMPOLINE_PA **不留洞**（2026-10-31 修正）：
//   它在低端（VA 0x80000）的 RX 恒等映射是另一个 VA，窗里同 PA 的别名不冲突；
//   而留洞会让本文件承诺的契约失真——`PANIC_MEM_VIEW_LOW_WINDOW` 的语义是
//   "窗覆盖全部可 dump RAM，panic 可安全按 vbase+pa 读任何 RAM 段（dump/账本）"。
//   第一版留了洞，panic 全量转储读到 PA 0x80000 直接 #PF（KVM 实测：
//   CR2 = vbase + 0x80000）。转储不能有洞，别名也不伤任何东西。
//
// 判据只用 memory_base.h 的 mem_type_is_dumpable_ram()：fullmemdump 用的是
// 同一份。两边一分叉，dump 就会踩到未映射段。

struct map_hole_t {
    phyaddr_t lo;
    phyaddr_t hi;
};

// [lo, hi) 都是页对齐的；KMMU 的 map 要求非空且页对齐。
loc_code_t map_piece(mmu_partition* p4, vaddr_t vbase, phyaddr_t lo, phyaddr_t hi)
{
    if (p4 == nullptr || hi <= lo) return 0;
    const phyaddr_t base = lo & ~0xFFFULL;
    const uint64_t  end  = align_up(hi, 0x1000);
    if (end <= base) return 0;
    pgaccess acc = { .is_kernel = 1, .is_writeable = 1, .is_readable = 1,
                     .is_executable = 0, .is_global = 1, .cache_strategy = WB };
    const vm_interval iv = { .vpn = (vbase + base) >> 12, .ppn = base >> 12,
                             .npages = (end - base) >> 12, .access = acc };
    return p4->map(iv);
}

// 映射 [lo, hi) 但跳过 holes[]（holes 之间不重叠；顺序无关，逐个切）。
loc_code_t map_range_minus_holes(mmu_partition* p4, vaddr_t vbase,
                                 phyaddr_t lo, phyaddr_t hi,
                                 const map_hole_t* holes, uint32_t hole_count)
{
    for (uint32_t i = 0; i < hole_count; ++i) {
        const map_hole_t& h = holes[i];
        if (h.hi <= lo || h.lo >= hi) continue;
        if (lo < h.lo) {
            const loc_code_t rc = map_piece(p4, vbase, lo, (h.lo < hi) ? h.lo : hi);
            if (rc != 0) return rc;
        }
        if (h.hi > lo) lo = h.hi;
        if (lo >= hi) return 0;
    }
    return map_piece(p4, vbase, lo, hi);
}

// 可 dump RAM 的物理上界（映射前先算出来 —— 窗 VA 基址要按它选）。
phyaddr_t dumpable_ram_top(const phymem_segment* view, uint64_t view_count)
{
    phyaddr_t top = 0;
    for (uint64_t i = 0; i < view_count; ++i) {
        const phymem_segment& s = view[i];
        if (!mem_type_is_dumpable_ram(s.type) || s.size == 0) continue;
        const phyaddr_t hi = s.start + s.size;
        if (hi > top) top = hi;
    }
    return top;
}

// ── 窗 VA 基址：init 运行期选定（动态，不在 ABI 写死）──
// 规则（与 kernel 的 init_main_window 同一路数：由 boot 期决定、写进交接结构）：
//   · 1GiB 对齐 —— KMMU 才可能把整段融成 1GB 大页（否则退化成 2MB/4KB）；
//   · 贴在 PANIC_IMG_BASE（64TB）下方：[vbase, vbase+dram_top) 与映像段
//     （≥64TB）天然不相交，也不会压到低端蹦床恒等页（0x80000）；
//   · 4GiB 地板：窗是有意的"非低端"映射，任何把窗压到低地址的机型直接
//     fail-closed（宁可 panic 世界没窗，也不偷偷退回恒等）。
// 返回 0 = 放不下（调用方 fail-closed）。
vaddr_t pick_pa_window_vbase(phyaddr_t window_top)
{
    constexpr uint64_t k1G = 1ULL << 30;
    constexpr vaddr_t  kFloor = 4ULL << 30;
    const uint64_t need = align_up(window_top, k1G);
    if (need == 0 || need >= PANIC_IMG_BASE) return 0;
    const vaddr_t vbase = (PANIC_IMG_BASE - need) & ~(k1G - 1);
    if (vbase < kFloor) return 0;
    if (vbase + need > PANIC_IMG_BASE) return 0;
    return vbase;
}

// 返回值：0 = 全部成功；非 0 = 至少一段失败（已逐段打日志）。
loc_code_t map_ram_window(mmu_partition* p4, vaddr_t vbase,
                          const phymem_segment* view, uint64_t view_count,
                          phyaddr_t fb_pa, uint64_t fb_bytes, uint64_t* top_out)
{
    if (top_out) *top_out = 0;
    if (p4 == nullptr || view == nullptr || view_count == 0) return SRC_LOC();

    map_hole_t holes[1] = {};
    uint32_t hole_count = 0;
    if (fb_pa != 0 && fb_bytes != 0) {
        holes[0] = { fb_pa & ~0xFFFULL, align_up(fb_pa + fb_bytes, 0x1000) };
        hole_count = 1;
    }

    uint64_t mapped_bytes = 0;
    uint64_t top = 0;
    uint32_t seg_count = 0;
    uint32_t fail_count = 0;
    for (uint64_t i = 0; i < view_count; ++i) {
        const phymem_segment& s = view[i];
        if (!mem_type_is_dumpable_ram(s.type) || s.size == 0) continue;
        if ((s.start & 0xFFF) != 0 || (s.size & 0xFFF) != 0) {
            init_printk("panic_mem: seg[%lu] unaligned start=0x%lx size=0x%lx, skip",
                        (unsigned long)i, (unsigned long)s.start,
                        (unsigned long)s.size);
            ++fail_count;
            continue;
        }
        const phyaddr_t lo = s.start;
        const phyaddr_t hi = s.start + s.size;
        const loc_code_t rc =
            map_range_minus_holes(p4, vbase, lo, hi, holes, hole_count);
        if (rc != 0) {
            init_printk("panic_mem: seg[%lu] 0x%lx+0x%lx map fail loc=0x%lx",
                        (unsigned long)i, (unsigned long)lo, (unsigned long)s.size,
                        (unsigned long)rc);
            ++fail_count;
            continue;
        }
        ++seg_count;
        mapped_bytes += s.size;
        if (hi > top) top = hi;
    }
    if (top_out) *top_out = top;
    init_printk("panic_mem: window vbase=0x%lx segs=%u bytes=0x%lx top=0x%lx fail=%u",
                (unsigned long)vbase, (unsigned)seg_count,
                (unsigned long)mapped_bytes, (unsigned long)top,
                (unsigned)fail_count);
    return (fail_count == 0) ? 0 : SRC_LOC();
}

// pa 必须完整落在某个 dumpable 段内（窗里才有对应映射）。
bool window_covers(const phymem_segment* view, uint64_t view_count,
                   phyaddr_t pa, uint64_t bytes)
{
    if (view == nullptr || bytes == 0) return false;
    const uint64_t end = pa + bytes;
    if (end < pa) return false;
    for (uint64_t i = 0; i < view_count; ++i) {
        const phymem_segment& s = view[i];
        if (!mem_type_is_dumpable_ram(s.type) || s.size == 0) continue;
        const uint64_t s_end = s.start + s.size;
        if (pa >= s.start && end <= s_end) return true;
    }
    return false;
}

// loader 透传设备里的 GOP 图形元信息（payload 是包内 PA，经窗口换算）。
const GlobalBasicGraphicInfoType* find_graphics_info(const BootInfoHeader_v2* header)
{
    if (header == nullptr) return nullptr;
    const auto* pts = reinterpret_cast<const pass_through_device_info*>(
        reinterpret_cast<const uint8_t*>(header) + header->pass_through_devices);
    for (uint64_t i = 0; i < header->pass_through_device_info_count; ++i) {
        if (pts[i].device_info != PASS_THROUGH_DEVICE_GRAPHICS_INFO) continue;
        return reinterpret_cast<const GlobalBasicGraphicInfoType*>(
            PHYACC_VA(reinterpret_cast<uint64_t>(pts[i].specify_data)));
    }
    return nullptr;
}

// kimg（kernel.elf 瞬态映像）内容基址。符号定位从它的 .symtab 读，
// 只取带 st_size 的少量锚点（字库两块的长度对账），与运行期 ksymmanager
// 的 v2 表（/ksym_kernel.ksym）互相独立。
const uint8_t* kimg_elf_base()
{
    const asset_entry_t* ka = g_asset_registry->read(asset_names::kimg);
    if (ka == nullptr || ka->data == nullptr) return nullptr;
    const auto* kf = reinterpret_cast<const movable_file_entry_t*>(ka->data);
    return reinterpret_cast<const uint8_t*>(PHYACC_VA(kf->base_ppn << 12));
}

struct kimg_symbol {
    uint64_t va;
    uint64_t size;
};

// 在 kimg 的 .symtab 里按名字取 {st_value, st_size}。未定义符号跳过。
bool kimg_lookup_symbol(const uint8_t* elf, const Elf64_Ehdr* eh, const char* want,
                        kimg_symbol* out)
{
    if (elf == nullptr || eh == nullptr || out == nullptr) return false;
    if (eh->e_shnum == 0 || eh->e_shoff == 0) return false;
    const auto* sh = reinterpret_cast<const Elf64_Shdr*>(elf + eh->e_shoff);
    for (Elf64_Half i = 0; i < eh->e_shnum; ++i) {
        if (sh[i].sh_type != SHT_SYMTAB) continue;
        if (sh[i].sh_link >= eh->e_shnum) return false;
        const char* strtab =
            reinterpret_cast<const char*>(elf + sh[sh[i].sh_link].sh_offset);
        const auto* syms =
            reinterpret_cast<const Elf64_Sym*>(elf + sh[i].sh_offset);
        const uint64_t n = sh[i].sh_size / sizeof(Elf64_Sym);
        for (uint64_t k = 0; k < n; ++k) {
            if (syms[k].st_shndx == SHN_UNDEF || syms[k].st_name == 0) continue;
            if (strcmp_in_kernel(strtab + syms[k].st_name, want) != 0) continue;
            out->va   = syms[k].st_value;
            out->size = syms[k].st_size;
            return true;
        }
        return false;   // 只有一个 .symtab
    }
    return false;
}

// kernel VA → PA：kernel 四段是【各自独立分配】的物理页（phase_3a 逐段
// free_ram_explore），所以没有"减链接基址"这种线性关系；必须按段的映射账本
// （资产树里的 vm_interval）换算。
bool kernel_symbol_pa(vaddr_t va, uint64_t size, phyaddr_t* pa_out)
{
    static const char* const names[] = {
        asset_names::kernel_rodata, asset_names::kernel_code,
        asset_names::kernel_data,   asset_names::kernel_bss,
    };
    for (const char* name : names) {
        const asset_entry_t* e = g_asset_registry->read(name);
        if (e == nullptr || e->data == nullptr) continue;
        const auto* iv = reinterpret_cast<const vm_interval*>(e->data);
        const vaddr_t vb = iv->vbase();
        if (va < vb || va + size > vb + iv->byte_cnt()) continue;
        *pa_out = iv->pbase() + (va - vb);
        return true;
    }
    return false;
}

// 屏幕：几何进 bbs->screen，帧缓冲以 WC 映射进 panic 物理访问窗（bbs->gop 记 PA）。
// 注意 bbs->gop 只描述**物理**帧缓冲（vpn/ppn 都是 fb>>12）；panic 侧一律
// `window.vbase() + gop.pbase()` 得到可写 VA —— 窗自身非恒等，不能拿 gop.vpn 当 VA。
void handover_screen(mmu_partition* p4, vaddr_t vbase,
                     const BootInfoHeader_v2* header, panic_bbs_t* bbs)
{
    const GlobalBasicGraphicInfoType* gfx = find_graphics_info(header);
    if (gfx == nullptr) {
        init_printk("panic_screen: no GRAPHICS_INFO, screen backend will be absent");
        return;
    }
    if (gfx->FrameBufferBase == 0 || gfx->FrameBufferSize == 0 ||
        gfx->horizentalResolution == 0 || gfx->verticalResolution == 0 ||
        gfx->PixelsPerScanLine < gfx->horizentalResolution) {
        init_printk("panic_screen: bad gfx info fb=0x%lx sz=0x%lx %lux%lu pitch=%lu",
                    (unsigned long)gfx->FrameBufferBase,
                    (unsigned long)gfx->FrameBufferSize,
                    (unsigned long)gfx->horizentalResolution,
                    (unsigned long)gfx->verticalResolution,
                    (unsigned long)gfx->PixelsPerScanLine);
        return;
    }
    if ((gfx->FrameBufferBase & 0xFFF) != 0) {
        // 不猜对齐：非 4K 对齐的 FB 交给 panic 世界是给自己埋 #PF
        init_printk("panic_screen: fb 0x%lx not 4K aligned, skip",
                    (unsigned long)gfx->FrameBufferBase);
        return;
    }

    uint64_t need = (uint64_t)gfx->PixelsPerScanLine * gfx->verticalResolution * 4;
    uint32_t height = gfx->verticalResolution;
    if (gfx->FrameBufferSize < need) {
        // 固件报的尺寸更小 → 按它截高度（宁可少画几行，也不越界写别人的内存）
        const uint64_t stride = (uint64_t)gfx->PixelsPerScanLine * 4;
        height = (uint32_t)(gfx->FrameBufferSize / stride);
        if (height == 0) {
            init_printk("panic_screen: fb size 0x%lx smaller than one row",
                        (unsigned long)gfx->FrameBufferSize);
            return;
        }
        need = stride * height;
    }

    if (map_in_window(p4, vbase, gfx->FrameBufferBase, need, KSPACE_RW_WC_ACCESS,
                      "gop fb") != 0)
        return;

    bbs->screen = bootinfo_graphic_info_t{};
    bbs->screen.horizentalResolution = gfx->horizentalResolution;
    bbs->screen.verticalResolution   = height;
    bbs->screen.pixelFormat          = gfx->pixelFormat;
    bbs->screen.PixelsPerScanLine    = gfx->PixelsPerScanLine;
    bbs->screen.FrameBufferBase      = gfx->FrameBufferBase;
    bbs->screen.FrameBufferSize      = (uint32_t)need;

    const phyaddr_t fb = gfx->FrameBufferBase;
    // 纯物理描述：ppn = 帧缓冲 PA；vpn 同步记 PA（不是 VA —— VA 由窗基址合成）。
    bbs->gop = { .vpn    = fb >> 12,
                 .ppn    = fb >> 12,
                 .npages = align_up(need, 0x1000) >> 12,
                 .access = KSPACE_RW_WC_ACCESS };

    init_printk("panic_screen: fb=0x%lx -> va=0x%lx %lux%lu pitch=%lu fmt=%lu npages=%lu",
                (unsigned long)fb, (unsigned long)(vbase + fb),
                (unsigned long)bbs->screen.horizentalResolution,
                (unsigned long)bbs->screen.verticalResolution,
                (unsigned long)bbs->screen.PixelsPerScanLine,
                (unsigned long)bbs->screen.pixelFormat,
                (unsigned long)bbs->gop.npages);
}

// 字库：kernel.elf .rodata 里的 unifont_plane0 / unifont_width，按符号定位后
// 直接借物理页（不拷贝）。物理访问窗由 map_ram_window 整段铺好，
// 这里只做**覆盖校验**，不再单独 map（单独 map 会与整段窗重叠，KMMU 直接报错）。
void handover_font(panic_bbs_t* bbs, const phymem_segment* view, uint64_t view_count)
{
    const uint8_t* elf = kimg_elf_base();
    if (elf == nullptr) {
        init_printk("panic_font: kimg asset missing");
        return;
    }
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(elf);
    if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3) {
        init_printk("panic_font: kimg bad ELF magic");
        return;
    }

    kimg_symbol plane{};
    kimg_symbol width{};
    if (!kimg_lookup_symbol(elf, eh, "unifont_plane0", &plane) ||
        !kimg_lookup_symbol(elf, eh, "unifont_width", &width)) {
        init_printk("panic_font: symbol not found in kimg .symtab "
                    "(stripped kernel?); screen text unavailable");
        return;
    }
    // st_size == 0 说明工具链没给尺寸：退回契约常量（shell_screen.h 的布局规范）
    const uint64_t plane_bytes = plane.size ? plane.size : UNIFONT_PLANE0_BYTES;
    const uint64_t width_bytes = width.size ? width.size : UNIFONT_WIDTH_BYTES;
    if (plane.size != 0 && plane.size != UNIFONT_PLANE0_BYTES) {
        init_printk("panic_font: unifont_plane0 size 0x%lx != contract 0x%lx",
                    (unsigned long)plane.size, (unsigned long)UNIFONT_PLANE0_BYTES);
        return;
    }
    if (width.size != 0 && width.size != UNIFONT_WIDTH_BYTES) {
        init_printk("panic_font: unifont_width size 0x%lx != contract 0x%lx",
                    (unsigned long)width.size, (unsigned long)UNIFONT_WIDTH_BYTES);
        return;
    }

    phyaddr_t plane_pa = 0;
    phyaddr_t width_pa = 0;
    if (!kernel_symbol_pa(plane.va, plane_bytes, &plane_pa) ||
        !kernel_symbol_pa(width.va, width_bytes, &width_pa)) {
        init_printk("panic_font: symbol outside kernel segments "
                    "(plane va=0x%lx width va=0x%lx)",
                    (unsigned long)plane.va, (unsigned long)width.va);
        return;
    }

    init_printk("panic_font: plane0 pa=0x%lx (0x%lx B) width pa=0x%lx (0x%lx B)",
                (unsigned long)plane_pa, (unsigned long)plane_bytes,
                (unsigned long)width_pa, (unsigned long)width_bytes);

    if (!window_covers(view, view_count, plane_pa, plane_bytes) ||
        !window_covers(view, view_count, width_pa, width_bytes)) {
        init_printk("panic_font: symbol pages not covered by pa window "
                    "(plane=0x%lx width=0x%lx); screen text unavailable",
                    (unsigned long)plane_pa, (unsigned long)width_pa);
        return;
    }

    bbs->kernel_dot_matrix_base       = plane_pa;
    bbs->kernel_dot_matrix_width_base = width_pa;
    init_printk("panic_font: borrowed through pa window (no extra map)");
}

// ════════════════════════════════════════════════════════════════════════
// 页框账本交接：mem_map 条目数 + free 区间描述符 + 纯洁物理视图
// ════════════════════════════════════════════════════════════════════════
// 三样都放进 bbs 这一页（尾部空闲 3 KiB 级）：
//   [sizeof(panic_bbs_t), +)  phymem_segment[]   ← 纯物理视图（逐字拷贝）
//   [phymem_segments_off+..]  interval_t[]       ← freeSystemRam 区间
//
// interval 的 base / npages 从 pure_view[pure_idx] 取，baseidx 从
// page_allocator_v2 的 free_seg_descriptor_t 取（它是 mem_map 的作者，
// 只有它知道每个区间首页在 mem_map 里的下标）。
//
// 容量不够 = 账本不可用（panic 仍可跳过去、串口/屏幕照旧），只清 flag 并打日志。
void fill_mem_view_handoff(panic_bbs_t* bbs, const phymem_segment* view,
                           uint64_t view_count)
{
    if (bbs == nullptr) return;
    bbs->phymem_segments_off   = 0;
    bbs->phymem_segments_count = 0;
    bbs->pages_arr_segs_count  = 0;
    bbs->segs_descriptor_off   = 0;
    bbs->pages_arr_entries     = 0;
    bbs->mem_view_flags       &= ~PANIC_MEM_VIEW_LEDGER;

    if (view == nullptr || view_count == 0) {
        init_printk("panic_ledger: no pure memory view");
        return;
    }

    const uint64_t pure_off  = align_up(sizeof(panic_bbs_t), 8);
    const uint64_t pure_bytes = view_count * sizeof(phymem_segment);
    const uint64_t iv_off    = align_up(pure_off + pure_bytes, 8);

    const uint64_t seg_count = page_allocator_v2::get_free_segs_count();
    free_seg_descriptor_t* segs = page_allocator_v2::get_free_segs();
    if (seg_count == 0 || segs == nullptr) {
        init_printk("panic_ledger: no free_segs descriptors (seg_count=%lu)",
                    (unsigned long)seg_count);
        return;
    }
    const uint64_t iv_bytes = seg_count * sizeof(interval_t);
    if (iv_off + iv_bytes > 0x1000) {
        init_printk("panic_ledger: bbs page overflow (pure=%luB iv=%luB need=%luB)",
                    (unsigned long)pure_bytes, (unsigned long)iv_bytes,
                    (unsigned long)(iv_off + iv_bytes));
        return;
    }

    // 逐字拷贝纯物理视图（来源是 init 主窗口 VA，目标在 bbs 页内）。
    memmove(reinterpret_cast<uint8_t*>(bbs) + pure_off,
            const_cast<phymem_segment*>(view), pure_bytes);

    interval_t* ivs = reinterpret_cast<interval_t*>(
        reinterpret_cast<uint8_t*>(bbs) + iv_off);
    uint64_t memmap_entries = 0;
    for (uint64_t i = 0; i < seg_count; ++i) {
        const uint64_t pidx = segs[i].in_pure_memview_idx;
        if (pidx >= view_count) {
            init_printk("panic_ledger: seg[%lu] pure_idx=%lu >= view_count=%lu",
                        (unsigned long)i, (unsigned long)pidx,
                        (unsigned long)view_count);
            return;
        }
        const phymem_segment& s = view[pidx];
        if (s.type != freeSystemRam || (s.start & 0xFFF) != 0 ||
            (s.size & 0xFFF) != 0 || s.size == 0) {
            init_printk("panic_ledger: seg[%lu] pure[%lu] type=%lu start=0x%lx "
                        "size=0x%lx not a usable freeSystemRam range",
                        (unsigned long)i, (unsigned long)pidx,
                        (unsigned long)s.type, (unsigned long)s.start,
                        (unsigned long)s.size);
            return;
        }
        ivs[i] = {
            .base              = s.start,
            .numof4kbpgs       = s.size >> 12,
            .baseidx_in_memmap = segs[i].baseidx_in_memmap,
            .pure_idx          = pidx,
        };
        if (segs[i].baseidx_in_memmap + ivs[i].numof4kbpgs <
            segs[i].baseidx_in_memmap) {
            init_printk("panic_ledger: seg[%lu] index overflow", (unsigned long)i);
            return;
        }
        memmap_entries += ivs[i].numof4kbpgs;
    }

    // mem_map 的**有效条目数** = 各 free 区间页数之和（baseidx + npages 的边界）。
    // pages_arr 资产尺寸是"缓冲页向上取整"后的字节数，会比有效条目数大几百字节
    //（2MiB 缓冲 vs 2,096,195 个有效页）——拿它当条目数会让 panic 扫描到从未
    // 初始化过的尾巴。资产尺寸只用来验证"缓冲确实装得下"。
    uint64_t asset_bytes = 0;
    const asset_entry_t* pa_e = g_asset_registry->read(asset_names::pages_arr);
    if (pa_e != nullptr && pa_e->data != nullptr) {
        const auto* pf = reinterpret_cast<const movable_file_entry_t*>(pa_e->data);
        asset_bytes = pf->size;
    }
    if (asset_bytes != 0 && asset_bytes < memmap_entries * sizeof(page)) {
        init_printk("panic_ledger: pages_arr buffer 0x%lx < entries %lu — skip",
                    (unsigned long)asset_bytes, (unsigned long)memmap_entries);
        return;
    }
    bbs->pages_arr_entries     = memmap_entries;
    bbs->phymem_segments_off   = pure_off;
    bbs->phymem_segments_count = (uint32_t)view_count;
    bbs->pages_arr_segs_count  = (uint32_t)seg_count;
    bbs->segs_descriptor_off   = iv_off;
    bbs->mem_view_flags       |= PANIC_MEM_VIEW_LEDGER;

    init_printk("panic_ledger: entries=%lu intervals=%lu pure=%lu "
                "(pure_off=0x%lx iv_off=0x%lx)",
                (unsigned long)bbs->pages_arr_entries,
                (unsigned long)seg_count, (unsigned long)view_count,
                (unsigned long)pure_off, (unsigned long)iv_off);
}

// ════════════════════════════════════════════════════════════════════════
// kernel 身份交接：四段物理区间 + GS 复合体基址（panic 转储 note 用）
// ════════════════════════════════════════════════════════════════════════
// 谁消费：panic.elf 的 fullmemdump 要写 SPARROW note，note 的职责是让外部
// 解析工具"最小找到根"——内核四段落哪、per-CPU GS 复合体在哪。这两样只有
// init 知道（资产树在 phase_3a/3b 登记），panic 世界既没有 kernel ELF 也没
// 资产表，不能自己猜。所以 bbs 里 kimg_4_sges[4] / GS_complex_base 就是
// 这条信息的交接点。
//
// 下标契约：kimg_4_sges[i] 的 i **就是** SPARROWOS_KSEG_*（text/data/rodata/
// bss）。这不是新约定——note 的 kintervals 本来就是这个顺序；这里让 bbs 和
// note 共用同一个枚举，改名/换序在编译期可见。
//
// 查不到（资产缺失）就留零：note 里表现为"该段未知"，不影响映射/账本/dump
// 本身，也绝不 halt。
void fill_kernel_identity(panic_bbs_t* bbs)
{
    if (bbs == nullptr || g_asset_registry == nullptr) return;

    struct seg_want { const char* name; uint32_t idx; };
    const seg_want table[] = {
        { asset_names::kernel_code,   SPARROWOS_KSEG_TEXT   },
        { asset_names::kernel_data,   SPARROWOS_KSEG_DATA   },
        { asset_names::kernel_rodata, SPARROWOS_KSEG_RODATA },
        { asset_names::kernel_bss,    SPARROWOS_KSEG_BSS    },
    };

    uint32_t got = 0;
    for (const seg_want& w : table) {
        bbs->kimg_4_sges[w.idx] = vm_interval{};
        const asset_entry_t* e = g_asset_registry->read(w.name);
        if (e == nullptr || e->data == nullptr) continue;
        bbs->kimg_4_sges[w.idx] = *static_cast<const vm_interval*>(e->data);
        ++got;
    }

    bbs->GS_complex_base = 0;
    if (const asset_entry_t* e = g_asset_registry->read(asset_names::gs_complexes)) {
        if (e->data != nullptr)
            bbs->GS_complex_base = static_cast<const vm_interval*>(e->data)->pbase();
    }

    // ── kernel.elf 镜像身份（bbs v11）──
    // 原样搬 phase_3a 在加载 kernel.elf 时抄出的那份（build_id + 四段源字节
    // FNV-1a）。**这里绝不重算**：段字节此刻早已被搬进 DRAM，重算只会得到
    // "运行中的内存"的指纹，而不是"init 搬进去的那份文件"的指纹，两者语义
    // 不同且后者才对得上 offline 的那份 kernel.elf。
    bbs->kernel_id = kernel_identity_t{};
    bool id_ok = false;
    if (const asset_entry_t* e = g_asset_registry->read(asset_names::kernel_build_id_struct)) {
        if (e->data != nullptr) {
            const kernel_identity_t* id = static_cast<const kernel_identity_t*>(e->data);
            if (kernel_identity_is_usable(id)) {
                bbs->kernel_id = *id;
                id_ok = true;
            }
        }
    }

    // build_id 打成人读的十六进制（freestanding 没有 snprintf）。
    // 这一行是实机/CI 日志里唯一能在"前日志时代"（kshell 起不来、GOP 前端
    // 还没接管）证明 note 身份字段真的存在过的证据。
    char hex[2 * KERNEL_BUILD_ID_MAX + 1];
    const uint32_t bid_n = (bbs->kernel_id.build_id_len > KERNEL_BUILD_ID_MAX)
                               ? KERNEL_BUILD_ID_MAX
                               : bbs->kernel_id.build_id_len;
    for (uint32_t i = 0; i < bid_n; ++i) {
        static const char k_digits[] = "0123456789abcdef";
        hex[2 * i]     = k_digits[(bbs->kernel_id.build_id[i] >> 4) & 0xF];
        hex[2 * i + 1] = k_digits[bbs->kernel_id.build_id[i] & 0xF];
    }
    hex[2 * bid_n] = '\0';

    init_printk("panic_prepare: kernel identity segs=%u/4 gs=0x%lx "
                "build_id=%s image_bytes=0x%lx handed=%s",
                (unsigned)got, (unsigned long)bbs->GS_complex_base,
                (bid_n != 0) ? hex : "(none)",
                (unsigned long)bbs->kernel_id.image_bytes,
                id_ok ? "yes" : "NO(note 将标身份未知)");
}

// ════════════════════════════════════════════════════════════════════════
// P4 配方交接：把 init 建 panic_partition 的"怎么做"整包交给 panic.elf
// ════════════════════════════════════════════════════════════════════════
// 验收口径（设计方 2026-10-31）：panic.elf **不是**继承一张黑盒页表，
// 而是拿同一份 mmu_root / mmu_partition 在同一张根上原样重建 P4：
//
//   init 侧（本函数之前的 C/D/G 段）           panic 侧（panic_mmu）
//   ─────────────────────────────────────     ──────────────────────────────
//   mmu_root panic_root(0)                 →   adopt panic_table_root（F2 校验）
//   panic_root.mark_foreign(256,511)       →   同
//   mmu_partition P4(&root,0,128)          →   同（同名锚点槽）
//   P4.map(...) × N                        →   P4.adopt_entry(...) × N（不重铺）
//   P4.set_arena(image_end, 129<<39)       →   同（bbs 记 base/limit）
//   P4.seal()                              →   同（bbs 记 SEALED）
//
// 所以这里必须交接：
//   · 锚点槽 [slot_lo, slot_hi]（重建时 claim 同名区间）；
//   · arena [base, limit)（vbase_alloc_map 的可用 VA 空间）；
//   · 台账（vm_interval[]，VA 升序，逐字节）——**这是 init 铺了什么的唯一真相**；
//   · 台账 CRC（panic 重建后重算，相等 = 两边逐字节一致）；
//   · 封印位（成品表运行期不得再改）。
//
// 台账放 bbs 页尾部（跟在纯物理视图 / interval 描述符之后）；放不下 =
// fail-closed：宁可让 panic 只用预铺只读视图，也不交一张"半份台账"。
uint64_t fnv1a64(const void* data, uint64_t bytes)
{
    constexpr uint64_t kOffset = 0xcbf29ce484222325ULL;
    constexpr uint64_t kPrime  = 0x100000001b3ULL;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
    uint64_t h = kOffset;
    for (uint64_t i = 0; i < bytes; ++i) {
        h ^= p[i];
        h *= kPrime;
    }
    return h;
}

loc_code_t fill_partition_handoff(panic_bbs_t* bbs, mmu_partition* p4,
                                  vaddr_t image_end)
{
    if (bbs == nullptr || p4 == nullptr) return SRC_LOC();
    if (image_end == 0) {
        init_printk("panic_mmu: image_end=0, partition handoff skipped");
        return SRC_LOC();
    }

    bbs->panic_partition_slot_lo = p4->slot_lo();
    bbs->panic_partition_slot_hi = p4->slot_hi();
    bbs->panic_partition_flags   = 0;
    bbs->panic_partition_entries = 0;
    bbs->panic_partition_ledger_off = 0;
    bbs->panic_partition_ledger_crc = 0;
    bbs->mem_view_flags &= ~PANIC_MEM_VIEW_MMU;

    // arena：从映像末端（2MB 对齐，留出大页同余）到锚点上界（槽 128 结束）。
    // 这段 VA 全在 P4 的私有槽里、且与低端蹦床/物理窗（<64TB）天然不相交，
    // panic 运行期新增映射（NVMe BAR、临时缓冲）只会往上长。
    const vaddr_t arena_base  = align_up(image_end, 0x200000ULL);
    const vaddr_t arena_limit = mmu_partition::pml4_idx_to_vbase(
        (uint16_t)(p4->slot_hi() + 1));
    if (arena_base >= arena_limit) {
        init_printk("panic_mmu: arena empty [0x%lx,0x%lx)",
                    (unsigned long)arena_base, (unsigned long)arena_limit);
        return SRC_LOC();
    }
    if (p4->set_arena(arena_base, arena_limit) != 0) {
        init_printk("panic_mmu: set_arena fail [0x%lx,0x%lx)",
                    (unsigned long)arena_base, (unsigned long)arena_limit);
        return SRC_LOC();
    }

    // 台账区起点：紧跟已打包的纯物理视图 + interval 描述符（两者都在 bbs 页内）。
    uint64_t tail = sizeof(panic_bbs_t);
    if ((bbs->mem_view_flags & PANIC_MEM_VIEW_LEDGER) != 0 &&
        bbs->segs_descriptor_off != 0) {
        tail = (uint64_t)bbs->segs_descriptor_off +
               (uint64_t)bbs->pages_arr_segs_count * sizeof(interval_t);
    }
    const uint64_t ledger_off = align_up(tail, 8);
    if (ledger_off >= 0x1000) {
        init_printk("panic_mmu: bbs page full before ledger (off=0x%lx)",
                    (unsigned long)ledger_off);
        return SRC_LOC();
    }
    const uint64_t cap = (0x1000 - ledger_off) / sizeof(vm_interval);
    const uint64_t entries = p4->export_ledger(nullptr, 0);
    if (entries == 0 || entries > cap) {
        init_printk("panic_mmu: ledger %lu entries > bbs capacity %lu",
                    (unsigned long)entries, (unsigned long)cap);
        return SRC_LOC();
    }

    uint8_t* const base = reinterpret_cast<uint8_t*>(bbs);
    vm_interval* const dst = reinterpret_cast<vm_interval*>(base + ledger_off);
    const uint64_t written = p4->export_ledger(dst, cap);
    if (written != entries) {
        init_printk("panic_mmu: ledger export %lu != %lu",
                    (unsigned long)written, (unsigned long)entries);
        return SRC_LOC();
    }
    const uint64_t crc = fnv1a64(dst, entries * sizeof(vm_interval));

    // 配方逐项落盘后封印：此后 init 侧不再动这张表（panic 侧重建后同样 seal）。
    p4->seal();

    bbs->panic_partition_entries    = (uint32_t)entries;
    bbs->panic_partition_ledger_off = (uint32_t)ledger_off;
    bbs->panic_partition_arena_base  = arena_base;
    bbs->panic_partition_arena_limit = arena_limit;
    bbs->panic_partition_flags      = PANIC_PARTITION_SEALED;
    bbs->panic_partition_ledger_crc = crc;
    bbs->mem_view_flags            |= PANIC_MEM_VIEW_MMU;

    init_printk("panic_mmu: P4[%u..%u] arena=[0x%lx,0x%lx) entries=%lu "
                "ledger_off=0x%lx crc=0x%lx sealed=1",
                (unsigned)bbs->panic_partition_slot_lo,
                (unsigned)bbs->panic_partition_slot_hi,
                (unsigned long)arena_base, (unsigned long)arena_limit,
                (unsigned long)entries, (unsigned long)ledger_off,
                (unsigned long)crc);
    // 逐条打印（与 panic 侧重建日志同一口径，验收时逐行对账）。
    for (uint64_t i = 0; i < entries; ++i) {
        const vm_interval& e = dst[i];
        init_printk("panic_mmu: ledger[%lu] v=0x%lx p=0x%lx np=%lu "
                    "k=%u w=%u r=%u x=%u g=%u",
                    (unsigned long)i, (unsigned long)e.vbase(),
                    (unsigned long)e.pbase(), (unsigned long)e.npages,
                    (unsigned)e.access.is_kernel, (unsigned)e.access.is_writeable,
                    (unsigned)e.access.is_readable, (unsigned)e.access.is_executable,
                    (unsigned)e.access.is_global);
    }
    return 0;
}

}  // namespace

phyaddr_t panic_prepare_bbs_pa()       { return s_bbs_pa; }
vaddr_t   panic_prepare_phyacc_vbase() { return s_phyacc_vbase; }
loc_code_t phase_4_panic_prepare(mmu_root* kernel_tmp_root,
                                 const ctx_early_mem* em,
                                 const BootInfoHeader_v2* header)
{
    if (!kernel_tmp_root || !em || !header || em->ramfs_base == 0) return SRC_LOC();

    // ── A. MAXPHYADDR 闸门 ──
    const uint64_t mpab = max_phyaddr_bits();
    init_printk("panic_prepare: MAXPHYADDR=%lu (image base=0x%lx)",
                (unsigned long)mpab, (unsigned long)PANIC_IMG_BASE);
    if (mpab > 46) {
        init_printk("panic_prepare: MAXPHYADDR>46 exceeds 4-level low half — fail-closed");
        return SRC_LOC();
    }

    // ── B. 蹦床页（从 kimg 按 section 名扫）──
    if (copy_trampoline_from_kimg() != 0) return SRC_LOC();

    // ── C. panic_table（T3）+ P4：蹦床恒等页 + 物理访问窗 + 64TB 映像槽 [128] ──
    loc_code_t rc = 0;
    mmu_root panic_root(0, &rc);
    if (rc != 0) {
        init_printk("panic_prepare: panic_root create fail loc=0x%lx", (unsigned long)rc);
        return rc;
    }
    if (panic_root.mark_foreign(256, 511) != 0) return SRC_LOC();   // 高半留空（D8 v1）
    mmu_partition P4(&panic_root, 0, 128, &rc);
    if (rc != 0) {
        init_printk("panic_prepare: P4 claim fail loc=0x%lx", (unsigned long)rc);
        return rc;
    }

    // 蹦床恒等页：RX / WB（切表后下一条指令从这里取）
    {
        pgaccess acc = { .is_kernel = 1, .is_writeable = 0, .is_readable = 1,
                         .is_executable = 1, .is_global = 1, .cache_strategy = WB };
        const vm_interval iv = { .vpn = PANIC_TRAMPOLINE_PA >> 12,
                                 .ppn = PANIC_TRAMPOLINE_PA >> 12,
                                 .npages = 1, .access = acc };
        if (P4.map(iv) != 0) {
            init_printk("panic_prepare: P4 map trampoline failed");
            return SRC_LOC();
        }
    }

    // ── C2. 物理访问窗：把全部可 dump RAM 铺进 panic_table（VA = vbase + PA）──
    //   panic.elf 的页框账本（mem_map）、全量 dump、以及之后从页框分配器拿到的
    //   每一页，都依赖这条窗。判据与 fullmemdump 共用 memory_base.h。
    //   窗 VA 基址这里**动态**定（贴 64TB 下方、1GB 对齐），不做编译期常量：
    //   与 kernel 的 init_main_window 一样，由 boot 期按真实 dram_top 决定。
    uint64_t pure_count = 0;
    const phymem_segment* pure_view = basic_allocator::get_pure_memory_view(&pure_count);
    phyaddr_t fb_pa = 0;
    uint64_t  fb_bytes = 0;
    if (const GlobalBasicGraphicInfoType* gfx = find_graphics_info(header)) {
        fb_pa    = gfx->FrameBufferBase;
        fb_bytes = gfx->FrameBufferSize;
    }
    const phyaddr_t ram_top = dumpable_ram_top(pure_view, pure_count);
    const vaddr_t win_vbase = pick_pa_window_vbase(ram_top);
    if (win_vbase == 0) {
        init_printk("panic_prepare: no VA room for pa window (dram_top=0x%lx)",
                    (unsigned long)ram_top);
        return SRC_LOC();
    }
    init_printk("panic_prepare: pa window vbase=0x%lx (dram_top=0x%lx)",
                (unsigned long)win_vbase, (unsigned long)ram_top);

    uint64_t window_top = 0;
    const bool window_ok =
        (map_ram_window(&P4, win_vbase, pure_view, pure_count, fb_pa, fb_bytes,
                        &window_top) == 0);

    // ── D. /panic.elf 映像 ──
    vaddr_t entry = 0;
    vaddr_t stack_top = 0;
    vaddr_t image_end = 0;
    if (load_panic_image(&P4, em, &entry, &stack_top, &image_end) != 0)
        return SRC_LOC();

    // ── E. bbs 4K 页 ──
    const phyaddr_t bbs_pa = page_allocator_v2::free_ram_explore(1, 12);
    if (bbs_pa == 0) {
        init_printk("panic_prepare: bbs OOM");
        return SRC_LOC();
    }
    if (page_allocator_v2::pages_set({bbs_pa, 0x1000}, page_state_t::panic_bbs) != 0) {
        init_printk("panic_prepare: bbs pages_set failed");
        return SRC_LOC();
    }
    if (!window_covers(pure_view, pure_count, bbs_pa, 0x1000)) {
        init_printk("panic_prepare: bbs 0x%lx not covered by pa window — fail-closed",
                    (unsigned long)bbs_pa);
        return SRC_LOC();
    }
    ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(bbs_pa)), 0, 0x1000);

    panic_bbs_t* bbs = reinterpret_cast<panic_bbs_t*>(PHYACC_VA(bbs_pa));
    bbs->magic                     = PANIC_BBS_MAGIC;
    bbs->version                   = PANIC_BBS_VERSION;
    // v12：启动盐（Phase 1a 已冻结）。bbs 页已整页清零，取不到就保持全零。
    if (const boot_salt_t* bs = boot_salt_current()) bbs->boot_salt = *bs;
    bbs->logical_processor_count   = header->logical_processor_count;
    bbs->whistle_blowser_x2apic_id = 0;    // kernel 发动 panic 时写
    bbs->pages_arr_segs_count      = 0;    // fill_mem_view_handoff 填
    bbs->COM1_port_addr            = g_uart_base_port;   // loader 包字段权威值
    for (uint32_t i = 0; i < 4; i++) bbs->kimg_4_sges[i] = vm_interval{};
    // 物理访问窗描述（panic 世界唯一口径）：[vbase, vbase+dram_top) ↔ [0, dram_top)。
    // 窗 VA 基址是 init 运行期选的（非 0、非恒等）；panic.elf 入口只收
    // `bbs_pa + vbase()` 这一个 arg0，从 bbs 里读出 vbase 后再按 vbase()+pa 访问。
    const uint64_t window_pages = align_up(window_top, 0x1000) >> 12;
    bbs->panic_img_paddr_access_window = { .vpn = win_vbase >> 12, .ppn = 0,
                                 .npages = window_pages,
                                 .access = { .is_kernel = 1, .is_writeable = 1,
                                             .is_readable = 1, .is_executable = 0,
                                             .is_global = 1, .cache_strategy = WB } };
    bbs->dram_top                   = window_top;
    bbs->panic_img_entry_addr       = entry;
    bbs->panic_table_root           = panic_root.get_root();
    bbs->panic_stack_top            = stack_top;
    bbs->GS_complex_base            = 0;   // MVP 不用
    bbs->pages_arr_base             = page_allocator_v2::get_mem_map_pbase();
    bbs->pages_arr_entries          = 0;   // fill_mem_view_handoff 填
    bbs->phymem_segments_off        = 0;
    bbs->phymem_segments_count      = 0;
    bbs->mem_view_flags             = window_ok ? PANIC_MEM_VIEW_LOW_WINDOW : 0;
    bbs->screen                     = bootinfo_graphic_info_t{};
    bbs->gop                        = vm_interval{};
    bbs->kernel_dot_matrix_base     = 0;   // MVP 不打点阵
    bbs->kernel_dot_matrix_width_base = 0; // 同上（全/半角位图）
    bbs->will[0]                    = '\0';
    // HPET：Phase 1 已经用 XSDT 解析过并与 init 自己的时基绑定；这里交接
    // 同一次解析结果（不是重新爬表）。panic 侧只读、不写 GEN_CONFIG。
    bbs->hpet_mmio_pa               = g_init_hpet_pa;
    // XSDT：Phase 1a 定格过一次（g_init_xsdt_pbase），panic 的 NVMe 找盘
    // （MCFG/DMAR）要用同一张表根。0 = 没有 ACPI 2.0，panic 侧降级。
    bbs->xsdt_pa                    = g_init_xsdt_pbase;

    // ── /boot.cfg 清洗态文本（v10）：Phase 2.5 已按实际大小解包 ──
    // 三端唯一事实源；bbs 只交 PA + 实际字节数，不再交任何解析结果。
    // panic 侧用自己的共享解析器读这段文本（owner = PANIC）。
    bbs->boot_cfg_pa       = 0;
    bbs->boot_cfg_size     = 0;
    bbs->boot_cfg_reserved = 0;
    if (g_init_boot_cfg_pa != 0 && g_init_boot_cfg_size != 0) {
        const uint64_t cfg_bytes =
            align_up(static_cast<uint64_t>(g_init_boot_cfg_size), 0x1000);
        if (window_covers(pure_view, pure_count, g_init_boot_cfg_pa,
                          cfg_bytes)) {
            bbs->boot_cfg_pa   = g_init_boot_cfg_pa;
            bbs->boot_cfg_size = g_init_boot_cfg_size;
            init_printk("panic_prepare: boot.cfg pa=0x%lx size=%lu",
                        (unsigned long)g_init_boot_cfg_pa,
                        (unsigned long)g_init_boot_cfg_size);
        } else {
            init_printk("panic_prepare: WARN boot.cfg 0x%lx not covered by "
                        "pa window — panic config unset",
                        (unsigned long)g_init_boot_cfg_pa);
        }
    } else {
        init_printk("panic_prepare: boot.cfg unset "
                    "(init Phase 2.5 did not unpack)");
    }

    // bbs 页本身不再单独 map：它是 freeSystemRam 的一页，已在 C2 的窗里。
    // （单独 map 会与整段窗重叠，KMMU 直接拒绝。）
    fill_mem_view_handoff(bbs, pure_view, pure_count);
    fill_kernel_identity(bbs);

    // ── G. 屏幕 / 字库：panic 世界的取证面 ──
    //   cell_matrix 不再由 init 预分配：panic.elf 的页框 MM 已就绪，由它按
    //   真实分辨率自己向 panic_pmem 要页（本文件只交接几何与字库物理地址）。
    handover_screen(&P4, win_vbase, header, bbs);
    handover_font(bbs, pure_view, pure_count);

    // ── E2. P4 配方交接（v6）：锚点槽 + arena + 台账 + CRC + 封印 ──
    //   顺序不可换：必须等所有 map 完成（窗 / 映像 / 蹦床 / GOP）之后导出，
    //   否则台账少条目 → panic 重建出来的账与页表脱钩。
    //   失败不 halt：panic 世界仍能靠预铺页表跑（只读取证），只是不能再 map。
    if (fill_partition_handoff(bbs, &P4, image_end) != 0) {
        init_printk("panic_prepare: WARN partition handoff failed "
                    "(panic keeps read-only view)");
    }

    // ── F. kernel_tmp_table 低半槽 0：蹦床恒等映射（E4 起跳）──
    //    P2 只克隆 P1 的 [64..255]，PML4[0] 不会自动存在——必须显式补。
    if (kernel_tmp_root->mark_foreign(0, 0) != 0) return SRC_LOC();
    {
        pgaccess acc = { .is_kernel = 1, .is_writeable = 0, .is_readable = 1,
                         .is_executable = 1, .is_global = 1, .cache_strategy = WB };
        if (mmu_map_foreign_identity_4k(kernel_tmp_root->get_root(),
                                        PANIC_TRAMPOLINE_PA, acc) != 0) {
            init_printk("panic_prepare: kernel_tmp trampoline identity map failed");
            return SRC_LOC();
        }
    }

    s_bbs_pa       = bbs_pa;
    s_phyacc_vbase = win_vbase;   // 运行期选定的窗基址（非恒等）

    init_printk("panic_prepare: done bbs=0x%lx root=0x%lx entry=0x%lx "
                "tramp=0x%lx win=0x%lx COM1=0x%x",
                (unsigned long)bbs_pa, (unsigned long)bbs->panic_table_root,
                (unsigned long)entry, (unsigned long)PANIC_TRAMPOLINE_PA,
                (unsigned long)win_vbase, (unsigned)bbs->COM1_port_addr);
    return 0;
}
