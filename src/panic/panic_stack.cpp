/**
 * panic_stack.cpp — 两段栈的"申请 + 映射 + 涂色 + 高水位"
 *
 * 这里只做数据面，**不切栈**：切栈是 entry.asm 的事（契约见 panic_stack.h
 * 文件头）。本 TU 的每个函数都跑在调用者的栈上，返回后由汇编决定下一段
 * 用哪根栈。
 *
 * 数据来源分工：
 *   · 起始小栈 —— panic.ld 的 .stack 段（NOLOAD），地址取链接符号
 *     __panic_stack_start / __panic_stack_end；上下各有一个 4 KiB guard
 *     地址空洞（不属任何 PT_LOAD，永远 not-present），由 loader 保证。
 *   · 大业务栈 —— panic_pmem 的物理连续页 + 运行期分区 WB 映射，上下各
 *     一个 reserve() 圈出来的 not-present 洞（panic_mmu_map_guarded_ram）。
 *
 * 涂色（0xA5）不是调试玩具：它就是"固有栈到底要多大"的唯一可信来源。
 * stage1 开头涂小栈、切栈前扫一次；大栈装好时整段涂、halt 前再扫一次。
 * 报出来的字节数是高水位下界（只算被写过的字节）。
 */
#include "panic/panic_stack.h"

#include "panic/panic_mmu.h"        // 运行期分区：带 guard 洞的 WB RAM 映射
#include "panic/panic_pmem.h"       // 物理连续页（mark = panic_property）
#include "panic/panic_printk.h"

// panic.ld 的 .stack 段边界（NOLOAD；链接符号，必须在全局作用域声明，
// 放进匿名 namespace 会变成内部链接符号，链接器找不到）。
extern char __panic_stack_start[];
extern char __panic_stack_end[];

namespace {

constexpr uint8_t kPaint = 0xA5;

panic_big_stack_info g_big = {};
bool g_boot_painted = false;

// 阶梯：先想 512K；真机/虚拟机都得接受"物理连续拿不到"的现实。
constexpr uint64_t kLadder[] = {
    panic_big_stack_target_bytes,   // 512 KiB
    256 * 1024,
    128 * 1024,
    64 * 1024,                      // = panic_big_stack_min_bytes
};

inline uint64_t read_rsp()
{
    uint64_t rsp;
    asm volatile("mov %%rsp, %0" : "=r"(rsp));
    return rsp;
}

} // namespace

uint64_t panic_boot_stack_size()
{
    return (uint64_t)(__panic_stack_end - __panic_stack_start);
}

void panic_boot_stack_paint()
{
    const uint64_t rsp = read_rsp();
    uint8_t* lo = reinterpret_cast<uint8_t*>(__panic_stack_start);
    // 留 512B 余量：涂色函数自己的帧 + 调用者的临时量不能被涂掉。
    uint8_t* hi = reinterpret_cast<uint8_t*>(rsp > 512 ? rsp - 512 : rsp);
    if (hi <= lo) return;
    for (uint8_t* p = lo; p < hi; ++p) *p = kPaint;
    g_boot_painted = true;
}

uint64_t panic_boot_stack_peak()
{
    if (!g_boot_painted) return 0;

    const uint8_t* lo = reinterpret_cast<const uint8_t*>(__panic_stack_start);
    const uint8_t* hi = reinterpret_cast<const uint8_t*>(__panic_stack_end);
    const uint8_t* p = lo;
    while (p < hi && *p == kPaint) ++p;

    // p 一定落在当前帧之上（<= 当前 RSP）；小栈总字节数 - 未触碰字节 = 已用。
    // 若一路涂到 hi（说明 stage1 没调用过任何深函数），按"满"报。
    return (uint64_t)(hi - p);
}

uint64_t panic_stack_install()
{
    if (g_big.ready) return (uint64_t)(g_big.data_va + g_big.bytes);

    for (uint64_t want : kLadder) {
        if (want < panic_big_stack_min_bytes) break;

        const uint64_t pages = want >> 12;
        const phyaddr_t pa = panic_pmem_alloc(pages, 12, page_state_t::panic_property);
        if (pa == 0) {
            panic_log::printk("panic_stack: no %lu contiguous pages, try smaller\n",
                              (unsigned long)pages);
            continue;
        }

        vaddr_t data_va = 0, span_lo = 0, span_hi = 0;
        if (!panic_mmu_map_guarded_ram(pa, want, panic_big_stack_guard_bytes,
                                       &data_va, &span_lo, &span_hi)) {
            // 页框已标 panic_property：panic 世界不回收，这里只继续试小一档。
            // （多要的页不还，换来的是"映射失败不 halt、继续找能用的尺寸"。）
            panic_log::printk("panic_stack: map %lu KiB failed, try smaller\n",
                              (unsigned long)(want >> 10));
            continue;
        }

        // 整段涂色：之后 halt 前扫一次就是业务阶段的高水位。
        volatile uint8_t* z = reinterpret_cast<volatile uint8_t*>(data_va);
        for (uint64_t i = 0; i < want; ++i) z[i] = kPaint;

        g_big.data_va = data_va;
        g_big.span_lo = span_lo;
        g_big.span_hi = span_hi;
        g_big.bytes   = want;
        g_big.pa      = pa;
        g_big.ready   = 1;

        panic_log::printk("panic_stack: big stack %lu KiB ok va=[0x%lx,0x%lx) "
                          "data=0x%lx pa=0x%lx guards=0x%lx/0x%lx\n",
                          (unsigned long)(want >> 10),
                          (unsigned long)span_lo, (unsigned long)span_hi,
                          (unsigned long)data_va, (unsigned long)pa,
                          (unsigned long)span_lo,
                          (unsigned long)(data_va + want));
        return (uint64_t)(data_va + want);
    }

    panic_log::printk("panic_stack: big stack unavailable — stay on boot stack\n");
    return 0;
}

bool panic_stack_big_active()
{
    return g_big.ready != 0;
}

const panic_big_stack_info* panic_stack_get()
{
    return &g_big;
}

uint64_t panic_stack_high_water()
{
    if (!g_big.ready) return 0;

    const uint8_t* lo = reinterpret_cast<const uint8_t*>(g_big.data_va);
    const uint8_t* hi = lo + g_big.bytes;
    const uint8_t* p  = lo;
    while (p < hi && *p == kPaint) ++p;

    return (uint64_t)(hi - p);
}
