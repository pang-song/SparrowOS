#pragma once
/**
 * pcie_type0_bars.h —— type-0（普通 endpoint）BAR 版面探测
 *
 * 为什么单独一个函数，不塞进 pcie_config：
 *   · pcie_config 的纪律是「只读」（write32 只给 lspci -B 的显式分支）；而
 *     BAR 尺寸探测必须写配置空间（写全 1 → 读 mask → 写回原值）。
 *   · 探测期间必须先把 Command 的 IO/MEM/BusMaster 关掉，否则设备会响应
 *     全 1 地址窗口、甚至发起 DMA。这个「先关再探最后恢复」的顺序属于
 *     探测本身的契约，不能留给每个调用方自己抄。
 *   · 所以这里只暴露一个函数：输入调用方已映射好的 ECAM 指针，输出纯内存
 *     结果；不查 global_container、不做 map、不打印、不分配。
 *
 * 依赖：只依赖 abi/src_loc.h 与 <stdint.h>，kernel.elf / init.elf 可编同一份。
 * 错误模型：loc_code_t + SRC_LOC()（三端通用），0 = 成功。
 */
#include <stdint.h>
#include "abi/src_loc.h"

namespace pcie_type0 {

enum class bar_kind : uint8_t {
    unused = 0,   // 未实现 / 全 0
    io,           // I/O 空间 BAR
    mem32,        // 32 位内存 BAR
    mem64,        // 64 位内存 BAR（低槽）
    upper_half,   // 64 位 BAR 的高 32 位槽（不是独立 BAR）
};

struct bar_probe {
    uint8_t  index;         // 0..5
    bar_kind kind;
    bool     valid;         // 尺寸探到且合法（2 的幂、<= 16 MiB）
    bool     assigned;      // 原基址非 0
    bool     prefetchable;  // 内存 BAR 的预取位
    uint64_t base;          // 原基址（按类型对齐）
    uint64_t size;          // 0 = 未探到 / 非法
    uint32_t raw_lo;        // 原低 32 位（证据）
    uint32_t raw_hi;        // 64 位 BAR 的高 32 位；否则 0
    uint32_t mask_lo;       // 写全 1 后读回的可写位（证据）
    uint32_t mask_hi;
};

struct result {
    uint16_t  command_before;   // 探测前 Command 原值
    uint16_t  command_after;    // 恢复后回读（应等于 before）
    uint8_t   header_type;      // 0x0E 原值（低 7 位应为 0）
    uint8_t   count;            // 固定 6
    uint8_t   mem_count;        // 内存 BAR 数（不含高半槽）
    int8_t    first_mem;        // 第一个 valid && assigned 的内存 BAR；-1 = 无
    bar_probe bars[6];
};

/// 配置空间访问原语。宿主测试用它注入假 ECAM；真机路径由 `probe` 用直接
/// MMIO 填这张表。放在 detail 里，调用方不应绕过 `probe` 自己拼 ops。
namespace detail {
struct ecam_ops {
    void* ctx;
    uint32_t (*read32)(void* ctx, uint16_t off);
    void (*write32)(void* ctx, uint16_t off, uint32_t value);
};

loc_code_t probe_with_ops(const ecam_ops& ops, result* out);
}  // namespace detail

/**
 * 探测 type-0 设备的 BAR 版面。
 *
 * @param ecam 该 function 的 4 KiB 配置页起点；调用方保证已用正确的 UC 映射。
 *             本函数不做 map、不查 global_container。
 * @param out  结果写入此结构（函数开头整体清零；失败时也保留已探测到的证据）。
 * @return 0 = 探测完成；非 0 = SRC_LOC()（空指针 / 非 type-0 / Command 恢复失败）。
 *
 * 内部顺序（契约，不留给调用方猜）：
 *   1. 读 Header Type(0x0E)，低 7 位必须为 0（type-0）；否则拒绝。
 *   2. 保存 Command，清 bit0/1/2（IO/MEM/BusMaster）——先关 DMA 与解码。
 *   3. 逐个 BAR：读原值 → 写全 1 → 读 mask → 原值写回；64 位 BAR 连高槽
 *      一起处理，高槽只作占位、不重复计入。
 *   4. 尺寸合法 = 2 的幂且 <= 16 MiB；否则 valid=false，mask 原样保留作证据。
 *   5. 恢复 Command，回读确认；恢复失败 → 返回 SRC_LOC()。
 *
 * 并发：不取锁。调用方必须保证同一设备的配置空间访问是串行的。
 */
loc_code_t probe(volatile uint8_t* ecam, result* out);

}  // namespace pcie_type0
