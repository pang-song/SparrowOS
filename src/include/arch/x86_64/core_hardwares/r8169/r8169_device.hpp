#pragma once
/**
 * r8169_device.hpp — Realtek RTL8169/8168 家族的硅片身份（硬件契约）
 *
 * 定位
 * ----
 *   PCI Device ID、MAC 代际枚举、XID→代际识别表，都是「这颗硅片是谁」的
 *   二进制事实，不是某一份驱动的状态机。init / kernel / panic 以及将来的
 *   多个驱动都要用它做分支，所以放进 r8169_abi。叶子头只 include <stdint.h>。
 *
 * 来源（逐条可 grep 对拍）
 * ----------------------
 *   · Linux 7.3.5 `drivers/net/ethernet/realtek/r8169.h`：
 *       `enum mac_version`（L15）；
 *   · Linux 7.3.5 `r8169_main.c`：
 *       `rtl_chip_infos[]`（L105，含 fw_name 列）、
 *       `rtl_chip_infos_extended[]`（L220）、
 *       `rtl8169_pci_tbl[]`（L228）、
 *       `rtl8169_get_chip_version()`（L2447）、
 *       `rtl8169_get_extended_chip_version()`（L2473）、
 *       `rtl_is_8125()` / `rtl_is_8168evl_up()` / `rtl_supports_eee()`、
 *       XID 提取（L5660：`(txconfig >> 20) & 0xfcf`）。
 *
 * 纪律
 * ----
 *   · 枚举顺序、表条目顺序与 Linux **1:1** 保留：序号同时是查表返回值，
 *     乱序会破坏与 Linux 的对拍；被 Linux 移除的历史项按源码注释保留；
 *   · Linux `BIT(n)` / `GENMASK` 放在 r8169_csr_bits.hpp；本文件只放身份；
 *   · 名字 1:1 保留（`RTL_GIGA_MAC_VER_46`、`RTL8168h/8111h`），
 *     任何一条都能在 Linux 源里 grep 到；
 *   · `fw_name` 列**收进来**：它是「这一代该喂哪份 PHY 补丁」的硬件家族
 *     事实，多份驱动应共享；空串/`nullptr` = 该代无固件补丁（Linux 同义）。
 *
 * 不在本文件
 * ----------
 *   · `struct rtl8169_private` / `rtl_fw` / `rtl8169_tc_offsets` ——
 *     驱动运行时状态，不是硬件属性；
 *   · `RTL_FLAG_*` / `rtl_dash_type` 等策略/变体开关。
 */
#include <stdint.h>

namespace r8169_abi {
namespace device {

// ════════════════════════════════════════════════════════════════
// PCI Device ID（Realtek vendor 0x10ec；rtl8169_pci_tbl）
// ════════════════════════════════════════════════════════════════
inline constexpr uint16_t REALTEK_VENDOR_ID = 0x10ec;

// 只收 vendor 0x10ec 的条目。DLINK/AT/USR/LINKSYS/NCUBE/0001:8168 这些
// 非 Realtek vendor 的兼容条目不在探针过滤范围内；需要时按 Linux 表补充。
inline constexpr uint16_t R8169_DEVICE_IDS[] = {
    0x2502, 0x2600, 0x8129, 0x8136, 0x8161, 0x8162, 0x8167,
    0x8168, 0x8169, 0x8125, 0x8126, 0x8127, 0x3000, 0x5000, 0x0e10
};

/// 这颗 device id 是否是 Linux r8169 驱动认领的 Realtek 网卡。
constexpr bool is_claimed_realtek_device(uint16_t device_id)
{
    for (uint32_t i = 0;
         i < sizeof(R8169_DEVICE_IDS) / sizeof(R8169_DEVICE_IDS[0]); ++i) {
        if (R8169_DEVICE_IDS[i] == device_id) return true;
    }
    return false;
}

// ════════════════════════════════════════════════════════════════
// MAC 代际（enum mac_version，与 Linux 同名同序）
// ════════════════════════════════════════════════════════════════
// 被 Linux 移除的历史项（VER_01/11/12/13/16/27/41/45/47/49/50/60/
// 67..69/71..79）按源码注释原样保留位置说明——序号是查表返回值，
// 不能压缩重排。
enum mac_version : uint8_t {
    /* support for ancient RTL_GIGA_MAC_VER_01 has been removed */
    RTL_GIGA_MAC_VER_02,
    RTL_GIGA_MAC_VER_03,
    RTL_GIGA_MAC_VER_04,
    RTL_GIGA_MAC_VER_05,
    RTL_GIGA_MAC_VER_06,
    RTL_GIGA_MAC_VER_07,
    RTL_GIGA_MAC_VER_08,
    RTL_GIGA_MAC_VER_09,
    RTL_GIGA_MAC_VER_10,
    /* VER_11 removed；VER_12 = VER_17；VER_13 = VER_10；VER_16 = VER_10 */
    RTL_GIGA_MAC_VER_14,
    RTL_GIGA_MAC_VER_17,
    RTL_GIGA_MAC_VER_18,
    RTL_GIGA_MAC_VER_19,
    RTL_GIGA_MAC_VER_20,
    RTL_GIGA_MAC_VER_21,
    RTL_GIGA_MAC_VER_22,
    RTL_GIGA_MAC_VER_23,
    RTL_GIGA_MAC_VER_24,
    RTL_GIGA_MAC_VER_25,
    RTL_GIGA_MAC_VER_26,
    /* VER_27 removed */
    RTL_GIGA_MAC_VER_28,
    RTL_GIGA_MAC_VER_29,
    RTL_GIGA_MAC_VER_30,
    RTL_GIGA_MAC_VER_31,
    RTL_GIGA_MAC_VER_32,
    RTL_GIGA_MAC_VER_33,
    RTL_GIGA_MAC_VER_34,
    RTL_GIGA_MAC_VER_35,
    RTL_GIGA_MAC_VER_36,
    RTL_GIGA_MAC_VER_37,
    RTL_GIGA_MAC_VER_38,
    RTL_GIGA_MAC_VER_39,
    RTL_GIGA_MAC_VER_40,
    /* VER_41 removed */
    RTL_GIGA_MAC_VER_42,
    RTL_GIGA_MAC_VER_43,
    RTL_GIGA_MAC_VER_44,
    /* VER_45 removed */
    RTL_GIGA_MAC_VER_46,
    /* VER_47 removed */
    RTL_GIGA_MAC_VER_48,
    /* VER_49 / VER_50 removed */
    RTL_GIGA_MAC_VER_51,
    RTL_GIGA_MAC_VER_52,
    /* VER_60 removed */
    RTL_GIGA_MAC_VER_61,
    RTL_GIGA_MAC_VER_63,
    RTL_GIGA_MAC_VER_64,
    RTL_GIGA_MAC_VER_65,
    RTL_GIGA_MAC_VER_66,
    RTL_GIGA_MAC_VER_70,
    RTL_GIGA_MAC_VER_80,
    RTL_GIGA_MAC_NONE,
    RTL_GIGA_MAC_VER_LAST      = RTL_GIGA_MAC_NONE - 1,
    RTL_GIGA_MAC_VER_EXTENDED  = RTL_GIGA_MAC_NONE + 1
};

// ════════════════════════════════════════════════════════════════
// 芯片识别表（struct rtl_chip_info，含 fw_name）
// ════════════════════════════════════════════════════════════════
struct chip_info {
    uint32_t    mask;
    uint32_t    val;
    mac_version version;
    const char* name;    // nullptr = 扩展 XID 路径 / catch-all
    const char* fw_name; // nullptr = 该代无 PHY 固件补丁
};

// Linux FIRMWARE_* 路径（r8169_main.c 顶部）。这里保留**名字**，不是内容；
// 固件字节从 initramfs / 资产表取，不属于契约。
namespace fw_name {
inline constexpr const char* RTL8168D_1   = "rtl_nic/rtl8168d-1.fw";
inline constexpr const char* RTL8168D_2   = "rtl_nic/rtl8168d-2.fw";
inline constexpr const char* RTL8168E_1   = "rtl_nic/rtl8168e-1.fw";
inline constexpr const char* RTL8168E_2   = "rtl_nic/rtl8168e-2.fw";
inline constexpr const char* RTL8168E_3   = "rtl_nic/rtl8168e-3.fw";
inline constexpr const char* RTL8168F_1   = "rtl_nic/rtl8168f-1.fw";
inline constexpr const char* RTL8168F_2   = "rtl_nic/rtl8168f-2.fw";
inline constexpr const char* RTL8105E_1   = "rtl_nic/rtl8105e-1.fw";
inline constexpr const char* RTL8402_1    = "rtl_nic/rtl8402-1.fw";
inline constexpr const char* RTL8411_1    = "rtl_nic/rtl8411-1.fw";
inline constexpr const char* RTL8411_2    = "rtl_nic/rtl8411-2.fw";
inline constexpr const char* RTL8106E_1   = "rtl_nic/rtl8106e-1.fw";
inline constexpr const char* RTL8106E_2   = "rtl_nic/rtl8106e-2.fw";
inline constexpr const char* RTL8168G_2   = "rtl_nic/rtl8168g-2.fw";
inline constexpr const char* RTL8168G_3   = "rtl_nic/rtl8168g-3.fw";
inline constexpr const char* RTL8168H_2   = "rtl_nic/rtl8168h-2.fw";
inline constexpr const char* RTL8168FP_3  = "rtl_nic/rtl8168fp-3.fw";
inline constexpr const char* RTL8107E_2   = "rtl_nic/rtl8107e-2.fw";
inline constexpr const char* RTL8125A_3   = "rtl_nic/rtl8125a-3.fw";
inline constexpr const char* RTL8125B_2   = "rtl_nic/rtl8125b-2.fw";
inline constexpr const char* RTL8125D_1   = "rtl_nic/rtl8125d-1.fw";
inline constexpr const char* RTL8125D_2   = "rtl_nic/rtl8125d-2.fw";
inline constexpr const char* RTL8125K_1   = "rtl_nic/rtl8125k-1.fw";
inline constexpr const char* RTL8125BP_2  = "rtl_nic/rtl8125bp-2.fw";
inline constexpr const char* RTL8125CP_1  = "rtl_nic/rtl8125cp-1.fw";
inline constexpr const char* RTL9151A_1   = "rtl_nic/rtl9151a-1.fw";
inline constexpr const char* RTL8126A_2   = "rtl_nic/rtl8126a-2.fw";
inline constexpr const char* RTL8126A_3   = "rtl_nic/rtl8126a-3.fw";
inline constexpr const char* RTL8127A_1   = "rtl_nic/rtl8127a-1.fw";
} // namespace fw_name

// `rtl8169_get_chip_version()` 里两个 !gmii 特例条目（r8169_main.c:2450）。
// mask/val 不参与匹配（函数直接返回它们），按 0/0 占位。
inline constexpr chip_info CHIP_8106EUS_INFO = {
    0u, 0u, RTL_GIGA_MAC_VER_43, "RTL8106eus", nullptr
};
inline constexpr chip_info CHIP_8107E_INFO = {
    0u, 0u, RTL_GIGA_MAC_VER_48, "RTL8107e", nullptr
};

// rtl_chip_infos[]（r8169_main.c:105），条目与顺序 1:1，含 fw_name 列。
inline constexpr chip_info CHIP_INFOS[] = {
    /* 8127A family. */
    { 0x7cf, 0x6c9, RTL_GIGA_MAC_VER_80, "RTL8127A", fw_name::RTL8127A_1 },
    /* 8126A family. */
    { 0x7cf, 0x64a, RTL_GIGA_MAC_VER_70, "RTL8126A", fw_name::RTL8126A_3 },
    { 0x7cf, 0x649, RTL_GIGA_MAC_VER_70, "RTL8126A", fw_name::RTL8126A_2 },
    /* 8125BP family. */
    { 0x7cf, 0x681, RTL_GIGA_MAC_VER_66, "RTL8125BP", fw_name::RTL8125BP_2 },
    /* 8125CP family. */
    { 0x7cf, 0x708, RTL_GIGA_MAC_VER_65, "RTL8125CP", fw_name::RTL8125CP_1 },
    /* 8125D family. */
    { 0x7cf, 0x68b, RTL_GIGA_MAC_VER_64, "RTL9151A", fw_name::RTL9151A_1 },
    { 0x7cf, 0x68a, RTL_GIGA_MAC_VER_64, "RTL8125K", fw_name::RTL8125K_1 },
    { 0x7cf, 0x689, RTL_GIGA_MAC_VER_64, "RTL8125D", fw_name::RTL8125D_2 },
    { 0x7cf, 0x688, RTL_GIGA_MAC_VER_64, "RTL8125D", fw_name::RTL8125D_1 },
    /* 8125B family. */
    { 0x7cf, 0x641, RTL_GIGA_MAC_VER_63, "RTL8125B", fw_name::RTL8125B_2 },
    /* 8125A family. */
    { 0x7cf, 0x609, RTL_GIGA_MAC_VER_61, "RTL8125A", fw_name::RTL8125A_3 },
    /* RTL8117 */
    { 0x7cf, 0x54b, RTL_GIGA_MAC_VER_52, "RTL8168fp/RTL8117", nullptr },
    { 0x7cf, 0x54a, RTL_GIGA_MAC_VER_52, "RTL8168fp/RTL8117", fw_name::RTL8168FP_3 },
    /* 8168EP family. */
    { 0x7cf, 0x502, RTL_GIGA_MAC_VER_51, "RTL8168ep/8111ep", nullptr },
    /* 8168H family. */
    { 0x7cf, 0x541, RTL_GIGA_MAC_VER_46, "RTL8168h/8111h", fw_name::RTL8168H_2 },
    /* Realtek calls it RTL8168M, but it's handled like RTL8168H */
    { 0x7cf, 0x6c0, RTL_GIGA_MAC_VER_46, "RTL8168M", fw_name::RTL8168H_2 },
    /* 8168G family. */
    { 0x7cf, 0x5c8, RTL_GIGA_MAC_VER_44, "RTL8411b", fw_name::RTL8411_2 },
    { 0x7cf, 0x509, RTL_GIGA_MAC_VER_42, "RTL8168gu/8111gu", fw_name::RTL8168G_3 },
    { 0x7cf, 0x4c0, RTL_GIGA_MAC_VER_40, "RTL8168g/8111g", fw_name::RTL8168G_2 },
    /* 8168F family. */
    { 0x7c8, 0x488, RTL_GIGA_MAC_VER_38, "RTL8411", fw_name::RTL8411_1 },
    { 0x7cf, 0x481, RTL_GIGA_MAC_VER_36, "RTL8168f/8111f", fw_name::RTL8168F_2 },
    { 0x7cf, 0x480, RTL_GIGA_MAC_VER_35, "RTL8168f/8111f", fw_name::RTL8168F_1 },
    /* 8168E family. */
    { 0x7c8, 0x2c8, RTL_GIGA_MAC_VER_34, "RTL8168evl/8111evl", fw_name::RTL8168E_3 },
    { 0x7cf, 0x2c1, RTL_GIGA_MAC_VER_32, "RTL8168e/8111e", fw_name::RTL8168E_1 },
    { 0x7c8, 0x2c0, RTL_GIGA_MAC_VER_33, "RTL8168e/8111e", fw_name::RTL8168E_2 },
    /* 8168D family. */
    { 0x7cf, 0x281, RTL_GIGA_MAC_VER_25, "RTL8168d/8111d", fw_name::RTL8168D_1 },
    { 0x7c8, 0x280, RTL_GIGA_MAC_VER_26, "RTL8168d/8111d", fw_name::RTL8168D_2 },
    /* 8168DP family. */
    { 0x7cf, 0x28a, RTL_GIGA_MAC_VER_28, "RTL8168dp/8111dp", nullptr },
    { 0x7cf, 0x28b, RTL_GIGA_MAC_VER_31, "RTL8168dp/8111dp", nullptr },
    /* 8168C family. */
    { 0x7cf, 0x3c9, RTL_GIGA_MAC_VER_23, "RTL8168cp/8111cp", nullptr },
    { 0x7cf, 0x3c8, RTL_GIGA_MAC_VER_18, "RTL8168cp/8111cp", nullptr },
    { 0x7c8, 0x3c8, RTL_GIGA_MAC_VER_24, "RTL8168cp/8111cp", nullptr },
    { 0x7cf, 0x3c0, RTL_GIGA_MAC_VER_19, "RTL8168c/8111c", nullptr },
    { 0x7cf, 0x3c2, RTL_GIGA_MAC_VER_20, "RTL8168c/8111c", nullptr },
    { 0x7cf, 0x3c3, RTL_GIGA_MAC_VER_21, "RTL8168c/8111c", nullptr },
    { 0x7c8, 0x3c0, RTL_GIGA_MAC_VER_22, "RTL8168c/8111c", nullptr },
    /* 8168B family. */
    { 0x7c8, 0x380, RTL_GIGA_MAC_VER_17, "RTL8168b/8111b", nullptr },
    /* This one is very old and rare, support has been removed.
     * { 0x7c8, 0x300, RTL_GIGA_MAC_VER_11, "RTL8168b/8111b" },
     */
    /* 8101 family. */
    { 0x7c8, 0x448, RTL_GIGA_MAC_VER_39, "RTL8106e", fw_name::RTL8106E_1 },
    { 0x7c8, 0x440, RTL_GIGA_MAC_VER_37, "RTL8402", fw_name::RTL8402_1 },
    { 0x7cf, 0x409, RTL_GIGA_MAC_VER_29, "RTL8105e", fw_name::RTL8105E_1 },
    { 0x7c8, 0x408, RTL_GIGA_MAC_VER_30, "RTL8105e", fw_name::RTL8105E_1 },
    { 0x7cf, 0x349, RTL_GIGA_MAC_VER_08, "RTL8102e", nullptr },
    { 0x7cf, 0x249, RTL_GIGA_MAC_VER_08, "RTL8102e", nullptr },
    { 0x7cf, 0x348, RTL_GIGA_MAC_VER_07, "RTL8102e", nullptr },
    { 0x7cf, 0x248, RTL_GIGA_MAC_VER_07, "RTL8102e", nullptr },
    { 0x7cf, 0x240, RTL_GIGA_MAC_VER_14, "RTL8401", nullptr },
    { 0x7c8, 0x348, RTL_GIGA_MAC_VER_09, "RTL8102e/RTL8103e", nullptr },
    { 0x7c8, 0x248, RTL_GIGA_MAC_VER_09, "RTL8102e/RTL8103e", nullptr },
    { 0x7c8, 0x340, RTL_GIGA_MAC_VER_10, "RTL8101e/RTL8100e", nullptr },
    /* 8110 family. */
    { 0xfc8, 0x980, RTL_GIGA_MAC_VER_06, "RTL8169sc/8110sc", nullptr },
    { 0xfc8, 0x180, RTL_GIGA_MAC_VER_05, "RTL8169sc/8110sc", nullptr },
    { 0xfc8, 0x100, RTL_GIGA_MAC_VER_04, "RTL8169sb/8110sb", nullptr },
    { 0xfc8, 0x040, RTL_GIGA_MAC_VER_03, "RTL8110s", nullptr },
    { 0xfc8, 0x008, RTL_GIGA_MAC_VER_02, "RTL8169s", nullptr },
    /* extended chip version（name=nullptr：命中后要读 TX_CONFIG_V2 再查
     * CHIP_INFOS_EXTENDED） */
    { 0x7cf, 0x7c8, RTL_GIGA_MAC_VER_EXTENDED, nullptr, nullptr },
    /* Catch-all（必然兜底命中） */
    { 0x000, 0x000, RTL_GIGA_MAC_NONE, nullptr, nullptr }
};
inline constexpr uint32_t CHIP_INFOS_COUNT =
    sizeof(CHIP_INFOS) / sizeof(CHIP_INFOS[0]);

// rtl_chip_infos_extended[]（r8169_main.c:220）
inline constexpr chip_info CHIP_INFOS_EXTENDED[] = {
    { 0x7fffffff, 0x00000000, RTL_GIGA_MAC_VER_64, "RTL9151AS", fw_name::RTL9151A_1 },
    /* Catch-all */
    { 0x00000000, 0x00000000, RTL_GIGA_MAC_NONE, nullptr, nullptr }
};
inline constexpr uint32_t CHIP_INFOS_EXTENDED_COUNT =
    sizeof(CHIP_INFOS_EXTENDED) / sizeof(CHIP_INFOS_EXTENDED[0]);

// ════════════════════════════════════════════════════════════════
// 识别函数
// ════════════════════════════════════════════════════════════════

/// XID 提取（r8169_main.c:5660：`xid = (txconfig >> 20) & 0xfcf`）。
constexpr uint32_t xid_from_txconfig(uint32_t txconfig)
{
    return (txconfig >> 20) & 0xfcfu;
}

/// gmii 判定（r8169_main.c:5627：`RTL_CFG_NO_GBIT` 只给 0x8136）。
constexpr bool gmii_from_pci_device(uint16_t device_id)
{
    return device_id != 0x8136u;
}

/// Linux `rtl8169_get_chip_version()`（r8169_main.c:2447）的 constexpr 移植。
constexpr const chip_info* get_chip_version(uint32_t xid, bool gmii)
{
    for (uint32_t i = 0; i < CHIP_INFOS_COUNT; ++i) {
        const chip_info* p = &CHIP_INFOS[i];
        if ((xid & p->mask) != p->val) continue;
        /* 1Gbps MAC + 100Mbps PHY 的 !gmii 特例 */
        if (p->version == RTL_GIGA_MAC_VER_42 && !gmii)
            return &CHIP_8106EUS_INFO;
        if (p->version == RTL_GIGA_MAC_VER_46 && !gmii)
            return &CHIP_8107E_INFO;
        return p;
    }
    return nullptr;
}

/// Linux `rtl8169_get_extended_chip_version()`（r8169_main.c:2473）。
constexpr const chip_info* get_extended_chip_version(uint32_t xid2)
{
    for (uint32_t i = 0; i < CHIP_INFOS_EXTENDED_COUNT; ++i) {
        const chip_info* p = &CHIP_INFOS_EXTENDED[i];
        if ((xid2 & p->mask) == p->val) return p;
    }
    return nullptr;
}

/// Linux `rtl_is_8125()`：VER_61 及以后（2.5G 家族，寄存器模型有差异）。
constexpr bool is_8125(mac_version v) { return v >= RTL_GIGA_MAC_VER_61; }

/// Linux `rtl_is_8168evl_up()`：VER_34..VER_52（不含 39）。
/// 只决定 `MaxTxPacketSize` 写不写 `EarlySize`（`rtl_hw_start_8168` 的写法）。
constexpr bool is_8168evl_up(mac_version v)
{
    return v >= RTL_GIGA_MAC_VER_34 && v != RTL_GIGA_MAC_VER_39 &&
           v <= RTL_GIGA_MAC_VER_52;
}

/// Linux `rtl_supports_eee()`：VER_34 起，排除 37/39。
constexpr bool supports_eee(mac_version v)
{
    return v >= RTL_GIGA_MAC_VER_34 && v != RTL_GIGA_MAC_VER_37 &&
           v != RTL_GIGA_MAC_VER_39;
}

// ════════════════════════════════════════════════════════════════
// 编译期钉死
// ════════════════════════════════════════════════════════════════
static_assert(xid_from_txconfig(0x54100000u) == 0x541u, "XID 提取");
static_assert(gmii_from_pci_device(0x8168), "8168 是 gigabit");
static_assert(!gmii_from_pci_device(0x8136), "8136 是 RTL_CFG_NO_GBIT");
static_assert(is_claimed_realtek_device(0x8168), "8168 被认领");
static_assert(!is_claimed_realtek_device(0x1234), "0x1234 不被认领");
static_assert(get_chip_version(0x541u, true)->version == RTL_GIGA_MAC_VER_46,
              "8168H XID → VER_46");
static_assert(get_chip_version(0x541u, true)->name[0] == 'R', "芯片名非空");
static_assert(get_chip_version(0x541u, true)->fw_name != nullptr, "8168H 有固件");
static_assert(get_chip_version(0x7c8u, true)->version == RTL_GIGA_MAC_VER_EXTENDED,
              "0x7c8 → 扩展 XID 路径");
static_assert(is_8168evl_up(RTL_GIGA_MAC_VER_46), "8168H 属于 evl_up");
static_assert(!is_8125(RTL_GIGA_MAC_VER_46), "8168H 不是 8125");
static_assert(is_8125(RTL_GIGA_MAC_VER_61), "VER_61 是 8125");

} // namespace device
} // namespace r8169_abi
