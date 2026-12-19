#pragma once
/**
 * device.hpp — Intel e1000e 家族の硅片身份（硬件契约）
 *
 * 来源：Linux 7.3.5 `drivers/net/ethernet/intel/e1000e/hw.h`
 *   · `E1000_DEV_ID_*`（L12..L124）逐条机械移植；
 *   · `enum e1000_mac_type` / `media_type` / `nvm_type` / `nvm_override` /
 *     `phy_type` / `bus_width` / `1000t_rx_status` / `rev_polarity` /
 *     `fc_mode` / `ms_type` / `smart_speed` / `serdes_link_state`（L133..L243）
 *     + `ich8lan.h` 的 `enum e1000_ulp_state`；
 *   · `manage.h` 的 `enum e1000_mng_mode`。
 *
 * 为什么这些进 e1000e_abi：
 *   · PCI Device ID 是「这颗硅片是谁」的二进制事实，init / kernel / panic
 *     三个世界都要用它做分支；
 *   · 上面这些枚举描述的是**硅片属性**（MAC 家族 / 介质 / NVM 形态 / PHY 类型 /
 *     总线宽度 / 流控模式），不是某一份驱动的内部状态机。
 *
 * 不在这里的东西（明确排除）：
 *   · `struct e1000_hw` / `e1000_adapter` / `e1000_info` —— 驱动运行时状态；
 *   · `enum e1000_boards`（e1000.h）—— Linux 板级表的下标，不是硬件属性；
 *   · `FLAG_*` / `FLAG2_*` —— 驱动特性开关。
 *
 * 命名：
 *   · Device ID 去掉 `E1000_DEV_ID_` 前缀；标识符不能以数字开头，数字家族
 *     再加 `E`，例如 `E1000_DEV_ID_82571EB_COPPER` → `device::id::E82571EB_COPPER`，
 *     `E1000_DEV_ID_80003ES2LAN_COPPER_DPT` → `device::id::E80003ES2LAN_COPPER_DPT`；
 *     数值后的注释保留 Linux 全名，可直接 grep 对拍；
 *   · 枚举成员去掉 `e1000_` 前缀，数字开头的家族改写为 `i82571` 形态。
 *
 * 边界：
 *   · I210 / I211 属于 `igb` 驱动，不在此表内（寄存器模型也不同）；
 *   · 本文件只有 `<stdint.h>`，不依赖内核错误码/平台抽象，三端可裸编译。
 */
#include <stdint.h>

namespace e1000e_abi {
namespace device {

// ── hw.h 的散装常数 ────────────────────────────────────────────────
inline constexpr uint8_t  REVISION_4 = 4;               // E1000_REVISION_4
inline constexpr uint8_t  FUNC_1     = 1;               // E1000_FUNC_1
inline constexpr uint8_t  ALT_MAC_ADDRESS_OFFSET_LAN0 = 0; // E1000_ALT_MAC_ADDRESS_OFFSET_LAN0
inline constexpr uint8_t  ALT_MAC_ADDRESS_OFFSET_LAN1 = 3; // E1000_ALT_MAC_ADDRESS_OFFSET_LAN1

// ── PCI Device ID（hw.h:12）────────────────────────────────────────
// 全部是 `E1000_DEV_ID_<成员名>`，成员名只去掉公共前缀。
namespace id {

// 82571 / 82572 / 82573 / 82574 / 82583（PCIe 分立 MAC）
inline constexpr uint16_t E82571EB_COPPER        = 0x105E; // E1000_DEV_ID_82571EB_COPPER
inline constexpr uint16_t E82571EB_FIBER         = 0x105F; // E1000_DEV_ID_82571EB_FIBER
inline constexpr uint16_t E82571EB_SERDES        = 0x1060; // E1000_DEV_ID_82571EB_SERDES
inline constexpr uint16_t E82571EB_QUAD_COPPER   = 0x10A4; // E1000_DEV_ID_82571EB_QUAD_COPPER
inline constexpr uint16_t E82571PT_QUAD_COPPER   = 0x10D5; // E1000_DEV_ID_82571PT_QUAD_COPPER
inline constexpr uint16_t E82571EB_QUAD_FIBER    = 0x10A5; // E1000_DEV_ID_82571EB_QUAD_FIBER
inline constexpr uint16_t E82571EB_QUAD_COPPER_LP = 0x10BC; // E1000_DEV_ID_82571EB_QUAD_COPPER_LP
inline constexpr uint16_t E82571EB_SERDES_DUAL   = 0x10D9; // E1000_DEV_ID_82571EB_SERDES_DUAL
inline constexpr uint16_t E82571EB_SERDES_QUAD   = 0x10DA; // E1000_DEV_ID_82571EB_SERDES_QUAD
inline constexpr uint16_t E82572EI_COPPER        = 0x107D; // E1000_DEV_ID_82572EI_COPPER
inline constexpr uint16_t E82572EI_FIBER         = 0x107E; // E1000_DEV_ID_82572EI_FIBER
inline constexpr uint16_t E82572EI_SERDES        = 0x107F; // E1000_DEV_ID_82572EI_SERDES
inline constexpr uint16_t E82572EI               = 0x10B9; // E1000_DEV_ID_82572EI
inline constexpr uint16_t E82573E                = 0x108B; // E1000_DEV_ID_82573E
inline constexpr uint16_t E82573E_IAMT           = 0x108C; // E1000_DEV_ID_82573E_IAMT
inline constexpr uint16_t E82573L                = 0x109A; // E1000_DEV_ID_82573L
inline constexpr uint16_t E82574L                = 0x10D3; // E1000_DEV_ID_82574L
inline constexpr uint16_t E82574LA               = 0x10F6; // E1000_DEV_ID_82574LA
inline constexpr uint16_t E82583V                = 0x150C; // E1000_DEV_ID_82583V

// 80003ES2LAN
inline constexpr uint16_t E80003ES2LAN_COPPER_DPT  = 0x1096; // E1000_DEV_ID_80003ES2LAN_COPPER_DPT
inline constexpr uint16_t E80003ES2LAN_SERDES_DPT  = 0x1098; // E1000_DEV_ID_80003ES2LAN_SERDES_DPT
inline constexpr uint16_t E80003ES2LAN_COPPER_SPT  = 0x10BA; // E1000_DEV_ID_80003ES2LAN_COPPER_SPT
inline constexpr uint16_t E80003ES2LAN_SERDES_SPT  = 0x10BB; // E1000_DEV_ID_80003ES2LAN_SERDES_SPT

// ICH8
inline constexpr uint16_t ICH8_82567V_3      = 0x1501; // E1000_DEV_ID_ICH8_82567V_3
inline constexpr uint16_t ICH8_IGP_M_AMT     = 0x1049; // E1000_DEV_ID_ICH8_IGP_M_AMT
inline constexpr uint16_t ICH8_IGP_AMT       = 0x104A; // E1000_DEV_ID_ICH8_IGP_AMT
inline constexpr uint16_t ICH8_IGP_C         = 0x104B; // E1000_DEV_ID_ICH8_IGP_C
inline constexpr uint16_t ICH8_IFE           = 0x104C; // E1000_DEV_ID_ICH8_IFE
inline constexpr uint16_t ICH8_IFE_GT        = 0x10C4; // E1000_DEV_ID_ICH8_IFE_GT
inline constexpr uint16_t ICH8_IFE_G         = 0x10C5; // E1000_DEV_ID_ICH8_IFE_G
inline constexpr uint16_t ICH8_IGP_M         = 0x104D; // E1000_DEV_ID_ICH8_IGP_M

// ICH9
inline constexpr uint16_t ICH9_IGP_AMT       = 0x10BD; // E1000_DEV_ID_ICH9_IGP_AMT
inline constexpr uint16_t ICH9_BM            = 0x10E5; // E1000_DEV_ID_ICH9_BM
inline constexpr uint16_t ICH9_IGP_M_AMT     = 0x10F5; // E1000_DEV_ID_ICH9_IGP_M_AMT
inline constexpr uint16_t ICH9_IGP_M         = 0x10BF; // E1000_DEV_ID_ICH9_IGP_M
inline constexpr uint16_t ICH9_IGP_M_V       = 0x10CB; // E1000_DEV_ID_ICH9_IGP_M_V
inline constexpr uint16_t ICH9_IGP_C         = 0x294C; // E1000_DEV_ID_ICH9_IGP_C
inline constexpr uint16_t ICH9_IFE           = 0x10C0; // E1000_DEV_ID_ICH9_IFE
inline constexpr uint16_t ICH9_IFE_GT        = 0x10C3; // E1000_DEV_ID_ICH9_IFE_GT
inline constexpr uint16_t ICH9_IFE_G         = 0x10C2; // E1000_DEV_ID_ICH9_IFE_G

// ICH10
inline constexpr uint16_t ICH10_R_BM_LM      = 0x10CC; // E1000_DEV_ID_ICH10_R_BM_LM
inline constexpr uint16_t ICH10_R_BM_LF      = 0x10CD; // E1000_DEV_ID_ICH10_R_BM_LF
inline constexpr uint16_t ICH10_R_BM_V       = 0x10CE; // E1000_DEV_ID_ICH10_R_BM_V
inline constexpr uint16_t ICH10_D_BM_LM      = 0x10DE; // E1000_DEV_ID_ICH10_D_BM_LM
inline constexpr uint16_t ICH10_D_BM_LF      = 0x10DF; // E1000_DEV_ID_ICH10_D_BM_LF
inline constexpr uint16_t ICH10_D_BM_V       = 0x1525; // E1000_DEV_ID_ICH10_D_BM_V

// PCH 早期（Ibex Peak / Cougar Point）
inline constexpr uint16_t PCH_M_HV_LM        = 0x10EA; // E1000_DEV_ID_PCH_M_HV_LM
inline constexpr uint16_t PCH_M_HV_LC        = 0x10EB; // E1000_DEV_ID_PCH_M_HV_LC
inline constexpr uint16_t PCH_D_HV_DM        = 0x10EF; // E1000_DEV_ID_PCH_D_HV_DM
inline constexpr uint16_t PCH_D_HV_DC        = 0x10F0; // E1000_DEV_ID_PCH_D_HV_DC
inline constexpr uint16_t PCH2_LV_LM         = 0x1502; // E1000_DEV_ID_PCH2_LV_LM
inline constexpr uint16_t PCH2_LV_V          = 0x1503; // E1000_DEV_ID_PCH2_LV_V

// PCH LPT（I217 / I218）
inline constexpr uint16_t PCH_LPT_I217_LM     = 0x153A; // E1000_DEV_ID_PCH_LPT_I217_LM
inline constexpr uint16_t PCH_LPT_I217_V      = 0x153B; // E1000_DEV_ID_PCH_LPT_I217_V
inline constexpr uint16_t PCH_LPTLP_I218_LM   = 0x155A; // E1000_DEV_ID_PCH_LPTLP_I218_LM
inline constexpr uint16_t PCH_LPTLP_I218_V    = 0x1559; // E1000_DEV_ID_PCH_LPTLP_I218_V
inline constexpr uint16_t PCH_I218_LM2        = 0x15A0; // E1000_DEV_ID_PCH_I218_LM2
inline constexpr uint16_t PCH_I218_V2         = 0x15A1; // E1000_DEV_ID_PCH_I218_V2
inline constexpr uint16_t PCH_I218_LM3        = 0x15A2; // E1000_DEV_ID_PCH_I218_LM3（Wildcat Point PCH）
inline constexpr uint16_t PCH_I218_V3         = 0x15A3; // E1000_DEV_ID_PCH_I218_V3（Wildcat Point PCH）

// PCH SPT（I219）
inline constexpr uint16_t PCH_SPT_I219_LM     = 0x156F; // E1000_DEV_ID_PCH_SPT_I219_LM（SPT PCH）
inline constexpr uint16_t PCH_SPT_I219_V      = 0x1570; // E1000_DEV_ID_PCH_SPT_I219_V（SPT PCH）
inline constexpr uint16_t PCH_SPT_I219_LM2    = 0x15B7; // E1000_DEV_ID_PCH_SPT_I219_LM2（SPT-H PCH）
inline constexpr uint16_t PCH_SPT_I219_V2     = 0x15B8; // E1000_DEV_ID_PCH_SPT_I219_V2（SPT-H PCH）
inline constexpr uint16_t PCH_LBG_I219_LM3    = 0x15B9; // E1000_DEV_ID_PCH_LBG_I219_LM3（LBG PCH）
inline constexpr uint16_t PCH_SPT_I219_LM4    = 0x15D7; // E1000_DEV_ID_PCH_SPT_I219_LM4
inline constexpr uint16_t PCH_SPT_I219_V4     = 0x15D8; // E1000_DEV_ID_PCH_SPT_I219_V4
inline constexpr uint16_t PCH_SPT_I219_LM5    = 0x15E3; // E1000_DEV_ID_PCH_SPT_I219_LM5
inline constexpr uint16_t PCH_SPT_I219_V5     = 0x15D6; // E1000_DEV_ID_PCH_SPT_I219_V5

// PCH CNP（I219）
inline constexpr uint16_t PCH_CNP_I219_LM6    = 0x15BD; // E1000_DEV_ID_PCH_CNP_I219_LM6
inline constexpr uint16_t PCH_CNP_I219_V6     = 0x15BE; // E1000_DEV_ID_PCH_CNP_I219_V6
inline constexpr uint16_t PCH_CNP_I219_LM7    = 0x15BB; // E1000_DEV_ID_PCH_CNP_I219_LM7
inline constexpr uint16_t PCH_CNP_I219_V7     = 0x15BC; // E1000_DEV_ID_PCH_CNP_I219_V7

// PCH ICP（I219）
inline constexpr uint16_t PCH_ICP_I219_LM8    = 0x15DF; // E1000_DEV_ID_PCH_ICP_I219_LM8
inline constexpr uint16_t PCH_ICP_I219_V8     = 0x15E0; // E1000_DEV_ID_PCH_ICP_I219_V8
inline constexpr uint16_t PCH_ICP_I219_LM9    = 0x15E1; // E1000_DEV_ID_PCH_ICP_I219_LM9
inline constexpr uint16_t PCH_ICP_I219_V9     = 0x15E2; // E1000_DEV_ID_PCH_ICP_I219_V9

// PCH CMP（I219）
inline constexpr uint16_t PCH_CMP_I219_LM10   = 0x0D4E; // E1000_DEV_ID_PCH_CMP_I219_LM10
inline constexpr uint16_t PCH_CMP_I219_V10    = 0x0D4F; // E1000_DEV_ID_PCH_CMP_I219_V10
inline constexpr uint16_t PCH_CMP_I219_LM11   = 0x0D4C; // E1000_DEV_ID_PCH_CMP_I219_LM11
inline constexpr uint16_t PCH_CMP_I219_V11    = 0x0D4D; // E1000_DEV_ID_PCH_CMP_I219_V11
inline constexpr uint16_t PCH_CMP_I219_LM12   = 0x0D53; // E1000_DEV_ID_PCH_CMP_I219_LM12
inline constexpr uint16_t PCH_CMP_I219_V12    = 0x0D55; // E1000_DEV_ID_PCH_CMP_I219_V12

// PCH TGP（I219）
inline constexpr uint16_t PCH_TGP_I219_LM13   = 0x15FB; // E1000_DEV_ID_PCH_TGP_I219_LM13
inline constexpr uint16_t PCH_TGP_I219_V13    = 0x15FC; // E1000_DEV_ID_PCH_TGP_I219_V13
inline constexpr uint16_t PCH_TGP_I219_LM14   = 0x15F9; // E1000_DEV_ID_PCH_TGP_I219_LM14
inline constexpr uint16_t PCH_TGP_I219_V14    = 0x15FA; // E1000_DEV_ID_PCH_TGP_I219_V14
inline constexpr uint16_t PCH_TGP_I219_LM15   = 0x15F4; // E1000_DEV_ID_PCH_TGP_I219_LM15
inline constexpr uint16_t PCH_TGP_I219_V15    = 0x15F5; // E1000_DEV_ID_PCH_TGP_I219_V15

// PCH RPL（I219）
inline constexpr uint16_t PCH_RPL_I219_LM23   = 0x0DC5; // E1000_DEV_ID_PCH_RPL_I219_LM23
inline constexpr uint16_t PCH_RPL_I219_V23    = 0x0DC6; // E1000_DEV_ID_PCH_RPL_I219_V23
inline constexpr uint16_t PCH_RPL_I219_LM22   = 0x0DC7; // E1000_DEV_ID_PCH_RPL_I219_LM22
inline constexpr uint16_t PCH_RPL_I219_V22    = 0x0DC8; // E1000_DEV_ID_PCH_RPL_I219_V22

// PCH ADP（I219）
inline constexpr uint16_t PCH_ADP_I219_LM16   = 0x1A1E; // E1000_DEV_ID_PCH_ADP_I219_LM16
inline constexpr uint16_t PCH_ADP_I219_V16    = 0x1A1F; // E1000_DEV_ID_PCH_ADP_I219_V16
inline constexpr uint16_t PCH_ADP_I219_LM17   = 0x1A1C; // E1000_DEV_ID_PCH_ADP_I219_LM17
inline constexpr uint16_t PCH_ADP_I219_V17    = 0x1A1D; // E1000_DEV_ID_PCH_ADP_I219_V17
inline constexpr uint16_t PCH_ADP_I219_LM19   = 0x550C; // E1000_DEV_ID_PCH_ADP_I219_LM19
inline constexpr uint16_t PCH_ADP_I219_V19    = 0x550D; // E1000_DEV_ID_PCH_ADP_I219_V19

// PCH MTP（I219）
inline constexpr uint16_t PCH_MTP_I219_LM18   = 0x550A; // E1000_DEV_ID_PCH_MTP_I219_LM18
inline constexpr uint16_t PCH_MTP_I219_V18    = 0x550B; // E1000_DEV_ID_PCH_MTP_I219_V18

// PCH LNP（I219）
inline constexpr uint16_t PCH_LNP_I219_LM20   = 0x550E; // E1000_DEV_ID_PCH_LNP_I219_LM20
inline constexpr uint16_t PCH_LNP_I219_V20    = 0x550F; // E1000_DEV_ID_PCH_LNP_I219_V20
inline constexpr uint16_t PCH_LNP_I219_LM21   = 0x5510; // E1000_DEV_ID_PCH_LNP_I219_LM21
inline constexpr uint16_t PCH_LNP_I219_V21    = 0x5511; // E1000_DEV_ID_PCH_LNP_I219_V21

// PCH ARL（I219）
inline constexpr uint16_t PCH_ARL_I219_LM24   = 0x57A0; // E1000_DEV_ID_PCH_ARL_I219_LM24
inline constexpr uint16_t PCH_ARL_I219_V24    = 0x57A1; // E1000_DEV_ID_PCH_ARL_I219_V24

// PCH PTP（I219）
inline constexpr uint16_t PCH_PTP_I219_LM25   = 0x57B3; // E1000_DEV_ID_PCH_PTP_I219_LM25
inline constexpr uint16_t PCH_PTP_I219_V25    = 0x57B4; // E1000_DEV_ID_PCH_PTP_I219_V25
inline constexpr uint16_t PCH_PTP_I219_LM27   = 0x57B7; // E1000_DEV_ID_PCH_PTP_I219_LM27
inline constexpr uint16_t PCH_PTP_I219_V27    = 0x57B8; // E1000_DEV_ID_PCH_PTP_I219_V27

// PCH NVL（I219）
inline constexpr uint16_t PCH_NVL_I219_LM29   = 0x57B9; // E1000_DEV_ID_PCH_NVL_I219_LM29
inline constexpr uint16_t PCH_NVL_I219_V29    = 0x57BA; // E1000_DEV_ID_PCH_NVL_I219_V29

} // namespace id

// ── 硅片家族（hw.h:133 `enum e1000_mac_type`）─────────────────────
// 顺序与 Linux 完全一致：板级表 / 分类代码按数值比较。
enum class mac_type : uint8_t {
    i82571 = 0,   // e1000_82571
    i82572,       // e1000_82572
    i82573,       // e1000_82573
    i82574,       // e1000_82574
    i82583,       // e1000_82583
    es2lan_80003, // e1000_80003es2lan
    ich8lan,      // e1000_ich8lan
    ich9lan,      // e1000_ich9lan
    ich10lan,     // e1000_ich10lan
    pchlan,       // e1000_pchlan
    pch2lan,      // e1000_pch2lan
    pch_lpt,      // e1000_pch_lpt
    pch_spt,      // e1000_pch_spt
    pch_cnp,      // e1000_pch_cnp
    pch_tgp,      // e1000_pch_tgp
    pch_adp,      // e1000_pch_adp
    pch_mtp,      // e1000_pch_mtp
    pch_lnp,      // e1000_pch_lnp
    pch_ptp,      // e1000_pch_ptp
    pch_nvp,      // e1000_pch_nvp
};

// ── 介质（hw.h:156 `enum e1000_media_type`）──────────────────────
enum class media_type : uint8_t {
    unknown = 0,      // e1000_media_type_unknown
    copper = 1,       // e1000_media_type_copper
    fiber = 2,        // e1000_media_type_fiber
    internal_serdes = 3, // e1000_media_type_internal_serdes
    num_media_types = 4, // e1000_num_media_types
};

// ── NVM 形态（hw.h:164 / hw.h:172）───────────────────────────────
enum class nvm_type : uint8_t {
    unknown = 0,     // e1000_nvm_unknown
    none,            // e1000_nvm_none
    eeprom_spi,      // e1000_nvm_eeprom_spi
    flash_hw,        // e1000_nvm_flash_hw
    flash_sw,        // e1000_nvm_flash_sw
};

enum class nvm_override : uint8_t {
    none = 0,        // e1000_nvm_override_none
    spi_small,       // e1000_nvm_override_spi_small
    spi_large,       // e1000_nvm_override_spi_large
};

// ── PHY 类型（hw.h:178 `enum e1000_phy_type`）─────────────────────
enum class phy_type : uint8_t {
    unknown = 0,     // e1000_phy_unknown
    none,            // e1000_phy_none
    m88,             // e1000_phy_m88
    igp,             // e1000_phy_igp
    igp_2,           // e1000_phy_igp_2
    gg82563,         // e1000_phy_gg82563
    igp_3,           // e1000_phy_igp_3
    ife,             // e1000_phy_ife
    bm,              // e1000_phy_bm
    i82578,          // e1000_phy_82578
    i82577,          // e1000_phy_82577
    i82579,          // e1000_phy_82579
    i217,            // e1000_phy_i217
};

// ── PCIe 链路宽度（hw.h:194 `enum e1000_bus_width`）───────────────
enum class bus_width : uint8_t {
    unknown = 0,       // e1000_bus_width_unknown
    pcie_x1,           // e1000_bus_width_pcie_x1
    pcie_x2,           // e1000_bus_width_pcie_x2
    pcie_x4 = 4,       // e1000_bus_width_pcie_x4
    pcie_x8 = 8,       // e1000_bus_width_pcie_x8
    bus_32,            // e1000_bus_width_32
    bus_64,            // e1000_bus_width_64
    reserved,          // e1000_bus_width_reserved
};

// ── 1000BASE-T 接收状态（hw.h:205）────────────────────────────────
enum class rx_status_1000t : uint8_t {
    not_ok = 0,        // e1000_1000t_rx_status_not_ok
    ok,                // e1000_1000t_rx_status_ok
    undefined = 0xFF,  // e1000_1000t_rx_status_undefined
};

// ── 线序极性（hw.h:211）──────────────────────────────────────────
enum class rev_polarity : uint8_t {
    normal = 0,        // e1000_rev_polarity_normal
    reversed,          // e1000_rev_polarity_reversed
    undefined = 0xFF,  // e1000_rev_polarity_undefined
};

// ── 流控模式（hw.h:217）──────────────────────────────────────────
enum class fc_mode : uint8_t {
    none = 0,          // e1000_fc_none
    rx_pause,          // e1000_fc_rx_pause
    tx_pause,          // e1000_fc_tx_pause
    full,              // e1000_fc_full
    default_mode = 0xFF, // e1000_fc_default
};

// ── 主/从模式（hw.h:225）─────────────────────────────────────────
enum class ms_type : uint8_t {
    hw_default = 0,    // e1000_ms_hw_default
    force_master,      // e1000_ms_force_master
    force_slave,       // e1000_ms_force_slave
    auto_neg,          // e1000_ms_auto
};

// ── 智能降速（hw.h:232）──────────────────────────────────────────
enum class smart_speed : uint8_t {
    default_mode = 0,  // e1000_smart_speed_default
    on,                // e1000_smart_speed_on
    off,               // e1000_smart_speed_off
};

// ── SerDes 链路状态（hw.h:238）───────────────────────────────────
enum class serdes_link_state : uint8_t {
    down = 0,          // e1000_serdes_link_down
    autoneg_progress,  // e1000_serdes_link_autoneg_progress
    autoneg_complete,  // e1000_serdes_link_autoneg_complete
    forced_up,         // e1000_serdes_link_forced_up
};

// ── I218 ULP 状态（hw.h:699 `enum e1000_ulp_state`）───────────────
enum class ulp_state : uint8_t {
    unknown = 0,       // e1000_ulp_state_unknown
    off,               // e1000_ulp_state_off
    on,                // e1000_ulp_state_on
};

// ── 管理引擎模式（manage.h `enum e1000_mng_mode`）─────────────────
enum class mng_mode : uint8_t {
    none = 0,          // e1000_mng_mode_none
    asf,               // e1000_mng_mode_asf
    pass_thru,         // e1000_mng_mode_pt
    ipmi,              // e1000_mng_mode_ipmi
    host_if_only,      // e1000_mng_mode_host_if_only
};

} // namespace device
} // namespace e1000e_abi
