#include "boot/panic_window_check.h"

#include <stdint.h>

#include "abi/panic_v2.h"
#include "arch/x86_64/abi/pgtable45.h"
#include "boot/panic_v2.h"
#include "log/init_printk.h"
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"
#include "unifont_embed.h"

// ════════════════════════════════════════════════════════════════════
// panic_window_check.cpp — “init 预铺的物理访问窗口” boot 期验收
//
// 为什么需要：
//   panic.elf 不再枚举/重建地址空间，它相信 init 交来的两样东西：
//     · bbs->pages_arr_base / intervals（页框账本）
//     · 低半恒等窗（VA == PA）覆盖全部可 dump RAM
//   这两样错了，panic 现场第一次解引用就是 #PF → nested panic。
//   因此在 kernel 正常启动时，用**它自己的高半页表**做一次交叉抽查：
//   VA --(kernel 页表)--> PA --(主窗口)--> 同字节；且 PA 在 panic 表里有
//   VA==PA 的 RW/WB 叶子。任何一步不等就喊出来（不 halt，kernel 本身没坏）。
//
// 实现刻意“手动遍历”：不调用 KspacePageTable 的翻译接口，避免用被测代码
// 证明被测代码。位域/大页/权限全部按 pgtable45.h 的字面定义读。
// ════════════════════════════════════════════════════════════════════

namespace {

// 与 init/panic_prepare.h 的 PANIC_TRAMPOLINE_PA 同值。这里不 include 那个
// 头（它会把 init 侧 MMU/phase 上下文拖进 kernel.elf），只钉住跨世界常量。
constexpr phyaddr_t kPanicTrampolinePa = 0x80000;

struct leaf_t {
    bool      present;
    bool      writable;
    bool      executable;
    bool      large;
    bool      cache_wb;   ///< PWT=PCD=PAT=0（正常 WB）
    phyaddr_t pa;         ///< 该 VA 的完整物理地址（含页内偏移）
    uint64_t  page_size;  ///< 4K / 2M / 1G
};

void fill_flags(leaf_t* o, bool w, bool x, bool large, bool pwt, bool pcd, bool pat)
{
    o->writable   = w;
    o->executable = x;
    o->large      = large;
    o->cache_wb   = (!pwt && !pcd && !pat);
}

// 手动走四级页表。root_pa 是 PML4 物理基址；va 由调用方保证 canonical。
bool walk(phyaddr_t root_pa, vaddr_t va, leaf_t* out)
{
    if (out == nullptr || root_pa == 0) return false;
    *out = leaf_t{};

    const PageTableEntryUnion* pml4 =
        reinterpret_cast<const PageTableEntryUnion*>(PHYACC_VA(root_pa));
    const uint32_t i4 = (uint32_t)((va >> 39) & 0x1FF);
    const PageTableEntryUnion e4 = pml4[i4];
    if (!e4.pml4.present) return false;

    const PageTableEntryUnion* pdpt = reinterpret_cast<const PageTableEntryUnion*>(
        PHYACC_VA((phyaddr_t)e4.pml4.pdpte_addr << 12));
    const uint32_t i3 = (uint32_t)((va >> 30) & 0x1FF);
    const PageTableEntryUnion e3 = pdpt[i3];
    if (!e3.pdpte.present) return false;
    if (e3.pdpte.large) {
        out->present   = true;
        out->page_size = 1ull << 30;
        out->pa = ((phyaddr_t)e3.pdpte1GB._1GB_Addr << 30) + (va & ((1ull << 30) - 1));
        fill_flags(out, e3.pdpte1GB.RWbit, !e3.pdpte1GB.EXECUTE_DENY, true,
                   e3.pdpte1GB.PWT, e3.pdpte1GB.PCD, e3.pdpte1GB.PAT);
        return true;
    }

    const PageTableEntryUnion* pd = reinterpret_cast<const PageTableEntryUnion*>(
        PHYACC_VA((phyaddr_t)e3.pdpte.PD_addr << 12));
    const uint32_t i2 = (uint32_t)((va >> 21) & 0x1FF);
    const PageTableEntryUnion e2 = pd[i2];
    if (!e2.pde.present) return false;
    if (e2.pde2MB.large) {
        out->present   = true;
        out->page_size = 1ull << 21;
        out->pa = ((phyaddr_t)e2.pde2MB._2mb_Addr << 21) + (va & ((1ull << 21) - 1));
        fill_flags(out, e2.pde2MB.RWbit, !e2.pde2MB.EXECUTE_DENY, true,
                   e2.pde2MB.PWT, e2.pde2MB.PCD, e2.pde2MB.PAT);
        return true;
    }

    const PageTableEntryUnion* pt = reinterpret_cast<const PageTableEntryUnion*>(
        PHYACC_VA((phyaddr_t)e2.pde.pt_addr << 12));
    const uint32_t i1 = (uint32_t)((va >> 12) & 0x1FF);
    const PageTableEntryUnion e1 = pt[i1];
    if (!e1.pte.present) return false;
    out->present   = true;
    out->page_size = 1ull << 12;
    out->pa = ((phyaddr_t)e1.pte.page_addr << 12) + (va & 0xFFF);
    fill_flags(out, e1.pte.RWbit, !e1.pte.EXECUTE_DENY, false,
               e1.pte.PWT, e1.pte.PCD, e1.pte.PAT);
    return true;
}

bool bytes_equal(const void* a, const void* b, uint64_t n)
{
    const volatile uint8_t* pa = static_cast<const volatile uint8_t*>(a);
    const volatile uint8_t* pb = static_cast<const volatile uint8_t*>(b);
    for (uint64_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return false;
    }
    return true;
}

// 故意放在 .rodata 且保持“used”：抽样必须命中一段非零、可辨识的只读数据。
__attribute__((used)) static const char kRoProbe[] =
    "SPARROWOS-PANIC-WINDOW-RODATA-PROBE-0123456789";

struct sample_t {
    const char* name;
    vaddr_t     va;
    uint64_t    len;
};

}  // namespace

void panic_window_check()
{
    const panic_bbs_t* bbs = panic_v2_bbs();
    if (bbs == nullptr) {
        init_printk("panic_window: skipped (bbs absent)");
        return;
    }
    if (bbs->magic != PANIC_BBS_MAGIC || bbs->version != PANIC_BBS_VERSION) {
        init_printk("panic_window: bbs bad magic/version (magic=0x%lx ver=%u)",
                    (unsigned long)bbs->magic, (unsigned)bbs->version);
        return;
    }
    if (gKernelSpace == nullptr || g_kernel_space_root_pa == 0) {
        init_printk("panic_window: skipped (gKernelSpace not ready)");
        return;
    }

    const phyaddr_t kernel_root = gKernelSpace->get_root_table_phybase();
    const phyaddr_t panic_root  = bbs->panic_table_root;
    if (kernel_root == 0 || panic_root == 0) {
        init_printk("panic_window: skipped (root pa missing k=0x%lx p=0x%lx)",
                    (unsigned long)kernel_root, (unsigned long)panic_root);
        return;
    }

    uint64_t cr3 = 0;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    const bool cr3_ok = ((cr3 & ~0xFFFull) == kernel_root);

    // ── 1. .text / .rodata 抽样：VA→PA→主窗口同字节；PA 在 panic 表里恒等 ──
    const sample_t samples[] = {
        { "text",    reinterpret_cast<vaddr_t>(&panic_window_check), 64 },
        { "rodata",  reinterpret_cast<vaddr_t>(&kRoProbe[0]), 32 },
        { "unifont", reinterpret_cast<vaddr_t>(&unifont_plane0[0x41 * UNIFONT_CELL_BYTES]), 32 },
    };

    uint32_t ok_samples = 0;
    for (const sample_t& s : samples) {
        leaf_t k{};
        if (!walk(kernel_root, s.va, &k) || !k.present) {
            init_printk("panic_window: %s va=0x%lx not mapped in gKernelSpace",
                        s.name, (unsigned long)s.va);
            continue;
        }

        // kernel 主窗口（[0,dram_top) 直映射）必须看到同一个 PA。
        leaf_t w{};
        if (!walk(kernel_root, (vaddr_t)(main_window_vbase + k.pa), &w) ||
            !w.present || w.pa != k.pa) {
            init_printk("panic_window: %s pa=0x%lx not reachable via main window",
                        s.name, (unsigned long)k.pa);
            continue;
        }
        if (!bytes_equal(reinterpret_cast<const void*>(s.va),
                         reinterpret_cast<const void*>(main_window_vbase + k.pa),
                         s.len)) {
            init_printk("panic_window: %s va=0x%lx vs pa=0x%lx bytes differ",
                        s.name, (unsigned long)s.va, (unsigned long)k.pa);
            continue;
        }

        // init 预铺的 panic_table：同一 PA 必须有 VA==PA 的 RW/WB 叶子。
        leaf_t p{};
        if (!walk(panic_root, k.pa, &p) || !p.present || p.pa != k.pa ||
            !p.writable || !p.cache_wb) {
            init_printk("panic_window: %s pa=0x%lx panic-table leaf bad "
                        "(present=%u pa=0x%lx w=%u wb=%u)",
                        s.name, (unsigned long)k.pa, (unsigned)p.present,
                        (unsigned long)p.pa, (unsigned)p.writable,
                        (unsigned)p.cache_wb);
            continue;
        }

        ++ok_samples;
    }

    // ── 2. 蹦床：gKernelSpace 与 panic_table 都必须有 RX 恒等页 ──
    bool tramp_k = false;
    bool tramp_p = false;
    {
        leaf_t k{};
        tramp_k = walk(kernel_root, kPanicTrampolinePa, &k) && k.present &&
                  k.pa == kPanicTrampolinePa && k.executable;
        if (!tramp_k) {
            init_printk("panic_window: trampoline NOT executable/mapped in gKernelSpace "
                        "(va=0x%lx)", (unsigned long)kPanicTrampolinePa);
        }
        leaf_t p{};
        tramp_p = walk(panic_root, kPanicTrampolinePa, &p) && p.present &&
                  p.pa == kPanicTrampolinePa && p.executable;
        if (!tramp_p) {
            init_printk("panic_window: trampoline NOT executable/mapped in panic_table "
                        "(va=0x%lx)", (unsigned long)kPanicTrampolinePa);
        }
    }

    // ── 3. 页框账本：mem_map 首/末页在 panic 恒等窗里可访问 ──
    bool ledger_ok = false;
    if (bbs->pages_arr_base != 0 && bbs->pages_arr_entries != 0) {
        const phyaddr_t base = bbs->pages_arr_base;
        const phyaddr_t last = base + (bbs->pages_arr_entries - 1) * 0x1000;
        leaf_t b{};
        leaf_t l{};
        ledger_ok = walk(panic_root, base, &b) && b.present && b.pa == base &&
                    walk(panic_root, last, &l) && l.present && l.pa == last;
        if (!ledger_ok) {
            init_printk("panic_window: ledger pages not identity-mapped in panic_table "
                        "(base=0x%lx last=0x%lx entries=%lu)",
                        (unsigned long)base, (unsigned long)last,
                        (unsigned long)bbs->pages_arr_entries);
        }
    } else {
        init_printk("panic_window: ledger absent (base=0x%lx entries=%lu)",
                    (unsigned long)bbs->pages_arr_base,
                    (unsigned long)bbs->pages_arr_entries);
    }

    init_printk("panic_window: samples=%u/%u cr3=%s tramp_k=%u tramp_p=%u "
                "ledger=%u dram_top=0x%lx flags=0x%lx",
                (unsigned)ok_samples, (unsigned)(sizeof(samples) / sizeof(samples[0])),
                cr3_ok ? "ok" : "MISMATCH",
                (unsigned)tramp_k, (unsigned)tramp_p, (unsigned)ledger_ok,
                (unsigned long)bbs->dram_top, (unsigned long)bbs->mem_view_flags);
    if (!cr3_ok) {
        init_printk("panic_window: CR3=0x%lx != gKernelSpace=0x%lx — "
                    "panic 跳蹦床前必须切表（panic_v2 已加守卫）",
                    (unsigned long)cr3, (unsigned long)kernel_root);
    }
}
