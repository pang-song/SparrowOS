#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_msix_decode.h — MSI-X 能力结构的**纯**解码（无硬件、无平台依赖）
 *
 * 为什么单独拆出来
 * --------------
 *   配置空间的字节布局是最容易抄错、也最值得用单测钉死的部分：
 *   `table_offset` 的低 3 位是 BIR 而不是偏移、`table_size` 是 **N-1**、
 *   cap 链是 `next` 字节的低 6 位。这些错一位都不会当场炸，而是"表映射到
 *   了错误的 BAR"这种后来才发作的形态。
 *
 *   所以这里只做一件事：吃一张 256 B 的配置空间快照，吐一个结构体。
 *   宿主单测直接编这个文件（`src/tests/r8169_msix_decode_test.cpp`），
 *   不需要内核、不需要设备。
 *
 * 与真机取证的边界（CONSTITUTION §7.8）
 * ----------------------------------
 *   本文件不含任何机器事实；真机原值在
 *   `real_mechain_test/data/r8169_msix_cfgspace_lpvice_0000-03-00.0.txt`。
 *   单测默认用脱敏合成夹具，需要真值时按路径引用那个文件。
 */
#include <stdint.h>

namespace r8169 {
namespace kernel {

/// MSI-X cap 的规范字节数（id + next + ctrl(2) + table(4) + pba(4)）。
constexpr uint32_t kMsixCapBytes = 12;

/// cap 链起始偏移（type-0 头里的 Capabilities Pointer）。
constexpr uint8_t kPciCapPtrOffset = 0x34;
/// cap 链里最小合法 cap 偏移（0x40 之前是标准头）。
constexpr uint8_t kPciFirstCapOffset = 0x40;
/// 链上有环或异常时的跳数上限。
constexpr uint32_t kPciCapChainMaxHops = 48;

constexpr uint8_t kPciCapIdMsi  = 0x05;   ///< 不解析，只用来记录"存在"
constexpr uint8_t kPciCapIdMsix = 0x11;

struct msix_layout {
    bool     present = false;        ///< 找到了 MSI-X cap
    uint8_t  cap_offset = 0;         ///< cap 在配置空间里的偏移

    uint16_t ctrl = 0;               ///< Message Control 原值
    bool     enabled = false;        ///< ctrl.bit15
    bool     function_masked = false;///< ctrl.bit14
    uint16_t vectors = 0;            ///< ctrl[10:0] + 1（**不是** ctrl[10:0]）

    uint8_t  table_bir = 0;          ///< Table Offset/BIR 低 3 位
    uint32_t table_offset = 0;       ///< 其余位（已清低 3 位）
    uint8_t  pba_bir = 0;
    uint32_t pba_offset = 0;

    uint32_t hops = 0;               ///< 走了几跳才找到（证据）
};

enum class msix_decode_status : uint8_t {
    ok = 0,
    empty_input,     ///< cfg == nullptr 或 len == 0
    no_cap_list,     ///< Status.CapList(bit4) == 0
    not_found,       ///< 链走完没有 0x11
    bad_chain,       ///< 指针越界 / 未对齐 / 成环
};

/**
 * 从配置空间快照解码 MSI-X 能力。
 *
 * @param cfg 至少 `len` 字节的配置空间副本（type-0 前 256 B 就够）。
 * @param len 快照长度；MSI-X cap 必须整块落在里面才认。
 * @param out 结果；`present=false` 时其余字段无意义（会被清零）。
 * @return ok 表示**链解析过程正常**（找不到 MSI-X 时 present=false、返回 ok）。
 *
 * 只读：不改 `cfg`，不做配置空间访问。
 */
msix_decode_status msix_decode(const uint8_t* cfg, uint32_t len,
                               msix_layout* out);

}  // namespace kernel
}  // namespace r8169
