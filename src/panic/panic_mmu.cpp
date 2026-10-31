#include "panic/panic_mmu.h"
#include "init/kernel_mmu.h"        // mmu_root / mmu_partition（与 init.elf 同一份源码）
#include "panic/panic_pmem.h"       // 页框级 MM：页表页的唯一来源
#include "panic/panic_printk.h"

#include <stddef.h>                // size_t（placement new 声明）

// ============================================================================
// panic_mmu.cpp — panic 世界的平台适配 + 分区重建（init.elf 建什么就重建什么）
// ============================================================================
// 两条边界：
//
// 1) 平台回调（mmu_platform）—— 这是 kernel_mmu.cpp 平台中立的落点：
//      · alloc_page：panic_pmem_alloc(1, 12, kernel_pgtable)。**必须**记
//        kernel_pgtable：它同时是 panic_pmem 的"禁止消费"位，保证后续分配
//        绝不会把页表页当数据页偷走；
//      · free_page ：空实现。panic 世界不回收（回收本身可能是第二处故障源），
//        mmu_partition::unmap 的回收动作在这里退化成"只清叶子"；
//      · pa_to_va  ：g_pa_window_vbase + pa（bbs 交接的物理访问窗，非恒等）。
//    页表页 PA 一定落在 [0, dram_top)，所以窗一定覆盖得到（init 已整段铺好）。
//
// 2) 重建配方 —— 与 init phase_4 的调用序列逐条对应（见该文件 E2 段注释）。
//    台账是字节级移交的（bbs 页尾 vm_interval[]），重建用的是 adopt_entry：
//    **只登记、不重铺**（页表是 init 建好的成品；重铺会撞 present 叶子）。
//    封印位照抄：init 封了，panic 也封——成品表运行期只读。
//
// 重建之后 P4 是冻结的证据模型；panic 真正需要新增映射时用同一根上的空闲槽
// （129..255，init 把 0..128 claim 了、256..511 标 foreign）另开运行期分区。
// ============================================================================

// 物理窗基址（main.cpp 在自指引导里定格；必须早于任何 mmu 操作）。
extern vaddr_t g_pa_window_vbase;

// placement new 由 backend_screen.cpp 提供（panic 世界不引 <new>）。
void* operator new(size_t, void* p) noexcept;

namespace {

// ── 运行期分区使用 init 留下的空闲槽：0..128 已归 P4，256..511 标 foreign ──
constexpr uint16_t kRuntimeSlotLo = 129;
constexpr uint16_t kRuntimeSlotHi = 255;

// 对账抽样步长：每 1GiB 采样一页（外加每段首末页）——窗有 10GB 也只走十几页。
constexpr uint64_t kVerifyStepPages = (1ULL << 30) / 0x1000;

// ── 静态存储 + placement new（panic 世界禁全局 C++ 构造）──
alignas(mmu_root)      unsigned char g_root_storage[sizeof(mmu_root)];
alignas(mmu_partition) unsigned char g_p4_storage[sizeof(mmu_partition)];
alignas(mmu_partition) unsigned char g_rt_storage[sizeof(mmu_partition)];

mmu_root*      g_root = nullptr;
mmu_partition* g_p4   = nullptr;   // init 成品表的重建视图（sealed）
mmu_partition* g_rt   = nullptr;   // 运行期分区（未封印，panic 自己的 map 出口）

panic_mmu_stats g_stats = {};
bool            g_rebuild_ok = false;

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

// ── 平台回调（kernel_mmu.cpp 唯一的外部依赖）──
phyaddr_t panic_mmu_alloc_page(void* /*ctx*/)
{
    return panic_pmem_alloc(1, 12, page_state_t::kernel_pgtable);
}

void panic_mmu_free_page(void* /*ctx*/, phyaddr_t /*pa*/)
{
    // 刻意不回收：panic 世界的页面生命周期 = 整机；unmap 只清叶子。
}

void* panic_mmu_pa_to_va(void* /*ctx*/, phyaddr_t pa)
{
    if (g_pa_window_vbase == 0) return nullptr;
    return reinterpret_cast<void*>(g_pa_window_vbase + pa);
}

const mmu_platform kPanicMmuPlatform = {
    .ctx        = nullptr,
    .alloc_page = panic_mmu_alloc_page,
    .free_page  = panic_mmu_free_page,
    .pa_to_va   = panic_mmu_pa_to_va,
};

// 单页对账：台账期望 PA  vs  页表真值（mmu_walk）。
void verify_one(uint32_t idx, const vm_interval& e, uint64_t page_off)
{
    const vaddr_t  va  = e.vbase() + (page_off << 12);
    const phyaddr_t exp = e.pbase() + (page_off << 12);
    phyaddr_t got = 0;
    ++g_stats.verified_pages;
    if (!mmu_walk(g_root->get_root(), va, &got)) {
        if (g_stats.mismatches < 4) {
            panic_log::printk("panic_mmu: MISMATCH ledger[%u] va=0x%lx "
                              "exp=0x%lx got=<not-present>\n",
                              (unsigned)idx, (unsigned long)va,
                              (unsigned long)exp);
        }
        ++g_stats.mismatches;
        return;
    }
    if (got != exp) {
        if (g_stats.mismatches < 4) {
            panic_log::printk("panic_mmu: MISMATCH ledger[%u] va=0x%lx "
                              "exp=0x%lx got=0x%lx\n",
                              (unsigned)idx, (unsigned long)va,
                              (unsigned long)exp, (unsigned long)got);
        }
        ++g_stats.mismatches;
    }
}

// 逐条对账：台账条目 → 页表真值（每 1GiB 一页 + 每段首末页）。
void verify_ledger(const vm_interval* ledger, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        const vm_interval& e = ledger[i];
        if (e.npages == 0) continue;
        // 圈地条目（access 五位全零）没有页表，跳过——不是"不一致"。
        if (!e.access.is_readable && !e.access.is_executable) continue;

        const uint64_t pages = e.npages;
        for (uint64_t p = 0; p < pages; p += kVerifyStepPages) {
            verify_one(i, e, p);
        }
        if ((pages - 1) % kVerifyStepPages != 0) verify_one(i, e, pages - 1);
    }
}

}  // namespace

// ── 平台导出：panic.elf 的 mmu_platform_current() ──────────────────────────
const mmu_platform* mmu_platform_current()
{
    return &kPanicMmuPlatform;
}

// ============================================================================
// panic_mmu_rebuild — init 怎么建，这里就怎么建
// ============================================================================
bool panic_mmu_rebuild(const panic_bbs_t* bbs, uint64_t vbase)
{
    g_rebuild_ok = false;
    g_stats = panic_mmu_stats{};

    if (bbs == nullptr) return false;
    if ((bbs->mem_view_flags & PANIC_MEM_VIEW_MMU) == 0) {
        panic_log::printk("panic_mmu: off (bbs has no v6 partition recipe)\n");
        return false;
    }

    const uint32_t n   = bbs->panic_partition_entries;
    const uint32_t off = bbs->panic_partition_ledger_off;
    if (n == 0 || off < sizeof(panic_bbs_t)) {
        panic_log::printk("panic_mmu: bad recipe entries=%u off=0x%x\n",
                          (unsigned)n, (unsigned)off);
        return false;
    }
    if ((uint64_t)off + (uint64_t)n * sizeof(vm_interval) > 0x1000) {
        panic_log::printk("panic_mmu: ledger overflows bbs page (off=0x%x n=%u)\n",
                          (unsigned)off, (unsigned)n);
        return false;
    }
    const auto* ledger = reinterpret_cast<const vm_interval*>(
        reinterpret_cast<const uint8_t*>(bbs) + off);

    g_stats.entries         = n;
    g_stats.slot_lo         = bbs->panic_partition_slot_lo;
    g_stats.slot_hi         = bbs->panic_partition_slot_hi;
    g_stats.init_ledger_crc = bbs->panic_partition_ledger_crc;
    g_stats.ledger_crc      = fnv1a64(ledger, (uint64_t)n * sizeof(vm_interval));
    g_stats.crc_match       = (g_stats.ledger_crc == g_stats.init_ledger_crc) ? 1 : 0;

    // ── ① adopt 根（F2 校验由 mmu_root 自己做：PML4[256..511] 必须全空）──
    loc_code_t rc = 0;
    g_root = new (g_root_storage) mmu_root(bbs->panic_table_root, &rc);
    if (rc != 0) {
        panic_log::printk("panic_mmu: adopt root 0x%lx failed loc=0x%lx\n",
                          (unsigned long)bbs->panic_table_root, (unsigned long)rc);
        g_root = nullptr;
        return false;
    }
    // ── ② 高半留空（与 init 的 D8 v1 决定一致）──
    if (g_root->mark_foreign(256, 511) != 0) {
        panic_log::printk("panic_mmu: mark_foreign(256..511) failed\n");
        return false;
    }
    // ── ③ claim 同名锚点槽（init 的 P4 是 [0..128]）──
    g_p4 = new (g_p4_storage) mmu_partition(
        g_root, bbs->panic_partition_slot_lo, bbs->panic_partition_slot_hi, &rc);
    if (rc != 0) {
        panic_log::printk("panic_mmu: claim P4[%u..%u] failed loc=0x%lx\n",
                          (unsigned)bbs->panic_partition_slot_lo,
                          (unsigned)bbs->panic_partition_slot_hi,
                          (unsigned long)rc);
        g_p4 = nullptr;
        return false;
    }
    // ── ④ 逐条 adopt 台账（只登记、不重铺：页表是 init 的成品）──
    for (uint32_t i = 0; i < n; ++i) {
        if (g_p4->adopt_entry(ledger[i]) != 0) {
            panic_log::printk("panic_mmu: adopt ledger[%u] v=0x%lx failed\n",
                              (unsigned)i, (unsigned long)ledger[i].vbase());
            return false;
        }
    }
    // ── ⑤ arena + 封印（与 init 交接值逐字一致）──
    if (g_p4->set_arena(bbs->panic_partition_arena_base,
                        bbs->panic_partition_arena_limit) != 0) {
        panic_log::printk("panic_mmu: set_arena [0x%lx,0x%lx) failed\n",
                          (unsigned long)bbs->panic_partition_arena_base,
                          (unsigned long)bbs->panic_partition_arena_limit);
        return false;
    }
    const bool sealed =
        (bbs->panic_partition_flags & PANIC_PARTITION_SEALED) != 0;
    if (sealed) g_p4->seal();
    g_stats.sealed = sealed ? 1 : 0;

    // ── ⑥ 对账：台账 vs 页表真值 ──
    verify_ledger(ledger, n);

    // ── ⑦ 运行期分区：dump 只读取证靠 P4，真正的 map 出口在这里 ──
    g_rt = new (g_rt_storage) mmu_partition(g_root, kRuntimeSlotLo,
                                            kRuntimeSlotHi, &rc);
    if (rc != 0) {
        panic_log::printk("panic_mmu: runtime partition [%u..%u] failed loc=0x%lx\n",
                          (unsigned)kRuntimeSlotLo, (unsigned)kRuntimeSlotHi,
                          (unsigned long)rc);
        g_rt = nullptr;
        return false;
    }

    g_rebuild_ok = true;
    panic_log::printk("panic_mmu: rebuild P4[%u..%u] arena=[0x%lx,0x%lx) "
                      "entries=%lu crc=0x%lx init=0x%lx %s sealed=%u\n",
                      (unsigned)g_stats.slot_lo, (unsigned)g_stats.slot_hi,
                      (unsigned long)g_p4->arena_base(),
                      (unsigned long)g_p4->arena_limit(),
                      (unsigned long)g_stats.entries,
                      (unsigned long)g_stats.ledger_crc,
                      (unsigned long)g_stats.init_ledger_crc,
                      g_stats.crc_match ? "MATCH" : "DIFF",
                      (unsigned)g_stats.sealed);
    // 逐条打印：与 init 的 `panic_mmu: ledger[i] ...` 同一格式，便于逐行对账。
    for (uint32_t i = 0; i < n; ++i) {
        const vm_interval& e = ledger[i];
        panic_log::printk("panic_mmu: ledger[%lu] v=0x%lx p=0x%lx np=%lu "
                          "k=%u w=%u r=%u x=%u g=%u\n",
                          (unsigned long)i, (unsigned long)e.vbase(),
                          (unsigned long)e.pbase(), (unsigned long)e.npages,
                          (unsigned)e.access.is_kernel,
                          (unsigned)e.access.is_writeable,
                          (unsigned)e.access.is_readable,
                          (unsigned)e.access.is_executable,
                          (unsigned)e.access.is_global);
    }
    panic_log::printk("panic_mmu: verify samples=%lu mismatch=%lu\n",
                      (unsigned long)g_stats.verified_pages,
                      (unsigned long)g_stats.mismatches);
    panic_log::printk("panic_mmu: runtime partition [%u..%u] arena=[0x%lx,0x%lx)\n",
                      (unsigned)kRuntimeSlotLo, (unsigned)kRuntimeSlotHi,
                      (unsigned long)g_rt->arena_base(),
                      (unsigned long)g_rt->arena_limit());
    return true;
}

// ============================================================================
// panic_mmu_probe_map — 端到端探针：pmem 出页 → 页表出页 → map → 写读回环
// ============================================================================
bool panic_mmu_probe_map()
{
    if (!g_rebuild_ok || g_rt == nullptr) {
        panic_log::printk("panic_mmu: probe skipped (rebuild not ok)\n");
        return false;
    }

    const phyaddr_t pa = panic_pmem_alloc(1, 12, page_state_t::panic_property);
    if (pa == 0) {
        panic_log::printk("panic_mmu: probe FAIL (no page frame)\n");
        return false;
    }

    const vm_interval req = {
        .vpn    = 0,                    // 哨兵：VA 由分区在 arena 里挑
        .ppn    = pa >> 12,
        .npages = 1,
        .access = KSPACE_RW_ACCESS,
    };
    vaddr_t va = 0;
    const loc_code_t rc = g_rt->vbase_alloc_map(req, &va);
    if (rc != 0) {
        panic_log::printk("panic_mmu: probe FAIL map pa=0x%lx loc=0x%lx\n",
                          (unsigned long)pa, (unsigned long)rc);
        return false;
    }

    // 写读回环：VA 是运行期分区新落的叶子（当前 CR3 = panic_table）。
    constexpr uint64_t kPattern = 0x50414E49434D4D55ULL;   // "PANICMMU"
    volatile uint64_t* cell = reinterpret_cast<volatile uint64_t*>(va);
    *cell = kPattern;
    const uint64_t back = *cell;
    if (back != kPattern) {
        panic_log::printk("panic_mmu: probe FAIL rw va=0x%lx want=0x%lx got=0x%lx\n",
                          (unsigned long)va, (unsigned long)kPattern,
                          (unsigned long)back);
        return false;
    }
    panic_log::printk("panic_mmu: probe map ok va=0x%lx pa=0x%lx np=1 rw=1 "
                      "(page-table pages from panic_pmem)\n",
                      (unsigned long)va, (unsigned long)pa);
    return true;
}

const panic_mmu_stats* panic_mmu_get_stats()
{
    return &g_stats;
}

// ============================================================================
// 运行期 MMIO 映射 — 设备寄存器（HPET / NVMe BAR / ECAM）的唯一入口
// ============================================================================
// 与 probe 的区别：probe 用 WB + 随机页，这里固定 UC（设备 MMIO 的唯一正确
// 缓存策略：WB 打到非 RAM 是错的，WC 只给 framebuffer）。区间按 4K 向上取整，
// 起点必须 4K 对齐——HPET/NVMe BAR 的 ACPI/PCIe 基址天然满足。
bool panic_mmu_map_mmio(phyaddr_t pa, uint64_t bytes, vaddr_t* va_out)
{
    if (va_out == nullptr) return false;
    if (!g_rebuild_ok || g_rt == nullptr) {
        panic_log::printk("panic_mmu: map_mmio skipped (runtime partition off)\n");
        return false;
    }
    if (pa == 0 || (pa & 0xFFF) != 0 || bytes == 0) {
        panic_log::printk("panic_mmu: map_mmio bad req pa=0x%lx bytes=%lu\n",
                          (unsigned long)pa, (unsigned long)bytes);
        return false;
    }
    const uint64_t npages = (bytes + 0xFFFull) >> 12;
    const vm_interval req = {
        .vpn    = 0,                    // 哨兵：VA 由分区在 arena 里挑
        .ppn    = pa >> 12,
        .npages = npages,
        .access = KSPACE_RW_UC_ACCESS,
    };
    vaddr_t va = 0;
    const loc_code_t rc = g_rt->vbase_alloc_map(req, &va);
    if (rc != 0) {
        panic_log::printk("panic_mmu: map_mmio FAIL pa=0x%lx np=%lu loc=0x%lx\n",
                          (unsigned long)pa, (unsigned long)npages,
                          (unsigned long)rc);
        return false;
    }
    *va_out = va;
    return true;
}

bool panic_mmu_unmap_mmio(vaddr_t base)
{
    if (!g_rebuild_ok || g_rt == nullptr || base == 0) return false;
    const loc_code_t rc = g_rt->unmap(base);
    if (rc != 0) {
        panic_log::printk("panic_mmu: unmap_mmio FAIL va=0x%lx loc=0x%lx\n",
                          (unsigned long)base, (unsigned long)rc);
        return false;
    }
    return true;
}

// ============================================================================
// 运行期 RAM：上下各带 guard 洞（大业务栈专用）
// ============================================================================
// 三个动作按"先圈地、后映射"的顺序做，任何一步失败都把已做的撤销：
//   ① reserve(span_lo, guard)                  ← 下洞（not-present）
//   ② map(data_va, pa, bytes, RW/WB)           ← 数据区
//   ③ reserve(data_va + bytes, guard)          ← 上洞（not-present）
// VA 取 arena 顶部：上洞的地址空间上界就是 arena_limit，洞外即 arena 之外，
// 后续 vbase_alloc_map 的 gap search 只在 arena 内找洞，永远不会落进来。
bool panic_mmu_map_guarded_ram(phyaddr_t pa, uint64_t bytes, uint64_t guard_bytes,
                               vaddr_t* data_va, vaddr_t* span_lo,
                               vaddr_t* span_hi)
{
    if (data_va == nullptr || span_lo == nullptr || span_hi == nullptr) return false;
    if (!g_rebuild_ok || g_rt == nullptr) {
        panic_log::printk("panic_mmu: guarded RAM skipped (runtime partition off)\n");
        return false;
    }
    if (pa == 0 || (pa & 0xFFF) != 0 || bytes == 0 || (bytes & 0xFFF) != 0 ||
        guard_bytes == 0 || (guard_bytes & 0xFFF) != 0) {
        panic_log::printk("panic_mmu: guarded RAM bad req pa=0x%lx bytes=%lu "
                          "guard=%lu\n",
                          (unsigned long)pa, (unsigned long)bytes,
                          (unsigned long)guard_bytes);
        return false;
    }

    // 运行期分区挂的是低半 canonical 槽（129..255，0x408000000000..0x800000000000），
    // 这里直接用 64 位 VA 算术；kernel_mmu.cpp 的 va_to48/va_from48 是它的内部
    // 工具函数（static），本文件不复用——高半符号扩展在这段区间里不会出现。
    const uint64_t total = guard_bytes + bytes + guard_bytes;
    const uint64_t hi    = (uint64_t)g_rt->arena_limit();
    const uint64_t lo0   = (uint64_t)g_rt->arena_base();
    if (hi <= lo0 || total > hi - lo0) return false;

    const uint64_t lo = (hi - total) & ~(uint64_t)0xFFF;
    const vaddr_t data = (vaddr_t)(lo + guard_bytes);
    const vaddr_t glo  = (vaddr_t)lo;
    const vaddr_t ghi  = (vaddr_t)(lo + guard_bytes + bytes);

    // ① 下洞
    if (g_rt->reserve(glo, guard_bytes) != 0) {
        panic_log::printk("panic_mmu: guarded RAM reserve_lo FAIL va=0x%lx\n",
                          (unsigned long)glo);
        return false;
    }
    // ② 数据区
    const vm_interval req = {
        .vpn    = (uint64_t)(data >> 12),
        .ppn    = pa >> 12,
        .npages = bytes >> 12,
        .access = KSPACE_RW_ACCESS,
    };
    if (g_rt->map(req) != 0) {
        (void)g_rt->unmap(glo);
        panic_log::printk("panic_mmu: guarded RAM map FAIL va=0x%lx np=%lu\n",
                          (unsigned long)data, (unsigned long)(bytes >> 12));
        return false;
    }
    // ③ 上洞
    if (g_rt->reserve(ghi, guard_bytes) != 0) {
        (void)g_rt->unmap(data);
        (void)g_rt->unmap(glo);
        panic_log::printk("panic_mmu: guarded RAM reserve_hi FAIL va=0x%lx\n",
                          (unsigned long)ghi);
        return false;
    }

    *data_va = data;
    *span_lo = glo;
    *span_hi = (vaddr_t)(lo + total);
    return true;
}
