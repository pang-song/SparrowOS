/**
 * rowhammer_attack.cpp — Row Hammer 实体机攻击（init 侧）· 业务入口
 *
 * 本回合做两件事
 * --------------
 *   ① 把资产表里的身份事实打印出来（证据）；
 *   ② **验明正身**：拿硬编码的期望指纹逐字段比对，全过才放行后续实验逻辑。
 *   不读 MCHBAR、不碰 EFI 配置表、不改任何资产 —— SMBIOS 表早在 Phase 1a 就被
 *   smbios_scan 解析成 24 条资产了，这里若再去摸 EFI 内存，等于把"事实只有
 *   一个来源"的纪律破掉（而且那块内存 Phase 1b 已回收）。
 *
 * 为什么闸门必须硬编码、且没有逃生口
 * --------------------------------
 *   行锤结论只对"这一台机器的这一套内存拓扑"成立。指纹一旦可配，实验就能在
 *   不知不觉中跑在别的机器上，产出的数就成了无法追溯的噪声。所以期望值写死在
 *   本文件，改动只能靠 commit 留痕（换机器 / 换内存），不提供 force / unsafe
 *   开关。闸门不通过不 init_fatal：这台机器不打实验而已，不需要开不了机。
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


// ════════════════════════════════════════════════════════════════
// 期望指纹 —— 硬编码，唯一来源：2026-10-31 真机实测
//   /mnt/huge_data/init_log_335b1f5619dff719.txt（LENOVO 21LE）
//
// 改这里的任何一条都必须单独 commit 写明理由（换机器 / 换内存 / 换 BIOS），
// 不提供 --force、不读 boot.cfg、没有 unsafe 旁路。闸门不通过就是不打实验。
//
// 为什么这些字段在闸门里：
//   · 机器身份（厂商/机型/版本/序列号/UUID/主板型号 + BIOS 厂商/版本）——
//     把"这一台"钉死，实验数据才能追溯；
//   · DRAM 拓扑（ECC 类型 / 条数 / 每条的插槽名、厂商、型号、容量、频率、
//     位宽、rank、类型、板型）—— 行锤结论直接依赖它，换一条同型号的内存都
//     可能换 die，必须重新测。
//
// 只在日志里报告、不进闸门的字段：BIOS 日期、SKU、Type 16 最大容量/槽位数
// （厂商常填 0xFFFE 之类的哨兵）、单条内存的序列号、电压 —— 这些不影响拓扑，
// 变了也不该拦住实验。
// ════════════════════════════════════════════════════════════════
namespace expect {

constexpr const char* FW_VENDOR    = "LENOVO";
constexpr const char* FW_VERSION   = "NJCN62WW";
constexpr const char* SYS_VENDOR   = "LENOVO";
constexpr const char* SYS_MODEL    = "21LE";
constexpr const char* SYS_VERSION  = "ThinkBook 16 G6+ IMH";
constexpr const char* SYS_SERIAL   = "MP2GF9Q4";
constexpr const char* UUID_STR     = "83138ae5-038c-11ef-a4f6-40c2ba4ccb64";
constexpr const char* BOARD_VENDOR = "LENOVO";
constexpr const char* BOARD_MODEL  = "LNVNB161216";

constexpr uint64_t ECC_NONE   = 3;   // SMBIOS Type 16 Error Correction Type: 3 = None
constexpr uint32_t DIMM_COUNT = 2;

struct dimm_expect {
    const char* locator;
    const char* manufacturer;
    const char* part_number;
    uint32_t    size_mb;
    uint16_t    speed_mts;
    uint16_t    configured_mts;
    uint16_t    data_width;
    uint16_t    total_width;
    uint8_t     rank;
    uint8_t     type;
    uint8_t     form_factor;
};

// 槽位序 = asset_names::dram_module[] 的登记序
constexpr dimm_expect DIMM[DIMM_COUNT] = {
    { "Controller0-ChannelA-DIMM0", "SK Hynix", "HMCG78AGBSA095N",
      16384, 5600, 5600, 64, 64, 1, 0x22, 0x0D },
    { "Controller1-ChannelA-DIMM0", "SK Hynix", "HMCG78AGBSA095N",
      16384, 5600, 5600, 64, 64, 1, 0x22, 0x0D },
};

}  // namespace expect

// ── 闸门记账 ──
struct gate_t {
    uint32_t pass;
    uint32_t fail;
};

bool text_eq(const char* a, const char* b)
{
    while (*a != '\0' && *a == *b) { ++a; ++b; }
    return *a == '\0' && *b == '\0';
}

// SMBIOS 的字符串字段是**空格填充的定长槽位**（实测 part_number 尾巴带 5 个空格），
// 比对前先剪掉尾部空白，否则"同一条内存"会因为补位长度不同被误判。
void trim_right(char* s)
{
    uint32_t n = 0;
    while (s[n] != '\0') ++n;
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
}

void gate_text(const char* what, const char* asset, uint32_t bytes,
               const char* want, gate_t& g)
{
    char got[96];
    const blob_view v = peek_blob(asset, bytes);
    if (v.state != hit_t::ok) {
        copy_literal(got, sizeof(got), "(absent)");
    } else {
        copy_text(got, sizeof(got), v.data, bytes);
        trim_right(got);
    }

    const bool ok = (v.state == hit_t::ok) && text_eq(got, want);
    if (ok) ++g.pass; else ++g.fail;
    init_printk("rowhammer: gate %-10s \"%s\" %s (want \"%s\")",
                what, got, ok ? "PASS" : "FAIL", want);
}

void gate_u64(const char* what, const char* asset, uint64_t want, gate_t& g)
{
    const blob_view v = peek_blob(asset, (uint32_t)sizeof(uint64_t));
    uint64_t got = 0;
    if (v.state == hit_t::ok)
        for (uint32_t i = 0; i < (uint32_t)sizeof(uint64_t); ++i)
            got |= static_cast<uint64_t>(v.data[i]) << (i * 8);

    const bool ok = (v.state == hit_t::ok) && (got == want);
    if (ok) ++g.pass; else ++g.fail;
    init_printk("rowhammer: gate %-10s %lu %s (want %lu)",
                what, (unsigned long)got, ok ? "PASS" : "FAIL", (unsigned long)want);
}

// UUID 按 SMBIOS 线格式（前三组小端）还原成 8-4-4-4-12 后再比字符串：
// 比逐字节比更贴近"人看到的是不是同一台机器"。
void hex2_append(char* out, uint32_t cap, uint32_t& n, uint8_t v)
{
    static const char d[] = "0123456789abcdef";
    if (n + 2 < cap) { out[n++] = d[(v >> 4) & 0xF]; out[n++] = d[v & 0xF]; }
}

void uuid_to_text(const uint8_t* u, char* out, uint32_t cap)
{
    uint32_t n = 0;
    auto dash = [&](uint32_t at) { if (n == at && n + 1 < cap) out[n++] = '-'; };
    hex2_append(out, cap, n, u[3]); hex2_append(out, cap, n, u[2]);
    hex2_append(out, cap, n, u[1]); hex2_append(out, cap, n, u[0]);
    dash(8);
    hex2_append(out, cap, n, u[5]); hex2_append(out, cap, n, u[4]);
    dash(13);
    hex2_append(out, cap, n, u[7]); hex2_append(out, cap, n, u[6]);
    dash(18);
    hex2_append(out, cap, n, u[8]); hex2_append(out, cap, n, u[9]);
    dash(23);
    for (uint32_t i = 10; i < 16; ++i) hex2_append(out, cap, n, u[i]);
    out[n < cap ? n : cap - 1] = '\0';
}

void gate_uuid(gate_t& g)
{
    char got[40];
    const blob_view v = peek_blob(asset_names::machine_uuid, MACHINE_UUID_LEN);
    if (v.state != hit_t::ok) copy_literal(got, sizeof(got), "(absent)");
    else uuid_to_text(v.data, got, sizeof(got));

    const bool ok = (v.state == hit_t::ok) && text_eq(got, expect::UUID_STR);
    if (ok) ++g.pass; else ++g.fail;
    init_printk("rowhammer: gate %-10s %s %s (want %s)",
                "uuid", got, ok ? "PASS" : "FAIL", expect::UUID_STR);
}

// 槽位图：装了条的槽必须正好是 0..DIMM_COUNT-1，多一条少一条都算不符。
void gate_dimm_slots(gate_t& g)
{
    uint32_t present = 0;
    bool all_readable = true;
    for (uint32_t i = 0; i < DRAM_MODULE_COUNT; ++i) {
        const blob_view v = peek_blob(asset_names::dram_module[i], DRAM_MODULE_BYTES);
        if (v.state != hit_t::ok) { all_readable = false; continue; }
        dram_module_t m;
        copy_module(&m, v.data);
        if ((m.flags & DRAM_MODULE_FLAG_PRESENT) != 0) present = present | (1u << i);
    }
    const uint32_t want = (1u << expect::DIMM_COUNT) - 1u;
    const bool ok = all_readable && (present == want);
    if (ok) ++g.pass; else ++g.fail;
    init_printk("rowhammer: gate %-10s slots=0x%x %s (want 0x%x)",
                "dimm_slots", (unsigned)present, ok ? "PASS" : "FAIL", (unsigned)want);
}

// 单条模组：先逐字段打印不符项（只在失败时出声），再给一行汇总。
void gate_dimm(uint32_t idx, const expect::dimm_expect& e, gate_t& g)
{
    const blob_view v = peek_blob(asset_names::dram_module[idx], DRAM_MODULE_BYTES);
    if (v.state != hit_t::ok) {
        ++g.fail;
        init_printk("rowhammer: gate dimm%lu      (absent) FAIL", (unsigned long)idx);
        return;
    }

    dram_module_t m;
    copy_module(&m, v.data);

    char loc [sizeof(m.locator)      + 1];
    char mfr [sizeof(m.manufacturer) + 1];
    char part[sizeof(m.part_number)  + 1];
    copy_text(loc,  sizeof(m.locator),      reinterpret_cast<const uint8_t*>(m.locator),      sizeof(m.locator));
    copy_text(mfr,  sizeof(m.manufacturer), reinterpret_cast<const uint8_t*>(m.manufacturer), sizeof(m.manufacturer));
    copy_text(part, sizeof(m.part_number),  reinterpret_cast<const uint8_t*>(m.part_number),  sizeof(m.part_number));
    trim_right(mfr);
    trim_right(part);

    bool ok = true;
    auto str_field = [&](const char* nm, const char* got, const char* want) {
        if (text_eq(got, want)) return true;
        init_printk("rowhammer: gate   dimm%lu.%s \"%s\" != \"%s\"",
                    (unsigned long)idx, nm, got, want);
        return false;
    };
    // 注意 && 的求值顺序：左边（判定函数）先求值 → 失败时一定打印，
    // 再与已有结果相与（不能写成 ok && str_field(...)，短路会吞掉打印）。
    ok = str_field("locator", loc, e.locator) && ok;
    ok = str_field("manufacturer", mfr, e.manufacturer) && ok;
    ok = str_field("part_number", part, e.part_number) && ok;

    auto num_field = [&](const char* nm, uint64_t got, uint64_t want) {
        if (got == want) return true;
        init_printk("rowhammer: gate   dimm%lu.%s %lu != %lu",
                    (unsigned long)idx, nm, (unsigned long)got, (unsigned long)want);
        return false;
    };
    ok = num_field("size_mb", m.size_mb, e.size_mb) && ok;
    ok = num_field("speed", m.speed_mts, e.speed_mts) && ok;
    ok = num_field("configured", m.configured_mts, e.configured_mts) && ok;
    ok = num_field("data_width", m.data_width, e.data_width) && ok;
    ok = num_field("total_width", m.total_width, e.total_width) && ok;
    ok = num_field("rank", m.rank, e.rank) && ok;
    ok = num_field("type", m.type, e.type) && ok;
    ok = num_field("form_factor", m.form_factor, e.form_factor) && ok;

    if (ok) ++g.pass; else ++g.fail;
    init_printk("rowhammer: gate dimm%lu      \"%s\" %s %luMB %lu/%luMT/s %lux%lu "
                "rank=%lu type=%s(0x%x) %s",
                (unsigned long)idx, part,
                ok ? "PASS" : "FAIL",
                (unsigned long)m.size_mb,
                (unsigned long)m.speed_mts, (unsigned long)m.configured_mts,
                (unsigned long)m.data_width, (unsigned long)m.total_width,
                (unsigned long)m.rank,
                platform_mem_type_name(m.type), (unsigned)m.type,
                platform_form_factor_name(m.form_factor));
}

// 全部闸门项跑一遍；返回 true 才允许业务逻辑继续。
bool verify_identity()
{
    gate_t g{};

    gate_text("fw_vendor",  asset_names::machine_fw_vendor,  MACHINE_FW_VENDOR_MAX,  expect::FW_VENDOR,  g);
    gate_text("fw_version", asset_names::machine_fw_version, MACHINE_FW_VERSION_MAX, expect::FW_VERSION, g);
    gate_text("sys_vendor", asset_names::machine_vendor,     MACHINE_VENDOR_MAX,     expect::SYS_VENDOR, g);
    gate_text("sys_model",  asset_names::machine_model,      MACHINE_MODEL_MAX,      expect::SYS_MODEL,  g);
    gate_text("sys_version",asset_names::machine_version,    MACHINE_VERSION_MAX,    expect::SYS_VERSION,g);
    gate_text("sys_serial", asset_names::machine_serial,     MACHINE_SERIAL_MAX,     expect::SYS_SERIAL, g);
    gate_uuid(g);
    gate_text("board_vendor", asset_names::board_vendor,     BOARD_VENDOR_MAX,       expect::BOARD_VENDOR, g);
    gate_text("board_model",  asset_names::board_model,      BOARD_MODEL_MAX,        expect::BOARD_MODEL,  g);

    gate_u64("dram_ecc", asset_names::dram_ecc_type, expect::ECC_NONE, g);
    gate_dimm_slots(g);
    for (uint32_t i = 0; i < expect::DIMM_COUNT; ++i)
        gate_dimm(i, expect::DIMM[i], g);

    const bool ok = (g.fail == 0);
    init_printk("rowhammer: gate summary: %lu PASS / %lu FAIL → %s",
                (unsigned long)g.pass, (unsigned long)g.fail,
                ok ? "VERIFIED" : "REFUSED");
    return ok;
}

}  // namespace

bool rowhammer_attack(mmu_partition& mmio)
{
    (void)mmio;   // R1 起消费；本笔只做签名交接，零行为改动

    init_printk("rowhammer: ==== identity: firmware self-report "
                "(SMBIOS snapshot from init Phase 1a) ====");

    if (g_asset_registry == nullptr) {
        init_printk("rowhammer: identity: 资产树未构造（g_asset_registry=null），"
                    "无身份事实可打印 —— 闸门无从比对，按 REFUSED 处理");
        return false;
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

    // ── 验明正身 ──
    //   期望指纹硬编码在 expect::* 里；任何一项不符都整段跳过，不 init_fatal。
    if (!verify_identity()) {
        init_printk("rowhammer: attack: 身份不符 —— 不是目标机器，"
                    "本次启动不开展任何行锤实验");
        return false;
    }

    // ════════════════════════════════════════════════════════════
    // 业务逻辑入口 —— 只有验明正身才会走到这里
    //   下一回合在此展开：R1 MCHBAR 映射 / MAD_* 与 ACT 计数骨架。
    //   要求：每一条产出都走 init_printk（随 sink 落盘），不新开日志面。
    // ════════════════════════════════════════════════════════════
    init_printk("rowhammer: attack: 验明正身通过，业务逻辑入口（本回合为空）");
    return true;
}
