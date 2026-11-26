/**
 * smbios_scan.cpp — SMBIOS 打捞 → 平台事实 → 逐字段资产
 *
 * 格式依据：SMBIOS Specification 3.9.0（DSP0134）
 *   入口点      5.2.1 Table 1（32 位 _SM_）/ 5.2.2 Table 2（64 位 _SM3_）
 *   结构遍历    6.1.2 Table 3（4 字节头）+ 6.1.3（双 NUL 结尾的字符串集）
 *   Type 0      Table 6     Platform Firmware Information
 *   Type 1      Table 10    System Information
 *   Type 2      Table 9     附录（Baseboard）
 *   Type 16     Table 73    Physical Memory Array
 *   Type 17     Table 75    Memory Device
 *
 * 三条必须遵守的实现纪律
 * ----------------------
 *   1. 所有固件里的地址都是 **PA**：init 世界是 v4 非恒等窗口，一律 PHYACC_VA；
 *      解引用前先做窗口边界检查（表可能落在 [0, dram_top) 之外 → 直接放弃，
 *      不能靠 #PF 去发现）。
 *   2. 每个可选字段先看结构的 Length 够不够（6.1.1：老固件 Type 17 只有 0x15），
 *      不够就留空/留 0，不去读下一个结构的头。
 *   3. 双 NUL 扫描必须有界，坏固件可以让它跑出整张表。
 *
 * 不做的事
 * --------
 *   · 不搬原始表（4 KB 里 90% 用不上，且表内是字符串偏移语义，搬了还要再解析）；
 *   · 不搬与 kernel 自己账本重复的事实（处理器拓扑靠 CPUID/AP 枚举，
 *     物理地址映射靠 phymem_segments）——一条事实只留一个权威来源。
 */
#include "init/util/smbios_scan.h"

#include "abi/asset_names.h"
#include "abi/platform_facts.h"
#include "init/init_asset_registry.h"
#include "init/kernel_mmu.h"       // PHYACC_VA
#include "init/phase_3.h"          // asset_reg_add
#include "init/util/boot_salt.h"   // boot_salt_publish
#include "init/util/printk.h"

#include <efi.h>                   // EFI_SYSTEM_TABLE / EFI_CONFIGURATION_TABLE / 两个 GUID

namespace {

// ── 采集结果的宿主（.bss）。资产数据指向这里，Phase 4 才被序列化进包 ──
platform_facts_t s_facts;
uint64_t         s_smbios_version = 0;
uint64_t         s_smbios_flags   = 0;

// ── 逐字节读：SMBIOS 的字段偏移经常不是自然对齐的，避免指针对齐/别名问题 ──
inline uint16_t rd16(const uint8_t* p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
inline uint32_t rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t rd64(const uint8_t* p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

bool guid_eq(const EFI_GUID& a, const EFI_GUID& b)
{
    const uint8_t* x = reinterpret_cast<const uint8_t*>(&a);
    const uint8_t* y = reinterpret_cast<const uint8_t*>(&b);
    for (uint32_t i = 0; i < 16; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

// PA 是否落在 init 窗口 [0, dram_top) 内（解引用前的唯一闸门）
bool pa_ok(uint64_t pa, uint64_t bytes, uint64_t dram_top)
{
    if (pa == 0 || bytes == 0 || dram_top == 0) return false;
    if (pa >= dram_top) return false;
    const uint64_t end = pa + bytes;
    return end > pa && end <= dram_top;
}

// EFI 配置表里按 GUID 找 VendorTable（PA）
bool cfg_lookup(const BootInfoHeader_v2* header, const EFI_GUID& want, uint64_t* pa_out)
{
    if (!header || !header->gST_ptr) return false;
    const EFI_SYSTEM_TABLE* st =
        reinterpret_cast<const EFI_SYSTEM_TABLE*>((uintptr_t)PHYACC_VA(header->gST_ptr));
    if (!st->ConfigurationTable || st->NumberOfTableEntries == 0) return false;

    const EFI_CONFIGURATION_TABLE* ct = reinterpret_cast<const EFI_CONFIGURATION_TABLE*>(
        (uintptr_t)PHYACC_VA((uint64_t)st->ConfigurationTable));
    for (UINTN i = 0; i < st->NumberOfTableEntries; ++i) {
        if (!guid_eq(ct[i].VendorGuid, want)) continue;
        const uint64_t pa = (uint64_t)ct[i].VendorTable;
        if (pa != 0) { *pa_out = pa; return true; }
    }
    return false;
}

bool eps_checksum_ok(const uint8_t* p, uint32_t len)
{
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; ++i) sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

// 结构 p 的第 idx 个字符串（1-based）；0 或越界返回 nullptr
const char* str_at(const uint8_t* p, uint8_t len, uint8_t idx, const uint8_t* end)
{
    if (idx == 0) return nullptr;
    const uint8_t* q = p + len;
    for (uint8_t skip = 1; skip < idx; ++skip) {
        while (q < end && *q != 0) ++q;      // 走到本串结尾
        if (q >= end) return nullptr;
        ++q;                                  // 跳过 NUL
        if (q >= end || *q == 0) return nullptr;   // 串集提前结束
    }
    if (q >= end || *q == 0) return nullptr;
    return reinterpret_cast<const char*>(q);
}

void copy_str(char* dst, uint32_t cap, const char* src, const uint8_t* end)
{
    uint32_t i = 0;
    if (src != nullptr && cap != 0) {
        while (i + 1 < cap && reinterpret_cast<const uint8_t*>(src + i) < end &&
               src[i] != 0) {
            dst[i] = src[i];
            ++i;
        }
    }
    if (cap != 0) dst[i] = '\0';
}

// ── Type 0：固件 ──
void parse_type0(const uint8_t* p, uint8_t len, const uint8_t* end, platform_facts_t* f,
                 uint8_t* flags)
{
    if (len >= 0x09) {                        // 0x04 Vendor / 0x05 Version / 0x08 Date
        copy_str(f->machine_fw_vendor,  MACHINE_FW_VENDOR_MAX,
                 str_at(p, len, p[0x04], end), end);
        copy_str(f->machine_fw_version, MACHINE_FW_VERSION_MAX,
                 str_at(p, len, p[0x05], end), end);
        copy_str(f->machine_fw_date,    MACHINE_FW_DATE_MAX,
                 str_at(p, len, p[0x08], end), end);
    }
    // 扩展字节 2（0x13）bit4 = "SMBIOS table describes a virtual machine"
    if (len >= 0x14 && (p[0x13] & 0x10) != 0)
        *flags |= SMBIOS_FLAG_VM_SELF_REPORTED;
}

// ── Type 1：整机 ──
void parse_type1(const uint8_t* p, uint8_t len, const uint8_t* end, platform_facts_t* f)
{
    if (len >= 0x08) {
        copy_str(f->machine_vendor,  MACHINE_VENDOR_MAX,
                 str_at(p, len, p[0x04], end), end);
        copy_str(f->machine_model,   MACHINE_MODEL_MAX,
                 str_at(p, len, p[0x05], end), end);
        copy_str(f->machine_version, MACHINE_VERSION_MAX,
                 str_at(p, len, p[0x06], end), end);
        copy_str(f->machine_serial,  MACHINE_SERIAL_MAX,
                 str_at(p, len, p[0x07], end), end);
    }
    if (len >= 0x18) {                        // 0x08 起 16 字节 UUID（原始线格式）
        for (uint32_t i = 0; i < MACHINE_UUID_LEN; ++i)
            f->machine_uuid[i] = p[0x08 + i];
    }
    if (len >= 0x1B) {                        // 0x19 SKU（0x1A Family 不用）
        copy_str(f->machine_sku, MACHINE_SKU_MAX,
                 str_at(p, len, p[0x19], end), end);
    }
}

// ── Type 2：主板 ──
void parse_type2(const uint8_t* p, uint8_t len, const uint8_t* end, platform_facts_t* f)
{
    if (len >= 0x07) {
        copy_str(f->board_vendor, BOARD_VENDOR_MAX,
                 str_at(p, len, p[0x04], end), end);
        copy_str(f->board_model,  BOARD_MODEL_MAX,
                 str_at(p, len, p[0x05], end), end);
    }
}

// ── Type 16：物理内存阵列 ──
void parse_type16(const uint8_t* p, uint8_t len, platform_facts_t* f)
{
    if (len < 0x0B) return;
    f->dram_ecc_type   = p[0x06];                 // Error Correction Type
    f->dram_slot_count = rd16(p + 0x0B);          // Number of Devices
    const uint32_t cap_kb = rd32(p + 0x07);       // Maximum Capacity（KB）
    if (cap_kb == 0x80000000u && len >= 0x0F) {   // 哨兵：看 Extended（字节）
        f->dram_max_capacity_kb = rd64(p + 0x0D) >> 10;
    } else {
        f->dram_max_capacity_kb = cap_kb;
    }
}

// ── Type 17：单条模组 ──
void parse_type17(const uint8_t* p, uint8_t len, const uint8_t* end, platform_facts_t* f,
                  uint32_t slot)
{
    dram_module_t* m = &f->dram_module[slot];
    for (uint32_t i = 0; i < sizeof(dram_module_t); ++i)
        reinterpret_cast<uint8_t*>(m)[i] = 0;

    m->data_width  = rd16(p + 0x0A);
    m->total_width = rd16(p + 0x08);
    m->form_factor = p[0x0E];
    m->type        = p[0x12];

    copy_str(m->locator, sizeof(m->locator), str_at(p, len, p[0x10], end), end);
    copy_str(m->bank,    sizeof(m->bank),    str_at(p, len, p[0x11], end), end);

    if (len >= 0x1B) {
        copy_str(m->manufacturer, sizeof(m->manufacturer),
                 str_at(p, len, p[0x17], end), end);
        copy_str(m->serial, sizeof(m->serial), str_at(p, len, p[0x18], end), end);
        copy_str(m->part_number, sizeof(m->part_number),
                 str_at(p, len, p[0x1A], end), end);
    }
    if (len >= 0x17) m->speed_mts = rd16(p + 0x15);
    if (len >= 0x1C) m->rank      = (uint8_t)(p[0x1B] & 0x0F);   // Attributes bits3:0
    if (len >= 0x22) m->configured_mts = rd16(p + 0x20);
    if (len >= 0x28) m->voltage_mv     = rd16(p + 0x26);

    // Size 的三个哨兵：0 = 空槽；0xFFFF = 未知；0x7FFF = 看 Extended Size。
    // 另：bit15 = 1 表示单位是 KB（其余按 MB）。
    const uint16_t raw = rd16(p + 0x0C);
    if (raw == 0) {
        m->flags = 0;                              // 空槽
        return;
    }
    m->flags = DRAM_MODULE_FLAG_PRESENT;
    if (raw == 0x7FFF && len >= 0x20) {
        m->size_mb = rd32(p + 0x1C) & 0x7FFFFFFFu; // Extended Size（MB）
        m->flags  |= DRAM_MODULE_FLAG_EXT_SIZE;
    } else if (raw == 0xFFFF) {
        m->size_mb = 0;                            // 未知
    } else if ((raw & 0x8000u) != 0) {
        m->size_mb = (uint32_t)(raw & 0x7FFFu) / 1024u;   // KiB → MiB
    } else {
        m->size_mb = raw;
    }
}

// ── 结构表遍历 ──
void parse_structures(const uint8_t* t, const uint8_t* tend, platform_facts_t* f,
                      uint8_t* flags)
{
    uint32_t slot = 0;
    bool     done = false;
    for (const uint8_t* p = t; p + 4 <= tend;) {
        const uint8_t type = p[0];
        const uint8_t len  = p[1];
        if (len < 4 || p + len > tend) break;          // 头坏了：停止，不猜

        // 字符串集：紧跟 formatted area，以双 NUL 结束；扫描必须有界
        const uint8_t* q = p + len;
        while (q + 1 < tend && !(q[0] == 0 && q[1] == 0)) ++q;
        const uint8_t* next = (q + 1 < tend) ? (q + 2) : tend;

        switch (type) {
            case 0:  parse_type0(p, len, tend, f, flags); break;
            case 1:  parse_type1(p, len, tend, f);        break;
            case 2:  parse_type2(p, len, tend, f);        break;
            case 16: parse_type16(p, len, f);             break;
            case 17:
                if (slot < DRAM_MODULE_COUNT) {
                    parse_type17(p, len, tend, f, slot);
                    ++slot;
                } else {
                    *flags |= SMBIOS_FLAG_MODULES_TRUNCATED;
                }
                break;
            case 127:                                      // End-of-Table
                done = true;
                break;
            default: break;
        }
        if (done) break;
        p = next;
    }
    f->dram_module_count = (uint8_t)slot;
}

// 定位入口点。3.x 优先：它的表地址是 64 位，表落在 4 GB 以上也读得到。
// 两个 GUID 各自独立校验，任一个通过即用。
bool locate_entry(const BootInfoHeader_v2* header, uint64_t* table_pa, uint64_t* table_len,
                  uint8_t* major, uint8_t* minor, uint8_t* docrev, uint8_t* flags)
{
    const uint64_t dram_top = header ? header->dram_top : 0;
    uint64_t eps_pa = 0;

    // ── SMBIOS 3.x：_SM3_，EPS 长 0x18 ──
    if (cfg_lookup(header, SMBIOS3_TABLE_GUID, &eps_pa) &&
        pa_ok(eps_pa, 0x18, dram_top)) {
        const uint8_t* ep = reinterpret_cast<const uint8_t*>((uintptr_t)PHYACC_VA(eps_pa));
        if (ep[0] == '_' && ep[1] == 'S' && ep[2] == 'M' && ep[3] == '3' && ep[4] == '_') {
            const uint8_t len = ep[0x06];
            if (len >= 0x18 && eps_checksum_ok(ep, len)) {
                *major    = ep[0x07];
                *minor    = ep[0x08];
                *docrev   = ep[0x09];
                *table_len = rd32(ep + 0x0C);    // Structure table maximum size
                *table_pa  = rd64(ep + 0x10);    // Structure table address
                *flags |= SMBIOS_FLAG_EPS_FOUND | SMBIOS_FLAG_CHECKSUM_OK;
                return *table_pa != 0 && *table_len != 0;
            }
        }
    }

    // ── SMBIOS 2.1+：_SM_，EPS 长 0x1F（个别 2.1 固件写 0x1E，按读到长度算校验和）──
    eps_pa = 0;
    if (cfg_lookup(header, SMBIOS_TABLE_GUID, &eps_pa) &&
        pa_ok(eps_pa, 0x1F, dram_top)) {
        const uint8_t* ep = reinterpret_cast<const uint8_t*>((uintptr_t)PHYACC_VA(eps_pa));
        if (ep[0] == '_' && ep[1] == 'S' && ep[2] == 'M' && ep[3] == '_') {
            const uint8_t len = ep[0x05];
            if (len >= 0x1F && eps_checksum_ok(ep, len)) {
                *major    = ep[0x06];
                *minor    = ep[0x07];
                *docrev   = 0;
                *table_len = rd16(ep + 0x16);    // Structure Table Length
                *table_pa  = rd32(ep + 0x18);    // Structure Table Address（32 位）
                *flags |= SMBIOS_FLAG_EPS_FOUND | SMBIOS_FLAG_CHECKSUM_OK;
                return *table_pa != 0 && *table_len != 0;
            }
        }
    }
    return false;
}

void register_facts()
{
    uint32_t bad = 0;
    auto add = [&bad](const char* name, void* data) {
        if (!asset_reg_add(name, data)) ++bad;
    };

    add(asset_names::machine_fw_vendor,  s_facts.machine_fw_vendor);
    add(asset_names::machine_fw_version, s_facts.machine_fw_version);
    add(asset_names::machine_fw_date,    s_facts.machine_fw_date);
    add(asset_names::machine_vendor,     s_facts.machine_vendor);
    add(asset_names::machine_model,      s_facts.machine_model);
    add(asset_names::machine_version,    s_facts.machine_version);
    add(asset_names::machine_sku,        s_facts.machine_sku);
    add(asset_names::machine_serial,     s_facts.machine_serial);
    add(asset_names::machine_uuid,       s_facts.machine_uuid);
    add(asset_names::board_vendor,       s_facts.board_vendor);
    add(asset_names::board_model,        s_facts.board_model);
    add(asset_names::smbios_version,     &s_smbios_version);
    add(asset_names::smbios_flags,       &s_smbios_flags);
    add(asset_names::dram_ecc_type,      &s_facts.dram_ecc_type);
    add(asset_names::dram_max_capacity,  &s_facts.dram_max_capacity_kb);
    add(asset_names::dram_slot_count,    &s_facts.dram_slot_count);
    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i)
        add(asset_names::dram_module[i], &s_facts.dram_module[i]);

    if (bad != 0)
        init_printk("smbios: %u 条平台事实资产登记失败（同名冲突？）", (unsigned)bad);
}

}  // namespace

bool smbios_facts_publish(const BootInfoHeader_v2* header)
{
    uint8_t  flags = 0;
    uint64_t table_pa = 0, table_len = 0;
    uint8_t  major = 0, minor = 0, docrev = 0;

    bool ok = locate_entry(header, &table_pa, &table_len, &major, &minor, &docrev, &flags);

    if (ok) {
        const uint64_t dram_top = header ? header->dram_top : 0;
        if (!pa_ok(table_pa, table_len, dram_top)) {
            flags |= SMBIOS_FLAG_TABLE_OUT_OF_WINDOW;
            ok = false;
        } else {
            parse_structures(reinterpret_cast<const uint8_t*>((uintptr_t)PHYACC_VA(table_pa)),
                             reinterpret_cast<const uint8_t*>(
                                 (uintptr_t)PHYACC_VA(table_pa + table_len)),
                             &s_facts, &flags);
        }
    }

    s_smbios_version = ((uint64_t)major << 16) | ((uint64_t)minor << 8) | (uint64_t)docrev;
    s_smbios_flags   = flags;

    // 无论成败都登记：空内容 + flags 才能区分"没有"和"没读到"
    register_facts();

    // 启动盐：SMBIOS 事实刚冻结，就地生成并登记（Phase 4 随包交接给 kernel，
    // 同时写进 panic_bbs；三端共用同一串文本）。放在这里而不是 init_init.cpp，
    // 是因为种子（uuid/serial/model）就在本文件手上，无需二次取资产。
    boot_salt_publish(&s_facts);

    init_printk("smbios: ver=%u.%u.%u flags=0x%x table=%p len=%lu modules=%u",
                (unsigned)major, (unsigned)minor, (unsigned)docrev,
                (unsigned)flags, (void*)table_pa, (unsigned long)table_len,
                (unsigned)s_facts.dram_module_count);
    if (ok) {
        init_printk("smbios: fw=\"%s\" ver=\"%s\" system=\"%s\"/\"%s\" board=\"%s\"",
                    s_facts.machine_fw_vendor, s_facts.machine_fw_version,
                    s_facts.machine_vendor, s_facts.machine_model,
                    s_facts.board_model);
    }
    return ok;
}
