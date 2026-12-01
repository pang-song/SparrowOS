#pragma once
/**
 * r8169_firmware.hpp — Realtek PHY 固件 blob 的二进制格式（硬件契约）
 *
 * 定位
 * ----
 *   厂商 PHY 补丁（如 `rtl_nic/rtl8168h-2.fw`）的**文件格式**与 opcode 编码，
 *   是固件与硅片之间的接口，不属于某一份驱动。格式解析/执行由驱动实现，
 *   本文件只冻结：头结构、校验规则、action 字位域、opcode 语义。
 *   叶子头只 include <stdint.h>/<stddef.h>。
 *
 * 来源
 * ----
 *   · Linux 7.3.5 `drivers/net/ethernet/realtek/r8169_firmware.c`：
 *       `enum rtl_fw_opcode`（L20）、`struct fw_info`（L35）、
 *       `rtl_fw_format_ok()`（L42）、`rtl_fw_data_ok()`（L88）、
 *       `rtl_fw_write_firmware()`（L140）；
 *   · Linux 7.3.5 `r8169_firmware.h`：`RTL_VER_SIZE = 32`。
 *
 * 格式两种形态（由 magic 决定）
 * ---------------------------
 *   1. `magic != 0`：整个文件就是 action 数组，`size % 4 == 0` 即合法；
 *   2. `magic == 0`：文件头是 `struct fw_info`，其后（从 fw_start 起）
 *      是 fw_len 个 action 字。额外约束：全文件字节累加和 == 0。
 *
 * action 字位域（小端）
 * --------------------
 *   opcode = action >> 28
 *   regno  = (action >> 16) & 0x0fff   —— 裸 12 位字段，**不是 page**
 *   data   = action & 0xffff
 *
 * page 从哪来（最容易照抄错的一处）
 * ------------------------------
 *   opcode 里**没有 page 字段**。page 是状态：由“写 0x1f 寄存器”这一步
 *   建立（见 r8169_phy.hpp 的 page_base_from_select）。执行器应把 0x1f 的写
 *   吸收成内部页状态，不转发给硬件；之后每条 PHY_READ/WRITE 都带当前页。
 *   通道（GPHY vs MAC MCU）只能由 `PHY_MDIO_CHG` 显式切换
 *   （data==1 → MAC MCU；data==0 → GPHY），不能靠 page 值猜。
 */
#include <stdint.h>
#include <stddef.h>

namespace r8169_abi {
namespace fw {

inline constexpr uint32_t RTL_VER_SIZE = 32;
inline constexpr uint32_t ACTION_BYTES = 4;

/// 带头的固件信息（magic==0 时使用）。`__packed`：文件布局，不能有填充。
struct fw_info {
    uint32_t magic;
    char     version[RTL_VER_SIZE];
    uint32_t fw_start;   // action 数组在文件内的字节偏移
    uint32_t fw_len;     // action 个数（不是字节数）
    uint8_t  chksum;     // 全文件字节累加和 == 0
} __attribute__((packed));

// ════════════════════════════════════════════════════════════════
// opcode（enum rtl_fw_opcode）
// ════════════════════════════════════════════════════════════════
enum class opcode : uint8_t {
    PHY_READ            = 0x0, // 读 regno → predata，count++
    PHY_DATA_OR         = 0x1, // predata |= data
    PHY_DATA_AND        = 0x2, // predata &= data
    PHY_BJMPN           = 0x3, // 反向跳：index -= regno + 1
    PHY_MDIO_CHG        = 0x4, // 切通道（data==1 → MAC MCU，0 → GPHY）
    PHY_CLEAR_READCOUNT = 0x7, // count = 0
    PHY_WRITE           = 0x8, // 写 regno = data
    PHY_READCOUNT_EQ_SKIP = 0x9, // count == data 时跳过下一条
    PHY_COMP_EQ_SKIPN   = 0xa, // predata == data 时 index += regno
    PHY_COMP_NEQ_SKIPN  = 0xb, // predata != data 时 index += regno
    PHY_WRITE_PREVIOUS  = 0xc, // 写 regno = predata
    PHY_SKIPN           = 0xd, // index += regno
    PHY_DELAY_MS        = 0xe, // 延时 data 毫秒
};

/// action 字位域提取。
constexpr uint8_t  action_opcode(uint32_t action) { return (uint8_t)(action >> 28); }
constexpr uint32_t action_regno(uint32_t action)  { return (action >> 16) & 0x0fffu; }
constexpr uint32_t action_data(uint32_t action)   { return action & 0xffffu; }

// ════════════════════════════════════════════════════════════════
// 校验规则（照 rtl_fw_format_ok / rtl_fw_data_ok）
// ════════════════════════════════════════════════════════════════

/// 是否走“带头”形态（magic==0 即带头）。
constexpr bool has_header(uint32_t magic) { return magic == 0u; }

/// 带头形态的区间是否自洽（只做形状判断，不读文件内容）。
constexpr bool header_range_ok(uint32_t file_size, uint32_t start, uint32_t count)
{
    if (start > file_size) return false;
    return count <= (file_size - start) / ACTION_BYTES;
}

/// 无头形态要求文件长度是 4 的倍数。
constexpr bool raw_size_ok(uint32_t file_size)
{
    return (file_size % ACTION_BYTES) == 0u;
}

static_assert(sizeof(fw_info) == 45, "fw_info 是 45 B 的 packed 文件头");
static_assert(offsetof(fw_info, magic)    == 0,  "fw_info.magic");
static_assert(offsetof(fw_info, version)  == 4,  "fw_info.version");
static_assert(offsetof(fw_info, fw_start) == 36, "fw_info.fw_start");
static_assert(offsetof(fw_info, fw_len)   == 40, "fw_info.fw_len");
static_assert(offsetof(fw_info, chksum)   == 44, "fw_info.chksum");
static_assert(action_opcode(0x8abc1234u) == 0x8u, "opcode 提取");
static_assert(action_regno(0x8abc1234u) == 0xabcu, "regno 提取");
static_assert(action_data(0x8abc1234u) == 0x1234u, "data 提取");

} // namespace fw
} // namespace r8169_abi
