/**
 * platform_facts.cpp — kernel.elf 侧：认领 init 打捞的固件平台事实并打印
 *
 * 数据来源只有一处：资产表里的 24 条 SMBIOS 快照（init 在 Phase 1a 登记）。
 * 本模块不碰 SMBIOS 表、不碰 EFI 配置表——那些内存早在 init 的 Phase 1b 就被
 * 回收了，kernel 世界里它们已经不存在。
 *
 * 打印是**硬编码的无条件行为**：机器身份/内存形态是任何时候都该在日志里的
 * 事实，不设配置开关，也不受 panic.mvp 等测试分支影响（调用点在它们之前）。
 */
#include "boot/platform_facts.h"

#include "abi/asset_names.h"
#include "boot/asset_table.h"
#include "log/init_printk.h"   // init_printk（继承环 + 文本后端）

namespace {

platform_facts_cache_t g_cache;

// boot 盐与平台事实同一批认领：资产表 boot 后即拆，必须在 .bss 留一份。
boot_salt_t g_boot_salt;
bool        g_boot_salt_ok = false;

// ── 认领一条 blob：尺寸不符则放弃（保持零值），无论成败都 deal ──
void take_blob(const char* name, void* dst, uint32_t bytes)
{
    if (g_asset_table == nullptr) return;
    const asset_table_entry* e = g_asset_table->read(name);
    if (e == nullptr) return;

    if (e->data != nullptr && e->desc_size == (uint16_t)bytes) {
        const uint8_t* s = reinterpret_cast<const uint8_t*>(e->data);
        uint8_t*       d = reinterpret_cast<uint8_t*>(dst);
        for (uint32_t i = 0; i < bytes; ++i) d[i] = s[i];
    }
    g_asset_table->deal(name);
}

void take_u64(const char* name, uint64_t* dst)
{
    if (g_asset_table == nullptr) return;
    const asset_table_entry* e = g_asset_table->read(name);
    if (e == nullptr) return;

    if (e->data != nullptr && e->desc_size == sizeof(uint64_t))
        *dst = *reinterpret_cast<const uint64_t*>(e->data);
    g_asset_table->deal(name);
}

// ── 枚举名解码：唯一实现在 abi/platform_facts.h（init / kernel 共用一张表）──
void take_all()
{
    platform_facts_t* f = &g_cache.facts;

    take_blob(asset_names::machine_fw_vendor,  f->machine_fw_vendor,  MACHINE_FW_VENDOR_MAX);
    take_blob(asset_names::machine_fw_version, f->machine_fw_version, MACHINE_FW_VERSION_MAX);
    take_blob(asset_names::machine_fw_date,    f->machine_fw_date,    MACHINE_FW_DATE_MAX);
    take_blob(asset_names::machine_vendor,     f->machine_vendor,     MACHINE_VENDOR_MAX);
    take_blob(asset_names::machine_model,      f->machine_model,      MACHINE_MODEL_MAX);
    take_blob(asset_names::machine_version,    f->machine_version,    MACHINE_VERSION_MAX);
    take_blob(asset_names::machine_sku,        f->machine_sku,        MACHINE_SKU_MAX);
    take_blob(asset_names::machine_serial,     f->machine_serial,     MACHINE_SERIAL_MAX);
    take_blob(asset_names::machine_uuid,       f->machine_uuid,       MACHINE_UUID_LEN);
    take_blob(asset_names::board_vendor,       f->board_vendor,       BOARD_VENDOR_MAX);
    take_blob(asset_names::board_model,        f->board_model,        BOARD_MODEL_MAX);

    take_u64(asset_names::smbios_version,    &g_cache.smbios_version);
    take_u64(asset_names::smbios_flags,      &g_cache.smbios_flags);
    take_u64(asset_names::dram_ecc_type,     &f->dram_ecc_type);
    take_u64(asset_names::dram_max_capacity, &f->dram_max_capacity_kb);
    take_u64(asset_names::dram_slot_count,   &f->dram_slot_count);

    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i) {
        take_blob(asset_names::dram_module[i], &f->dram_module[i], DRAM_MODULE_BYTES);
        if ((f->dram_module[i].flags & DRAM_MODULE_FLAG_PRESENT) != 0)
            f->dram_module_count = (uint8_t)(i + 1);
    }

    take_blob(asset_names::boot_salt, &g_boot_salt, (uint32_t)sizeof(boot_salt_t));
    g_boot_salt_ok = boot_salt_is_usable(&g_boot_salt);
}

void print_all()
{
    const platform_facts_t* f = &g_cache.facts;

    if ((g_cache.smbios_flags & SMBIOS_FLAG_EPS_FOUND) == 0) {
        init_printk("[platform] smbios absent (flags=0x%lx) — no firmware facts",
                    (unsigned long)g_cache.smbios_flags);
        return;
    }

    const uint64_t v = g_cache.smbios_version;
    init_printk("[platform] smbios=%lu.%lu.%lu flags=0x%lx",
                (unsigned long)((v >> 16) & 0xFFu),
                (unsigned long)((v >> 8) & 0xFFu),
                (unsigned long)(v & 0xFFu),
                (unsigned long)g_cache.smbios_flags);

    init_printk("[platform] fw  vendor=\"%s\" ver=\"%s\" date=\"%s\"",
                f->machine_fw_vendor, f->machine_fw_version, f->machine_fw_date);
    init_printk("[platform] sys vendor=\"%s\" model=\"%s\" ver=\"%s\"",
                f->machine_vendor, f->machine_model, f->machine_version);
    init_printk("[platform] sys sku=\"%s\" sn=\"%s\"", f->machine_sku, f->machine_serial);

    const uint8_t* u = f->machine_uuid;
    init_printk("[platform] uuid=%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x"
                "-%02x%02x%02x%02x%02x%02x",
                (unsigned)u[3], (unsigned)u[2], (unsigned)u[1], (unsigned)u[0],
                (unsigned)u[5], (unsigned)u[4], (unsigned)u[7], (unsigned)u[6],
                (unsigned)u[8], (unsigned)u[9], (unsigned)u[10], (unsigned)u[11],
                (unsigned)u[12], (unsigned)u[13], (unsigned)u[14], (unsigned)u[15]);

    init_printk("[platform] board vendor=\"%s\" model=\"%s\"",
                f->board_vendor, f->board_model);

    init_printk("[platform] dram ecc=%s max=%luKB slots=%lu modules=%u%s",
                platform_ecc_type_name(f->dram_ecc_type),
                (unsigned long)f->dram_max_capacity_kb,
                (unsigned long)f->dram_slot_count,
                (unsigned)f->dram_module_count,
                ((g_cache.smbios_flags & SMBIOS_FLAG_MODULES_TRUNCATED) != 0) ? " (truncated)" : "");

    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i) {
        const dram_module_t* m = &f->dram_module[i];
        if ((m->flags & DRAM_MODULE_FLAG_PRESENT) == 0) continue;

        init_printk("[platform] dimm%lu %s %s %luMB %lu/%luMT/s %lux%lu rank=%lu"
                    " \"%s\" sn=\"%s\" loc=\"%s\"",
                    (unsigned long)i,
                    platform_form_factor_name(m->form_factor), platform_mem_type_name(m->type),
                    (unsigned long)m->size_mb,
                    (unsigned long)m->speed_mts, (unsigned long)m->configured_mts,
                    (unsigned long)m->data_width, (unsigned long)m->total_width,
                    (unsigned long)m->rank,
                    m->part_number, m->serial, m->locator);
    }
}

}  // namespace

const platform_facts_cache_t* platform_facts()
{
    return &g_cache;
}

const boot_salt_t* boot_salt_kernel()
{
    return g_boot_salt_ok ? &g_boot_salt : nullptr;
}

void platform_facts_report()
{
    if (g_cache.ready == 0) {
        take_all();
        g_cache.ready = 1;
    }
    print_all();
}
