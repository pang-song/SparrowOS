#include "boot/panic_v2.h"
#include "abi/boot.h"
#include "abi/panic_v2.h"
#include "arch/x86_64/cpuid_intel.h"                       // query_x2apicid()
#include "arch/x86_64/Interrupt_system/loacl_processor.h"  // fast_get_processor_id()
#include "arch/x86_64/abi/GS_complex.h"                    // gs_complex_t
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"    // PROCESSOR_ID_GS_INDEX
#include "arch/x86_64/core_hardwares/serial_port.h"        // polling_puts
#include "arch/x86_64/core_hardwares/lapic.h"              // x2apic ICR（广播 NMI_STOP）
#include "ktime.h"                                         // get_microsecond_stamp()（有界等待）
#include "panic.h"                    // panic_context::x64_context / panic_frame()
#include "init/init_fatal.h"
#include "abi/src_loc.h"
#include "log/vprintkv2.h"
#include "arch/x86_64/abi/base.h"     // MAX_PROCESSORS_COUNT（panic 槽 BSS 定容）
#include "arch/x86_64/intel_processor_trace.h"  // PT 黑匣子：panic 时冻结本核的环
#include <cstdarg>

// panic 路径只认这一条声明，不 include 整个中断管理器头：
// 那个头会把调度器/中断的一大堆类型拖进本 TU，panic 不该有这种编译期依赖。
extern "C" void broadcast_halt();

// 遗言落盘（2026-12-07 实机事故后补）：由 src/fs/rfs_kshell/rfs_log_backend.cpp
// 提供。语义见那里的注释 —— 只在「没有任何核在日志路径里」时才真写盘，
// 返回 false 一律当作「跳过」，panic 侧不做任何补救。
extern "C" bool rfs_log_panic_flush_best_effort(uint64_t* out_bytes);

// 全局（常量初始化，无动态构造）
panic_cpu_slot* g_panic_slots = nullptr;
// 槽数组 BSS 定容：核数上限由 MAX_PROCESSORS_COUNT 约束，永不新分配。
// panic 槽必须在 multi_heap_enable 之前就可用（第一条可能 panic 的路径），
// 因此不能依赖堆。共 < 64 × sizeof(panic_cpu_slot) 的 BSS 预算。
alignas(panic_cpu_slot) static panic_cpu_slot g_panic_slots_storage[MAX_PROCESSORS_COUNT];
uint32_t        g_panic_ncpu  = 0;
volatile uint32_t g_panic_owner = 0;
// 「已经有一个停车者」的全局锁存（NMI 快捷停车用，见 header 说明）。
volatile uint8_t g_panic_park_latched = 0;
// 见头文件注释：false = 其余核还在固件里，广播 NMI 会替我们把整机复位。
bool g_panic_aps_launched = false;
// NMI 快捷路命中次数：>0 就证明「自锁存」真的把后续 NMI 拦在了压帧之前。
volatile uint32_t g_panic_nmi_fast_count = 0;
// gKernelSpace 根表 PA：mem_init 建好后写一次。panic 跳蹦床前用它强制切表
// （用户 AddressSpace / 其它 CR3 下低半没有蹦床映射）。
phyaddr_t g_kernel_space_root_pa = 0;

// g_gs_by_apicid 由 Processor/APs_bringup.cpp 定义（头里只有无长度版本）。
// 长度由同一文件在本跳导出，供槽索引做边界检查。
// 注：这两条声明放在匿名 namespace 之外 —— 匿名 namespace 会给名字内部链接，
//     与 APs_bringup.cpp 的外部定义对不上（链接期未定义引用）。
extern gs_complex_t** g_gs_by_apicid;
extern uint32_t       g_gs_by_apicid_count;

extern "C" void panic_trampoline(void);   // .panic_trampoline 段（低半恒等，0x80000）

namespace {
phyaddr_t g_bbs_pa       = 0;
vaddr_t   g_kernel_phyacc = 0;

// 只信 rdmsr + 静态表，绝不读 GS。
// 门闩在用户态出错时也可能被调用（此刻 GS 可能还是用户的），
// 以及 panic 现场 GS 本身就可能被毁 —— 两条都要求这条路不碰 GS。
bool lookup_pid_no_gs(uint32_t* out)
{
    const uint32_t apic = query_x2apicid();
    if (g_gs_by_apicid == nullptr || apic >= g_gs_by_apicid_count) return false;
    gs_complex_t* cx = g_gs_by_apicid[apic];
    if (cx == nullptr) return false;
    *out = (uint32_t)(cx->slots[PROCESSOR_ID_GS_INDEX] & 0xFFFFFFFFu);
    return true;
}

// 槽索引不能依赖 GS：GS 正是 panic 现场最可能被毁的东西。
// x2APIC ID 走 rdmsr，是唯一可信来源；再由 g_gs_by_apicid 换 processor_id。
// 表未就绪（APs_bringup 之前）才退回 GS —— 那时一定是内核上下文。
uint32_t self_pid_robust()
{
    uint32_t p = 0;
    if (lookup_pid_no_gs(&p)) return p;
    return fast_get_processor_id();
}

bool ctx_is_plausible(const x64_standard_context_v2* c)
{
    if (c == nullptr) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(c);
    if (p < 0xFFFF800000000000ULL) return false;   // 内核高半
    if ((p & 0x7u) != 0) return false;             // 8 字节对齐
    return true;
}

[[noreturn]] void park_forever()
{
    for (;;) asm volatile("cli; hlt");
}

// 旁观核停车：只置 HALTED，不置 FILLED —— 它没有遗言要写。
// 与败犬共用同一个「不可返回」语义，区别只在有没有现场。
// 认不出自己（静态表未就绪）就不写槽，直接停 —— 宁可不留痕，不写错别人的槽。
[[noreturn]] void park_self_slot()
{
    // 旁观核：确认停车 = 冻结本核的 PT 环。放在最前面，后面只剩写槽和 cli;hlt。
    // 用 pid 版本（不读 GS）：走到这里说明已 panic，GS 可能是坏的。
    __atomic_store_n(&g_panic_park_latched, 1, __ATOMIC_RELEASE);
    uint32_t me = 0;
    const bool have_me = lookup_pid_no_gs(&me);
    if (have_me) pt_blackbox_disable_pid(me);
    if (have_me && g_panic_slots != nullptr && me < g_panic_ncpu) {
        // 只给「还没挂过牌」的核贴 GATED。已经 HALTED 的核是败犬（它先挂牌
        // 再写遗言），若此刻被 NMI 打断，它仍应被记成「败犬中途而死」，
        // 而不是伪装成被门闩叫停的旁观核 —— 那是两种不同的证据。
        const uint8_t prev = __atomic_load_n(&g_panic_slots[me].flags, __ATOMIC_ACQUIRE);
        if (!(prev & PANIC_SLOT_HALTED))
            __atomic_fetch_or(&g_panic_slots[me].flags,
                              (uint8_t)(PANIC_SLOT_HALTED | PANIC_SLOT_GATED),
                              __ATOMIC_ACQ_REL);
    }
    for (;;) asm volatile("cli; hlt");
}

// panic 打印：只走串口轮询（无锁、无后端、无日志环），CRLF 自己补。
uint32_t cstr_len(const char* s, uint32_t cap)
{
    uint32_t n = 0;
    while (n < cap && s[n] != '\0') ++n;
    return n;
}
void pp_puts(const char* s) { polling_puts(s, cstr_len(s, 4096)); }
// 定长版本：槽里的 will 只有 512 字节，越界读会把相邻槽一起拖进串口。
void pp_puts_n(const char* s, uint32_t cap) { polling_puts(s, cstr_len(s, cap)); }

void pp_printf(const char* fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    klog::vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);
    pp_puts(buf);
}

void report_slots(uint32_t me)
{
    for (uint32_t i = 0; i < g_panic_ncpu; ++i) {
        const panic_cpu_slot* s = &g_panic_slots[i];
        const uint8_t f = __atomic_load_n(&s->flags, __ATOMIC_ACQUIRE);
        if (f == 0 && i != me) continue;
        if (f & PANIC_SLOT_FILLED) {
            // 有现场：打完整一行（nmi_latched 让「锁存生效」在串口上可观测）
            pp_printf("[panic] cpu=%u %s%sFILLED park_latched=%u "
                      "rip=0x%llx cr2=0x%llx cr3=0x%llx\r\n",
                      (unsigned)i,
                      (i == me) ? "WINNER " : "LOSER ",
                      (f & PANIC_SLOT_HALTED) ? "HALTED " : "",
                      (unsigned)__atomic_load_n(&g_panic_park_latched, __ATOMIC_ACQUIRE),
                      (unsigned long long)s->ctx.rip,
                      (unsigned long long)s->ctx.cr2,
                      (unsigned long long)s->ctx.cr3);
            pp_puts("[panic]   will: ");
            pp_puts_n(s->will, (uint32_t)sizeof(s->will));
            pp_puts("\r\n");
            if (s->call_pc != 0)
                pp_printf("[panic]   call_pc=0x%llx call_rsp=0x%llx\r\n",
                          (unsigned long long)s->call_pc,
                          (unsigned long long)s->call_rsp);
        } else {
            // 只挂了牌没写完。GATED 的核留给第二次点卯统一报（否则会重复两遍），
            // 这里只报「败犬挂完牌就死了」—— 写遗言途中二次异常，那是证据。
            if (!(f & PANIC_SLOT_GATED))
                pp_printf("[panic] cpu=%u LOSER HALTED but no will "
                          "(died while writing it)\r\n", (unsigned)i);
        }
    }
}

// ── 有界等待 & 广播 ────────────────────────────────────────────────
// 时间预算的由来：调度器的 deadline 是 20ms 量级。整个 panic 窗口必须短于它，
// 否则自旋期间别的核会把 sleeper 唤醒、开始改调度器状态 —— 那正好和"冻结证据"
// 的目的相反。实测败犬写完 512B 遗言只需 <10µs，5ms 已是 500 倍冗余；
// 两段上限合计 10ms，仍稳稳落在 20ms 以内。
constexpr uint32_t PANIC_WAIT_FILLED_US = 5000;   // 等败犬交遗言
constexpr uint32_t PANIC_WAIT_HALTED_US = 5000;   // 等旁观核被停住（TCG 下 2ms 曾漏过 1/6）

uint32_t count_mask(uint8_t mask, uint32_t exclude)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_panic_ncpu; ++i) {
        if (i == exclude) continue;
        if (__atomic_load_n(&g_panic_slots[i].flags, __ATOMIC_ACQUIRE) & mask) ++n;
    }
    return n;
}

void wait_mask(uint8_t mask, uint32_t want, uint32_t me, uint32_t budget_us)
{
    if (want == 0) return;
    const uint64_t deadline = ktime::get_microsecond_stamp() + budget_us;
    while (count_mask(mask, me) < want &&
           ktime::get_microsecond_stamp() < deadline)
        asm volatile("pause");
}

// 广播 NMI：delivery mode = NMI，ALL_EXCLUDING_SELF。向量被硬件忽略。
// 这是唯一能停住 IF=0 自旋核的手段；固定 IPI 只是礼貌。
void broadcast_nmi_allbutself()
{
    x2apic::x2apic_icr_t icr = {};
    icr.param.vector                = 0;
    icr.param.delivery_mode         = LAPIC_PARAMS_ENUM::DELIVERY_MODE_T::NMI;
    icr.param.destination_mode      = LAPIC_PARAMS_ENUM::DESTINATION_T::PHYSICAL;
    icr.param.destination_shorthand = LAPIC_PARAMS_ENUM::DESTINATION_SHORTHAND_T::ALL_EXCLUDING_SELF;
    icr.param.destination.id        = 0;
    x2apic::x2apic_driver::raw_send_ipi(icr);
}

// 只报被门闩停住的旁观核（第二次点卯）。与第一次的"败犬遗言"分开打，
// 免得同一条信息出现两遍。
void report_gated(uint32_t me)
{
    for (uint32_t i = 0; i < g_panic_ncpu; ++i) {
        if (i == me) continue;
        const uint8_t f = __atomic_load_n(&g_panic_slots[i].flags, __ATOMIC_ACQUIRE);
        if (!(f & PANIC_SLOT_GATED)) continue;
        pp_printf("[panic] cpu=%u GATED (stopped by panic gate)\r\n", (unsigned)i);
    }
}
}  // namespace

// ── 公共门闩 ─────────────────────────────────────────────────────
// 装在所有中断/异常入口的最前面：
//   · 已 panic 且本核是赢家 → 立即返回（赢家不能被自己发动的广播停掉）；
//   · 已 panic 且不是赢家   → 置本槽 HALTED + cli;hlt，永不返回。
// 这里不打印、不加锁、不 EOI —— 世界已死，任何副作用都可能踩到赢家的证据。
extern "C" [[gnu::noinline]] void panic_gate()
{
    const uint32_t o = __atomic_load_n(&g_panic_owner, __ATOMIC_ACQUIRE);
    if (o == 0) return;
    uint32_t me = 0;
    if (lookup_pid_no_gs(&me) && o == me + 1) return;   // 赢家自己不许被自己停掉
    park_self_slot();
}

// 统一停车原语的两个薄壳：门闩 / IPI_HALT / NMI 快捷路都落在这一个点上，
// 保证「一个停车点、一份证据格式」（HALTED|GATED）。
extern "C" [[noreturn]] void panic_stop_self()     { park_self_slot(); }
extern "C" [[noreturn]] void panic_nmi_park_fast()
{
    // 走到这里 = 已锁存：说明这条 NMI 被拦在了压帧之前。计一次，供验收判读。
    __atomic_fetch_add(&g_panic_nmi_fast_count, 1u, __ATOMIC_RELAXED);
    park_self_slot();
}

bool panic_slots_init(uint32_t ncpu)
{
    if (g_panic_slots != nullptr) return true;
    if (ncpu == 0 || ncpu > MAX_PROCESSORS_COUNT) return false;
    // panic_cpu_slot 是纯 POD：用 BSS 定容数组 + 显式清零（等价于 new T[n]()）。
    __builtin_memset(g_panic_slots_storage, 0, ncpu * sizeof(panic_cpu_slot));
    g_panic_slots = g_panic_slots_storage;
    g_panic_ncpu = ncpu;
    return true;
}

// ============================================================================
// kernel.elf 侧 panic 发动（MVP）
// ============================================================================
// 两个全局（常量初始化，无动态构造）：
//   g_bbs_pa        —— bbs 物理页（init 预建，packet 一等字段）
//   g_kernel_phyacc —— kernel 世界物理窗口基址（_kernel_Init arg1），
//                      用来在本世界读 bbs；不用 main_window_vbase，因为
//                      exec_env_prepare 之前它还没落地。
// panic 世界的窗口基址不作为入口参数传：目录只有 bbs_pa 一个 arg0，
// vbase 由 panic.elf 从 bbs->panic_img_paddr_access_window 自指推导。
// ============================================================================

extern "C" void panic_v2_prepare(void* pkg_raw, uint64_t window_vbase)
{
    auto* pkg = reinterpret_cast<init_to_kernel_header_v2*>(pkg_raw);
    if (pkg == nullptr || pkg->magic != INFO_PKG_V2_MAGIC) {
        // 此刻 IDTR 仍是 init 的：init_fatal 能打印（但 kernel 侧 g_uart_base_port
        // 尚未认领 → 默认静默停机；fail-closed 是预期行为）。
        init_fatal::halt(SRC_LOC());
    }

    g_kernel_phyacc = window_vbase;
    g_bbs_pa        = pkg->panic_bbs_pa;

    if (g_bbs_pa == 0) init_fatal::halt(SRC_LOC());

    auto* bbs = reinterpret_cast<panic_bbs_t*>(g_kernel_phyacc + g_bbs_pa);
    if (bbs->magic != PANIC_BBS_MAGIC || bbs->version != PANIC_BBS_VERSION)
        init_fatal::halt(SRC_LOC());

    // 窗口基址的唯一口径在 bbs 里（panic_img_paddr_access_window.vbase()）；
    // packet 的 panic_phyacc_vbase 只是 init 顺手报的副本。两边不一致 = ABI 漂了，
    // panic.elf 会按 bbs 的值去访问物理内存 → 不可预测，故 fail-closed。
    if (pkg->panic_phyacc_vbase != bbs->panic_img_paddr_access_window.vbase())
        init_fatal::halt(SRC_LOC());
}

// 验收/自检入口：bbs 在 kernel 世界下的可访问 VA。
extern "C" const panic_bbs_t* panic_v2_bbs()
{
    if (g_bbs_pa == 0) return nullptr;
    return reinterpret_cast<const panic_bbs_t*>(g_kernel_phyacc + g_bbs_pa);
}

extern "C" [[noreturn]] void panic_v2(x64_standard_context_v2* ctx, const char* fmt, ...)
{
    asm volatile("cli" ::: "memory");

    // ── 普通函数调用发动的 panic：调用点本身就是现场 ──
    // arg0 不是内核指针（最常见是 nullptr）时，没有异常帧可归一化。
    // 用 __builtin_frame_address(0) 读本函数的帧指针（这个内建会强制 GCC
    // 为本函数保留 rbp，即使 Release -O2 也不省略），于是：
    //   rbp + 8   = 返回地址槽 = 进入本函数时的 rsp
    //   [rbp + 8] = 返回地址   = 调用点之后那条指令的 PC
    // 两个值写进本核槽；全量内存转储之后可在 dump 里以 call_rsp 为起点
    // 回溯调用者栈。ctx 合法（异常/中断帧）时保持 0，现场看 ctx。
    const bool     call_frame = !ctx_is_plausible(ctx);
    const uint64_t call_rbp   = (uint64_t)__builtin_frame_address(0);
    const uint64_t call_pc    = call_frame ? (uint64_t)__builtin_return_address(0) : 0;
    const uint64_t call_rsp   = call_frame ? (call_rbp + 8) : 0;

    const uint32_t me = self_pid_robust();
    if (g_panic_slots == nullptr || me >= g_panic_ncpu)
        park_forever();                        // 槽未就绪：不跳（跳过去也读不到）

    panic_cpu_slot* mine = &g_panic_slots[me];

    // ── 抢赢家：唯一真相源 ──
    uint32_t expect = 0;
    const bool winner =
        __atomic_compare_exchange_n(&g_panic_owner, &expect, me + 1,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);

    if (!winner) {
        // ── 败犬：先挂牌（良民证），再写自己的现场，然后停车，永不返回 ──
        if (__atomic_fetch_or(&mine->flags, PANIC_SLOT_HALTED, __ATOMIC_ACQ_REL)
                & PANIC_SLOT_HALTED)
            park_forever();                    // 重入：挂过牌了，不再格式化（防坏栈死循环）
        // 确认不是重入之后才写调用点：重入的第二次 panic 不能覆盖第一次的证据。
        mine->call_pc  = call_pc;
        mine->call_rsp = call_rsp;
        // 确认 panic 身份后立刻冻结本核的 PT 环：后面的写槽/格式化/串口输出
        // 都是 panic 自己产生的噪声，不该覆盖崩溃前的历史。
        pt_blackbox_disable_pid(me);
        if (ctx_is_plausible(ctx)) panic_frame(ctx, &mine->ctx);
        if (fmt) {
            va_list ap; va_start(ap, fmt);
            klog::vprintkv2(fmt, ap, mine->will, (uint32_t)sizeof(mine->will));
            va_end(ap);
        } else {
            mine->will[0] = '\0';
        }
        __atomic_store_n(&mine->flags,
                         (uint8_t)(mine->flags | PANIC_SLOT_FILLED), __ATOMIC_RELEASE);
        park_forever();
    }

    // ── 赢家：先保命（现场 + 遗言），再动世界 ──
    // 但 PT 环要第一个冻：panic 自己的格式化/串口输出跑起来之后，环里就只剩
    // panic 的噪声了。先清 TraceEn 同时把内部缓冲 flush 干净，崩溃前的尾巴
    // 才真正落在内存里。
    mine->call_pc  = call_pc;
    mine->call_rsp = call_rsp;
    pt_blackbox_disable_pid(me);

    auto* bbs = g_bbs_pa ? reinterpret_cast<panic_bbs_t*>(g_kernel_phyacc + g_bbs_pa)
                         : nullptr;
    if (bbs == nullptr || bbs->magic != PANIC_BBS_MAGIC ||
        bbs->version != PANIC_BBS_VERSION)
        park_forever();

    if (ctx_is_plausible(ctx)) panic_frame(ctx, &mine->ctx);

    if (fmt) {
        va_list ap; va_start(ap, fmt);
        klog::vprintkv2(fmt, ap, bbs->will, (uint32_t)sizeof(bbs->will));
        va_end(ap);
    } else {
        bbs->will[0] = '\0';
    }
    for (uint32_t i = 0; i < sizeof(mine->will); ++i) mine->will[i] = bbs->will[i];
    // 把"发动 panic 的那颗核"写进 bbs；panic_dump 原样搬进 note.executor_x2apic_id。
    bbs->whistle_blowser_x2apic_id = query_x2apicid();
    __atomic_store_n(&mine->flags,
                     (uint8_t)(mine->flags | PANIC_SLOT_FILLED), __ATOMIC_RELEASE);

    // ── 世界是否已经被我们放出去？──
    // g_panic_aps_launched == false（EARLY_BOOT..APs_INFLIGHT）：其余核还停在
    // 固件里等 SIPI，固件 IDT[2] 未必有映射。此时广播 NMI 会把它们打成
    // #PF→#DF→三重故障，整机复位，反而把本核的跳转掐死在蹦床之前。
    // 这一段只停 BSP —— 它们本来也没在跑内核代码。
    if (!g_panic_aps_launched) {
        report_slots(me);
    } else {
        // ① 等败犬交遗言（有界；超时照继续）
        wait_mask(PANIC_SLOT_FILLED, g_panic_ncpu - 1, me, PANIC_WAIT_FILLED_US);

        // ② 点卯：败犬遗言（串口单写者）
        report_slots(me);

        // ③ 广播：先礼貌（固定 IPI），再保证（NMI）。两条都发，不做"等超时才升级"。
        //    ⚠ 注：x86_vecs_deliver_mgr.cpp 里 idt_vec_demux_entry 的
        //    case ipi_vecs::IPI_HALT 现在被 panic_gate() 先行拦截 —— 已 panic 的核
        //    在进入 demux 之前就被门闩停住，那条 case 实际不可达。此处不删（避免动
        //    别人正在改的文件），保留它作为"门闩未覆盖时"的兜底。
        broadcast_halt();
        broadcast_nmi_allbutself();

        // ④ 等旁观核被门闩停住（有界；超时照跳 —— 证据比完美重要）
        wait_mask(PANIC_SLOT_HALTED, g_panic_ncpu - 1, me, PANIC_WAIT_HALTED_US);

        // ⑤ 第二次点卯：只报被门闩停住的旁观核
        report_gated(me);

        // ⑥ 停核收据：让验收不必靠反汇编猜「世界是不是真的安分了」
        pp_printf("[panic] stop-check: halted=%u/%u park_latched=%u nmi_fast=%u\r\n",
                  (unsigned)count_mask(PANIC_SLOT_HALTED, me),
                  (unsigned)(g_panic_ncpu - 1),
                  (unsigned)__atomic_load_n(&g_panic_park_latched, __ATOMIC_ACQUIRE),
                  (unsigned)__atomic_load_n(&g_panic_nmi_fast_count, __ATOMIC_RELAXED));
    }

    // ── ⑦ 遗言落盘 ──
    //   环里的最后几 KB 只在内存里（inode 只有 close 才提交），而 panic 不等命令
    //   边界。这里在「世界已经安静、尚未跳蹦床」的唯一窗口做一次 drain + commit，
    //   让卷上的 kshell_log_*.txt 带着崩溃前的尾巴。守卫条件在 backend 侧：
    //   任何核在日志/NVMe 路径上就跳过 —— 宁可少一段文本，不能丢转储。
    uint64_t witness_bytes = 0;
    const bool witness_ok = rfs_log_panic_flush_best_effort(&witness_bytes);
    pp_printf("[panic] witness-log: %s bytes=%llu\r\n",
              witness_ok ? "committed" : "skipped",
              (unsigned long long)witness_bytes);

    // ── 跳低半蹦床（保持原实现不变）──
    // ⚠ CR3 不变量：蹦床（VA=PA=0x80000）只映射在 **gKernelSpace 的低半**。
    //   kernel_tmp_table 时代 init 也补过一条，但一旦切成 gKernelSpace，其它
    //   AddressSpace（用户进程）的低半就没有它了；此时直接 jmp 蹦床 = #PF →
    //   nested panic。跳之前强制把 CR3 切回 gKernelSpace（若已经在，无操作）。
    //   栈/代码都在高半，gKernelSpace 照常映射；bbs 已读完，不依赖旧 CR3。
    if (g_kernel_space_root_pa != 0) {
        uint64_t cr3 = 0;
        asm volatile("mov %%cr3, %0" : "=r"(cr3));
        if ((cr3 & ~0xFFFull) != g_kernel_space_root_pa) {
            asm volatile("mov %0, %%cr3" ::"r"(g_kernel_space_root_pa) : "memory");
        }
    }

    const uint64_t root  = bbs->panic_table_root;
    const uint64_t entry = bbs->panic_img_entry_addr;
    if (root == 0 || entry == 0) park_forever();

    // ── 入口唯一参数（自指）：arg0 = bbs_pa + panic 物理窗 vbase ──
    //   窗口基址只能从 bbs 里读；panic.elf 拿到 arg0 后先解引用出 bbs，再从
    //   bbs->panic_img_paddr_access_window.vbase() 反推窗基址与 bbs_pa。
    //   bbs 页本身在窗里（init 用 window_covers 校验过），所以这个 VA 一定有映射。
    const uint64_t bbs_va = g_bbs_pa + bbs->panic_img_paddr_access_window.vbase();

    const uint64_t tramp = reinterpret_cast<uint64_t>(&panic_trampoline);
    // 入口只传 arg0：vbase 由 panic.elf 从 bbs 的窗口描述自指推导。
    asm volatile(
        "mov %0, %%rdi\n"
        "mov %1, %%rax\n"
        "mov %2, %%rcx\n"
        "jmp *%3\n"
        :
        : "r"(bbs_va),
          "r"(root), "r"(entry), "r"(tramp)
        : "rdi", "rax", "rcx", "memory");
    __builtin_unreachable();
}
