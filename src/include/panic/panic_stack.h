#pragma once
#include <stdint.h>

#include "memory/memory_base.h"   // vaddr_t / phyaddr_t

// ════════════════════════════════════════════════════════════════════
// panic_stack — 两段栈：起始小栈（链接脚本里）+ 大业务栈（运行期建）
//
// 为什么分两段（设计方 2026-10-31 拍板）：
//   panic.elf 的**固有栈尽可能小**——启动阶段只做 IDT/GDT、bbs 自指引导、
//   串口、页框账本、堆、MMU 重建这些"环境准备"；这一段在 panic.ld 的
//   `.stack` 段里（NOLOAD，上下各有 4 KiB guard 地址空洞），尺寸是编译期
//   常量，不需要任何分配，也没有"分配失败就没栈"的死结。
//
//   一旦页框 MM + MMU 就绪（"打下洛阳"），就向 panic_pmem 要一段物理连续
//   页、经运行期分区映射成 WB 内存，**上下各留一个 4 KiB not-present 洞**，
//   然后由 entry.asm 把 RSP 切过去。此后全量内存转储这类"大业务"（RavenFS
//   的 8 KiB 片缓冲、B+tree RMW、日志格式化……）都在这段大栈上跑。
//
// 切栈只在汇编里发生（`src/panic/entry.asm`，借鉴 `ap_bootstrap_init`
// 返回新 RSP 的写法）：
//
//     call panic_stage1        ; 小栈：环境准备，返回大栈 RSP（0 = 没有）
//     test rax, rax
//     jz   .keep
//     mov  rsp, rax            ; ← 唯一一次切栈
//     xor  rbp, rbp
// .keep:
//     call panic_stage2        ; 大栈：业务（[[noreturn]]，不再返回）
//
// **高级语言内部坚决不切栈**：C++ 函数只负责"申请 + 映射 + 返回新栈底"，
// 它自己仍然跑在旧栈上，返回后由汇编决定下一段用哪根栈。这样编译器对
// 栈帧的假设、返回地址、异常帧（panic_vec_common 用当前 RSP）都不会被
// 语言层面凭空改变的 RSP 破坏。
//
// 失败语义：大栈拿不到（物理页不连续 / arena 没空间）→ 返回 0，entry.asm
// 保持小栈继续；需要大栈的业务（RavenFS）由 main 侧显式跳过并打日志。
// ════════════════════════════════════════════════════════════════════

/// 目标大栈字节数（先按这个要，拿不到按 256K/128K/64K 阶梯回退）。
inline constexpr uint64_t panic_big_stack_target_bytes = 512 * 1024;
/// 低于这个尺寸就不算"大栈"（RavenFS 实测峰值 ~19 KiB，64K 仍留 3 倍余量）。
inline constexpr uint64_t panic_big_stack_min_bytes    = 64 * 1024;
/// 两端 guard 洞各一页（not-present，写在上面直接 #PF）。
inline constexpr uint64_t panic_big_stack_guard_bytes = 4 * 1024;

struct panic_big_stack_info {
    vaddr_t  data_va;     ///< 数据区起点（下洞之后第一页）
    vaddr_t  span_lo;     ///< 整段起点（含下洞）
    vaddr_t  span_hi;     ///< 整段上界（exclusive，含上洞）
    uint64_t bytes;       ///< 数据区字节数（= 可用栈空间）
    phyaddr_t pa;         ///< 物理基址
    uint8_t  ready;       ///< 1 = 已映射并涂色；0 = 失败（其余字段无意义）
};

/**
 * 申请 + 映射 + 涂色（0xA5，供高水位统计）。**不切栈**。
 *
 * @return 交给 entry.asm 的新 RSP（= 大栈高地址端 = 数据区末尾，16 字节对齐）；
 *         0 = 没有大栈（调用方继续用小栈）。
 *
 * 前置条件：panic_pmem 与 panic_mmu 都已就绪（运行期分区可映射）。本函数
 * 自己在内部按阶梯回退，失败只打日志。
 */
uint64_t panic_stack_install();

/// 大栈是否可用（main 侧据此决定要不要跑 RavenFS 这类大栈业务）。
bool panic_stack_big_active();

// 最近一次 install 的取证面（未 install 返回零值结构）。
const panic_big_stack_info* panic_stack_get();

/**
 * 大栈已用字节数高水位（扫描涂色，从数据区底部往上找第一个非 0xA5 字节）。
 * 必须在大栈装好之后、且确实跑在大栈上时调用才有意义；未装好返回 0。
 */
uint64_t panic_stack_high_water();

/// 起始小栈的已用高水位（同样靠涂色：stage1 开头涂，切栈前扫）。
/// 由 main 侧在 stage1 里调用，返回字节数；未涂色返回 0。
uint64_t panic_boot_stack_peak();

/// 起始小栈的总字节数（panic.ld 的 .stack 段大小）。
uint64_t panic_boot_stack_size();

/// 给起始小栈涂色（0xA5）。必须在 stage1 的**第一条**调用：它只涂当前 RSP
/// 以下的区域，之前的栈使用不留证据 —— 这正是"stage1 自己的高水位"。
void panic_boot_stack_paint();
