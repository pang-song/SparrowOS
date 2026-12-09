#include "abi/panic_v2.h"
#include "panic/panic_backends.h"                     // 内置后端（串口）
#include "panic/panic_heap.h"                          // 128MiB 堆（复用 init_heap 算法）
#include "panic/panic_pmem.h"                          // 页框级 MM（账本 + 分配）
#include "panic/panic_mmu.h"                           // 重建 init 的 P4（复用 kernel_mmu）
#include "panic/panic_time.h"                          // 只读时间源（RTC / TSC / HPET）
#include "panic/panic_nvme.h"                          // NVMe（dump 信道；与 init 同一份驱动）
#include "panic/panic_boot_cfg.h"                      // bbs 解包区 → /boot.cfg.blob（三端共享解析）
#include "panic/panic_rfs.h"                           // RavenFS（dump 落点；按 UUID 找卷）
#include "panic/panic_dump.h"                          // 全量内存转储（DRAM → .vmcore）
#include "panic/panic_stack.h"                        // 两段栈：起始小栈 + 大业务栈
#include "panic/panic_printk.h"                       // panic_log::printk（vprintkv2 驱动）
#include "arch/x86_64/core_hardwares/serial_port.h"   // 三端共用轮询串口（后端的介质）

// 中断/描述符表的核心数据结构一律复用 kernel/init 的既有件，不在 panic 世界
// 另起一套（自造轮子的字段顺序/位域迟早和内核那份分叉）：
//   · IDTEntry / IDTR / x64_gdtentry / GDTR  ← arch/x86_64/Interrupt_system/loacl_processor.h
//   · x64_standard_context_v2 / IDT_RIP 等   ← arch/x86_64/abi/pt_regs.h
// panic 只做"填表 + lidt/lgdt + 停机"，结构体本身不复制。
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/abi/pt_regs.h"

// ============================================================================
// panic.elf — MVP 主程序（COM1 打印遗言后停机）
// ============================================================================
// 纪律：
//   · 零 libc / 零全局动态构造；只用 POD 全局 + 循环；
//   · 第一条语句就装 IDT（切 CR3 时 IDTR 还指向 kernel 的 IDT，panic_table
//     高半为空 → 任何异常都会三级故障；先把自己 IDT 立起来）；
//   · 打印一律走 panic_log::printk（内部 = klog::vprintkv2 + 后端分发）；
//     本文件不再自己拼十六进制/十进制，也不碰 I/O 指令；
//   · 串口端口来自 bbs->COM1_port_addr（0 = 静默），端口编程与轮询发送归
//     serial_module，介质适配（'\n'→"\r\n"）归串口后端。
// ============================================================================

extern "C" {
extern uint64_t vec_stub_table[256];   // entry.asm 产出的 256 个桩地址表
}

// ── GDT：复用 x64_gdtentry 常量（kspace_CS_entry / kspace_DS_SS_entry）。
//    · 必须放在【全局作用域】：entry.asm 按裸符号 panic_gdtr 引用它
//      （C++ 全局变量不参与名字修饰，放进匿名命名空间就变成内部符号了）。
//    · 放 .data（非 const）：段寄存器重装会让 CPU 回写描述符的 Accessed 位，
//      只读映射下 mov ds 直接 #PF（2026-10-30 TCG 实测，error code 3）。
//    · 槽位：0 = null，0x08 = CS，0x10 = DS/SS（对齐 kernel 的 K_cs_idx/K_ds_ss_idx）。
x64_gdtentry g_panic_gdt[3] = {
    {},                 // [0] null
    kspace_CS_entry,    // [1] 0x08：64-bit code（L=1、A=1）
    kspace_DS_SS_entry, // [2] 0x10：data RW（A=1）
};
GDTR panic_gdtr = {
    .limit = (uint16_t)(sizeof(g_panic_gdt) - 1),
    .base  = (uint64_t)&g_panic_gdt[0],
};

static_assert(sizeof(IDTEntry) == 16, "IDTEntry 必须是 16 字节");
static_assert(sizeof(x64_gdtentry) == 8, "x64_gdtentry 必须是 8 字节");
static_assert(sizeof(GDTR) == 10 && sizeof(IDTR) == 10, "GDTR/IDTR 必须是 10 字节");

// ── 物理访问窗基址：panic 世界访问物理地址的唯一口径 ──
//   `pa_to_va(pa) = g_pa_window_vbase + pa`，来自 bbs->panic_img_paddr_access_window。
//   定义在全局作用域（不是匿名命名空间）：panic_mmu.cpp 的平台回调也要用它，
//   而匿名命名空间里的变量只有本 TU 可见。
//   窗是 init 运行期选定的 VA 基址（非 0、非恒等）：panic 世界只有蹦床页
//   是低端恒等映射，其它一切物理访问都从这里出来。
vaddr_t g_pa_window_vbase = 0;

namespace {

/**
 * 阶段一 → 阶段二的交接（全部在 .bss/.data，不依赖任何栈局部量）。
 *
 * 为什么必须走全局：切栈之后旧栈帧已经全部弹掉（entry.asm 在 stage1 返回
 * 后才换 RSP），stage1 的函数局部变量一律不可再引用。这里只放"阶段二真正
 * 需要"的少量标量；bbs 自己在窗里，stage2 从 bbs_va 重新取。
 */
struct stage_state {
    panic_bbs_t* bbs        = nullptr;
    phyaddr_t    bbs_pa     = 0;
    uint64_t     boot_peak  = 0;   ///< 起始小栈高水位（字节）
    bool         ledger_ok  = false;
    bool         heap_ok    = false;
    bool         mmu_ok     = false;
} g_stage;

// ── 选择子：与 GDT 槽位一一对应（0x08 = [1] CS，0x10 = [2] DS/SS）──
constexpr uint16_t PANIC_SEL_CS = 0x08;
[[maybe_unused]] constexpr uint16_t PANIC_SEL_DS = 0x10;

// ── IDT：256 项，全推（纪律：不留空洞向量）──
alignas(16) IDTEntry g_idt[256];
IDTR g_idtr;

void panic_idt_init()
{
    // 逐项填法照抄 kernel 的 template_idt_apply_region：只用 IDTEntry 的字段名，
    // 不碰 offset_low/mid/high 之外的裸字节。
    for (uint32_t v = 0; v < 256; ++v) {
        const uint64_t off = vec_stub_table[v];
        IDTEntry& e = g_idt[v];
        e.offset_low       = (uint16_t)(off & 0xFFFF);
        e.offset_mid       = (uint16_t)((off >> 16) & 0xFFFF);
        e.offset_high      = (uint32_t)((off >> 32) & 0xFFFFFFFF);
        e.segment_selector = PANIC_SEL_CS;
        e.ist_index        = 0;      // panic 世界没有 TSS/IST，全部落当前栈
        e.type             = 0xE;    // 64-bit interrupt gate（P/DPL 是另外两位）
        e.dpl              = 0;
        e.present          = 1;
        e.reserved1        = 0;
        e.reserved2        = 0;
        e.reserved3        = 0;
    }
    g_idtr.limit = (uint16_t)(sizeof(g_idt) - 1);
    g_idtr.base  = (uint64_t)&g_idt[0];
    asm volatile("lidt %0" : : "m"(g_idtr));
}

[[noreturn]] void halt_forever()
{
    for (;;) asm volatile("cli; hlt");
}

uint64_t read_cr3()
{
    uint64_t v;
    asm volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

uint64_t read_cr2()
{
    uint64_t v;
    asm volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

inline uint8_t* pa_to_va(phyaddr_t pa)
{
    return reinterpret_cast<uint8_t*>(g_pa_window_vbase + pa);
}

}  // namespace

// 入口契约（v5）：**只有一个参数**。
//   arg0 = bbs_pa + panic_img_paddr_access_window.vbase()
//        —— bbs 4K 页在 panic 世界物理访问窗里的 VA。
//   不再传"窗口基址"当第二个参数（v4 的 arg1）：vbase 就藏在 arg0 里，而 bbs
//   自己又存着窗口描述 —— 这就是自指引导：
//     ① 直接用 arg0 解引用 bbs（窗里一定有映射，init 保证）；
//     ② 从 bbs->panic_img_paddr_access_window 读出 vbase；
//     ③ 反解 bbs_pa = arg0 - vbase，此后一切物理访问都是 `vbase + pa`。
// ════════════════════════════════════════════════════════════════════
// 阶段一：起始小栈上的环境准备
//
// 这一段刻意只做"没有它就没法分配/没法打印"的事：
//   IDT/GDT → bbs 自指引导 → 串口 → 页框账本 → 堆 → MMU 重建 → 大栈。
// 起始小栈是 panic.ld 里 16 KiB 的 .stack（NOLOAD），上下各有 4 KiB guard
// 地址空洞；它必须足够小（缓存/页表都还没热），也必须够用（本函数只有
// 一次串口/账本/MMU 的浅调用链）。
//
// 返回值：交给 entry.asm 的**大业务栈进入 RSP**（= 大栈高地址端）；
// 0 = 没建起来（entry.asm 保持小栈，阶段二自己会按 big_active() 降级）。
// ════════════════════════════════════════════════════════════════════
extern "C" uint64_t panic_stage1(uint64_t bbs_va)
{
    // 第一条语句：给起始小栈涂色。之后 stage1 里任何深调用都会留下痕迹，
    // 切栈前扫一次就是"固有栈到底需要多大"的实测值。
    panic_boot_stack_paint();

    panic_idt_init();                 // 第一优先：先有自己的 IDT

    // ── 自指引导第一步：arg0 已经带着窗基址，直接当 bbs 的 VA 用 ──
    const auto* boot = reinterpret_cast<const panic_bbs_t*>(bbs_va);
    if (boot->magic != PANIC_BBS_MAGIC) halt_forever();   // 不可信 → 不碰任何端口

    // ── 自指引导第二步：从 bbs 取窗口描述，定格 vbase 并反解物理地址 ──
    //   · vbase 非 0：panic 世界不铺低端恒等（除蹦床），窗必须是"抬高"的；
    //   · bbs_va 必须在窗的 VA 区间内（否则说明 arg0 与 bbs 描述自相矛盾）；
    //   · 反解出的 bbs_pa 必须在窗的 PA 区间内（窗的物理侧是 [pbase, +bytes)）。
    const vm_interval& win = boot->panic_img_paddr_access_window;
    const vaddr_t vbase = win.vbase();
    if (vbase == 0 || vbase >= bbs_va || win.npages == 0 ||
        !win.vaddr_belong(bbs_va))
        halt_forever();
    const phyaddr_t bbs_pa = bbs_va - vbase;
    if (!win.paddr_belong(bbs_pa)) halt_forever();
    g_pa_window_vbase = vbase;

    panic_bbs_t* bbs = reinterpret_cast<panic_bbs_t*>(pa_to_va(bbs_pa));
    // 自指闭环：经 `vbase + pa` 再看一遍 bbs，必须与入口那次读到的一致。
    if (bbs->magic != PANIC_BBS_MAGIC || bbs->version != PANIC_BBS_VERSION)
        halt_forever();

    // 串口基址来自 bbs（loader 包字段的交接值），校验/编程/轮询都归 serial 模块：
    // 非 0 且 <= 0xFFFF 才认，否则按"无串口"静默。
    serial_set_base_port(bbs->COM1_port_addr);
    serial_port_init();

    // 后端挂载：此后打印只认 panic_log::printk（格式化 = klog::vprintkv2）。
    // 串口先挂（快路，永远拿得到完整一行），屏幕后挂（慢半拍也不影响串口）。
    panic_serial_backend_attach();

    // ── /boot.cfg.blob：bbs 交的解包区（v10）就在物理窗里，直接读同一份 blob ──
    //   必须在 panic_rfs::probe() 之前：目标卷 UUID 现在由 panic 自己从 blob 解析。
    //   校验/解析走三端共享 core；失败只回默认（不 halt）。
    const uint32_t cfg_applied = panic_boot_cfg_load(bbs, g_pa_window_vbase);
    {
        const boot_cfg_stat* cs = panic_boot_cfg_stat();
        panic_log::printk("boot.cfg: pa=0x%lx size=%u status=%s applied=%u "
                          "foreign=%u unknown=%u invalid=%u dump=%u\n",
                          (unsigned long)bbs->boot_cfg_pa,
                          (unsigned)bbs->boot_cfg_size,
                          boot_cfg_status_name(cs->status),
                          (unsigned)cfg_applied, (unsigned)cs->foreign,
                          (unsigned)cs->unknown, (unsigned)cs->invalid,
                          (unsigned)panic_boot_cfg_dump_mode());
    }

    // ── 页框级 MM：在 init 交接的 mem_map 上重建账本 ──
    //   ledger 失败不影响跳转：屏幕/串口照旧，只是不能分配页。
    const bool ledger_ok = panic_pmem_init_from_bbs(bbs, g_pa_window_vbase);
    if (ledger_ok) {
        const panic_pmem_stats* st = panic_pmem_get_stats();
        panic_log::printk("mem: ledger on entries=%lu intervals=%lu total=%lu "
                          "free=%lu uanon=%lu ufile=%lu dma=%lu kfile=%lu "
                          "reserved=%lu\n",
                          (unsigned long)st->entries,
                          (unsigned long)st->intervals,
                          (unsigned long)st->total_pages,
                          (unsigned long)st->by_state[(unsigned)page_state_t::free],
                          (unsigned long)st->by_state[(unsigned)page_state_t::user_anonymous],
                          (unsigned long)st->by_state[(unsigned)page_state_t::user_file],
                          (unsigned long)st->by_state[(unsigned)page_state_t::dma],
                          (unsigned long)st->by_state[(unsigned)page_state_t::kernel_file_property],
                          (unsigned long)st->reserved_pages);
        // 账本副本：copy=on 表示 g_pages 指向私有副本，原始 pages_arr 只读。
        panic_log::printk("mem: ledger copy=%s orig_pa=0x%lx copy_pa=0x%lx "
                          "bytes=%lu pages=%lu crc=0x%08x\n",
                          st->ledger_copied ? "on" : "off(in-place)",
                          (unsigned long)st->ledger_orig_pa,
                          (unsigned long)st->ledger_copy_pa,
                          (unsigned long)st->ledger_bytes,
                          (unsigned long)st->ledger_copy_pages,
                          (unsigned)st->ledger_crc);
        // 探针：真实环境里走一次分配（1 页），证明账本/窗口/状态改写是通的。
        const phyaddr_t probe =
            panic_pmem_alloc(1, 12, page_state_t::panic_property);
        panic_log::printk("mem: probe %s pa=0x%lx\n",
                          probe ? "ok" : "FAIL", (unsigned long)probe);
    } else {
        panic_log::printk("mem: ledger off (flags=0x%lx entries=%lu segs=%lu off=0x%lx)\n",
                          (unsigned long)bbs->mem_view_flags,
                          (unsigned long)bbs->pages_arr_entries,
                          (unsigned long)bbs->pages_arr_segs_count,
                          (unsigned long)bbs->segs_descriptor_off);
    }

    // ── 堆：页框级 MM 就绪后**第一时间**建（128 MiB 数据面 + 2 MiB 位图）──
    //   时机不能晚：mmu_partition 的台账节点（RBTree）走全局 operator new，
    //   MMU 重建之前就必须有堆；而堆自身只要页框，不需要页表。
    //   数据面/位图都经物理访问窗（vbase + PA），不为堆另建 MMU 映射。
    const bool heap_ok = ledger_ok &&
                         panic_heap_init(g_pa_window_vbase, bbs->dram_top);
    if (heap_ok) {
        panic_log::printk("panic_heap: size=%lu free=%lu used=%lu\n",
                          (unsigned long)panic_heap_capacity(),
                          (unsigned long)panic_heap_free_bytes(),
                          (unsigned long)panic_heap_used_bytes());
    } else if (ledger_ok) {
        panic_log::printk("panic_heap: off — MMU rebuild / screen degraded "
                          "(serial only)\n");
    }

    // ── MMU：init 怎么建 P4，panic 就怎么重建（同一份 kernel_mmu 源码）──
    //   重建 + 对账只读（adopt 台账、mmu_walk 逐段核 PA）；
    //   运行期新映射走同根上的第二个分区（probe 证明"页框→页表→map→访问"全通）。
    if (ledger_ok && heap_ok) {
        if (panic_mmu_rebuild(bbs)) {
            (void)panic_mmu_probe_map();
        }
    } else if (ledger_ok) {
        panic_log::printk("panic_mmu: skipped (panic heap unavailable)\n");
    } else {
        panic_log::printk("panic_mmu: skipped (page-frame ledger unavailable)\n");
    }

    // ── 阶段一收尾：记账 → 量小栈 → 申请大栈（不切栈！）──
    //   entry.asm 拿到这里的返回值后才 mov rsp；本函数返回时仍在起始小栈上，
    //   所以 g_stage 必须在 return 之前写好。
    g_stage.bbs       = bbs;
    g_stage.bbs_pa    = bbs_pa;
    g_stage.ledger_ok = ledger_ok;
    g_stage.heap_ok   = heap_ok;
    g_stage.boot_peak = panic_boot_stack_peak();

    panic_log::printk("panic_stack: boot stack peak=%lu / %lu bytes (16 KiB .stack)\n",
                      (unsigned long)g_stage.boot_peak,
                      (unsigned long)panic_boot_stack_size());

    // 只申请 + 映射 + 涂色；切栈由 entry.asm 做（语言层不碰 RSP）。
    return panic_stack_install();
}

// ════════════════════════════════════════════════════════════════════
// 阶段二：大业务栈上的取证主线
//
// 时间源（要 UMIP/HPET 映射）、NVMe（要运行期 UC 映射与超时）、RavenFS
// （8 KiB 片缓冲 + B+tree RMW）都在这段。若大栈没建起来，entry.asm 保持
// 起始小栈，这里按 big_active() 显式降级（RavenFS 跳过，不赌"也许装得下"）。
// ════════════════════════════════════════════════════════════════════
extern "C" [[noreturn]] void panic_stage2(uint64_t bbs_va)
{
    // bbs 的 VA 在 entry.asm 的 rbx 里跨越切栈保存；vbase 是 stage1 定格的
    // 全局量。两者在 stage1 都做过自指闭环校验，这里不再重复。
    panic_bbs_t* bbs = reinterpret_cast<panic_bbs_t*>(bbs_va);
    const phyaddr_t bbs_pa = g_stage.bbs_pa;
    const vm_interval& win = bbs->panic_img_paddr_access_window;
    (void)g_stage.bbs;

    // ── 时间源（只读）：RTC 锚点 + TSC 三端解析 + HPET 只读 ──
    //   必须排在 MMU 重建之后：HPET 的 UC 映射走运行期分区；TSC/RTC 不依赖
    //   任何映射，所以 MMU 失败时这里只掉 HPET 一层，仍然拿得到微秒/墙钟。
    //   任何一层失败都不会 halt —— 时间只影响"记录得准不准"，不影响出口。
    const bool time_ok = panic_time_init(bbs);
    {
        panic_wall_clock wc{};
        panic_time_now(&wc);
        panic_log::printk("panic_time: now epoch=%lu ns=%09lu src=%u us_ok=%u\n",
                          (unsigned long)wc.posix_s,
                          (unsigned long)wc.nanoseconds,
                          (unsigned)wc.src, (unsigned)time_ok);
    }

    // ── NVMe：dump 的落盘信道（与 init.elf 同一份驱动，只换平台）──
    //   时机：MMU（运行期 UC 映射）+ 时间源（超时判定）之后。
    //   失败只降级 —— 没有盘就没有落盘 dump，串口/屏幕仍完整。
    const bool nvme_ok = panic_nvme::probe(bbs);
    if (nvme_ok) {
        const panic_nvme::report* nr = panic_nvme::get();
        panic_log::printk("panic_nvme: ready bar0=0x%lx devices=%u ctrl=%u ns=%u "
                          "dmar_off=%u\n",
                          (unsigned long)nr->bar0_pa,
                          (unsigned)nr->device_count,
                          (unsigned)nr->ctrl_ready,
                          (unsigned)nr->ns_total,
                          (unsigned)nr->dmar_off);
    } else {
        panic_log::printk("panic_nvme: off (no dump channel)\n");
    }

    // ── RavenFS：dump 的落点（按 bbs 交接的卷 UUID 找裸 NS 并挂载）──
    //   必须在 NVMe 之后：它消费 panic_nvme 收集到的裸 namespace 列表。
    //   数据面只读；挂载会写卷生命周期收据（Primary SB），dump 之后走卸载手续。
    //   失败只降级，遗言/屏幕照旧。
    //   RavenFS 的 8 KiB 片缓冲/B+tree RMW 是按大栈设计的（实测挂载路径
    //   18.9 KiB、写路径更深）；大栈没建起来时显式跳过，不赌 16 KiB 装得下。
    const bool big_stack = panic_stack_big_active();
    const bool rfs_ok = big_stack && panic_rfs::probe();
    if (!big_stack) {
        panic_log::printk("panic_rfs: skipped (no big stack)\n");
    }
    {
        const panic_rfs::report* rr = panic_rfs::get();
        if (rfs_ok) {
            panic_log::printk("panic_rfs: mounted ns[%u] version=%u blocks=%lu "
                              "world_base_lba=%lu bs=%u\n",
                              (unsigned)rr->ns_index,
                              (unsigned)rr->sb_version,
                              (unsigned long)rr->sb_total_blocks,
                              (unsigned long)rr->sb_world_base_lba,
                              (unsigned)rr->sb_block_size);
        } else {
            panic_log::printk("panic_rfs: off (uuid_ok=%u matched=%u rc=%d)\n",
                              (unsigned)rr->uuid_configured,
                              (unsigned)rr->matched, (int)rr->mount_rc);
        }
    }

    const bool screen_ok = panic_screen_backend_attach(bbs, g_pa_window_vbase);
    if (screen_ok) {
        panic_log::printk("mem: heap reserved=%lu used=%lu\n",
                          (unsigned long)panic_heap_capacity(),
                          (unsigned long)panic_heap_used_bytes());
    }

    panic_log::printk("\n");
    panic_log::printk("================ SPARROWOS PANIC.ELF (MVP) ================\n");
    // 十六进制统一 "0x" + 16 位零填充（%016lX），与上一版人工拼的宽度/大小写一致。
    panic_log::printk("bbs_va=0x%016lX  bbs_pa=0x%016lX  vbase=0x%016lX\n",
                     (unsigned long)bbs_va, (unsigned long)bbs_pa,
                     (unsigned long)g_pa_window_vbase);
    panic_log::printk("window: [0x%016lX,+%lu pages) dram_top=0x%016lX (pa+vbase)\n",
                     (unsigned long)g_pa_window_vbase,
                     (unsigned long)win.npages, (unsigned long)bbs->dram_top);
    panic_log::printk("panic_table_root=0x%016lX  cr3=0x%016lX\n",
                     (unsigned long)bbs->panic_table_root, (unsigned long)read_cr3());
    panic_log::printk("whistle_x2apic_id=%u  logical_cpus=%u\n",
                     (unsigned)bbs->whistle_blowser_x2apic_id,
                     (unsigned)bbs->logical_processor_count);
    panic_log::printk("screen: %s  %lux%lu pitch=%lu fmt=%lu\n",
                     screen_ok ? "gop on" : "gop off (serial only)",
                     (unsigned long)bbs->screen.horizentalResolution,
                     (unsigned long)bbs->screen.verticalResolution,
                     (unsigned long)bbs->screen.PixelsPerScanLine,
                     (unsigned long)bbs->screen.pixelFormat);
    panic_log::printk("font: plane0=0x%08lX width=0x%08lX\n",
                     (unsigned long)bbs->kernel_dot_matrix_base,
                     (unsigned long)bbs->kernel_dot_matrix_width_base);
    panic_log::printk("will: %s\n", bbs->will[0] ? bbs->will : "(empty)");

    // ── 账本只读自证：copy 模式下，原始 pages_arr 从 init 到现在应一字未改 ──
    //   放在转储之前：此前所有分配/释放都已发生，是最有说服力的检查点。
    {
        const panic_pmem_stats* ps = panic_pmem_get_stats();
        if (ps->ledger_copied) {
            panic_log::printk("mem: ledger intact=%s (crc=0x%08x)\n",
                              panic_pmem_ledger_intact() ? "yes" : "NO",
                              (unsigned)ps->ledger_crc);
        } else {
            panic_log::printk("mem: ledger in-place; crash-time ledger was mutable\n");
        }
    }

    // ── 核心业务：全量内存转储（DRAM → 目标卷根目录的 .vmcore）──
    //   放在遗言之后：先让外面看到"谁、为什么"，再打写盘进度（实测 KVM 7 s /
    //   TCG 25 s，8.19 GiB）。
    //   闸门（大栈 / 纯物理视图 / 物理窗 / 已挂载卷）都在 panic_dump 里，
    //   缺一样就只打原因并继续走 halt —— 取证路径绝不因为转储失败而掉出口。
    (void)panic_dump::run(bbs);

    // ── 转储后的卸载手续 ──
    //   顺序：dump 写盘/提交之后 → entity 析构提交兜底 + sync → mount 写干净
    //   卸载收据（latest_umount / latest_syn 对齐 / system_mount 累计）→
    //   platform_dma_free 把 FS 的 DMA scratch 还给 panic_pmem。
    //   放在 halt 之前：先拿到 dump，再把账清干净；卸载失败只影响收据，不影响出口。
    const uint64_t before_unmount_property =
        panic_pmem_get_stats()->by_state[(unsigned)page_state_t::panic_property];
    panic_rfs::shutdown();
    {
        // 只看本步归还了多少页：panic_property 里还混着 panic_nvme 的 DMA 页，
        // 绝对值不是判据。RavenFS 的归还量 = scratch（≤1024 页）+ 4K 页(1) +
        // 8K 片(2) [+ 位图窗口页 1，若数据面用过]；探测缓冲更早在找卷结束时就归还。
        panic_log::printk("panic_rfs: unmounted (dma pages returned=%lu)\n",
                          (unsigned long)(before_unmount_property -
                                          panic_pmem_get_stats()->by_state[
                                              (unsigned)page_state_t::panic_property]));
    }

    if (panic_stack_big_active()) {
        const panic_big_stack_info* bs = panic_stack_get();
        panic_log::printk("panic_stack: big stack %lu KiB used=%lu "
                          "span=[0x%lx,0x%lx)\n",
                          (unsigned long)(bs->bytes >> 10),
                          (unsigned long)panic_stack_high_water(),
                          (unsigned long)bs->span_lo,
                          (unsigned long)bs->span_hi);
    }
    panic_log::printk("================ PANIC.ELF halted (MVP) =================\n");

    halt_forever();
}

// 256 个桩的公共出口：GPR + 向量号已由 entry.asm 推好，rdi = 帧首。
//
// 帧类型直接复用内核的 x64_standard_context_v2（rax…rbp + core_ctx）。
// MVP 的桩对 256 个向量【统一】压向量号，所以：
//   · 无错误码向量 → 栈布局与 x64_standard_context_v2 完全一致；
//   · 带硬件错误码的向量（#DF/#TS/#NP/#SS/#GP/#PF/#AC/#CP）→ 硬件已压 errcode，
//     桩再压向量号会让 iret 区左移一格（core_ctx.num 仍是向量号，但 iret.rip
//     实际是 errcode）。要正确解读这类帧，得按 kernel 的做法分型
//     （x64_errcode_exception_frame + filt_frame）——留给下一轮，MVP 只报
//     向量号 + CR2/CR3，不假装能还原 RIP。
extern "C" [[noreturn]] void panic_vec_demux_cpp(x64_standard_context_v2* frame)
{
    if (frame != nullptr) {
        panic_log::printk("\n!!! PANIC-IN-PANIC: vec=%lu cr2=0x%016lX cr3=0x%016lX — halted !!!\n",
                          (unsigned long)frame->core_ctx.idtctx.num.vec,
                          (unsigned long)read_cr2(),
                          (unsigned long)read_cr3());
    } else {
        panic_log::printk("\n!!! PANIC-IN-PANIC: (no frame) — halted !!!\n");
    }
    halt_forever();
}
