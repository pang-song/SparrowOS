#pragma once
/**
 * manage.hpp — Intel e1000e 管理引擎（ME/AMT）与 Host 接口（硬件契约）
 *
 * 来源：Linux 7.3.5
 *   · `manage.h`  MNG DHCP cookie 常量、IAMT 签名；
 *   · `hw.h`      Host Interface Rev1 / Rev2 的二进制结构
 *                 （`e1000_host_mng_dhcp_cookie`、`e1000_host_command_header`、
 *                  `e1000_host_mng_command_header` 及两个 info 容器）。
 *
 * 为什么单独一层：
 *   这些结构和常量不是网口数据面，而是「驱动 ↔ 管理固件」的共享内存/寄存器
 *   协议：cookie 放在 Host 接口 RAM 的固定偏移，命令头有固定字段顺序。
 *   它和 CSR 位（HICR/FWSM/FACTPS/H2ME，已在 csr_bits.hpp）配合使用。
 *
 * 分层：
 *   manage::dhcp         DHCP cookie 与 Host 命令结构
 *   manage::host_if      Host Interface "Rev 1" 命令容器
 *   manage::host_if_mng  Host Interface "Rev 2"（MNG）命令容器
 *
 * 不收：
 *   · E1000_MNG_DHCP_COMMAND_TIMEOUT（等待策略）；
 *   · 具体命令 id 的业务含义（IPMI/ASF 流程）——属于驱动/固件交互逻辑。
 */
#include <stdint.h>
#include <stddef.h>

namespace e1000e_abi {
namespace manage {

// ════════════════════════════════════════════════════════════════
// DHCP cookie（manage.h / hw.h:449）
// ════════════════════════════════════════════════════════════════
namespace dhcp {
inline constexpr uint8_t  COOKIE_LENGTH   = 0x10;     // E1000_MNG_DHCP_COOKIE_LENGTH
inline constexpr uint16_t COOKIE_OFFSET   = 0x06F0;   // E1000_MNG_DHCP_COOKIE_OFFSET
inline constexpr uint8_t  TX_PAYLOAD_CMD  = 64;       // E1000_MNG_DHCP_TX_PAYLOAD_CMD
inline constexpr uint8_t  STATUS_PARSING  = 0x1;      // E1000_MNG_DHCP_COOKIE_STATUS_PARSING
inline constexpr uint8_t  STATUS_VLAN     = 0x2;      // E1000_MNG_DHCP_COOKIE_STATUS_VLAN
inline constexpr uint32_t IAMT_SIGNATURE  = 0x544D4149; // E1000_IAMT_SIGNATURE（"IAMD" 小端）

// hw.h:449 `struct e1000_host_mng_dhcp_cookie`
struct cookie {
    uint32_t signature;
    uint8_t  status;
    uint8_t  reserved0;
    uint16_t vlan_id;
    uint32_t reserved1;
    uint16_t reserved2;
    uint8_t  reserved3;
    uint8_t  checksum;
};
} // namespace dhcp

// ════════════════════════════════════════════════════════════════
// Host Interface "Rev 1"（hw.h:461）
// ════════════════════════════════════════════════════════════════
namespace host_if {
inline constexpr uint32_t MAX_DATA_LENGTH = 252; // E1000_HI_MAX_DATA_LENGTH

// hw.h:461 `struct e1000_host_command_header`
struct command_header {
    uint8_t command_id;
    uint8_t command_length;
    uint8_t command_options;
    uint8_t checksum;
};

// hw.h:469 `struct e1000_host_command_info`
struct command_info {
    command_header header; ///< Linux 字段名 command_header
    uint8_t        command_data[MAX_DATA_LENGTH];
};
} // namespace host_if

// ════════════════════════════════════════════════════════════════
// Host Interface "Rev 2"（MNG，hw.h:475）
// ════════════════════════════════════════════════════════════════
namespace host_if_mng {
inline constexpr uint32_t MAX_MNG_DATA_LENGTH = 0x6F8; // E1000_HI_MAX_MNG_DATA_LENGTH

// hw.h:475 `struct e1000_host_mng_command_header`
struct command_header {
    uint8_t  command_id;
    uint8_t  checksum;
    uint16_t reserved1;
    uint16_t reserved2;
    uint16_t command_length;
};

// hw.h:484 `struct e1000_host_mng_command_info`
struct command_info {
    command_header header; ///< Linux 字段名 command_header
    uint8_t        command_data[MAX_MNG_DATA_LENGTH];
};
} // namespace host_if_mng

// ════════════════════════════════════════════════════════════════
// 编译期钉死（与 Linux struct 布局一致）
// ════════════════════════════════════════════════════════════════
static_assert(sizeof(dhcp::cookie) == 16);
static_assert(offsetof(dhcp::cookie, status) == 4);
static_assert(offsetof(dhcp::cookie, vlan_id) == 6);
static_assert(offsetof(dhcp::cookie, checksum) == 15);

static_assert(sizeof(host_if::command_header) == 4);
static_assert(sizeof(host_if::command_info) == 256);
static_assert(sizeof(host_if_mng::command_header) == 8);
static_assert(sizeof(host_if_mng::command_info) == 8 + 0x6F8);

} // namespace manage
} // namespace e1000e_abi
