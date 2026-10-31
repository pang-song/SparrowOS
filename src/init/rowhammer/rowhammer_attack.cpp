/**
 * rowhammer_attack.cpp — Row Hammer 实体机攻击（init 侧）· 业务入口
 *
 * 本回合的边界（刻意收得很窄）
 * ----------------------------
 *   只读资产表、只打印。不读 MCHBAR、不碰 EFI 配置表、不改任何资产、不做判定。
 *   （函数本身是攻击业务入口；验明正身那一步紧接着在这条链上加。）
 *   SMBIOS 表本身早在 Phase 1a 就被 smbios_scan 解析成 24 条资产了，这里若再去
 *   摸 EFI 内存，等于把"事实只有一个来源"的纪律破掉（而且那块内存 Phase 1b 已回收）。
 *
 * 为什么必须是资产系统的消费者而不是直接调 smbios_scan
 * ----------------------------------------------------
 *   资产表是 init 与 kernel 之间唯一的交接面。身份事实既然已经按"一条资产 =
 *   一个语义原子"登记过，消费者就该按名字取用、按名字里携带的尺寸校验 —— 这条
 *   路径在真机上跑通，kernel 侧 platform_facts_report() 的认领才算有据可依。
 *
 * 输出会去哪
 * ----------
 *   调用点在 init_leave_with_log() 的 sink 之前；init_printk 除了落 ring_log，
 *   还会走 UART/GOP。sink 把整条 ring 写进 RavenFS 的 init_log_<salt>.txt，
 *   于是"这台机器是谁"与"这台上做了什么"落在同一份文件里。
 *
 * 缺失语义
 * --------
 *   资产不存在      → 打印 (absent)，计入 absent
 *   资产在但尺寸不符 → 打印 (absent) 并计入 bad_size（生产方/消费方契约漂移）
 *   资产在但内容为空 → 打印 ""（固件确实没填，不是我们没读到）
 *   末尾汇总行给出 ok/absent/bad_size，分母是 24 条身份事实。
 */
#include "init/rowhammer/rowhammer_attack.h"

#include "abi/asset_names.h"
#include "abi/platform_facts.h"
#include "init/init_asset_registry.h"
#include "init/util/printk.h"

namespace {

// 身份事实的条目数：11 条身份字符串 + 5 条标量（smbios_version/flags、
// dram_ecc_type/max_capacity/slot_count）+ 8 条模组槽位 = 24。
// 与 abi/asset_names.h 的 machine_* / board_* / smbios_* / dram_* 段一一对应；
// 汇总行拿它当分母，谁少登记一条立刻看得见。
constexpr uint32_t IDENTITY_ASSET_TOTAL =
    11 + 5 + DRAM_MODULE_COUNT;

enum class hit_t : uint8_t { absent, size_mismatch, ok };

struct tally_t {
    uint32_t ok;
    uint32_t absent;
    uint32_t bad_size;
};

struct blob_view {
    hit_t          state;
    const uint8_t* data;
};

// 按名字查一条 blob 资产，并核对**名字里携带的**尺寸。
// 尺寸的唯一来源是资产名（arg1=blob + arg2=0xNN，经 abi/asset_route.h 路由解析），
// 不是消费方在注释里写的约定：生产方改了尺寸而消费方没跟上时必须报 bad_size，
// 绝不允许照着旧尺寸继续读（那正是越界读别的字段）。
blob_view peek_blob(const char* name, uint32_t want)
{
    const asset_entry_t* e = (g_asset_registry != nullptr)
                                 ? g_asset_registry->read(name)
                                 : nullptr;
    if (e == nullptr || e->data == nullptr) return {hit_t::absent, nullptr};
    if (asset_desc_size(*e) != (uint64_t)want) return {hit_t::size_mismatch, nullptr};
    return {hit_t::ok, static_cast<const uint8_t*>(e->data)};
}

blob_view find_blob(const char* name, uint32_t want, tally_t& t)
{
    const blob_view v = peek_blob(name, want);
    switch (v.state) {
    case hit_t::ok:            ++t.ok;       break;
    case hit_t::absent:        ++t.absent;   break;
    case hit_t::size_mismatch: ++t.bad_size; break;
    }
    return v;
}

// 定长槽位里的字符串 → 本地缓冲，并保证 NUL 结尾。
// 生产方（smbios_scan）写入时已经补过 NUL，这里再兜一次：坏固件不能借 %s
// 把读取带出槽位边界。
void copy_text(char* dst, uint32_t cap, const uint8_t* src, uint32_t bytes)
{
    uint32_t i = 0;
    if (src != nullptr) {
        while (i < cap && i < bytes && src[i] != '\0') {
            dst[i] = static_cast<char>(src[i]);
            ++i;
        }
    }
    dst[i] = '\0';
}

void copy_literal(char* dst, uint32_t cap, const char* s)
{
    copy_text(dst, cap, reinterpret_cast<const uint8_t*>(s), cap);
}

// 取一条字符串资产；缺失/尺寸不符 → "(absent)"（和"空字符串"区分开）
void take_text(const char* name, uint32_t slot_bytes, char* out, uint32_t cap, tally_t& t)
{
    const blob_view v = find_blob(name, slot_bytes, t);
    if (v.state != hit_t::ok) {
        copy_literal(out, cap, "(absent)");
        return;
    }
    copy_text(out, cap, v.data, slot_bytes);
}

// 取一条标量资产（scalar 路由，载荷恒为 uint64）。
// 逐字节拼，避免对资产内存做对齐/别名假设（跨世界重定位后对齐没有保证）。
bool take_u64(const char* name, uint64_t* out, tally_t& t)
{
    const blob_view v = find_blob(name, (uint32_t)sizeof(uint64_t), t);
    if (v.state != hit_t::ok) return false;
    uint64_t x = 0;
    for (uint32_t i = 0; i < (uint32_t)sizeof(uint64_t); ++i)
        x |= static_cast<uint64_t>(v.data[i]) << (i * 8);
    *out = x;
    return true;
}

// smbios_flags 的位名（位定义见 abi/platform_facts.h）。
// 打解码串的意义：让"表找到了但校验没过"和"根本没有表"在同一行里就能分开。
void format_flags(uint64_t flags, char* out, uint32_t cap)
{
    struct bit_name { uint8_t mask; const char* name; };
    static const bit_name kBits[] = {
        { SMBIOS_FLAG_EPS_FOUND,           "eps"   },
        { SMBIOS_FLAG_CHECKSUM_OK,         "sum"   },
        { SMBIOS_FLAG_VM_SELF_REPORTED,    "vm"    },
        { SMBIOS_FLAG_MODULES_TRUNCATED,   "trunc" },
        { SMBIOS_FLAG_TABLE_OUT_OF_WINDOW, "oow"   },
    };

    uint32_t n = 0;
    auto put = [&](char c) { if (n + 1 < cap) out[n++] = c; };

    for (uint32_t i = 0; i < (uint32_t)(sizeof(kBits) / sizeof(kBits[0])); ++i) {
        if ((flags & kBits[i].mask) == 0) continue;
        if (n != 0) put('|');
        for (const char* p = kBits[i].name; *p != '\0'; ++p) put(*p);
    }
    if (n == 0) put('-');
    out[n] = '\0';
}

// 模组记录整体搬进本地：资产内存只保证是字节流，不保证对齐。
void copy_module(dram_module_t* dst, const uint8_t* src)
{
    uint8_t* d = reinterpret_cast<uint8_t*>(dst);
    for (uint32_t i = 0; i < DRAM_MODULE_BYTES; ++i) d[i] = src[i];
}

void report_firmware(tally_t& t)
{
    char vendor [MACHINE_FW_VENDOR_MAX  + 1];
    char version[MACHINE_FW_VERSION_MAX + 1];
    char date   [MACHINE_FW_DATE_MAX    + 1];

    take_text(asset_names::machine_fw_vendor,  MACHINE_FW_VENDOR_MAX,
              vendor,  MACHINE_FW_VENDOR_MAX,  t);
    take_text(asset_names::machine_fw_version, MACHINE_FW_VERSION_MAX,
              version, MACHINE_FW_VERSION_MAX, t);
    take_text(asset_names::machine_fw_date,    MACHINE_FW_DATE_MAX,
              date,    MACHINE_FW_DATE_MAX,    t);

    init_printk("rowhammer: fw    vendor=\"%s\" version=\"%s\" date=\"%s\"",
                vendor, version, date);
}

void report_system(tally_t& t)
{
    char vendor [MACHINE_VENDOR_MAX  + 1];
    char model  [MACHINE_MODEL_MAX   + 1];
    char version[MACHINE_VERSION_MAX + 1];
    char sku    [MACHINE_SKU_MAX     + 1];
    char serial [MACHINE_SERIAL_MAX  + 1];

    take_text(asset_names::machine_vendor,  MACHINE_VENDOR_MAX,
              vendor,  MACHINE_VENDOR_MAX,  t);
    take_text(asset_names::machine_model,   MACHINE_MODEL_MAX,
              model,   MACHINE_MODEL_MAX,   t);
    take_text(asset_names::machine_version, MACHINE_VERSION_MAX,
              version, MACHINE_VERSION_MAX, t);
    take_text(asset_names::machine_sku,     MACHINE_SKU_MAX,
              sku,     MACHINE_SKU_MAX,     t);
    take_text(asset_names::machine_serial,  MACHINE_SERIAL_MAX,
              serial,  MACHINE_SERIAL_MAX,  t);

    init_printk("rowhammer: sys   vendor=\"%s\" model=\"%s\" version=\"%s\"",
                vendor, model, version);
    init_printk("rowhammer: sys   sku=\"%s\" serial=\"%s\"", sku, serial);

    // UUID：SMBIOS 线格式是混合端序（前三组小端），按 8-4-4-4-12 惯例还原。
    const blob_view u = find_blob(asset_names::machine_uuid, MACHINE_UUID_LEN, t);
    if (u.state != hit_t::ok) {
        init_printk("rowhammer: sys   uuid=(absent)");
        return;
    }
    init_printk("rowhammer: sys   uuid=%02x%02x%02x%02x-%02x%02x-%02x%02x-"
                "%02x%02x-%02x%02x%02x%02x%02x%02x",
                (unsigned)u.data[3],  (unsigned)u.data[2],
                (unsigned)u.data[1],  (unsigned)u.data[0],
                (unsigned)u.data[5],  (unsigned)u.data[4],
                (unsigned)u.data[7],  (unsigned)u.data[6],
                (unsigned)u.data[8],  (unsigned)u.data[9],
                (unsigned)u.data[10], (unsigned)u.data[11],
                (unsigned)u.data[12], (unsigned)u.data[13],
                (unsigned)u.data[14], (unsigned)u.data[15]);
}

void report_board(tally_t& t)
{
    char vendor[BOARD_VENDOR_MAX + 1];
    char model [BOARD_MODEL_MAX  + 1];

    take_text(asset_names::board_vendor, BOARD_VENDOR_MAX,
              vendor, BOARD_VENDOR_MAX, t);
    take_text(asset_names::board_model,  BOARD_MODEL_MAX,
              model,  BOARD_MODEL_MAX,  t);

    init_printk("rowhammer: board vendor=\"%s\" model=\"%s\"", vendor, model);
}

void report_dram(tally_t& t)
{
    uint64_t ecc = 0, max_kb = 0, slots = 0;
    take_u64(asset_names::dram_ecc_type,     &ecc,    t);
    take_u64(asset_names::dram_max_capacity, &max_kb, t);
    take_u64(asset_names::dram_slot_count,   &slots,  t);

    // 第一遍：只数"装了条的槽位"，用于和 kernel 侧同一个口径的 dimms=N。
    uint8_t present_mask = 0;
    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i) {
        const blob_view v = find_blob(asset_names::dram_module[i], DRAM_MODULE_BYTES, t);
        if (v.state != hit_t::ok) continue;
        dram_module_t m;
        copy_module(&m, v.data);
        if ((m.flags & DRAM_MODULE_FLAG_PRESENT) != 0)
            present_mask = (uint8_t)(present_mask | (1u << i));
    }
    uint32_t present = 0;
    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i)
        if ((present_mask & (1u << i)) != 0) ++present;

    init_printk("rowhammer: dram  ecc=%s max=%luKB slots=%lu dimms=%lu",
                platform_ecc_type_name(ecc),
                (unsigned long)max_kb, (unsigned long)slots, (unsigned long)present);

    // 第二遍：逐条打印实际装了的模组（空槽不打印，靠上面的 dimms=N 体现）。
    // 这一遍不再计入 tally —— 同一条资产不能被数两次。
    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i) {
        if ((present_mask & (1u << i)) == 0) continue;
        const blob_view v = peek_blob(asset_names::dram_module[i], DRAM_MODULE_BYTES);
        if (v.state != hit_t::ok) continue;

        dram_module_t m;
        copy_module(&m, v.data);
        const uint32_t n = i;   // 槽位序 = 资产登记序（asset_names::dram_module[]）

        // 字符串逐个搬进本地定长缓冲再打印：%.*s 仍会先 strlen 到 NUL，
        // 遇到没有 NUL 的坏记录会越过槽位；copy_text 是有界截断。
        char loc [sizeof(m.locator)      + 1];
        char bank[sizeof(m.bank)         + 1];
        char mfr [sizeof(m.manufacturer) + 1];
        char part[sizeof(m.part_number)  + 1];
        char sn  [sizeof(m.serial)       + 1];
        copy_text(loc,  sizeof(m.locator),      reinterpret_cast<const uint8_t*>(m.locator),      sizeof(m.locator));
        copy_text(bank, sizeof(m.bank),         reinterpret_cast<const uint8_t*>(m.bank),         sizeof(m.bank));
        copy_text(mfr,  sizeof(m.manufacturer), reinterpret_cast<const uint8_t*>(m.manufacturer), sizeof(m.manufacturer));
        copy_text(part, sizeof(m.part_number),  reinterpret_cast<const uint8_t*>(m.part_number),  sizeof(m.part_number));
        copy_text(sn,   sizeof(m.serial),       reinterpret_cast<const uint8_t*>(m.serial),       sizeof(m.serial));

        init_printk("rowhammer: dimm%lu loc=\"%s\" bank=\"%s\" mfr=\"%s\" "
                    "part=\"%s\" sn=\"%s\"",
                    (unsigned long)n, loc, bank, mfr, part, sn);

        init_printk("rowhammer: dimm%lu %luMB %lu/%luMT/s %lux%lu rank=%lu "
                    "type=%s(0x%x) form=%s(0x%x) %lumV%s",
                    (unsigned long)n,
                    (unsigned long)m.size_mb,
                    (unsigned long)m.speed_mts,
                    (unsigned long)m.configured_mts,
                    (unsigned long)m.data_width,
                    (unsigned long)m.total_width,
                    (unsigned long)m.rank,
                    platform_mem_type_name(m.type), (unsigned)m.type,
                    platform_form_factor_name(m.form_factor), (unsigned)m.form_factor,
                    (unsigned long)m.voltage_mv,
                    ((m.flags & DRAM_MODULE_FLAG_EXT_SIZE) != 0) ? " ext-size" : "");
    }
}

}  // namespace

void rowhammer_attack()
{
    init_printk("rowhammer: ==== identity: firmware self-report "
                "(SMBIOS snapshot from init Phase 1a) ====");

    if (g_asset_registry == nullptr) {
        init_printk("rowhammer: identity: 资产树未构造（g_asset_registry=null），"
                    "无身份事实可打印");
        return;
    }

    tally_t t{};

    uint64_t ver = 0, flags = 0;
    const bool has_ver   = take_u64(asset_names::smbios_version, &ver,   t);
    const bool has_flags = take_u64(asset_names::smbios_flags,   &flags, t);

    char fl[64];
    format_flags(flags, fl, sizeof(fl));
    init_printk("rowhammer: smbios ver=%s%lu.%lu.%lu flags=0x%lx [%s]",
                has_ver ? "" : "(absent) ",
                (unsigned long)((ver >> 16) & 0xFFu),
                (unsigned long)((ver >> 8) & 0xFFu),
                (unsigned long)(ver & 0xFFu),
                (unsigned long)flags, fl);

    if (has_flags && (flags & SMBIOS_FLAG_EPS_FOUND) == 0)
        init_printk("rowhammer: identity: 没找到 SMBIOS 入口点 —— 后面各字段只可能是空的");

    report_firmware(t);
    report_system(t);
    report_board(t);
    report_dram(t);

    init_printk("rowhammer: identity: assets ok=%lu/%lu absent=%lu bad_size=%lu",
                (unsigned long)t.ok,
                (unsigned long)IDENTITY_ASSET_TOTAL,
                (unsigned long)t.absent,
                (unsigned long)t.bad_size);
}
