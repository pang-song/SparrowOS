#pragma once
#include <stdint.h>

/* ═══════════════════════════════════════════════════════════════════════════
 * platform_facts — 固件自述的平台事实（SMBIOS 快照的 ABI）
 *
 * 定位
 * ----
 *   init.elf 在 Phase 0（UEFI 内存回收之前）从 EFI 配置表把 SMBIOS 表解析成
 *   这份 POD，再**逐字段**登记成资产（一条资产 = 一个语义原子）；
 *   kernel.elf 在 boot 期从资产表认领、拷进自己的 .bss 后再 deal 掉条目。
 *   三个世界（init / kernel / panic）共用同一份布局。
 *
 * 为什么逐字段而不是一个大 blob
 * ----------------------------
 *   消费方只需要自己那几个字段，不需要背别人的结构版本。字段名即资产名，
 *   谁读谁认领，改一个字段不会牵动其他消费者。
 *
 * 纪律
 * ----
 *   · POD：无指针、无构造/析构、无 STL，只依赖 <stdint.h>；
 *   · 每个字符串字段的容量在本文件定义，**唯一来源**；
 *     abi/asset_names.h 里资产名写死的 hex 尺寸必须与之相等（static_assert 兜底）；
 *   · 只追加、不改序；追加先吃尾部保留区。
 *
 * 来源字段（SMBIOS 3.9 / DSP0134，Table 6 / 10 / 75）
 * -------------------------------------------------
 *   Type 0 Platform Firmware Information：Vendor / Firmware Version / Release Date
 *   Type 1 System Information：Manufacturer / Product / Version / SKU / Serial / UUID
 *   Type 2 Baseboard：Manufacturer / Product
 *   Type 16 Physical Memory Array：Error Correction Type / Maximum Capacity / Devices
 *   Type 17 Memory Device：见 dram_module_t
 * ═══════════════════════════════════════════════════════════════════════════ */

// ── 字段容量（资产名里的 hex 尺寸必须与此相等）──
constexpr uint32_t MACHINE_FW_VENDOR_MAX  = 24;   // 资产 machine_fw_vendor  blob 0x18
constexpr uint32_t MACHINE_FW_VERSION_MAX = 24;   // 资产 machine_fw_version blob 0x18
constexpr uint32_t MACHINE_FW_DATE_MAX    = 12;   // 资产 machine_fw_date    blob 0x0c
constexpr uint32_t MACHINE_VENDOR_MAX     = 24;   // 资产 machine_vendor     blob 0x18
constexpr uint32_t MACHINE_MODEL_MAX      = 32;   // 资产 machine_model      blob 0x20
constexpr uint32_t MACHINE_VERSION_MAX    = 40;   // 资产 machine_version    blob 0x28
constexpr uint32_t MACHINE_SKU_MAX        = 64;   // 资产 machine_sku        blob 0x40
constexpr uint32_t MACHINE_SERIAL_MAX     = 40;   // 资产 machine_serial     blob 0x28
constexpr uint32_t MACHINE_UUID_LEN       = 16;   // 资产 machine_uuid       blob 0x10
constexpr uint32_t BOARD_VENDOR_MAX       = 24;   // 资产 board_vendor       blob 0x18
constexpr uint32_t BOARD_MODEL_MAX        = 24;   // 资产 board_model        blob 0x18

// ── DRAM 模组槽位 ──
//   8 条上限：笔记本 2、台式 4、单路服务器 8。撞上限置
//   SMBIOS_FLAG_MODULES_TRUNCATED，**不静默截断**——"看起来 8 条"和"其实 12 条"
//   必须能分辨。
constexpr uint32_t DRAM_MODULE_COUNT = 8;
constexpr uint32_t DRAM_MODULE_BYTES = 0xac;      // 资产 dram_moduleN     blob 0xac

// ── smbios_flags 的位定义 ──
enum : uint8_t {
    SMBIOS_FLAG_EPS_FOUND          = 1u << 0,  // 找到并校验通过了入口点
    SMBIOS_FLAG_CHECKSUM_OK        = 1u << 1,  // EPS / IEPS 校验和 = 0
    SMBIOS_FLAG_VM_SELF_REPORTED   = 1u << 2,  // Type 0 扩展字节 2 bit4：表自述虚拟机
    SMBIOS_FLAG_MODULES_TRUNCATED  = 1u << 3,  // Type 17 条数超过 DRAM_MODULE_COUNT
    SMBIOS_FLAG_TABLE_OUT_OF_WINDOW= 1u << 4,  // 表地址越出 init 的 [0, dram_top) 窗口
};

// ── 单条 DRAM 模组（SMBIOS Type 17 的选定字段）──
enum : uint8_t {
    DRAM_MODULE_FLAG_PRESENT  = 1u << 0,  // 本槽实际装了模组（Size != 0）
    DRAM_MODULE_FLAG_EXT_SIZE = 1u << 1,  // size_mb 取自 Extended Size
};

struct dram_module_t {          // 172 B = 0xac
    char     locator[40];       // 0x10 Device Locator（物理插槽名）
    char     bank[24];          // 0x11 Bank Locator
    char     manufacturer[24];  // 0x17
    char     part_number[32];   // 0x1a，换条检测靠它
    char     serial[32];        // 0x18，同型号同批次的两条靠它区分
    uint32_t size_mb;           // 0x0c Size / 0x1c Extended Size，统一折算成 MB
    uint16_t speed_mts;         // 0x15 标称
    uint16_t configured_mts;    // 0x20 实际跑频
    uint16_t data_width;        // 0x0a
    uint16_t total_width;       // 0x08（> data_width 即含 ECC 位）
    uint16_t voltage_mv;        // 0x26
    uint8_t  type;              // 0x12 Memory Type（0x22 = DDR5）
    uint8_t  form_factor;       // 0x0e（0x0d = SODIMM）
    uint8_t  rank;              // 0x1b Attributes bits3:0（0 = 未知）
    uint8_t  flags;             // DRAM_MODULE_FLAG_*
    uint8_t  reserved[2];
};
static_assert(sizeof(dram_module_t) == DRAM_MODULE_BYTES,
              "dram_module_t 尺寸必须等于资产名里的 0xac");

/* 一次采集的全部事实。init 侧作 .bss 暂存（逐字段被资产指向），
 * kernel 侧作缓存本体（认领后长期持有）。 */
struct platform_facts_t {
    // ── Type 0 固件 ──
    char     machine_fw_vendor[MACHINE_FW_VENDOR_MAX];
    char     machine_fw_version[MACHINE_FW_VERSION_MAX];
    char     machine_fw_date[MACHINE_FW_DATE_MAX];
    // ── Type 1 整机 ──
    char     machine_vendor[MACHINE_VENDOR_MAX];
    char     machine_model[MACHINE_MODEL_MAX];
    char     machine_version[MACHINE_VERSION_MAX];
    char     machine_sku[MACHINE_SKU_MAX];
    char     machine_serial[MACHINE_SERIAL_MAX];
    uint8_t  machine_uuid[MACHINE_UUID_LEN];   // 原始字节序（SMBIOS 表 11 的线格式）
    // ── Type 2 主板 ──
    char     board_vendor[BOARD_VENDOR_MAX];
    char     board_model[BOARD_MODEL_MAX];
    // ── Type 16 阵列（scalar 资产的宿主）──
    uint8_t  dram_module_count;      // 实际填入的条数
    uint8_t  dram_module_truncated;  // 与 smbios_flags 同义，冗余一份便于纯结构读者
    uint16_t reserved0;
    uint64_t dram_ecc_type;          // Type 16 Error Correction Type（5 = None）
    uint64_t dram_max_capacity_kb;   // Type 16 Maximum Capacity，KB（原始单位）
    uint64_t dram_slot_count;        // Type 16 Number of Devices
    // ── Type 17 模组 ──
    dram_module_t dram_module[DRAM_MODULE_COUNT];
};

/* ═══════════════════════════════════════════════════════════════════════════
 * 枚举解码 —— 只为日志可读，不参与任何判据
 *
 * 为什么放在 ABI 头而不是各自的 .cpp：
 *   这些名字描述的是 SMBIOS 线格式里的枚举值（DSP0134 3.9：Table 77 Memory Type、
 *   Table 73 Error Correction Type、Table 74 Form Factor），属于数据契约的一部分。
 *   init.elf 与 kernel.elf 都要打印同一份事实，各写一张表必然在某次规范更新后
 *   静默分叉（对照 dram_module_count 那次两侧各算一遍的教训）。一张表，两处共用。
 *
 * 未知值一律给 "unknown"/"other"，**不猜**：打印出枚举原值（调用点负责带 %u）比
 * 猜一个像样的名字更有用。
 * ═══════════════════════════════════════════════════════════════════════════ */

inline const char* platform_mem_type_name(uint8_t t)
{
    switch (t) {
    case 0x12: return "DDR";
    case 0x13: return "DDR2";
    case 0x18: return "DDR3";
    case 0x1A: return "DDR4";
    case 0x1E: return "LPDDR4";
    case 0x22: return "DDR5";
    case 0x23: return "LPDDR5";
    case 0x25: return "MRDIMM";
    default:   return "unknown";
    }
}

inline const char* platform_ecc_type_name(uint64_t v)
{
    switch (v) {
    case 3: return "None";
    case 4: return "Parity";
    case 5: return "Single-bit-ECC";
    case 6: return "Multi-bit-ECC";
    case 7: return "CRC";
    default: return "unknown";
    }
}

inline const char* platform_form_factor_name(uint8_t v)
{
    switch (v) {
    case 0x09: return "DIMM";
    case 0x0D: return "SODIMM";
    case 0x11: return "CAMM";
    case 0x12: return "CUDIMM";
    case 0x13: return "CSODIMM";
    default:   return "other";
    }
}

static_assert(MACHINE_FW_VENDOR_MAX  == 0x18, "核对资产名 machine_fw_vendor  的 0x18");
static_assert(MACHINE_FW_VERSION_MAX == 0x18, "核对资产名 machine_fw_version 的 0x18");
static_assert(MACHINE_FW_DATE_MAX    == 0x0c, "核对资产名 machine_fw_date    的 0x0c");
static_assert(MACHINE_VENDOR_MAX     == 0x18, "核对资产名 machine_vendor     的 0x18");
static_assert(MACHINE_MODEL_MAX      == 0x20, "核对资产名 machine_model      的 0x20");
static_assert(MACHINE_VERSION_MAX    == 0x28, "核对资产名 machine_version    的 0x28");
static_assert(MACHINE_SKU_MAX        == 0x40, "核对资产名 machine_sku        的 0x40");
static_assert(MACHINE_SERIAL_MAX     == 0x28, "核对资产名 machine_serial     的 0x28");
static_assert(MACHINE_UUID_LEN       == 0x10, "核对资产名 machine_uuid       的 0x10");
static_assert(BOARD_VENDOR_MAX       == 0x18, "核对资产名 board_vendor       的 0x18");
static_assert(BOARD_MODEL_MAX        == 0x18, "核对资产名 board_model        的 0x18");
