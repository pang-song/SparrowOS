#include "init/panic_prepare.h"
#include "abi/asset_names.h"
#include "abi/panic_v2.h"
#include "arch/x86_64/core_hardwares/serial_port.h"   // g_uart_base_port（loader 包字段权威值）
#include "init/init_asset_registry.h"         // g_asset_registry（kimg 资产）
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "init/page_allocator_v2.h"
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
