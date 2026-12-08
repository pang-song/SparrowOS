#pragma once
// ════════════════════════════════════════════════════════════════════════
// fpu_xstate.h — FPU 解禁的全局模板（0.1.0 / WP1）
//
// 契约来源：Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §2.1
//           Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md §5.0 / §5.1 / §5.8
//
// 定位
// ----
//   BSP 在 AP bring-up 之前一次性完成：
//     ① CPUID 硬门槛（SSE2 / FXSR / XSAVE / AVX / AVX2 / SMEP / SMAP，缺一收尸）；
//     ② XCR0 剪枝（{0,1,2} + 有则 {5,6,7}；PKRU/MPX/AMX 不开）；
//     ③ 保存方式选择（XSAVES > XSAVEOPT > XSAVE）；
//     ④ 用「与热路径同族」的保存指令生成初始模板。
//   结果写进 g_fpu（kernel .bss），之后对 AP / 用户态只读。
//
// 本文件只覆盖 WP1（boot 地基）。每任务分配 / 切换 / #NM 属 WP2-WP4，
// 这里只留 area_is_used() 这一个判据接口，不实现分配与切换。
// ════════════════════════════════════════════════════════════════════════

#include <stdint.h>

// 前置声明：避免为了一个只读判据把整份 Scheduler/task.h 拖进 boot 头。
// 实现侧（fpu_xstate.cpp）包含完整 task.h。
class task;

namespace fpu {

// 保存指令族。数值写进 g_fpu.save_kind，也是热路径选择的唯一依据。
enum class save_kind : uint32_t {
    XSAVE    = 0,   // 无 XSAVEOPT / XSAVES 时的兜底（标准格式）
    XSAVEOPT = 1,   // TCG 档：有 XSAVEOPT 无 XSAVES
    XSAVES   = 2,   // 有则优先（压缩格式，仅 CPL0）
};

// BSP 唯一写者，发布后只读。ready 用 release store 发布，AP 用 acquire 读。
struct global_t {
    uint64_t xcr0;          // 剪枝后的有效位（P2 = 0x7 / P3 = 0xE7）
    uint32_t area_size;     // 每任务区容量：XSAVES = cmp_size，否则 std_size
    uint32_t std_size;      // CPUID.0D.0:EBX（在 XSETBV 之后读，反映剪枝后 XCR0）
    uint32_t cmp_size;      // 按剪枝掩码逐组件累加（压缩格式上限）
    uint32_t save_kind;     // enum save_kind
    uint8_t  ready;         // BSP 发布标志（release）；0 = 模板未就绪
    uint8_t  _reserved[7];  // 显式补齐，使 template_area 自然落在 8 字节边界
    uint8_t* template_area; // 64 B 对齐，容量 >= area_size

    // 懒分配账本（WP2）。异常上下文的 pr_* 只进全局环、不进 kshell 的
    // exec_log_slice，所以判据不能靠日志行，必须可查询：
    //   lazy_allocs = 累计 #NM 分配次数（每个用过 FPU 的任务恰好 +1）
    //   lazy_bytes  = 累计分配的区字节数（size class × 次数）
    //   live_areas  = 当前仍存活的区数（退出回收 -1）
    uint64_t lazy_allocs;
    uint64_t lazy_bytes;
    uint64_t live_areas;

    // 每核 xcr0 快照：核 c 只写自己的槽（BSP 在 boot_probe_bsp、AP 在
    // boot_load_ap 断言通过后），kshell `fpu` 命令只读。它是「不依赖
    // log.uart 开关」的取证入口：启动横幅可能不进串口，这里的快照让三组
    // 环境（TCG/KVM/SPDB）都能事后核对每核 XCR0 是否一致。
    //
    // 64 = task.h 里 affinity 掩码的宽度（boot 期已断言
    // logical_processor_count <= 64）。不用 MAX_PROCESSORS_COUNT（4096，
    // 会平白多占 32 KiB .bss），也不为这一张表引入更多头依赖。
    uint64_t cpu_xcr0[64];
};

extern global_t g_fpu;      // kernel .bss；不依赖 C++ 全局构造

// BSP：探测 + XSETBV + 生成模板 + 发布 g_fpu。必须在 AP bring-up 之前。
void boot_probe_bsp();

// AP：读 BSP 发布的 xcr0 → XSETBV → 双重断言。AP 不自己探测。
void boot_load_ap();

// 重灌：把模板拷进任务区（纯 memcpy，无 FPU 语义）。
void area_flush_to_template(void* dst);

// 「该任务用过 FPU」的唯一判据：uctx && xsave_area（不额外存标志位）。
bool area_is_used(const task* t);

} // namespace fpu
