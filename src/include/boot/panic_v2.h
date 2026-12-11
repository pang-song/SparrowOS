#pragma once
#include <stdint.h>
#include "arch/x86_64/abi/pt_regs.h" 

struct panic_bbs_t;
// ════════════════════════════════════════════════════════════════
// panic_v2 — kernel.elf 侧 panic 早初始化 + 发动（MVP）
//
// 时间线（见 Docs/abi/page_table_switch.drawio E4 注记）：
//   · panic_v2_prepare 在 _kernel_Init 里、lidt [global_idtr] **之前**调用；
//     此刻 IDTR 仍指向 init 的 bsp_init_idtr，失败走 init_fatal（init 屏幕/串口）。
//   · lidt 之后 kernel panic 才归 kernel 管；panic_v2 是真正的"跳出 kernel"入口：
//     填 bbs 遗言 → 从 bbs 取 panic_table 根/入口 → jmp 低半恒等蹦床 →
//     蹦床清 PGE / mov cr3 / jmp panic.elf 入口。
//
// 边界（第 1 跳：per-CPU 证据槽 + 胜负选举）：
//   · 选举：g_panic_owner 的 CAS 是唯一真相源，赢家跳 panic.elf，败犬写自己的
//     槽后永久停车（本跳不做 IPI/NMI 广播、不做中断门闩、不自旋等待）；
//   · 槽数组未就绪 / 自身 pid 越界 → 直接停车，不跳（fail-closed）；
//   · 不读 kernel 高半（切表后 panic.elf 只认低半恒等窗 + 64TB 自身映像）；
//   · 打印只走 COM1（端口号来自 bbs->COM1_port_addr，见 abi/panic_v2.h）。
// ════════════════════════════════════════════════════════════════

// 信息包 v2 magic（与 info_fill.cpp / info_pkg_link.cpp 同一常量）
constexpr uint64_t INFO_PKG_V2_MAGIC = 0x494E494B524E4C48ULL;   // "INIKRNLH"

// 早初始化：pkg = kernel 世界页表下的信息包 VA；window_vbase = kernel 世界
// 物理访问窗口基址（_kernel_Init 的 arg1）。失败 → init_fatal::halt。
extern "C" void panic_v2_prepare(void* pkg, uint64_t window_vbase);

// panic 世界黑板（kernel 世界可访问 VA；bbs 未就绪返回 nullptr）。
// 验收/自检用：panic_window_check 要读 pages_arr / pure view / panic_table_root。
extern "C" const panic_bbs_t* panic_v2_bbs();

// gKernelSpace 的根表物理地址（mem_init 建好后定格）。
// panic 跳出前必须保证 CR3 是它：低半蹦床只在 gKernelSpace 的低半有映射，
// 用户 AddressSpace / 其它 CR3 下直接 jmp 蹦床 = #PF → nested panic。
extern uint64_t g_kernel_space_root_pa;

// 发动：fmt + ... 经 klog::vprintkv2 格式化进 bbs->will（512 字节含 NUL，
// 超限自动截断、保证 NUL 结尾），写 whistle 方 x2apic id，然后跳 panic.elf。
// 永不返回。
// 转换符与 init_printk 一致（%c %s %d %i %u %o %x %X %b %p %% + flags/width/
// precision/length，不支持浮点）；%b 是本内核 formatter 的扩展，printf format
// 属性可能对其报 -Wformat 警告——用不用自己权衡。
extern "C" [[noreturn]] void panic_v2(x64_standard_context_v2*ctx,const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

// ════════════════════════════════════════════════════════════════
// SMP panic：per-CPU 证据槽
//   索引 = processor_id（不是 x2apic id）。由 exec_env_prepare 在
//   logical_processor_count 落账后的第一时刻初始化（panic_slots_init）。
//   槽数组是 BSS 定容（MAX_PROCESSORS_COUNT），不依赖堆，早于 multi_heap_enable。
//   只依赖「堆 + 核数」两件事，不依赖调度器 / 中断 / 分配器之后的状态。
// ════════════════════════════════════════════════════════════════
struct panic_cpu_slot {
    panic_context::x64_context ctx;   // 现场（ctx 合法才填，见 ctx_is_plausible）
    // 普通函数调用发动的 panic（arg0 不是内核指针）没有异常帧可归一化，
    // 但调用点本身就是现场：
    //   call_pc  = panic_v2 的返回地址（调用点之后那条指令）
    //   call_rsp = 进入 panic_v2 时的 rsp，恰好指向保存 call_pc 的那个栈槽
    // 全量内存转储之后，可在 dump 里以 call_rsp 为起点回溯调用者栈。
    // ctx 合法（异常/中断帧）时两者为 0，现场看 ctx。
    uint64_t call_pc;
    uint64_t call_rsp;
    uint8_t  flags;                   // 单调 OR 位掩码，唯一发布点
    char     will[512];               // 自己的遗言（含 NUL 位）
};

// flags 只增不减，一律 __atomic_fetch_or。
//   HALTED —— 「已进入不可返回停车道，除本槽外不再碰任何内存」。先置（良民证）。
//   FILLED —— 「本槽 ctx / call_pc / call_rsp / will 已写完」。后置，读方据此才可读。
//   GATED  —— 「被统一停车原语停住」（旁观核，没有遗言，也不该有）。
//              注意：不只门闩会置它 —— IPI_HALT / NMI 快捷路也走同一个
//              panic_stop_self()，所以它读作「被叫停」而非「被门闩叫停」。
// 读方纪律：HALTED 是「安全」判据；FILLED 是「可读」判据。两者不可混用。
//   GATED 与 FILLED 互斥：GATED = 被叫停的旁观核；HALTED 无 FILLED 无 GATED
//   = 败犬挂完牌就死了（写遗言途中二次异常），那是另一种证据。
constexpr uint8_t PANIC_SLOT_HALTED = 1u << 0;
constexpr uint8_t PANIC_SLOT_FILLED = 1u << 1;
constexpr uint8_t PANIC_SLOT_GATED  = 1u << 2;

extern panic_cpu_slot* g_panic_slots;   // 长度 = g_panic_ncpu；nullptr = 未就绪
extern uint32_t        g_panic_ncpu;

// 唯一胜负真相源：0 = 无 panic；非 0 = 已有 panic，值为「赢家 pid + 1」。
// 只用 __atomic_* 访问。kernel_state / GlobalKernelStatus 不参与胜负判定。
extern volatile uint32_t g_panic_owner;

// 分配槽数组；成功 true。调用方失败时必须 boot_halt（fail-closed）。
bool panic_slots_init(uint32_t ncpu);

// AP 是否已经进入「可能执行内核代码」的阶段：由 APs_bringup 在首个 SIPI 之前置位。
// false 的窗口（EARLY_BOOT..APs_INFLIGHT）里 panic 只停 BSP，**不许广播**：
// 此刻其余核还停在固件里等 SIPI，固件的 IDT[2] 不一定有映射 —— 一条 NMI 就能
// 把它们打成 #PF → #DF → 三重故障，整机复位反而会把 BSP 的跳转掐死在蹦床之前。
extern bool g_panic_aps_launched;

// 中断/异常公共门闩（C 链接：asm 异常入口也调它）。
// 语义：本核发现系统已进入 panic 且自己不是赢家 → 置本槽 HALTED → cli;hlt。
// 快路径只有一条原子 load（g_panic_owner == 0 时立即返回）。
extern "C" void panic_gate();

// ── NMI 自锁存 ────────────────────────────────────────────────────
// 一旦有核在 panic 中停过，后续 NMI 直接走「不压异常帧」的快捷停车，
// 避免 NMI 的 IST 栈被反复叠帧（32KB / 每层约 176B ≈ 186 次就溢出
// → #DF → 三重故障，证据全丢）。
// 语义是「已经有一个停车者」，所以是全局而不是 per-CPU：panic 中任何核的
// NMI 都只该做停机这一件事。
// ⚠ 它在 park_self_slot() 里置位 —— 也就是**任何**一次停车（门闩 / IPI_HALT /
//   NMI）都会置它，这正是锁存该有的语义（"已经有人停过了，后面别再做重活"）。
//   所以串口上 park_latched=1 只说明"已有停车者"，**不能**单独当作"NMI 锁存
//   生效"的证据；后者要看 nmi_fast>0。
extern volatile uint8_t g_panic_park_latched;

// 统一停车原语：置本槽 HALTED|GATED → cli;hlt，永不返回。
// 门闩 / IPI_HALT / NMI 快捷路都走它 —— 一个停车点、一份证据格式。
extern "C" [[noreturn]] void panic_stop_self();

// NMI 快捷停车：asm 入口在「已锁存」时直接 call 它，不压异常帧。
// ⚠ 它和 panic_gate 一样**不得读 GS**：用户态 NMI 进来时 GS 还是用户的，
//   这条路径上任何一次 GS 读都会变成 #PF → 三重故障。
extern "C" [[noreturn]] void panic_nmi_park_fast();
