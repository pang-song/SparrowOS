#pragma once
/**
 * kshell_v2_ci.h —— kshell_v2 的「魔法断点 + gdb」前端（宿主 CI / LLM 自动测试用）
 *
 * ════════════════════════════════════════════════════════════════
 * 原理：guest 侧前端；与 host 通过一段【共享信箱】交换输入/输出，
 *      以【魔法断点】作为每次交互的同步点。
 *
 * 魔法断点 = outb(0xDB, 0x80) → 打过补丁的 QEMU 在 ioport80 写 0xDB 时
 *   vm_stop(RUN_STATE_DEBUG) 暂停整机；host（gdb/QMP）观测到 STOP 后
 *   "读上一轮输出 + 写下一轮输入"，再放行。非常适合脚本/LLM 驱动。
 *
 * 一次交互（每次 STOP = 一次往返）：
 *   guest: get_line() → outb(0xDB,0x80) ──vm_stop──▶ host
 *   host : 读 out_area（若 out_ready）→ 清 out_ready
 *          写 in_line + 置 in_ready（或置 in_abort 终止）
 *          放行（continue / QMP cont）
 *   guest: 读 in_line → 返回；跑命令；emit_one_run() 把整片输出序列化进 out_area
 *   ……循环：下一条命令又会在 outb(0xDB,0x80) 停下
 *
 * host 每次 STOP 都必须回应（写输入或 abort）——否则 guest 会在 get_line 打转、
 *   反复触发 STOP（"空转停点"）。
 *
 * ⚠️ 依赖打过补丁的 QEMU（dev_tools/tcg-trace/patches/qemu-ioport80-magic-bp.patch）。
 *    实体机 / 未打补丁 QEMU 上该写为无害的 POST 口写，但【不会】停下 →
 *    本前端必须先经 debug_cap 能力探测，不支持时【降级】（见 debug_cap.h）。
 *
 * 这是"整片原子输出"（emit_one_run）落到宿主的最简实现：一次 stop 交付一整个
 *   命令运行的完整日志片。
 * ════════════════════════════════════════════════════════════════
 */
#include <stdint.h>
#include <stddef.h>
#include "shell/kshell_v2.h"   // kshell_v2_frontend

namespace kshell_v2_ci_cfg
{
constexpr size_t LINE_MAX = 512;         // 单条命令输入上限
constexpr size_t OUT_MAX  = 16 * 1024;   // 单次 run 的序列化输出上限（超出即截断）
}  // namespace kshell_v2_ci_cfg

// stop 请求类型（guest → host，信箱 req_kind）：区分「普通取行」与「危险确认问询」
constexpr uint32_t KSHELL_CI_REQ_INPUT   = 0;   // 取普通命令行
constexpr uint32_t KSHELL_CI_REQ_CONFIRM = 1;   // 危险命令 yes/no 确认

// ════════════════════════════════════════════════════════════════
// 共享信箱（host / guest 双向）—— 布局即协议，两端不得各自复现。
// ════════════════════════════════════════════════════════════════
struct kshell_v2_ci_mailbox
{
    // ── host → guest ──
    volatile uint32_t in_ready;    // 1 = in_line 有效（放行一条命令）
    volatile uint32_t in_abort;    // 1 = 请求终止会话（get_line 返回 -1）
    char              in_line[kshell_v2_ci_cfg::LINE_MAX];

    // ── guest → host ──
    volatile uint32_t req_kind;    // 本次 stop 请求类型：0=INPUT 1=CONFIRM（见 KSHELL_CI_REQ_*）
    volatile uint32_t out_ready;   // 1 = out_area 有效（一次 run 的输出就绪）
    volatile uint32_t out_count;   // 本次 run 的记录条数
    uint32_t          out_bytes;   // out_area 有效字节数
    char              out_area[kshell_v2_ci_cfg::OUT_MAX];
};

// ── 魔法断点：guest 每次取输入前 outb(KSHELL_CI_MAGIC_BYTE, KSHELL_CI_MAGIC_PORT) ──
//   （补丁只认 ioport80 写 0xDB → vm_stop；其余写法对未打补丁环境无害。）
#define KSHELL_CI_MAGIC_PORT 0x80
#define KSHELL_CI_MAGIC_BYTE 0xDB

// ── 共享信箱实例指针（全局符号，host 可经 gdb/kernel.elf 符号寻址）──
//   ⚠️ ABI/协议变化：该符号现在是指针（kshell_v2_ci_mailbox*），不再是信箱对象本身。
//   信箱在 kshell_v2_ci_frontend() 首次被调用且该前端获选时才 FPA exact 分配；
//   未选中（或被选择链降级）时指针保持 nullptr。
//   宿主必须先经符号读一次指针值，得到非零地址后再按结构体偏移访问；
//   指针为空 = 信箱未分配，必须明确报错，禁止按偏移读 0 地址。
extern "C" kshell_v2_ci_mailbox* g_kshell_v2_ci_mailbox;

// ── 信箱运行时地址（供无符号表的 host 抓取）；未分配时返回 nullptr ──
extern "C" const void* kshell_v2_ci_mailbox_addr(void);

// ── 前端工厂：返回静态 kshell_v2_frontend 的地址 ──
// ymir 用法：pkg.func_raw = (uint64_t)kshell_v2::main_loop;
//             pkg.args[0]  = (uint64_t)kshell_v2_ci_frontend();
const kshell_v2_frontend* kshell_v2_ci_frontend(void);
