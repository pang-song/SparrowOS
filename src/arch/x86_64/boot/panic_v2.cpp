#include "boot/panic_v2.h"
#include "abi/boot.h"
#include "abi/panic_v2.h"
#include "arch/x86_64/cpuid_intel.h"   // query_x2apicid()
#include "init/init_fatal.h"
#include "abi/src_loc.h"
#include "log/vprintkv2.h"             // klog::vprintkv2（三世界共用的唯一 formatter）
#include <cstdarg>

// ============================================================================
// kernel.elf 侧 panic 发动（MVP）
// ============================================================================
// 三个全局（常量初始化，无动态构造）：
//   g_bbs_pa        —— bbs 物理页（init 预建，packet 一等字段）
//   g_kernel_phyacc —— kernel 世界物理窗口基址（_kernel_Init arg1），
//                      用来在本世界读 bbs；不用 main_window_vbase，因为
//                      exec_env_prepare 之前它还没落地。
//   g_panic_phyacc  —— panic 世界的物理访问窗口基址（MVP = 0 恒等），
//                      作为 panic.elf 入口 arg1。
// ============================================================================

namespace {
phyaddr_t g_bbs_pa       = 0;
vaddr_t   g_kernel_phyacc = 0;
vaddr_t   g_panic_phyacc  = 0;
}

extern "C" void panic_trampoline(void);   // .panic_trampoline 段（低半恒等，0x80000）

extern "C" void panic_v2_prepare(void* pkg_raw, uint64_t window_vbase)
{
    auto* pkg = reinterpret_cast<init_to_kernel_header_v2*>(pkg_raw);
    if (pkg == nullptr || pkg->magic != INFO_PKG_V2_MAGIC) {
        // 此刻 IDTR 仍是 init 的：init_fatal 能打印（但 kernel 侧 g_uart_base_port
        // 尚未认领 → 默认静默停机；fail-closed 是预期行为）。
        init_fatal::halt(SRC_LOC());
    }

    g_kernel_phyacc = window_vbase;
    g_panic_phyacc  = pkg->panic_phyacc_vbase;
    g_bbs_pa        = pkg->panic_bbs_pa;

    if (g_bbs_pa == 0) init_fatal::halt(SRC_LOC());

    auto* bbs = reinterpret_cast<panic_bbs_t*>(g_kernel_phyacc + g_bbs_pa);
    if (bbs->magic != PANIC_BBS_MAGIC || bbs->version != PANIC_BBS_VERSION)
        init_fatal::halt(SRC_LOC());
}

extern "C" [[noreturn]] void panic_v2(const char* fmt, ...)
{
    asm volatile("cli" ::: "memory");

    auto* bbs = g_bbs_pa ? reinterpret_cast<panic_bbs_t*>(g_kernel_phyacc + g_bbs_pa)
                         : nullptr;
    if (bbs == nullptr || bbs->magic != PANIC_BBS_MAGIC ||
        bbs->version != PANIC_BBS_VERSION) {
        // 没有可信 bbs：不跳（跳过去也读不到参数），静默停机。
        for (;;) asm volatile("hlt");
    }

    // ── 遗言：fmt + ... → klog::vprintkv2 直接格式化进 bbs->will ──
    //    will 本身（512 字节含 NUL 位）就是缓冲：vprintkv2 保证 NUL 结尾、
    //    超限截断（snprintf 语义），无需再抄一遍；panic 现场不做多余 memcpy。
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        klog::vprintkv2(fmt, ap, bbs->will, sizeof(bbs->will));
        va_end(ap);
    } else {
        bbs->will[0] = '\0';
    }

    // ── 吹哨方 ──
    bbs->whistle_blowser_x2apic_id = query_x2apicid();

    const uint64_t root  = bbs->panic_table_root;
    const uint64_t entry = bbs->panic_img_entry_addr;
    if (root == 0 || entry == 0) {
        for (;;) asm volatile("hlt");
    }

    // ── 跳低半蹦床：rdi=bbs_pa(arg0) rsi=panic 窗口(arg1)
    //    rax=panic root cr3        rcx=panic.elf 入口
    //    蹦床只做：cli → 清 PGE → mov cr3 → jmp rcx；不碰栈。 ──
    const uint64_t tramp = reinterpret_cast<uint64_t>(&panic_trampoline);
    asm volatile(
        "mov %0, %%rdi\n"
        "mov %1, %%rsi\n"
        "mov %2, %%rax\n"
        "mov %3, %%rcx\n"
        "jmp *%4\n"
        :
        : "r"(static_cast<uint64_t>(g_bbs_pa)),
          "r"(static_cast<uint64_t>(g_panic_phyacc)),
          "r"(root), "r"(entry), "r"(tramp)
        : "rdi", "rsi", "rax", "rcx", "memory");
    __builtin_unreachable();
}
