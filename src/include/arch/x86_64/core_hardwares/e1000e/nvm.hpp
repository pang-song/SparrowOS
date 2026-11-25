#pragma once
/**
 * nvm.hpp — Intel e1000e NVM / Flash 地址空间（硬件契约）
 *
 * 来源：Linux 7.3.5
 *   · `defines.h`  NVM 字偏移、Word 0x0f/0x1a/0x03 位、PBA 布局、SPI opcode、
 *                  ID LED 字、checksum 常量；
 *   · `nvm.h`      STM opcode；
 *   · `ich8lan.h`  ICH/PCH flash 寄存器、cycle、段大小、NVM 签名/K1；
 *   · `82571.h`    NVM_INIT_CTRL2_MNGM 与 82573 的 LED 默认字。
 *
 * 为什么 NVM 单独一层：
 *   EEPROM/Flash 不在 BAR0 的普通寄存器语义里：一部分走 `EERD/EEWR`
 *   （字地址 + START/DONE），一部分走 `EECD` 的 SPI 位脉冲，ICH/PCH 又换成
 *   独立的 flash 寄存器窗口。字布局和 opcode 是 NVM 自己的地址空间契约。
 *
 * 分层：
 *   nvm::eeprom    EERD/EEWR 的字段偏移与 EEMNGCTL 的 cfg-done 位
 *   nvm::word      NVM 字偏移与字段掩码
 *   nvm::spi       SPI opcode / 状态位 / STM opcode
 *   nvm::pba       PBA（printed board assembly）号布局
 *   nvm::led       ID LED 默认字编码
 *   nvm::k1        K1 配置字
 *   nvm::ich       ICH/PCH NVM 签名
 *   nvm::ich_flash ICH/PCH flash 寄存器窗口、cycle、段大小
 *
 * 不收：
 *   · NVM 等待次数（NVM_MAX_RETRY_SPI、E1000_FLASH_UPDATES、
 *     ICH_FLASH_*_COMMAND_TIMEOUT、ICH_FLASH_CYCLE_REPEAT_COUNT）——驱动策略；
 *   · checksum 校验流程 / 写保护流程——驱动行为。
 */
#include <stdint.h>

namespace e1000e_abi {
namespace nvm {

// ════════════════════════════════════════════════════════════════
// EERD / EEWR / EEMNGCTL（defines.h / nvm.h）
// ════════════════════════════════════════════════════════════════
namespace eeprom {
inline constexpr uint8_t  RW_REG_DATA   = 16; // E1000_NVM_RW_REG_DATA（数据在寄存器中的偏移）
inline constexpr uint8_t  RW_REG_DONE   = 2;  // E1000_NVM_RW_REG_DONE
inline constexpr uint8_t  RW_REG_START  = 1;  // E1000_NVM_RW_REG_START
inline constexpr uint8_t  RW_ADDR_SHIFT = 2;  // E1000_NVM_RW_ADDR_SHIFT
inline constexpr uint8_t  POLL_WRITE    = 1;  // E1000_NVM_POLL_WRITE
inline constexpr uint8_t  POLL_READ     = 0;  // E1000_NVM_POLL_READ
// EEMNGCTL：MNG 配置周期完成位
inline constexpr uint32_t CFG_DONE_PORT_0 = 0x00040000; // E1000_NVM_CFG_DONE_PORT_0
inline constexpr uint32_t CFG_DONE_PORT_1 = 0x00080000; // E1000_NVM_CFG_DONE_PORT_1
// 校验和契约
inline constexpr uint16_t SUM          = 0xBABA; // NVM_SUM（所有字之和应为 0xBABA）
inline constexpr uint16_t CHECKSUM_UNINITIALIZED = 0xFFFF; // NVM_CHECKSUM_UNINITIALIZED
inline constexpr uint8_t  WORD_SIZE_BASE_SHIFT = 6; // NVM_WORD_SIZE_BASE_SHIFT
} // namespace eeprom

// ════════════════════════════════════════════════════════════════
// NVM 字偏移（defines.h）
// ════════════════════════════════════════════════════════════════
namespace word {
inline constexpr uint16_t COMPAT              = 0x0003; // NVM_COMPAT
inline constexpr uint16_t ID_LED_SETTINGS     = 0x0004; // NVM_ID_LED_SETTINGS
inline constexpr uint16_t FUTURE_INIT_WORD1   = 0x0019; // NVM_FUTURE_INIT_WORD1
inline constexpr uint16_t INIT_CONTROL2_REG   = 0x000F; // NVM_INIT_CONTROL2_REG
inline constexpr uint16_t INIT_CONTROL3_PORT_B = 0x0014; // NVM_INIT_CONTROL3_PORT_B
inline constexpr uint16_t INIT_3GIO_3          = 0x001A; // NVM_INIT_3GIO_3
inline constexpr uint16_t INIT_CONTROL3_PORT_A = 0x0024; // NVM_INIT_CONTROL3_PORT_A
inline constexpr uint16_t CFG                 = 0x0012; // NVM_CFG
inline constexpr uint16_t ALT_MAC_ADDR_PTR    = 0x0037; // NVM_ALT_MAC_ADDR_PTR
inline constexpr uint16_t CHECKSUM_REG        = 0x003F; // NVM_CHECKSUM_REG
// 字 0x03（NVM_COMPAT）字段
inline constexpr uint16_t COMPAT_VALID_CSUM   = 0x0001; // NVM_COMPAT_VALID_CSUM
inline constexpr uint16_t COMPAT_LOM          = 0x0800; // NVM_COMPAT_LOM
// 字 0x19 字段
inline constexpr uint16_t FUTURE_INIT_WORD1_VALID_CSUM = 0x0040; // NVM_FUTURE_INIT_WORD1_VALID_CSUM
// 字 0x0f 字段（flow control 默认）
inline constexpr uint16_t WORD0F_PAUSE_MASK   = 0x3000; // NVM_WORD0F_PAUSE_MASK
inline constexpr uint16_t WORD0F_PAUSE        = 0x1000; // NVM_WORD0F_PAUSE
inline constexpr uint16_t WORD0F_ASM_DIR      = 0x2000; // NVM_WORD0F_ASM_DIR
// 字 0x1a 字段（ASPM）
inline constexpr uint16_t WORD1A_ASPM_MASK    = 0x000C; // NVM_WORD1A_ASPM_MASK
// 字 0x0f 中的 manageability 操作模式（82571.h）
inline constexpr uint16_t INIT_CTRL2_MNGM     = 0x6000; // E1000_NVM_INIT_CTRL2_MNGM
inline constexpr uint32_t SHADOW_RAM_WORDS    = 2048;   // E1000_ICH8_SHADOW_RAM_WORDS（hw.h）
inline constexpr uint32_t MAX_MTA_REG         = 128;    // MAX_MTA_REG（hw.h，MTA 表上限）
} // namespace word

// ════════════════════════════════════════════════════════════════
// SPI（defines.h / nvm.h）
// ════════════════════════════════════════════════════════════════
namespace spi {
inline constexpr uint8_t READ_OPCODE  = 0x03; // NVM_READ_OPCODE_SPI
inline constexpr uint8_t WRITE_OPCODE = 0x02; // NVM_WRITE_OPCODE_SPI
inline constexpr uint8_t A8_OPCODE    = 0x08; // NVM_A8_OPCODE_SPI（opcode bit3 = 地址 bit8）
inline constexpr uint8_t WREN_OPCODE  = 0x06; // NVM_WREN_OPCODE_SPI
inline constexpr uint8_t RDSR_OPCODE  = 0x05; // NVM_RDSR_OPCODE_SPI
inline constexpr uint8_t STATUS_RDY   = 0x01; // NVM_STATUS_RDY_SPI
inline constexpr uint16_t STM_OPCODE  = 0xDB00; // E1000_STM_OPCODE（nvm.h）
} // namespace spi

// ════════════════════════════════════════════════════════════════
// PBA 号（defines.h）
// ════════════════════════════════════════════════════════════════
namespace pba {
inline constexpr uint8_t  NUM_LENGTH   = 11;     // E1000_PBANUM_LENGTH
inline constexpr uint16_t OFFSET_0     = 8;      // NVM_PBA_OFFSET_0
inline constexpr uint16_t OFFSET_1     = 9;      // NVM_PBA_OFFSET_1
inline constexpr uint16_t PTR_GUARD    = 0xFAFA; // NVM_PBA_PTR_GUARD
} // namespace pba

// ════════════════════════════════════════════════════════════════
// ID LED 默认字（defines.h + 82571.h + ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace led {
inline constexpr uint16_t ID_LED_RESERVED_0000 = 0x0000; // ID_LED_RESERVED_0000
inline constexpr uint16_t ID_LED_RESERVED_FFFF = 0xFFFF; // ID_LED_RESERVED_FFFF
inline constexpr uint16_t ID_LED_RESERVED_F746 = 0xF746; // ID_LED_RESERVED_F746（82571.h）
inline constexpr uint16_t ID_LED_DEF1_DEF2 = 0x1; // ID_LED_DEF1_DEF2
inline constexpr uint16_t ID_LED_DEF1_ON2  = 0x2; // ID_LED_DEF1_ON2
inline constexpr uint16_t ID_LED_DEF1_OFF2 = 0x3; // ID_LED_DEF1_OFF2
inline constexpr uint16_t ID_LED_ON1_DEF2  = 0x4; // ID_LED_ON1_DEF2
inline constexpr uint16_t ID_LED_ON1_ON2   = 0x5; // ID_LED_ON1_ON2
inline constexpr uint16_t ID_LED_ON1_OFF2  = 0x6; // ID_LED_ON1_OFF2
inline constexpr uint16_t ID_LED_OFF1_DEF2 = 0x7; // ID_LED_OFF1_DEF2
inline constexpr uint16_t ID_LED_OFF1_ON2  = 0x8; // ID_LED_OFF1_ON2
inline constexpr uint16_t ID_LED_OFF1_OFF2 = 0x9; // ID_LED_OFF1_OFF2
// 组合默认字（表达式形状与 Linux 一致）
inline constexpr uint16_t ID_LED_DEFAULT = // ID_LED_DEFAULT
    (ID_LED_OFF1_ON2 << 12) | (ID_LED_OFF1_OFF2 << 8) |
    (ID_LED_DEF1_DEF2 << 4) | ID_LED_DEF1_DEF2;
inline constexpr uint16_t ID_LED_DEFAULT_82573 = // ID_LED_DEFAULT_82573
    (ID_LED_DEF1_DEF2 << 12) | (ID_LED_OFF1_ON2 << 8) |
    (ID_LED_DEF1_DEF2 << 4) | ID_LED_DEF1_DEF2;
inline constexpr uint16_t ID_LED_DEFAULT_ICH8LAN = // ID_LED_DEFAULT_ICH8LAN
    (ID_LED_DEF1_DEF2 << 12) | (ID_LED_OFF1_OFF2 << 8) |
    (ID_LED_OFF1_ON2 << 4) | ID_LED_DEF1_DEF2;
// IGP 活动 LED
inline constexpr uint32_t IGP_ACTIVITY_LED_MASK   = 0xFFFFF0FF; // IGP_ACTIVITY_LED_MASK
inline constexpr uint32_t IGP_ACTIVITY_LED_ENABLE = 0x00000300; // IGP_ACTIVITY_LED_ENABLE
inline constexpr uint32_t IGP_LED3_MODE           = 0x07000000; // IGP_LED3_MODE
} // namespace led

// ════════════════════════════════════════════════════════════════
// K1（ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace k1 {
inline constexpr uint16_t CONFIG_WORD   = 0x1B; // E1000_NVM_K1_CONFIG
inline constexpr uint16_t ENABLE        = 0x1;  // E1000_NVM_K1_ENABLE
inline constexpr uint8_t  ENTRY_LATENCY = 0;    // K1_ENTRY_LATENCY
inline constexpr uint8_t  MIN_TIME      = 1;    // K1_MIN_TIME
} // namespace k1

// ════════════════════════════════════════════════════════════════
// ICH/PCH NVM 签名（ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace ich {
inline constexpr uint16_t SIG_WORD       = 0x0013; // E1000_ICH_NVM_SIG_WORD
inline constexpr uint16_t SIG_MASK       = 0xC000; // E1000_ICH_NVM_SIG_MASK
inline constexpr uint16_t VALID_SIG_MASK = 0x00C0; // E1000_ICH_NVM_VALID_SIG_MASK
inline constexpr uint16_t SIG_VALUE      = 0x0080; // E1000_ICH_NVM_SIG_VALUE
inline constexpr uint32_t SIZE_MULTIPLIER = 4096;  // NVM_SIZE_MULTIPLIER
} // namespace ich

// ════════════════════════════════════════════════════════════════
// ICH/PCH flash 窗口（ich8lan.h）
// ════════════════════════════════════════════════════════════════
namespace ich_flash {
// 寄存器（窗口内偏移）
inline constexpr uint16_t GFPREG  = 0x0000; // ICH_FLASH_GFPREG
inline constexpr uint16_t HSFSTS  = 0x0004; // ICH_FLASH_HSFSTS
inline constexpr uint16_t HSFCTL  = 0x0006; // ICH_FLASH_HSFCTL
inline constexpr uint16_t FADDR   = 0x0008; // ICH_FLASH_FADDR
inline constexpr uint16_t FDATA0  = 0x0010; // ICH_FLASH_FDATA0
inline constexpr uint16_t PR0     = 0x0074; // ICH_FLASH_PR0
// 布局 / 编码
inline constexpr uint32_t LINEAR_ADDR_MASK   = 0x00FFFFFF; // ICH_FLASH_LINEAR_ADDR_MASK
inline constexpr uint32_t FLASH_BASE_ADDR    = 0x0000E000; // E1000_FLASH_BASE_ADDR（NVM 访问寄存器偏移）
inline constexpr uint16_t GFPREG_BASE_MASK   = 0x1FFF;     // FLASH_GFPREG_BASE_MASK
inline constexpr uint8_t  SECTOR_ADDR_SHIFT  = 12;         // FLASH_SECTOR_ADDR_SHIFT
// cycle 类型
inline constexpr uint8_t CYCLE_READ  = 0; // ICH_CYCLE_READ
inline constexpr uint8_t CYCLE_WRITE = 2; // ICH_CYCLE_WRITE
inline constexpr uint8_t CYCLE_ERASE = 3; // ICH_CYCLE_ERASE
// 段大小
inline constexpr uint32_t SEG_SIZE_256 = 256;   // ICH_FLASH_SEG_SIZE_256
inline constexpr uint32_t SEG_SIZE_4K  = 4096;  // ICH_FLASH_SEG_SIZE_4K
inline constexpr uint32_t SEG_SIZE_8K  = 8192;  // ICH_FLASH_SEG_SIZE_8K
inline constexpr uint32_t SEG_SIZE_64K = 65536; // ICH_FLASH_SEG_SIZE_64K
} // namespace ich_flash

// ════════════════════════════════════════════════════════════════
// 编译期抽查
// ════════════════════════════════════════════════════════════════
static_assert(eeprom::SUM == 0xBABA);
static_assert(led::ID_LED_DEFAULT == 0x8911);
static_assert(led::ID_LED_DEFAULT_82573 == 0x1811);
static_assert(led::ID_LED_DEFAULT_ICH8LAN == 0x1981);
static_assert(ich_flash::SECTOR_ADDR_SHIFT == 12);

} // namespace nvm
} // namespace e1000e_abi
