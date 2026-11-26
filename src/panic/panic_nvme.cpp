// ════════════════════════════════════════════════════════════════════
// panic_nvme.cpp — panic.elf 的 NVMe 平台实现 + 找盘 + 一台控制器 bring-up
//
// 三件事，按顺序：
//   1) 平台面：nvme::platform（DMA / MMIO / 时间 / 日志）+ nvme::scan_platform
//      （ACPI/PCIe 探查面）。两者都落在 panic 世界已有的三件基础设施上：
//      panic_pmem（页框）+ bbs 物理访问窗（vbase + pa）+ 运行期 UC 分区。
//   2) 找盘：nvme::dmar_disable + nvme::scan_pcie_nvme（与 init.elf 同一份）。
//   3) 选一台盘：逐台 new + init，第一台 CTRL_READY 且有命名空间的就停手。
//
// 为什么不回收、不重试、不 halt：
//   · panic 是终态，页框/映射还给谁都没人再用 —— 回收只会多出第二个故障源；
//   · 找不到盘 = 没有 dump 信道，串口/屏幕仍是完整出口，所以只降级；
//   · 任何一层失败都打日志（带 stage/detail），让宿主从串口就能定位是
//     "没 DMAR 表 / 没 MCFG / BAR 没分配 / 控制器没起来"的哪一段。
//
// 时序前提（main.cpp 里保证）：MMU 重建 + 时间源就绪之后再调 probe()。
// ════════════════════════════════════════════════════════════════════
#include "panic/panic_nvme.h"

#include "panic/panic_heap.h"       // 128MiB 堆（controller 对象 + 台账节点）
#include "panic/panic_mmu.h"        // 运行期 UC 映射（BAR / ECAM / DMAR）
#include "panic/panic_pmem.h"       // DMA 页框（页框账本唯一出口）
#include "panic/panic_printk.h"     // 日志（vprintkv2）
#include "panic/panic_time.h"       // now_us / delay_us

#include "init/core_hardwares/nvme/nvme_pci_scan.h"

#include "log/vprintkv2.h"

#include <stddef.h>                 // size_t（placement new 声明）

// bbs 物理访问窗基址（panic.elf 的唯一口径，main.cpp 定义）。
extern vaddr_t g_pa_window_vbase;

// placement new：必须在全局命名空间声明（定义在 backend_screen.cpp）。
void* operator new(size_t, void* p) noexcept;

namespace {

constexpr uint64_t kPageBytes = 0x1000;

// ── 全局状态（单线程、无锁；construction 一律在 probe() 里显式做）──
nvme::scan_result g_scan = {};      // POD：不用构造
// 静态数组而不是增长容器：panic 世界每次 new 都是新的失败面，
// 上限（8 控 / 16 ns）远超取证机器上真正会有的盘数。
nvme::controller* g_ctrls[panic_nvme::max_controllers] = {};
blk::device*      g_ns[panic_nvme::max_namespaces] = {};
uint32_t          g_ctrl_count = 0;
uint32_t          g_ns_count   = 0;
panic_nvme::report g_report = {};
bool g_ready = false;

/**
 * panic 世界的平台实现。
 *
 * 两个面（nvme::platform / nvme::scan_platform）共用一个 log 实现：
 * 两个基类的 log 签名逐字相同，一个 override 同时满足两边。
 */
class panic_platform final : public nvme::platform, public nvme::scan_platform {
public:
    explicit panic_platform(const panic_bbs_t* bbs) : bbs_(bbs) {}

    // ── nvme::platform ───────────────────────────────────────
    nvme::dma_buffer dma_alloc(uint64_t bytes, uint32_t align) override;
    void dma_free(nvme::dma_buffer buffer) override;

    volatile void* map_mmio(uint64_t pa, uint64_t bytes) override;
    void unmap_mmio(volatile void* va, uint64_t bytes) override;

    uint64_t now_us() override;
    void delay_us(uint64_t us) override;

    void log(nvme::log_level level, const char* fmt, ...) override;

    // ── nvme::scan_platform ──────────────────────────────────
    uint64_t map_region(uint64_t pa, uint64_t bytes,
                        uint64_t* base_out) override;
    void unmap_region(uint64_t base) override;
    void* ram_va(uint64_t pa) override;

private:
    bool pa_in_ram(uint64_t pa) const;

    const panic_bbs_t* bbs_;
};

// 平台对象放静态存储 + placement new：全局 C++ 构造函数在本项目是禁止项
// （vptr 由构造函数写入，静态初始化顺序未定义）。
alignas(16) unsigned char g_plat_storage[256];
static_assert(sizeof(panic_platform) <= sizeof(g_plat_storage),
              "panic_platform 超过预留静态存储，改 g_plat_storage 尺寸");

nvme::dma_buffer panic_platform::dma_alloc(uint64_t bytes, uint32_t align)
{
    nvme::dma_buffer out{};
    if (bytes == 0) return out;

    const uint64_t pages = (bytes + (kPageBytes - 1)) >> 12;

    // 2^align_log2 >= align（panic_pmem_alloc 会把 <12 的抬回 4096）
    uint32_t align_log2 = 12;
    while (((1ull << align_log2) < (uint64_t)align) && align_log2 < 30)
        ++align_log2;

    // 只接受 panic_property（页表页才用 kernel_pgtable）；拿不到就降级。
    const phyaddr_t pa = panic_pmem_alloc(pages, (uint8_t)align_log2,
                                          page_state_t::panic_property);
    if (pa == 0) {
        log(nvme::log_level::error,
            "dma_alloc: no %lu contiguous pages (align=%lu)",
            (unsigned long)pages, (unsigned long)align);
        return out;
    }

    // 零填充：驱动契约要求全零（SQ/CQ 的 phase tag 从 1 开始，
    // 残留的旧数据会让轮询误判完成）。
    volatile uint8_t* z = reinterpret_cast<volatile uint8_t*>(
        g_pa_window_vbase + pa);
    for (uint64_t i = 0; i < pages * kPageBytes; ++i) z[i] = 0;

    out.va    = const_cast<uint8_t*>(z);
    out.pa    = pa;
    out.bytes = pages * kPageBytes;
    return out;
}

void panic_platform::dma_free(nvme::dma_buffer buffer)
{
    if (!buffer.valid()) return;
    // panic 世界不回收：页框账本已经把它标成 panic_property，回收没有下一个
    // 使用者，反而要改 mem_map（= 第二处可能翻车的地方）。只记录一句。
    log(nvme::log_level::debug, "dma_free: keep pa=0x%lx (%lu B) — no reclaim",
        (unsigned long)buffer.pa, (unsigned long)buffer.bytes);
}

volatile void* panic_platform::map_mmio(uint64_t pa, uint64_t bytes)
{
    vaddr_t va = 0;
    if (!panic_mmu_map_mmio(pa, bytes, &va)) return nullptr;
    return reinterpret_cast<volatile void*>(va);
}

void panic_platform::unmap_mmio(volatile void* va, uint64_t bytes)
{
    (void)bytes;
    (void)panic_mmu_unmap_mmio(reinterpret_cast<vaddr_t>(
        const_cast<void*>(reinterpret_cast<const volatile void*>(va))));
}

uint64_t panic_platform::now_us()
{
    // 时间源在 MMU 之后初始化，probe() 的调用点保证了这一点；拿到 0 说明
    // 连 RTC 都没有（panic_time 会打 clock=none），此时退化成一个每次 +1000
    // 的假时钟：只保证驱动的超时能触发，不假装是真实微秒。
    const uint64_t t = panic_time_now_us();
    if (t != 0) return t;
    static uint64_t fake = 0;
    fake += 1000;
    return fake;
}

void panic_platform::delay_us(uint64_t us)
{
    // 没有可走字的时基时 panic_time_spin_us 直接返回：驱动的"等 100ms 再
    // 看 CSTS"在这种机器上退化成连续轮询，仍由 now_us 的超时窗口兜住。
    panic_time_spin_us(us);
}

void panic_platform::log(nvme::log_level level, const char* fmt, ...)
{
    (void)level;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    uint64_t n = klog::vprintkv2(fmt, ap, buf, sizeof(buf) - 1u);
    va_end(ap);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    buf[n] = '\0';
    // 前缀沿用 init.elf 的 "nvme: "，两边日志可以直接对账。
    panic_log::printk("nvme: %s\n", buf);
}

// ── scan_platform ────────────────────────────────────────────────
// pa 可能不是 4K 对齐（DMAR 的 register_base 按规范是页对齐的，但这里
// 不假设）：向下取整映射，返回值再加回 delta。
uint64_t panic_platform::map_region(uint64_t pa, uint64_t bytes,
                                    uint64_t* base_out)
{
    if (bytes == 0) return 0;
    const uint64_t pa_lo = pa & ~(kPageBytes - 1);
    const uint64_t delta = pa - pa_lo;

    vaddr_t va = 0;
    if (!panic_mmu_map_mmio(pa_lo, delta + bytes, &va)) return 0;
    if (base_out != nullptr) *base_out = va;
    return va + delta;
}

void panic_platform::unmap_region(uint64_t base)
{
    if (base != 0) (void)panic_mmu_unmap_mmio(base);
}

// ACPI 表是 RAM：必须在 bbs 交接的物理访问窗里，否则返回 nullptr（当作
// "表不存在"降级），绝不拿一个窗外的 PA 去解引用 —— 那就是第二次 #PF。
void* panic_platform::ram_va(uint64_t pa)
{
    if (pa == 0 || g_pa_window_vbase == 0) return nullptr;
    if (!pa_in_ram(pa)) return nullptr;
    return reinterpret_cast<void*>(g_pa_window_vbase + pa);
}

// 用 bbs 页尾的纯物理视图（全部 RAM 段，逐字拷贝）判定，而不是"pa < dram_top"：
// dram_top 以下有大量 MMIO 空洞（ECAM/APIC/FB…），落在空洞里的地址窗里没映射。
bool panic_platform::pa_in_ram(uint64_t pa) const
{
    if (bbs_ == nullptr) return false;

    if (bbs_->phymem_segments_count == 0 ||
        (bbs_->mem_view_flags & PANIC_MEM_VIEW_LEDGER) == 0) {
        // 没有纯物理视图：只保留 dram_top 上界这条最弱判据（窗是怎么铺的
        // init 已保证，这里不能更严格也不能更松）。
        return pa < bbs_->dram_top;
    }

    const auto* view = reinterpret_cast<const phymem_segment*>(
        reinterpret_cast<const uint8_t*>(bbs_) + bbs_->phymem_segments_off);
    for (uint32_t i = 0; i < bbs_->phymem_segments_count; ++i) {
        const phymem_segment& s = view[i];
        if (pa >= s.start && pa - s.start < s.size) return true;
    }
    return false;
}

} // namespace

// ════════════════════════════════════════════════════════════════════
// 公共接口
// ════════════════════════════════════════════════════════════════════

namespace panic_nvme {

void shutdown()
{
    for (uint32_t i = 0; i < g_ctrl_count; ++i) {
        if (g_ctrls[i] == nullptr) continue;
        (void)g_ctrls[i]->shutdown();
        delete g_ctrls[i];
        g_ctrls[i] = nullptr;
    }
    g_ctrl_count = 0;
    for (uint32_t i = 0; i < g_ns_count; ++i) g_ns[i] = nullptr;
    g_ns_count = 0;
    g_ready = false;
}

bool probe(const panic_bbs_t* bbs)
{
    if (g_ready) return true;

    // 上一次失败留下的半成品先清掉（幂等：空的时候什么都不做）。
    shutdown();
    g_report = report{};

    if (bbs == nullptr) {
        panic_log::printk("nvme: off (no bbs)\n");
        return false;
    }
    if (bbs->xsdt_pa == 0) {
        panic_log::printk("nvme: off (bbs xsdt_pa=0 — init 未解析 ACPI)\n");
        return false;
    }
    g_report.xsdt_ok = 1;

    auto* plat = new (g_plat_storage) panic_platform(bbs);

    // ① DMAR：NVMe DMA 之前必须关；没有 DMAR 表的机器这里直接成功。
    g_report.dmar_off = nvme::dmar_disable(*plat, bbs->xsdt_pa) ? 1 : 0;

    // ② MCFG → ECAM → class=01/08 → BAR0（与 init.elf 同一份实现）
    if (!nvme::scan_pcie_nvme(*plat, bbs->xsdt_pa, &g_scan)) {
        plat->log(nvme::log_level::error, "no NVMe controller found on PCIe");
        return false;
    }
    g_report.device_count =
        (uint8_t)(g_scan.device_count > 0xFFu ? 0xFFu : g_scan.device_count);

    // ③ 逐台起来，收集每台的裸命名空间。
    //    为什么不再"第一台就走人"：找 RavenFS 卷靠的是 SB.uuid 比对，
    //    而卷落在哪台控制器/哪个 namespace 是机器相关的事实（TCG 实验盘
    //    就挂在第 3 台）。NVMe 层只提供"有哪些裸 NS"，选哪一个归上层。
    for (uint32_t i = 0; i < g_scan.device_count; ++i) {
        if (g_ctrl_count >= max_controllers || g_ns_count >= max_namespaces)
            break;

        char name[8] = { 'n', 'v', 'm', 'e', '0', '\0', '\0', '\0' };
        if (i < 10u) {
            name[4] = static_cast<char>('0' + i);
        } else {
            name[4] = '1';
            name[5] = static_cast<char>('0' + (i - 10u));
            name[6] = '\0';
        }

        nvme::controller* c = new nvme::controller();
        const blk::result r = c->init(*plat, g_scan.devices[i], name);
        if (!r.ok()) {
            plat->log(nvme::log_level::error,
                      "%s init failed: %s stage=%u detail=0x%x",
                      name, blk::status_name(r.code), (unsigned)r.stage,
                      (unsigned)r.detail);
            delete c;
            continue;
        }
        if (c->namespace_count() == 0) {
            plat->log(nvme::log_level::warn, "%s: no namespace, skip", name);
            (void)c->shutdown();
            delete c;
            continue;
        }

        // 先记账再收集：controller 已被接管，失败路径由 shutdown() 统一拆。
        g_ctrls[g_ctrl_count++] = c;
        g_report.ctrl_ready = (uint8_t)g_ctrl_count;

        for (uint32_t ni = 0; ni < c->namespace_count(); ++ni) {
            if (g_ns_count >= max_namespaces) break;
            blk::device* ns = c->namespace_at(ni);
            if (ns == nullptr) continue;
            g_ns[g_ns_count++] = ns;
        }
    }

    if (g_ns_count == 0) {
        plat->log(nvme::log_level::error, "no usable NVMe namespace");
        return false;
    }
    g_report.ns_total = (uint8_t)g_ns_count;

    // 取证面里的"第一台"只用于日志基线：真正选哪个卷归 panic_rfs。
    blk::device* first = g_ns[0];
    const nvme::controller_identity& id = g_ctrls[0]->identity();
    g_report.bar0_pa       = g_scan.devices[0].bar0_pa;
    g_report.ns_bytes      = first->block_count() * first->logical_block_size();
    g_report.ns_blocks     = first->block_count();
    g_report.ns_block_size = first->logical_block_size();
    g_report.mps_bytes     = g_ctrls[0]->mps_bytes();
    g_report.ready         = 1;

    panic_log::printk("nvme: %s ready — model='%s' fw='%s' sn='%s'\n",
                      g_ctrls[0]->name(), id.model, id.firmware, id.serial);
    panic_log::printk("nvme: controllers=%lu namespaces=%lu "
                      "(first %s bs=%lu blocks=%lu bytes=%lu mps=%lu max_io=%lu)\n",
                      (unsigned long)g_ctrl_count, (unsigned long)g_ns_count,
                      first->name(),
                      (unsigned long)first->logical_block_size(),
                      (unsigned long)first->block_count(),
                      (unsigned long)g_report.ns_bytes,
                      (unsigned long)g_ctrls[0]->mps_bytes(),
                      (unsigned long)g_ctrls[0]->max_io_bytes());

    g_ready = true;
    return true;
}

blk::device* device()
{
    return g_ready ? g_ns[0] : nullptr;
}

uint32_t namespace_count()
{
    return g_ready ? g_ns_count : 0;
}

blk::device* namespace_at(uint32_t index)
{
    if (!g_ready || index >= g_ns_count) return nullptr;
    return g_ns[index];
}

const report* get()
{
    return &g_report;
}

} // namespace panic_nvme
