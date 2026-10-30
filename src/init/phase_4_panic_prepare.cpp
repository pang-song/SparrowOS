#include "init/panic_prepare.h"
#include "abi/asset_names.h"
#include "abi/panic_v2.h"
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"  // GlobalBasicGraphicInfoType（透传 payload）
#include "arch/x86_64/core_hardwares/serial_port.h"   // g_uart_base_port（loader 包字段权威值）
#include "init/init_asset_registry.h"         // g_asset_registry（kimg 资产）
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "init/page_allocator_v2.h"
#include "shell/shell_screen.h"               // SHELL_SCREEN_CELL_BYTES_RESERVED（arena 口径）
#include "unifont_embed.h"                    // UNIFONT_* 布局契约（与 panic.elf 同一份常量）
#include "util/OS_utils.h"
#include "init/util/printk.h"
#include <elf.h>
#include <stddef.h>

// 与 panic_trampoline.asm 的硬编码偏移是契约：bbs 是 4K 页，蹦床切表后从
// [rdi + PANIC_BBS_OFF_STACK_TOP] 装 rsp。布局漂了必须在编译期炸。
static_assert(offsetof(panic_bbs_t, panic_stack_top) == 216,
              "panic_bbs_t::panic_stack_top offset changed; sync panic_trampoline.asm");
static_assert(sizeof(panic_bbs_t) <= 0x1000, "panic_bbs_t must fit one 4K page");

// ============================================================================
// phase_4_panic_prepare — panic.elf 世界预铺（MVP）
// ============================================================================
// 设计见 Docs/Panic/panic_elf_draft.md + Docs/init_v2/init_v4_mmu_root_partition_draft.md §六。
// 本文件是"刻意走弯路"的落点：蹦床不靠约定符号，而是像考古一样按 section 名
// 从 kimg 里扫出来——名字本身就是契约，值得多写这几行。
//
// 顺序（不可换）：
//   A. MAXPHYADDR 闸门（>46 → fail-closed，64TB 与恒等窗重叠）
//   B. 蹦床页：kimg 扫 ".panic_trampoline" → 拷到 0x80000（<1MB 恒等）
//   C. panic_table（T3）+ P4：低半槽覆盖恒等页，slot 128 覆盖 64TB 映像
//   D. /panic.elf 装载（PT_LOAD → panic_property 物理页 + 映射）
//   E. bbs 4K 页（panic_bbs）：填静态字段
//   F. kernel_tmp_table 低半槽 0 补一条蹦床恒等映射（E4 起跳，别赌 loader 残留）
// ============================================================================

namespace {

phyaddr_t s_bbs_pa        = 0;
vaddr_t   s_phyacc_vbase  = 0;    // MVP：恒等（VA == PA）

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
        ksystemramcpy(const_cast<uint8_t*>(elf + sh[i].sh_offset), dst,
                      sh[i].sh_size);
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
                            vaddr_t* entry_out, vaddr_t* stack_top_out)
{
    if (!p4 || !em || !entry_out || !stack_top_out) return SRC_LOC();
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
            ksystemramcpy(const_cast<uint8_t*>(elf + ph[i].p_offset),
                          reinterpret_cast<void*>(PHYACC_VA(pa)), ph[i].p_filesz);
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
// 恒等口径：panic_table 低半是物理视图（vpn == ppn），bbs 里交出去的每个 PA，
// panic.elf 都用「窗口基址 + PA」合成访问地址。这里映射的页必须与这个口径一致，
// 否则 panic.elf 那边第一次解引用就 #PF（会以 PANIC-IN-PANIC 的形式现形）。

// 恒等映射 [pa, pa+bytes)；页对齐向下取整，保证非页对齐的符号也能整块可读。
loc_code_t map_identity(mmu_partition* p4, phyaddr_t pa, uint64_t bytes,
                        pgaccess acc, const char* what)
{
    if (p4 == nullptr || bytes == 0) return SRC_LOC();
    const phyaddr_t base = pa & ~0xFFFULL;
    const uint64_t  end  = align_up(pa + bytes, 0x1000);
    const vm_interval iv = { .vpn    = base >> 12,
                             .ppn    = base >> 12,
                             .npages = (end - base) >> 12,
                             .access = acc };
    const loc_code_t rc = p4->map(iv);
    if (rc != 0)
        init_printk("panic_prepare: %s identity map fail loc=0x%lx", what,
                    (unsigned long)rc);
    return rc;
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

// kimg（kernel.elf 瞬态映像）内容基址。符号定位从它的 .symtab 读——
// 比 /ksymbols.bin 强的地方是有 st_size：字库两块的长度可以直接对账。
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

// 屏幕：几何进 bbs->screen，帧缓冲以 WC + 恒等映射进 panic_table（bbs->gop）。
void handover_screen(mmu_partition* p4, const BootInfoHeader_v2* header,
                     panic_bbs_t* bbs)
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

    if (map_identity(p4, gfx->FrameBufferBase, need, KSPACE_RW_WC_ACCESS, "gop fb") != 0)
        return;

    bbs->screen = bootinfo_graphic_info_t{};
    bbs->screen.horizentalResolution = gfx->horizentalResolution;
    bbs->screen.verticalResolution   = height;
    bbs->screen.pixelFormat          = gfx->pixelFormat;
    bbs->screen.PixelsPerScanLine    = gfx->PixelsPerScanLine;
    bbs->screen.FrameBufferBase      = gfx->FrameBufferBase;
    bbs->screen.FrameBufferSize      = (uint32_t)need;

    const phyaddr_t fb = gfx->FrameBufferBase;
    bbs->gop = { .vpn    = fb >> 12,
                 .ppn    = fb >> 12,
                 .npages = align_up(need, 0x1000) >> 12,
                 .access = KSPACE_RW_WC_ACCESS };

    init_printk("panic_screen: fb=0x%lx %lux%lu pitch=%lu fmt=%lu npages=%lu",
                (unsigned long)fb,
                (unsigned long)bbs->screen.horizentalResolution,
                (unsigned long)bbs->screen.verticalResolution,
                (unsigned long)bbs->screen.PixelsPerScanLine,
                (unsigned long)bbs->screen.pixelFormat,
                (unsigned long)bbs->gop.npages);
}

// 字库：kernel.elf .rodata 里的 unifont_plane0 / unifont_width，按符号定位后
// 直接借物理页（不拷贝），以 WB + 恒等映射进 panic_table。
void handover_font(mmu_partition* p4, panic_bbs_t* bbs)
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

    pgaccess ro = { .is_kernel = 1, .is_writeable = 0, .is_readable = 1,
                    .is_executable = 0, .is_global = 1, .cache_strategy = WB };
    init_printk("panic_font: plane0 pa=0x%lx (0x%lx B) width pa=0x%lx (0x%lx B)",
                (unsigned long)plane_pa, (unsigned long)plane_bytes,
                (unsigned long)width_pa, (unsigned long)width_bytes);

    if (map_identity(p4, plane_pa, plane_bytes, ro, "font plane0") != 0) return;

    // 两个符号在 .rodata 里是连排的（同一 TU），plane0 的映射经常已经盖住了
    // width 的起始页。KMMU 对重叠区间直接报错，所以这里只补"没被盖住"的尾巴，
    // 已覆盖就静默跳过 —— 不猜符号间距，也不重复 map。
    const uint64_t plane_hi = align_up(plane_pa + plane_bytes, 0x1000);
    const uint64_t width_hi = align_up(width_pa + width_bytes, 0x1000);
    uint64_t width_lo = width_pa & ~0xFFFULL;
    if (width_lo < plane_hi) width_lo = plane_hi;    // 前段已被 plane0 的映射覆盖
    if (width_lo < width_hi) {
        if (map_identity(p4, width_lo, width_hi - width_lo, ro, "font width") != 0) return;
    }

    bbs->kernel_dot_matrix_base       = plane_pa;
    bbs->kernel_dot_matrix_width_base = width_pa;
    init_printk("panic_font: mapped [0x%lx, 0x%lx) + [0x%lx, 0x%lx)",
                (unsigned long)(plane_pa & ~0xFFFULL), (unsigned long)plane_hi,
                (unsigned long)width_lo, (unsigned long)width_hi);
}

// cell_matrix 空间：panic 世界没有堆，shell_screen 的 new[] 只从这块 bump。
// 尺寸按真实分辨率算，留 SHELL_SCREEN_CELL_BYTES_RESERVED 的余量。
void handover_cell_matrix(mmu_partition* p4, panic_bbs_t* bbs)
{
    const uint32_t cols = bbs->screen.horizentalResolution / (UNIFONT_CELL_H / 2);
    const uint32_t rows = bbs->screen.verticalResolution / UNIFONT_CELL_H;
    if (cols == 0 || rows == 0) {
        init_printk("panic_arena: no screen grid (%ux%u), skip", cols, rows);
        return;
    }
    const uint64_t bytes = (uint64_t)cols * rows * SHELL_SCREEN_CELL_BYTES_RESERVED;
    if (bytes > 8ull * 1024 * 1024) {   // 病态分辨率：宁可没有矩阵，也不吃 8MB+
        init_printk("panic_arena: %lu B too large, skip", (unsigned long)bytes);
        return;
    }
    const uint64_t npg = align_up(bytes, 0x1000) >> 12;
    const phyaddr_t pa = page_allocator_v2::free_ram_explore(npg, 12);
    if (pa == 0) {
        init_printk("panic_arena: OOM (%lu pages)", (unsigned long)npg);
        return;
    }
    if (page_allocator_v2::pages_set({pa, npg << 12}, page_state_t::panic_property) != 0) {
        init_printk("panic_arena: pages_set failed");
        return;
    }
    ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(pa)), 0, npg << 12);
    if (map_identity(p4, pa, npg << 12, KSPACE_RW_ACCESS, "cell_matrix") != 0) return;

    bbs->cell_matrix_arena = { .vpn    = pa >> 12,
                               .ppn    = pa >> 12,
                               .npages = npg,
                               .access = KSPACE_RW_ACCESS };
    init_printk("panic_arena: %u x %u cells, %lu B @ 0x%lx (%lu pages)",
                cols, rows, (unsigned long)bytes, (unsigned long)pa,
                (unsigned long)npg);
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
        init_printk("panic_prepare: MAXPHYADDR>46 collides with 64TB image — fail-closed");
        return SRC_LOC();
    }

    // ── B. 蹦床页（从 kimg 按 section 名扫）──
    if (copy_trampoline_from_kimg() != 0) return SRC_LOC();

    // ── C. panic_table（T3）+ P4：低半槽 [0] + 64TB 映像槽 [128] ──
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

    // ── D. /panic.elf 映像 ──
    vaddr_t entry = 0;
    vaddr_t stack_top = 0;
    if (load_panic_image(&P4, em, &entry, &stack_top) != 0) return SRC_LOC();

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
    ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(bbs_pa)), 0, 0x1000);

    panic_bbs_t* bbs = reinterpret_cast<panic_bbs_t*>(PHYACC_VA(bbs_pa));
    bbs->magic                     = PANIC_BBS_MAGIC;
    bbs->version                   = PANIC_BBS_VERSION;
    bbs->logical_processor_count   = header->logical_processor_count;
    bbs->whistle_blowser_x2apic_id = 0;    // kernel 发动 panic 时写
    bbs->pages_arr_segs_count      = 0;    // MVP：不做 mem_map 段描述
    bbs->COM1_port_addr            = g_uart_base_port;   // loader 包字段权威值
    for (uint32_t i = 0; i < 4; i++) bbs->kimg_4_sges[i] = vm_interval{};
    // 物理访问窗口（MVP = 恒等）：panic.elf 只经它读 bbs 这一页
    bbs->paddr_access_window = { .vpn = bbs_pa >> 12, .ppn = bbs_pa >> 12,
                                 .npages = 1,
                                 .access = { .is_kernel = 1, .is_writeable = 1,
                                             .is_readable = 1, .is_executable = 0,
                                             .is_global = 1, .cache_strategy = WB } };
    bbs->panic_img_entry_addr       = entry;
    bbs->panic_img_paddr_access_img = PANIC_IMG_BASE;
    bbs->panic_table_root           = panic_root.get_root();
    bbs->panic_stack_top            = stack_top;
    bbs->GS_complex_base            = 0;   // MVP 不用
    bbs->pages_arr_base             = page_allocator_v2::get_mem_map_pbase();
    bbs->segs_descriptor_off        = 0;   // MVP 无段描述数组
    bbs->screen                     = bootinfo_graphic_info_t{};
    bbs->gop                        = vm_interval{};
    bbs->kernel_dot_matrix_base     = 0;   // MVP 不打点阵
    bbs->kernel_dot_matrix_width_base = 0; // 同上（全/半角位图）
    bbs->cell_matrix_arena          = vm_interval{};
    bbs->will[0]                    = '\0';

    // bbs 恒等页进 panic_table（panic.elf 经 arg1+PA 读）
    {
        const vm_interval iv = { .vpn = bbs_pa >> 12, .ppn = bbs_pa >> 12,
                                 .npages = 1, .access = bbs->paddr_access_window.access };
        if (P4.map(iv) != 0) {
            init_printk("panic_prepare: P4 map bbs failed");
            return SRC_LOC();
        }
    }

    // ── G. 屏幕 / 字库 / cell_matrix：panic 世界的取证面 ──
    //   顺序有意义：arena 的尺寸依赖 screen 的几何，所以 screen 先落。
    handover_screen(&P4, header, bbs);
    handover_font(&P4, bbs);
    handover_cell_matrix(&P4, bbs);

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
    s_phyacc_vbase = 0;   // 恒等

    init_printk("panic_prepare: done bbs=0x%lx root=0x%lx entry=0x%lx "
                "tramp=0x%lx COM1=0x%x",
                (unsigned long)bbs_pa, (unsigned long)bbs->panic_table_root,
                (unsigned long)entry, (unsigned long)PANIC_TRAMPOLINE_PA,
                (unsigned)bbs->COM1_port_addr);
    return 0;
}
