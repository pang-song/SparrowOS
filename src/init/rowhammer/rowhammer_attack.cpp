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
 * 输出会去哪（2026-10-31 修：窗口内不上屏）
 * ----------------------------------------
 *   调用点在 init_leave_with_log() 的 sink 之前。本函数在进场/出场各留一行上屏，
 *   **窗口内部关掉 GOP 文本后端**（screen_quiet_t）：每行 GOP 输出触发一次整屏
 *   MoveUp ≈ 3.9 MB FB 读写 ≈ 90 ms，而 FB 就在 DRAM 里 —— 既是内存噪音也是
 *   时序噪音（详见 screen_quiet_t 的注释）。
 *   记录本身一条不丢：init_printk 照旧落 ring_log，sink 把整条环写成
 *   init_log_<salt>.txt。"屏幕看得见"降级为"事后看得见"，这是刻意付的代价。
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
#include "arch/x86_64/core_hardwares/Meteor_Lake_MC.h"
#include "init/init_asset_registry.h"
#include "init/kernel_mmu.h"            /* mmu_partition / vm_interval（UC 映射） */
#include "init/page_allocator_v2.h"     /* free_ram_explore / pages_set（工作集） */
#include "init/util/bsp_identity.h"     /* bsp_l3_bytes：工作集是否突破 L3 */
#include "init/util/init_time.h"        /* init_tsc_now / fs_per_tick / to_ns */
#include "init/util/printk.h"
#include "memory/memory_base.h"         /* KSPACE_RW_UC_ACCESS */

#include <sys/io.h>                     /* inl/outl：D0:F0 配置空间（与 init_time 同源） */

/* 单调微秒时基（HPET）。契约写在 init/util/hpet_early.h：没有 HPET 时恒 0。
 * 只取声明、不引整套 printk 基础设施 —— init_time.cpp 就是同一写法。
 * 为什么不引 rdtsc：日志里的 ts 列本来就是 now_ts_us，测量与日志同一时基，
 * 跨启动比对时不需要再换算一次；TSC 换算留一份在 init_time 里就够了。 */
extern "C" uint64_t now_ts_us();

namespace {

// ════════════════════════════════════════════════════════════════
// 屏幕静默窗口 —— 本课题里唯一真正"关掉噪音"的开关
//
// 为什么必须关（两条独立的理由，来自真机实测，不是推理）
// ------------------------------------------------------
//   init_printk 的 GOP 后端在屏幕填满后，**每条日志触发一次整屏 MoveUp**
//   （textconsole_GoP::PutChar → InitGop::MoveUp），约 24 行 × 32 px × 1280 px
//   × 4 B ≈ **3.9 MB 的 FB 读改写**。而 iGPU 直接拿 DRAM 当显存，于是每条日志
//   同时制造两种噪音：
//     内存面：3.9 MB 的 DRAM 写突发。FB 与工作集地址不相交，但 eim + 256 B
//             粒度把两者打散到同一批 bank 的不同 row —— 它会翻动我们正要
//             施压的那些 bank。
//     时序面：整屏重绘 ~90 ms（实测 205 行 ≈ 18.4 s 全花在画屏上）。这段时间
//             核心忙在 MMIO 写 WC 映射，拉高功耗/OPP 状态、把 L3 冲干净 ——
//             下一次测量的起步状态因此不可复现。
//
// 代价（必须写明白）
// ----------------
//   这台机器 `uart: 无串口`，屏幕是唯一的活体视图。窗口内静默 ⇒ 若实验卡死，
//   屏幕上只剩进场那一行：知道"死在实验里"，不知道死在第几步。
//   接受这个代价，是因为**结果不依赖屏幕**：init_printk 除了刷屏，还会落
//   ring_log；leave_with_log 的 sink 把整条环写成 init_log_<salt>.txt。
//   换句话说，屏幕只是"实时性"的代价，不是"可见性"的代价。
//
// 折中
// ----
//   窗口边界各留一行（进场 / 出场），窗口内部全部静默。排障时把
//   kRhScreenTrace 改成 true 重编 —— 立刻恢复"每行都上屏"的旧行为。
constexpr bool kRhScreenTrace = false;

struct screen_quiet_t
{
    bool restore_to;   // 进场时读到的现场值（不能直接写回 true：会盖掉 boot.cfg）
    bool active;

    explicit screen_quiet_t(bool quiet)
        : restore_to(init_printk_gop_enabled()), active(quiet)
    {
        if (active) init_printk_set_gop(false);
    }
    ~screen_quiet_t() { release(); }

    // 提前恢复：让函数末尾那几行"结果/失败"重新上屏。
    void release()
    {
        if (!active) return;
        init_printk_set_gop(restore_to);
        active = false;
    }

    screen_quiet_t(const screen_quiet_t&)            = delete;
    screen_quiet_t& operator=(const screen_quiet_t&) = delete;
};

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

// ════════════════════════════════════════════════════════════════
// R1 —— MC 观测底座（MCHBAR；唯一一次写是 telemetry.bit0）
//
// 这一层要回答的问题，按顺序，前一个不成立就不往下走：
//   ① 能不能在 init 世界读到 D0:F0 的配置空间？（MCHBAR 基址的唯一来源）
//   ② 能不能按 UC 把 128 KB MCHBAR 映射进来？（窗口不能用来摸 MMIO，见下）
//   ③ 读出来的解码/时序寄存器，跟 mchbar_dump 的实测值逐位一致吗？
//   ④ PWM_ACT_COUNT 这个仪表是活的吗？（telemtry 位开没开）
//
// 为什么 MCHBAR 不能走 PHYACC_VA
// ------------------------------
//   init 的物理窗口是 [0, dram_top) 的 **DRAM 直映射**。本机 dram_top ≈ 33 GB，
//   而 MCHBAR 在 0xFEDC_0000（4.27 GB）—— 数值上落在窗口内，PHYACC_VA 会算出
//   一个完全合法的 VA，然后以 WB 属性去读一块 MMIO：轻则读到缓存里的陈迹，
//   重则把不可缓存语义当成可缓存用。唯一正确的路子是 P1 按 UC 单独映射。
//
// 为什么闸门要延伸到寄存器
// ------------------------
//   身份闸门（SMBIOS）钉住的是「这台机器 + 这套内存」；但行锤结论真正依赖的是
//   **固件决定的地址解码配置**：eim / decoder_ebh / bg0hash / DIMM 形态 / 时序。
//   BIOS 一升级，这些都可能在内存条一条没换的情况下变掉。所以：
//     · 寄存器值进闸门，与身份闸门同构 —— 不符就整段跳过，不 init_fatal；
//     · 写 MCHBAR **只有一次**：OS_TELEMETRY_CONTROL.bit0（2026-10-31 设计方
//       批准，兜底口径见 telemetry_enable）。除此之外全程只读。
// ════════════════════════════════════════════════════════════════

namespace expect_reg {

// 唯一来源：2026-10-31 真机实测（Tools/dram-probe/mchbar_dump）。
// 改动这里的任何一条都要单独 commit 写明理由（换 BIOS / 换机器 / 换内存）。
//
// ⚠ 2026-10-31 真机日志（init_log_9714a8970c6f244e）证明：
//   这里只能钉**地址解码配置**（MAD_*），时序寄存器是 **OPP 状态**，不是固件配置。
//   证据：同一台机器两次 dump，sref 800→1401、rrd_sg 8→14、trcd 26→45、
//   refm 208→364 —— 四个字段同时按 1.750 缩放，而 1.75 恰好 = 5600/3200。
//   按 tCK 解释（5600 下 357 ps）四次都落在同一个物理值上：
//   500 ns / 5.0 ns / 16.06 ns / 130 ns，旧 dump 在 3200 下也分别是
//   500 / 5.0 / 16.25 / 130 ns —— 是同一个物理配置的两个频率点。
//   所以时序寄存器降级为「记录 + 归一化」，只拦真·配置变化（MAD_*）。
constexpr uint32_t MAD_INTER      = 0x08010001u;   // DDR5 / x32 / 8.0 GB per channel
constexpr uint32_t MAD_INTRA_CH0  = 0x01018100u;   // eim=1 ebh=1 bg0hash=A[8]
constexpr uint32_t MAD_INTRA_CH1  = 0x01018100u;
constexpr uint32_t MAD_DIMM_CH0   = 0x00000010u;   // x8 / 1 rank / 8.0 GB
constexpr uint32_t MAD_DIMM_CH1   = 0x00000010u;

// 2026-10-31 那次 3200 MT/s 状态下的 sref 快照，只用来算 OPP 比值，**不进闸门**。
constexpr uint32_t REF_SREF_3200  = 0x00000320u;

}  // namespace expect_reg

// ── PCI 配置空间：CF8/CFC 对 ──
// 只用来读 D0:F0 的 0x48，不需要 ECAM（那是 NVMe 那条一次性的 MCFG 路径）。
uint32_t pci_cfg_read32(uint32_t bus, uint32_t dev, uint32_t fun, uint32_t off)
{
    const uint32_t addr = 0x80000000u
                        | ((bus & 0xFFu) << 16)
                        | ((dev & 0x1Fu) << 11)
                        | ((fun & 0x7u)  << 8)
                        | (off & 0xFCu);
    outl(addr, 0x0CF8u);
    return (uint32_t)inl(0x0CFCu);
}

// 把 [pa, pa+bytes) 按 UC 映进 P1，返回 VA 基址；失败返回 0。
vaddr_t map_uc(mmu_partition& mmio, uint64_t pa, uint64_t bytes)
{
    if (pa == 0 || (pa & 0xFFFull) != 0 || bytes == 0 || (bytes & 0xFFFull) != 0)
        return 0;

    const vm_interval req = { .vpn    = 0,            // 0 = VA 哨兵：由分区来挑
                              .ppn    = pa >> 12,
                              .npages = bytes >> 12,
                              .access = KSPACE_RW_UC_ACCESS };
    vaddr_t va = 0;
    if (mmio.vbase_alloc_map(req, &va) != 0) return 0;
    return va;
}

const char* ddr_type_name(uint32_t t)
{
    switch (t) {
    case MTL::mc::DDR_TYPE_DDR5:   return "DDR5";
    case MTL::mc::DDR_TYPE_LPDDR5: return "LPDDR5";
    case MTL::mc::DDR_TYPE_LPDDR4: return "LPDDR4";
    default:                       return "?";
    }
}

const char* ch_width_name(uint32_t w)
{
    switch (w) {
    case MTL::mc::CH_WIDTH_x16: return "x16";
    case MTL::mc::CH_WIDTH_x32: return "x32";
    case MTL::mc::CH_WIDTH_x64: return "x64";
    default:                    return "?";
    }
}

// hash_bit_t → 被 XOR 进 BG[n] 的 DRAM 列地址位（A6..A11）；0 = 关闭。
const char* hash_bit_name(uint32_t h)
{
    switch (h) {
    case MTL::mc::HASH_DISABLE: return "off";
    case MTL::mc::HASH_A6:      return "A6";
    case MTL::mc::HASH_A7:      return "A7";
    case MTL::mc::HASH_A8:      return "A8";
    case MTL::mc::HASH_A9:      return "A9";
    case MTL::mc::HASH_A10:     return "A10";
    case MTL::mc::HASH_A11:     return "A11";
    default:                    return "?";
    }
}

// 0.5 GB 为单位的容量 → "%lu.%luGB" 的两个入参（不走浮点：freestanding 没有）。
#define HALF_GB_WHOLE(h) ((unsigned long)((h) / 2u))
#define HALF_GB_FRAC(h)  ((unsigned long)(((h) & 1u) * 5u))

// 单条闸门：相等就只记账，不相等才出声（正常的启动不该被 13 行 PASS 刷屏）。
bool gate_reg(const char* what, uint64_t got, uint64_t want, gate_t& g)
{
    if (got == want) { ++g.pass; return true; }
    ++g.fail;
    init_printk("rowhammer: r1: gate %-18s FAIL got=0x%lx want=0x%lx",
                what, (unsigned long)got, (unsigned long)want);
    return false;
}

// 一行原始值 + 一行解码：raw 是证据（可逐位回推），解码是给人看的（可能被
// 我的字段理解弄错，所以永远与 raw 相邻打印，不单独成立）。
void report_mc(uint32_t idx, volatile MTL::mc::mc_block_t* blk, gate_t& g)
{
    using namespace MTL::mc;

    const uint32_t inter  = blk->shared.mad_inter_channel.raw;
    const uint32_t intra0 = blk->shared.mad_intra_ch0.raw;
    const uint32_t intra1 = blk->shared.mad_intra_ch1.raw;
    const uint32_t dimm0  = blk->shared.mad_dimm_ch0.raw;
    const uint32_t dimm1  = blk->shared.mad_dimm_ch1.raw;
    const uint32_t sref   = blk->shared.pm_opp_sref_idle_timer.raw;
    const uint32_t tel    = blk->shared.os_telemetry_control.raw;
    const uint64_t act    = blk->shared.pwm_act_count;
    const uint64_t nonsr  = blk->shared.pwm_non_sr_count;

    init_printk("rowhammer: r1: mc%lu MAD inter=0x%lx intra0=0x%lx intra1=0x%lx "
                "dimm0=0x%lx dimm1=0x%lx sref=0x%lx",
                (unsigned long)idx, (unsigned long)inter, (unsigned long)intra0,
                (unsigned long)intra1, (unsigned long)dimm0, (unsigned long)dimm1,
                (unsigned long)sref);

    init_printk("rowhammer: r1: mc%lu     ddr=%s chw=%s ch_s=%lu.%luGB "
                "eim=%lu ebh=%lu bg0=%s bg1=%s bg2=%s ecc=%lu "
                "dimm_s=%lu.%luGB %s rank=%lu",
                (unsigned long)idx,
                ddr_type_name((inter >> 0) & 0x7u),
                ch_width_name((inter >> 27) & 0x3u),
                HALF_GB_WHOLE((inter >> 12) & 0xFFu),
                HALF_GB_FRAC((inter >> 12) & 0xFFu),
                (unsigned long)((intra0 >> 8) & 0x1u),
                (unsigned long)((intra0 >> 24) & 0x1u),
                hash_bit_name((intra0 >> 15) & 0x7u),
                hash_bit_name((intra0 >> 18) & 0x7u),
                hash_bit_name((intra0 >> 21) & 0x7u),
                (unsigned long)((intra0 >> 12) & 0x3u),
                HALF_GB_WHOLE(dimm0 & 0x7Fu),
                HALF_GB_FRAC(dimm0 & 0x7Fu),
                ((dimm0 >> 7) & 0x1u) ? "x16" : "x8",
                (unsigned long)(((dimm0 >> 9) & 0x1u) + 1u));

    init_printk("rowhammer: r1: mc%lu     telemetry=0x%lx%s act=%lu nonsr=%lu",
                (unsigned long)idx, (unsigned long)tel,
                (tel & 1u) ? "" : " (bit0=0: ACT 计数不统计)",
                (unsigned long)act, (unsigned long)nonsr);

    // ── 地址解码闸门（真·固件配置：决定 PA → {MC,ch,bank,row} 的映射）──
    bool ok = true;
    ok &= gate_reg(idx == 0 ? "mc0.mad_inter"  : "mc1.mad_inter",  inter,  expect_reg::MAD_INTER,     g);
    ok &= gate_reg(idx == 0 ? "mc0.mad_intra0" : "mc1.mad_intra0", intra0, expect_reg::MAD_INTRA_CH0, g);
    ok &= gate_reg(idx == 0 ? "mc0.mad_intra1" : "mc1.mad_intra1", intra1, expect_reg::MAD_INTRA_CH1, g);
    ok &= gate_reg(idx == 0 ? "mc0.mad_dimm0"  : "mc1.mad_dimm0",  dimm0,  expect_reg::MAD_DIMM_CH0,  g);
    ok &= gate_reg(idx == 0 ? "mc0.mad_dimm1"  : "mc1.mad_dimm1",  dimm1,  expect_reg::MAD_DIMM_CH1,  g);
    init_printk("rowhammer: r1: gate mc%lu      mad %s",
                (unsigned long)idx, ok ? "PASS" : "FAIL（逐项见上）");
}

// 时序面：TC_ACT 四个通道窗口全打（互相不一致就是映射错了），
// TC_REFm / TC_RFTP / RFP / TC_CAS 取 mc0.ch0 作代表。
// **不进门禁**：这些是 OPP 状态（见 expect_reg 的注释），只记录 + 归一化。
void report_timing(volatile MTL::mc::mc_block_t* mc0,
                   volatile MTL::mc::mc_block_t* mc1)
{
    const uint64_t a00 = mc0->channel[0].tc_act.raw;
    const uint64_t a01 = mc0->channel[1].tc_act.raw;
    const uint64_t a10 = mc1->channel[0].tc_act.raw;
    const uint64_t a11 = mc1->channel[1].tc_act.raw;

    init_printk("rowhammer: r1: tc_act mc0.ch0=0x%lx mc0.ch1=0x%lx "
                "mc1.ch0=0x%lx mc1.ch1=0x%lx",
                (unsigned long)a00, (unsigned long)a01,
                (unsigned long)a10, (unsigned long)a11);

    // TC_ACT 解出 tFAW / tRRD_sg / tRRD_dg / tRCD：R5 算 ACT 速率上限的输入。
    const MTL::mc::tc_act_t ta{ .raw = a00 };
    init_printk("rowhammer: r1: tc_act mc0.ch0 tfaw=%lu rrd_sg=%lu rrd_dg=%lu trcd=%lu",
                (unsigned long)ta.tfaw, (unsigned long)ta.trrd_sg,
                (unsigned long)ta.trrd_dg, (unsigned long)ta.trcd);

    const uint32_t refm = mc0->channel[0].tc_refm.raw;
    const uint64_t rftp = mc0->channel[0].tc_rftp.raw;
    const uint32_t rfp  = mc0->channel[0].rfp.raw;
    const MTL::mc::tc_rftp_t rp{ .raw = rftp };
    init_printk("rowhammer: r1: tc_refm mc0.ch0=0x%lx(%lu)  "
                "tc_rftp=0x%lx tREFI=%lu tRFC=%lu  rfp=0x%lx oref_ri=%lu",
                (unsigned long)refm, (unsigned long)(refm & 0x7FFu),
                (unsigned long)rftp, (unsigned long)rp.t_refi,
                (unsigned long)rp.t_rfc, (unsigned long)rfp,
                (unsigned long)(rfp & 0xFFu));

    // TC_CAS 的 tCL 是**单位判据**：本内存条是 CL46。
    //   tcl 读 46 ⇒ TC_* 家族按 tCK（DRAM 时钟周期）编程；
    //   tcl 读 23 ⇒ 按 DCLK（= tCK/2，gear2）。
    // 一条寄存器就把「tRCD=45 到底是 32 ns 还是 16 ns」定死，不用猜。
    const uint32_t cas = mc0->channel[0].tc_cas.raw;
    const uint32_t tcl  = (cas >> 16) & 0x7Fu;
    const uint32_t tcwl = (cas >> 24) & 0xFFu;
    init_printk("rowhammer: r1: tc_cas mc0.ch0=0x%lx tcl=%lu tcwl=%lu "
                "（本内存条 CL46：tcl=46 ⇒ TC_* 按 tCK；tcl=23 ⇒ 按 DCLK）",
                (unsigned long)cas, (unsigned long)tcl, (unsigned long)tcwl);

    // TC_PRE 的 tRAS/tRP 决定**单 bank 的 ACT 天花板**：同 bank 反复开关行时，
    // 每次 ACT 都要等 tRC = tRAS + tRP。速率测量给出的是"总访问/秒"，
    // 天花板按 bank 算 —— 两个数必须并排看，否则会把总速率误当成行锤速率。
    const uint64_t pre = mc0->channel[0].tc_pre.raw;
    const MTL::mc::tc_pre_t tp{ .raw = pre };
    init_printk("rowhammer: r1: tc_pre mc0.ch0=0x%lx tras=%lu trp=%lu trc=%lu(tCK)",
                (unsigned long)pre, (unsigned long)tp.t_ras,
                (unsigned long)tp.t_rppb,
                (unsigned long)(tp.t_ras + tp.t_rppb));
}

// MCHBAR 映射在 r1_mc_probe 建、在 r1_rate_probe 末尾拆 —— OPP 的 ns 换算要借
// d64 那一轮的计数器增量，必须让映射活到速率测量之后。单核、一次性、无并发，
// 一个文件级静态指针足够，不必为此引入生命周期管理。
volatile MTL::mc::mc_block_t* s_mc0       = nullptr;
volatile MTL::mc::mc_block_t* s_mc1       = nullptr;
vaddr_t                       s_mchbar_va = 0;

// telemetry 是否已经真的打开（写成功且读回 bit0=1）。false ⇒ 一切 ACT 结论作废。
bool s_telemetry_ok = false;

// ════════════════════════════════════════════════════════════════
// OS_TELEMETRY_CONTROL.bit0 —— 本课题**唯一一次写 MCHBAR**
//
// 为什么非写不可：PWM_ACT_COUNT 默认不统计真实 ACT。真机首跑（telemetry=0）
// 读到的 act=2764，而整个 init 搬了几十 MB —— 真按 256 B 粒度该是 20 万量级，
// 差两个半数量级。不打开这一位，R2 的「ACT/访问」根本无从谈起。
//
// 设计方 2026-10-31 批准写入，并同日拍板兜底口径（本节就是它的落地）：
//   ① 写失败 / 读回 bit0 仍为 0 → 报一行、标记不可用、**放弃 R2**，不 init_fatal。
//      这台机器不该因为一个诊断计数器开不了机。
//   ② 写成功但计数不涨 → 不在这里下结论（此刻没有已知流量可对照），
//      交给 r1_rate_probe 用一个**访问量已知**的扫描去判：若 ACT 增量为 0，
//      判定本代 MC 不吐 ACT，R2 整条路线作废，转 R5 纯速率判据。
//
// 每个 MC 一份（MC0 0xDA10 / MC1 0x1DA10）：只开 MC0 会漏掉一半 channel。
// ════════════════════════════════════════════════════════════════
bool telemetry_enable(volatile MTL::mc::mc_block_t* mc, uint32_t idx)
{
    using namespace MTL::mc;

    const uint32_t before = mc->shared.os_telemetry_control.raw;
    if (before & 1u) {
        init_printk("rowhammer: r1: telemetry mc%lu 已是 bit0=1（0x%lx），无需写",
                    (unsigned long)idx, (unsigned long)before);
        return true;
    }

    os_telemetry_control_t v{ .raw = before };
    v.enable_os_telemetry = 1;
    mc->shared.os_telemetry_control.raw = v.raw;      // 唯一一次 MMIO 写

    const uint32_t after = mc->shared.os_telemetry_control.raw;
    if ((after & 1u) == 0) {
        init_printk("rowhammer: r1: telemetry mc%lu 写失败 before=0x%lx wrote=0x%lx "
                    "readback=0x%lx —— 本机器不吐 ACT，放弃 R2（不 halt）",
                    (unsigned long)idx, (unsigned long)before,
                    (unsigned long)v.raw, (unsigned long)after);
        return false;
    }

    init_printk("rowhammer: r1: telemetry mc%lu 写入 bit0=1 before=0x%lx after=0x%lx",
                (unsigned long)idx, (unsigned long)before, (unsigned long)after);
    return true;
}

// 两个 MC 的 ACT 计数之和（少读一个 MC 会稳定少一半 —— 踩过一次）
inline uint64_t act_total()
{
    if (s_mc0 == nullptr || s_mc1 == nullptr) return 0;
    return s_mc0->shared.pwm_act_count + s_mc1->shared.pwm_act_count;
}

// 拆 MCHBAR 映射（r1_mc_probe 建、这里拆）。任何提前返回都要走它，
// 否则 P1 的台账里会留 32 页没人认领的 MMIO 映射。
void r1_mchbar_release(mmu_partition& mmio)
{
    if (s_mchbar_va != 0) (void)mmio.unmap(s_mchbar_va);
    s_mchbar_va = 0;
    s_mc0       = nullptr;
}

bool r1_mc_probe(mmu_partition& mmio)
{
    using namespace MTL::host_bridge;

    // ── ① D0:F0 配置空间 ──
    const uint32_t vid_did = pci_cfg_read32(BUS_HOST_BRIDGE, DEV_HOST_BRIDGE,
                                            FUN_HOST_BRIDGE, 0x00);
    const uint32_t cmd     = pci_cfg_read32(BUS_HOST_BRIDGE, DEV_HOST_BRIDGE,
                                            FUN_HOST_BRIDGE, 0x04) & 0xFFFFu;
    init_printk("rowhammer: r1: pci 0:0.0 vendor=0x%lx did=0x%lx cmd=0x%lx",
                (unsigned long)(vid_did & 0xFFFFu),
                (unsigned long)(vid_did >> 16), (unsigned long)cmd);

    if ((vid_did & 0xFFFFu) != VENDOR_ID_INTEL) {
        init_printk("rowhammer: r1: D0:F0 不是 Intel host bridge（vid=0x%lx）——"
                    " 没有 MCHBAR 可读，底座放弃",
                    (unsigned long)(vid_did & 0xFFFFu));
        return false;
    }

    const uint64_t mchbar_lo = pci_cfg_read32(BUS_HOST_BRIDGE, DEV_HOST_BRIDGE,
                                              FUN_HOST_BRIDGE, 0x48);
    const uint64_t mchbar_hi = pci_cfg_read32(BUS_HOST_BRIDGE, DEV_HOST_BRIDGE,
                                              FUN_HOST_BRIDGE, 0x4C);
    const uint64_t mchbar_raw = (mchbar_hi << 32) | (mchbar_lo & 0xFFFFFFFFu);
    const uint64_t mchbar_pa  = mchbar_raw & MCHBAR_BASE_MASK;
    const bool     enabled    = (mchbar_raw & 1u) != 0;

    init_printk("rowhammer: r1: mchbar raw=0x%lx en=%lu base=0x%lx size=0x%lx",
                (unsigned long)mchbar_raw, (unsigned long)(enabled ? 1u : 0u),
                (unsigned long)mchbar_pa,
                (unsigned long)MCHBAR_WINDOW_BYTES);

    if (!enabled || mchbar_pa == 0) {
        init_printk("rowhammer: r1: MCHBAR 未使能或基址为 0 —— 读不到 MC 寄存器，"
                    "底座放弃（不写这一位：改固件配置不在本阶段授权内）");
        return false;
    }

    // ── ② UC 映射整个 128 KB 窗口 ──
    const vaddr_t mchbar_va = map_uc(mmio, mchbar_pa, MCHBAR_WINDOW_BYTES);
    if (mchbar_va == 0) {
        init_printk("rowhammer: r1: MCHBAR UC 映射失败（pa=0x%lx pages=%lu）",
                    (unsigned long)mchbar_pa,
                    (unsigned long)(MCHBAR_WINDOW_BYTES >> 12));
        return false;
    }
    init_printk("rowhammer: r1: mchbar va=%p (%lu pages, UC)",
                (void*)mchbar_va,
                (unsigned long)(MCHBAR_WINDOW_BYTES >> 12));

    volatile uint8_t* const mchbar =
        reinterpret_cast<volatile uint8_t*>(mchbar_va);
    volatile MTL::mc::mc_block_t* const mc0 = MTL::mc::mc_block_of(mchbar, 0);
    volatile MTL::mc::mc_block_t* const mc1 = MTL::mc::mc_block_of(mchbar, 1);

    // ── ③ 原始值 + 解码 + 寄存器闸门 ──
    gate_t g{};
    report_mc(0, mc0, g);
    report_mc(1, mc1, g);
    report_timing(mc0, mc1);
    s_mc0        = mc0;
    s_mc1        = mc1;
    s_mchbar_va  = mchbar_va;

    const bool ok = (g.fail == 0);
    init_printk("rowhammer: r1: gate mad: %lu PASS / %lu FAIL → %s "
                "（时序寄存器是 OPP 状态，只记录不拦截）",
                (unsigned long)g.pass, (unsigned long)g.fail,
                ok ? "VERIFIED" : "REFUSED");

    // ── ④ ACT 仪表：置 OS_TELEMETRY_CONTROL.bit0（唯一一次写 MCHBAR）──
    //   上面 report_mc 打的是**写前**的 raw（固件留下的状态），这里是写后。
    //   两个值都留着：将来换 BIOS 能看出它是自己开的还是我们开的。
    const bool t0 = telemetry_enable(mc0, 0);
    const bool t1 = telemetry_enable(mc1, 1);
    s_telemetry_ok = t0 && t1;
    if (!s_telemetry_ok) {
        init_printk("rowhammer: r1: telemetry 未完全打开（mc0=%u mc1=%u）—— "
                    "ACT/访问 不作结论，R2 放弃；R1 速率测量不受影响照跑",
                    (unsigned)(t0 ? 1u : 0u), (unsigned)(t1 ? 1u : 0u));
    }

    return ok;   // 映射留到 r1_rate_probe 末尾再拆（OPP 换算要用 s_mc0）
}

// ════════════════════════════════════════════════════════════════
// R1 —— 可达访问速率上限（工作集 128 MB，用完归还）
//
// 这一跳要回答的问题是：**单核 init 能往 DRAM 上打多快？**
// 它是 R5「无害 hammer」的可行性判据 —— 打不到足够的 ACT/s，L4（翻转）
// 现在就该判死，而不是等 R3/R4 绕一大圈再发现。
//
// 工作集为什么取 128 MB —— 以及为什么这个数字其实**不敏感**
// --------------------------------------------------------
//   原本的理由：256 B 步长每 4 步才落到一条新 64 B 行，被触碰的行只有 span/4；
//   32 MB 的 span 只触碰 8 MB 行，可能全部落在 24 MB 的 L3 里。
//
//   2026-10-31 真机实测把这条理由**证伪**了：
//     d256/32M  12.03 ns/访问     d256/128M  11.80 ns/访问   （差 2%）
//   而且两组都**没有轮间预热**（第 2/3 轮不比第 1 轮快，比值 1.014 / 1.011）。
//   结论：span 大小不影响这个测量 —— 它不是缓存问题，是**内存级并行度
//   （MLP）**把它钉住了。最可能的物理原因：256 B 是 2 的幂，游标在 L3 里
//   落不满组、重复利用率趋零（这解释了"没有预热"）；而速率上限由单核能
//   挂起多少未决请求决定（11.8 ns/访问 × 约 7-8 个未决 ≈ DRAM 延迟）。
//
//   所以 128 MB 现在只是"留足余量"的选择，下一步可以缩到 32 MB 省一次大分配。
//   **别再拿"必须突破 L3"当理由** —— 数据不支持。
//
// 为什么连"三轮分别计时"都打出来
// ----------------------------
//   第 2、3 轮明显快于第 1 轮 ⇒ 工作集确实被缓存吃掉了。
//   这是本测量唯一能自证清白的字段：不靠我算的 L3 常量，靠数据自己说话。
//   （本次三组都没有预热，正好反证了上面的结论。）
//
// 计时口径：只用 TSC（设计方定），每轮都落**原始 tick 增量**，宿主侧拿同一份
// fs/tick 重演换算。日志里不出现无法复核的 ns。
// ════════════════════════════════════════════════════════════════

constexpr uint64_t MB = 1024ull * 1024ull;
constexpr uint64_t kRateWantBytes = 128ull * MB;
constexpr uint8_t  kRateAlignLog2 = 21;      // 2 MB 对齐：与窗口的大页尽量同余
constexpr uint32_t kRateRounds     = 3;

struct ws_t {
    phyaddr_t pa;
    uint64_t  bytes;
};

// 从大到小试：128 MB 拿不到就 64 / 32，拿到多少测多少（span 如实落盘）。
ws_t ws_take(uint64_t want)
{
    for (uint64_t b = want; b >= 32ull * MB; b /= 2) {
        const phyaddr_t pa = page_allocator_v2::free_ram_explore(b >> 12, kRateAlignLog2);
        if (pa != 0) return {pa, b};
    }
    return {0, 0};
}

// 逐页写-读回：证明这段物理内存真的可读写。映射有洞时这里能指出**哪一页**，
// 而速率测量只会给出一个偏小的数、不会告诉你在哪坏。
bool ws_verify(phyaddr_t pa, uint64_t bytes)
{
    const uint64_t pages = bytes >> 12;
    for (uint64_t i = 0; i < pages; ++i) {
        volatile uint64_t* p =
            reinterpret_cast<volatile uint64_t*>(PHYACC_VA(pa + (i << 12)));
        const uint64_t pat = 0xA5A5A5A500000000ull | (i & 0xFFFFFFFFull);
        p[0]   = pat;
        p[511] = ~pat;                       // 页内最后一字节所在的双字
        if (p[0] != pat || p[511] != ~pat) {
            init_printk("rowhammer: r1: ws verify FAIL page=%lu pa=0x%lx "
                        "read=0x%lx/0x%lx want=0x%lx/0x%lx",
                        (unsigned long)i, (unsigned long)(pa + (i << 12)),
                        (unsigned long)p[0], (unsigned long)p[511],
                        (unsigned long)pat, (unsigned long)~pat);
            return false;
        }
    }
    return true;
}

struct rate_t {
    uint64_t acc_per_round;
    uint64_t ticks[kRateRounds];   // 原始 TSC 增量：全量落盘，供外部重演
    uint64_t nonsr[kRateRounds];   // 同轮 PWM_NON_SR_COUNT 增量：DCLK 实测的来源
    uint64_t act[kRateRounds];     // 同轮 ACT 增量（两个 MC 之和）：按轮可分离背景
    uint64_t checksum;
};

// 从一次**真实扫描**里反推 DCLK（Hz）。返回 0 = 计数器不走 / 值不合理。
//
// 为什么不能空闲自旋着测（2026-10-31 真机踩的坑）
// ----------------------------------------------
//   第一版是"读计数器 → 自旋 2 ms → 再读"，结果拿到 dclk≈27 kHz，
//   下游 ns 换算全线变成 1e7 量级。原因写在寄存器名字里：
//   PWM_NON_SR_COUNT 统计的是 **非 self-refresh** 的 DCLK —— 自旋期间一个
//   内存访问都没有，而本平台的 SREF 空闲阈值只有 500 ns，计数器当场停摆。
//   所以要测频率，必须让 MC 一直忙：直接借 d64 那一轮的起止计数器增量。
uint64_t dclk_from_rate(const rate_t& r, uint64_t fs)
{
    if (fs == 0) return 0;
    const uint64_t d  = r.nonsr[kRateRounds - 1];   // 稳态轮：MC 全程在搬数据
    const uint64_t ns = init_tsc_to_ns(r.ticks[kRateRounds - 1]);
    if (d == 0 || ns == 0) return 0;
    const uint64_t hz = d * 1000000000ull / ns;
    // 合理区间 100 MHz ~ 6 GHz：超出就是计数器语义变了，不要拿它换算
    return (hz >= 100000000ull && hz <= 6000000000ull) ? hz : 0;
}

// 固定步长扫一遍 span：独立 load（不是依赖链）——测"能发多快"，不是"来回多慢"。
// 累加和随结果返回并打印，编译器因此不能把这段消掉（不需要 volatile 或屏障）。
//
// 唯一一处刻意脱离构建配置的代码：默认构建是 Debug/-O0，而 -O0 会把循环变量
// 与基址反复落栈、把 ROB 塞满，MLP 起不来 —— 那样测出来的是**编译器的上限**，
// 不是硬件的上限。微基准的数不该随构建配置变，所以这一个函数固定在 -O2。
// （公共 flags 里的 -mgeneral-regs-only 让 O2 也无法把 4 条 64B 间隔的标量
//    load 向量化成更少的请求，请求计数不会被优化掉。）
__attribute__((optimize("O2")))
rate_t run_stride(phyaddr_t pa, uint64_t span, uint64_t stride,
                  volatile MTL::mc::mc_block_t* mc)
{
    const uint64_t base = PHYACC_VA(pa);
    const uint64_t n    = span / stride;     // 每轮访问数

    rate_t r{};
    r.acc_per_round = n;

    uint64_t sum = 0;
    for (uint32_t round = 0; round < kRateRounds; ++round) {
        const uint64_t n0 = (mc != nullptr) ? mc->shared.pwm_non_sr_count : 0;
        const uint64_t a0 = (mc != nullptr) ? act_total() : 0;
        const uint64_t t0 = init_tsc_now();
        uint64_t i = 0;
        for (; i + 4 <= n; i += 4) {         // 展开 4：让 MLP 起得来
            sum += *reinterpret_cast<const uint64_t*>(base + (i + 0) * stride);
            sum += *reinterpret_cast<const uint64_t*>(base + (i + 1) * stride);
            sum += *reinterpret_cast<const uint64_t*>(base + (i + 2) * stride);
            sum += *reinterpret_cast<const uint64_t*>(base + (i + 3) * stride);
        }
        for (; i < n; ++i)
            sum += *reinterpret_cast<const uint64_t*>(base + i * stride);
        r.ticks[round] = init_tsc_now() - t0;
        const uint64_t n1 = (mc != nullptr) ? mc->shared.pwm_non_sr_count : 0;
        r.nonsr[round] = (n1 > n0) ? (n1 - n0) : 0;
        if (mc != nullptr) {
            const uint64_t a1 = act_total();
            r.act[round] = (a1 >= a0) ? (a1 - a0) : 0;
        }
    }
    r.checksum = sum;
    return r;
}

// 一行汇总：raw ticks 在前（证据），换算是给读的人看的（可能与你的常量不同）。
void report_rate(const char* tag, uint64_t span, uint64_t stride,
                 const rate_t& r, uint64_t fs_per_tick, uint64_t l3)
{
    const uint64_t touched_kb = ((span / stride) * 64ull) >> 10;
    const uint64_t l3_kb      = l3 >> 10;

    // 每条 rate 行都自带**这一轮实测的 DCLK**：如果画屏/等待让 OPP 变了，
    // 这里立刻能看出来，不需要假设"每次启动内存都停在同一档"。
    const uint64_t hz_run = dclk_from_rate(r, fs_per_tick);
    if (hz_run != 0)
        init_printk("rowhammer: r1: rate %s stride=%luB span=%luMB acc/rd=%lu "
                    "dclk=%lu.%luMHz ticks=%lu,%lu,%lu checksum=0x%lx",
                    tag, (unsigned long)stride, (unsigned long)(span / MB),
                    (unsigned long)r.acc_per_round,
                    (unsigned long)(hz_run / 1000000ull),
                    (unsigned long)((hz_run / 100000ull) % 10ull),
                    (unsigned long)r.ticks[0], (unsigned long)r.ticks[1],
                    (unsigned long)r.ticks[2], (unsigned long)r.checksum);
    else
        init_printk("rowhammer: r1: rate %s stride=%luB span=%luMB acc/rd=%lu "
                    "dclk=? ticks=%lu,%lu,%lu checksum=0x%lx",
                    tag, (unsigned long)stride, (unsigned long)(span / MB),
                    (unsigned long)r.acc_per_round,
                    (unsigned long)r.ticks[0], (unsigned long)r.ticks[1],
                    (unsigned long)r.ticks[2], (unsigned long)r.checksum);

    // 稳态取最后一轮（前两轮可能被缓存预热/污染）。
    const uint64_t ns = init_tsc_to_ns(r.ticks[kRateRounds - 1]);
    if (fs_per_tick != 0 && ns != 0) {
        const uint64_t ns_x100 = (ns * 100ull) / r.acc_per_round;
        const uint64_t macc    = (r.acc_per_round * 1000ull) / ns;   // acc/us
        init_printk("rowhammer: r1: rate %s ns/acc=%lu.%02lu Macc/s=%lu "
                    "touched=%luKB l3=%luKB touched/l3=%lu.%02lux",
                    tag, (unsigned long)(ns_x100 / 100), (unsigned long)(ns_x100 % 100),
                    (unsigned long)macc, (unsigned long)touched_kb,
                    (unsigned long)l3_kb,
                    (unsigned long)(l3_kb ? (touched_kb * 100ull) / l3_kb : 0),
                    (unsigned long)(l3_kb ? (touched_kb * 10000ull / l3_kb) % 100ull : 0));
    } else {
        init_printk("rowhammer: r1: rate %s ns/acc=?（TSC 不可信）touched=%luKB "
                    "l3=%luKB", tag, (unsigned long)touched_kb,
                    (unsigned long)l3_kb);
    }
}

// ════════════════════════════════════════════════════════════════
// ACT 计量核对 —— telemetry 打开后的第一道自证
//
// 为什么必须配一次"访问量已知"的扫描：写了 bit0 不等于计数器就会动。
// 真机首跑的证据摆在那里 —— bit0=0 时 act 读到 2764（整个 init 搬了几十 MB），
// 说明那个值根本不是 ACT。
//
// ⚠ 归一化踩过的坑（2026-10-31 第三跑）：第一版拿 `act_delta / acc_per_round`
//   当 act/acc，可是 act_delta 覆盖的是**三轮**访问（run_stride 跑 3 轮），
//   于是打印值总是真值的 3 倍（0.65 而非 0.217），act/s 同样虚高 3 倍。
//   现在计数按轮存在 rate_t::act[] 里，累加三轮、除以三轮访问 —— 口径唯一。
//
// 读数怎么理解（第三跑实测 0.217，不是"坏了"）：
//   §2.4 的 0.89 来自 Linux 侧 12 线程 + clflush 的**冲突型**访问 —— 每次访问
//   都撞一条新 row。而这里是单线程 256 B 顺序流，MC 会把连续几个 256 B 单元
//   并进同一条已打开的 row（row hit 不产生 ACT），所以 act/acc 明显更低。
//   **这个差异本身是 R3 的输入**：它说明顺序流远不是最凶的打法，
//   rowhammer 要的 A→B→A 强制冲突必须靠地址选择，不能靠顺序扫。
//
// 交叉污染（背景）——不再靠估，靠 L3 对照量出来：
//   调用点会再跑一组 16 MB span 的扫描（只触碰 4 MB 行，装得进 24 MB L3）：
//   第 1 轮是首触 DRAM，第 2/3 轮几乎全命中 L3，于是那三个 rounds= 数字
//   直接给出「背景 ACT」（iGPU 扫 FB 2560×1600×4×60Hz ≈ 983 MB/s + 固件轮询）。
//   从 d256 的 act/acc 里扣背景这件事留到 R2，这里只如实打出来。
//   另：两个 MC 的计数必须相加，只读 MC0 会稳定少一半（已经踩过一次）。
// ════════════════════════════════════════════════════════════════
void report_act(const char* tag, const rate_t& r, uint64_t fs)
{
    (void)fs;
    if (!s_telemetry_ok) {
        init_printk("rowhammer: r1: act  %s skipped（telemetry 未打开，不产生 ACT 结论）", tag);
        return;
    }

    uint64_t d = 0, ticks = 0;
    for (uint32_t i = 0; i < kRateRounds; ++i) { d += r.act[i]; ticks += r.ticks[i]; }
    const uint64_t acc = r.acc_per_round * (uint64_t)kRateRounds;   // 三轮合计
    if (acc == 0) return;

    const uint64_t per_x100 = d * 100ull / acc;      // ACT/访问 ×100
    const uint64_t ns = init_tsc_to_ns(ticks);
    const uint64_t act_hz = (ns != 0) ? (d * 1000000000ull / ns) : 0;

    init_printk("rowhammer: r1: act %s rounds=%lu,%lu,%lu acc=%lu act=%lu "
                "act/acc=%lu.%02lu act/s=%lu.%luM",
                tag,
                (unsigned long)r.act[0], (unsigned long)r.act[1], (unsigned long)r.act[2],
                (unsigned long)acc, (unsigned long)d,
                (unsigned long)(per_x100 / 100), (unsigned long)(per_x100 % 100),
                (unsigned long)(act_hz / 1000000ull),
                (unsigned long)((act_hz / 100000ull) % 10ull));

    // 首扫效应：同一段内存**第一次**扫过时，ACT 明显多于稳态（页表遍历 / 首次触碰）。
    // 第四跑实测：d256 首扫三轮 139880→112703→88612（-37%），而同参数的第二次扫
    // 平坦在 74372/75078/75081。所以「第一个数字」不能当稳态速率用 —— 这里把
    // 末轮的稳态值单独算一份，宿主判读时优先取它。
    if (d != 0 && r.act[2] != 0 && r.act[0] > (r.act[2] + r.act[2] / 5)) {
        const uint64_t ratio_x100 = r.act[0] * 100ull / r.act[2];
        const uint64_t ns2 = init_tsc_to_ns(r.ticks[2]);
        const uint64_t hz2 = (ns2 != 0) ? (r.act[2] * 1000000000ull / ns2) : 0;
        init_printk("rowhammer: r1: act %s 首扫偏高（首轮/末轮=%lu.%02lux）→ "
                    "稳态取末轮：act=%lu act/s=%lu.%luM",
                    tag,
                    (unsigned long)(ratio_x100 / 100), (unsigned long)(ratio_x100 % 100),
                    (unsigned long)r.act[2],
                    (unsigned long)(hz2 / 1000000ull),
                    (unsigned long)((hz2 / 100000ull) % 10ull));
    }

    if (d == 0) {
        init_printk("rowhammer: r1: act %s verdict=FROZEN —— telemetry 写进去了但计数不动："
                    "本代 MC 不吐 ACT，R2 作废，转 R5 纯速率判据", tag);
    } else if (per_x100 > 150ull) {
        init_printk("rowhammer: r1: act %s verdict=IMPLAUSIBLE —— ACT/访问 >1.5，"
                    "先怀疑计数器语义（或窗口混进了别的流量）", tag);
    } else {
        init_printk("rowhammer: r1: act %s verdict=OK", tag);
    }
}

// ════════════════════════════════════════════════════════════════
// R2 前哨 —— 步长扫描：一次 ACT 到底覆盖多少个访问单元？
//
// 要回答的问题（它决定 R3 的网格怎么铺）：
//   本平台的地址交织把物理地址打散成若干"激活单元"。同一单元内多次访问只
//   产生一次 ACT（row hit），跨单元才要重新 ACT。所以 **ACT/访问** 随步长变化
//   的形状，就是激活单元跨度的直接画像。
//
// 为什么先扫这个而不是直接做 bank 指纹：
//   第三跑已经给出反例 —— 256 B 顺序流的 ACT/访问只有 0.217（远低于 Linux
//   12 线程的 0.89），说明顺序流里绝大多数访问被 row hit 合并掉了。不先量清
//   "合并发生在什么尺度上"，R3 的网格间距就是拍脑袋，测出来的 bank 编号也会
//   把 row hit 误当成 bank 冲突。
//
// 量什么：同一 span（沿用 R1 的 128 MB 工作集，不额外分配）、不同步长下
//   ACT/访问 与 **B/act（一次 ACT 摊到多少字节）**。后者若在某段步长上收敛，
//   那段就是激活跨度；不收敛就说明模型不成立，如实记录、不硬解释。
//
// 成本：7 个步长 × 3 轮，合计约 75 ms 的 DRAM 扫描（静默窗口内，不上屏）。
//
// 第四跑（`init_log_b55a6d4c79f4c34b`）的实测曲线 —— 留着当基线，
// 换内存/换 BIOS 后先看它变没变：
//
//   stride   64    128    192    256    512   1024   4096
//   act/acc .031   .066   .077   .143   .245   .452  1.567
//   B/act   2065   1939   2494   1790   2090   2265   2614
//
// **B/act 在七点上平坦（1.8~2.6 KB）** ⇒ 一次 ACT 覆盖约 2 KB 地址跨度，
// 与步长无关。这条直接推翻 §2.4 里"激活粒度 ≈ 256 B"的旧结论 ——
// 那个数字来自 Linux 12 线程 + clflush 的**冲突型**访问，被线程间的
// row 冲突放大了约 10 倍（同样 64B 步长：Linux 0.321 vs 我们 0.031）。
// ════════════════════════════════════════════════════════════════
constexpr uint64_t kSweepStrides[] = { 64, 128, 192, 256, 512, 1024, 4096 };
constexpr uint32_t kSweepCount =
    (uint32_t)(sizeof(kSweepStrides) / sizeof(kSweepStrides[0]));

void r2_stride_sweep(phyaddr_t pa, uint64_t span, uint64_t l3, uint64_t fs)
{
    if (!s_telemetry_ok) {
        init_printk("rowhammer: r2: sweep skipped（telemetry 未打开，ACT 无从计量）");
        return;
    }

    init_printk("rowhammer: r2: sweep 开始（span=%luMB，与 R1 同一个工作集）",
                (unsigned long)(span / MB));

    // 两个特征的记录口径（都要如实打，不硬套模型）：
    //   plateau_*  ：最小步长那个点的 B/act —— 模型成立时它应≈激活单元跨度；
    //   sat_stride ：act/acc 首次 ≥ 0.90 的步长 —— 再大也不会更"凶"了。
    uint64_t plateau_bpa    = 0;
    uint64_t plateau_stride = 0;
    uint64_t sat_stride     = 0;
    uint64_t sat_x100       = 0;
    uint64_t bpa_min        = ~0ull;
    uint64_t bpa_max        = 0;

    for (uint32_t i = 0; i < kSweepCount; ++i) {
        const uint64_t stride = kSweepStrides[i];
        if (stride > span) continue;

        const rate_t r = run_stride(pa, span, stride, s_mc0);

        uint64_t act = 0, ticks = 0;
        for (uint32_t k = 0; k < kRateRounds; ++k) { act += r.act[k]; ticks += r.ticks[k]; }
        const uint64_t acc = r.acc_per_round * (uint64_t)kRateRounds;
        if (acc == 0) continue;

        const uint64_t ns       = init_tsc_to_ns(ticks);
        const uint64_t per_x100 = act * 100ull / acc;                 // ACT/访问 ×100
        // B/act：一次 ACT 摊到的字节数 = stride × 访问数 / ACT 数
        const uint64_t bpa      = (act != 0) ? (stride * acc / act) : 0;
        const uint64_t macc     = (ns != 0) ? (acc * 1000ull / ns) : 0;  // M 访问/s

        init_printk("rowhammer: r2: sweep stride=%luB acc=%lu act=%lu "
                    "act/acc=%lu.%02lu B/act=%lu Macc/s=%lu",
                    (unsigned long)stride, (unsigned long)acc, (unsigned long)act,
                    (unsigned long)(per_x100 / 100), (unsigned long)(per_x100 % 100),
                    (unsigned long)bpa, (unsigned long)macc);

        // plateau：第一个（= 最小）累积到足够 ACT 的步长
        if (act >= 1000 && plateau_stride == 0) {
            plateau_bpa    = bpa;
            plateau_stride = stride;
        }
        // 饱和：ACT/访问 已经接近 1，说明每次访问都要开一次行
        if (act >= 1000 && sat_stride == 0 && per_x100 >= 90ull) {
            sat_stride = stride;
            sat_x100   = per_x100;
        }
        if (act >= 1000) {
            if (bpa < bpa_min) bpa_min = bpa;
            if (bpa > bpa_max) bpa_max = bpa;
        }

        // 逐轮细节只在小步长打：这三个数能看出 row hit 是不是按轮稳定发生的。
        if (stride <= 256) {
            init_printk("rowhammer: r2: sweep stride=%luB rounds act=%lu,%lu,%lu "
                        "ticks=%lu,%lu,%lu l3=%luKB",
                        (unsigned long)stride,
                        (unsigned long)r.act[0], (unsigned long)r.act[1],
                        (unsigned long)r.act[2],
                        (unsigned long)r.ticks[0], (unsigned long)r.ticks[1],
                        (unsigned long)r.ticks[2],
                        (unsigned long)(l3 / 1024ull));
        }
        (void)fs;
    }

    // 汇总：只报**测到的特征**，不套模型。
    //   判据（第四跑实测已落在这个形状上）：
    //     bpa_max/bpa_min ≈ 1 ~ 1.5  → 一次 ACT 的地址跨度基本是个常数，
    //                                   把它当"激活跨度"用（R3 网格间距的下界）；
    //     远远不收敛                  → 顺序流里有跨单元 row hit，
    //                                   "激活跨度 = 单值"不成立，R3 只能靠定向
    //                                   A→B→A 定位。
    if (plateau_stride != 0) {
        const uint64_t flat_x100 = (bpa_min != 0) ? (bpa_max * 100ull / bpa_min) : 0;
        init_printk("rowhammer: r2: sweep B/act 范围=%lu..%luB（平坦度=%lu.%02lux，"
                    "七点中位数≈2KB）",
                    (unsigned long)bpa_min, (unsigned long)bpa_max,
                    (unsigned long)(flat_x100 / 100), (unsigned long)(flat_x100 % 100));
        init_printk("rowhammer: r2: sweep %s → 激活跨度≈%luB",
                    (flat_x100 <= 150ull)
                        ? "B/act 收敛（一次 ACT 覆盖固定跨度）"
                        : "B/act 不收敛（存在跨单元 row hit）",
                    (unsigned long)plateau_bpa);
        if (sat_stride != 0) {
            init_printk("rowhammer: r2: sweep 饱和 stride=%luB act/acc=%lu.%02lu%s",
                        (unsigned long)sat_stride,
                        (unsigned long)(sat_x100 / 100), (unsigned long)(sat_x100 % 100),
                        (sat_x100 > 120ull)
                            ? "（>1.2：每访问超过一次 ACT，先怀疑预取/页表/背景，别当纯 row 冲突）"
                            : "");
        }
    } else {
        init_printk("rowhammer: r2: sweep 没有任何步长累积到足够 ACT —— "
                    "曲线不可用，R3 不得据此铺网格");
    }
}

// ════════════════════════════════════════════════════════════════
// R3 开门第一刀 —— A→B 冲突探测（bank 指纹），走 WB + clflush
//
// 主窗口是什么内存类型，不看猜，看 loader 源码：
//   edk2/PlayOSLoaderPkg/InitTmpTable.c
//     MapRange(..., LeafBitsFromAccess(INIT_WINDOW_ACCESS_BITS), 1GB|2MB, ...)
//     LeafBitsFromAccess = PRESENT | RW | NX —— **没有 PWT/PCD** ⇒ 默认 WB。
//   页大小优先 1GB（CpuHas1GBPages），也就是设计意图里的 TLB 融合。
// 所以：缓存是通的，普通 load 会命中 L1（实测 1.43 ns），必须自己把它打掉。
//
// 两种打掉缓存的办法，只有一种能用：
//   · UC 映射（第六/七跑试过）：每次访问 ~172 ns 串行化，第 k=0 的点自己就
//     冒出 1706 次 ACT（本该≈背景），行状态被这种串行化搅乱 → 判据失效。
//   · **clflush**：只失效缓存行，**不碰 DRAM 的行状态**。这正是冲突探测要的：
//     访问 A 打开 A 的行，访问 B 若同 bank 不同 row 就必须 precharge+ACT。
//
// 判据（二元，不依赖任何 MAD_* 哈希模型）：
//   同 bank 不同 row → 每次换地址都 ACT → act/访问 ≈ 1.0，且 ns/访问被 tRC 拖住
//   不同 bank / 同一 row → 两次访问各开各的（或命中），ACT ≈ 0
//
// k = 0 是同行控制（同址 ping-pong，clflush 后仍是同一条 row）。
// 另有**串联控制**：2 KB 内顺序走 32 条线、每条前 clflush —— 这一组必须
// 复现"每 2 KB 一次 ACT"的已知结论（act/访问 ≈ 1/32）。它不复现，就说明
// 探测本身坏了，后面的 bank 结论一律不认。
// ════════════════════════════════════════════════════════════════
constexpr uint64_t kActUnitBytes = 2048;      // 一次 ACT 的地址跨度（实测）
constexpr uint64_t kPairCount    = 5000;      // 每个间距点 5000 对
constexpr uint64_t kDenseKMax    = 64;        // 2 KB × 64 = 128 KB
// ⚠ k 的上界不是"能写多大就写多大"：B = base + k×2048 还要读 8 字节，
//   所以 k×2048 + 8 必须 ≤ span。k=65536 时 B 正好落在 128 MB 工作集的末尾，
//   **越界** —— 第八跑就是被这条卡死的（整段 R3 被 skipped，白丢一次启动）。
//   上界取 32768（64 MB），留出一半余量。
constexpr uint64_t kSparseK[]    = { 96, 128, 192, 256, 384, 512, 768, 1024,
                                     1536, 2048, 3072, 4096, 8192, 16384,
                                     32768 };
constexpr uint32_t kSparseCount  =
    (uint32_t)(sizeof(kSparseK) / sizeof(kSparseK[0]));

// 失效一条 64B 缓存行。`memory` clobber 防止编译器把后面的 load 提到前面去 ——
// 提早就等于没 flush，整个探测退化成 L1 测速（第六跑就是这么翻车的）。
static inline void flush_line(const void* p)
{
    asm volatile("clflush (%0)" :: "r"(p) : "memory");
}

// 两个地址交替读 pairs 次，每次读前都失效两条线。
uint64_t ping_pong(phyaddr_t pa, phyaddr_t pb, uint64_t pairs)
{
    const uint64_t va = PHYACC_VA(pa);
    const uint64_t vb = PHYACC_VA(pb);
    uint64_t s = 0;
    for (uint64_t i = 0; i < pairs; ++i) {
        flush_line(reinterpret_cast<const void*>(va));
        flush_line(reinterpret_cast<const void*>(vb));
        s += *reinterpret_cast<const volatile uint64_t*>(va);
        s += *reinterpret_cast<const volatile uint64_t*>(vb);
    }
    return s;
}

// 串联控制：在一条 2 KB 单元内顺序走 32 条线，每条前 clflush。
// 期望 act ≈ 1 次/遍（32 次访问），即 0.031 —— 与第四跑 sweep 的 stride=64B 同值。
uint64_t walk_unit(phyaddr_t pa, uint32_t rounds, uint64_t* out_act, uint64_t* out_acc)
{
    const uint64_t va = PHYACC_VA(pa);
    uint64_t s = 0;
    const uint64_t a0 = act_total();
    for (uint32_t r = 0; r < rounds; ++r) {
        for (uint32_t i = 0; i < 32; ++i) {
            const uint64_t p = va + (uint64_t)i * 64ull;
            flush_line(reinterpret_cast<const void*>(p));
            s += *reinterpret_cast<const volatile uint64_t*>(p);
        }
    }
    *out_act = act_total() - a0;
    *out_acc = (uint64_t)rounds * 32ull;
    return s;
}

// 单点测量。out_ns_per_acc 是 ns×100（无浮点）。
uint64_t probe_point(phyaddr_t pa, phyaddr_t pb,
                     uint64_t* out_ns_per_acc, uint64_t* out_act)
{
    (void)ping_pong(pa, pb, 32);                  // 预热

    const uint64_t a0 = act_total();
    const uint64_t t0 = init_tsc_now();
    (void)ping_pong(pa, pb, kPairCount);
    const uint64_t t1 = init_tsc_now();
    const uint64_t a1 = act_total();

    const uint64_t acc = kPairCount * 2ull;
    const uint64_t d   = (a1 >= a0) ? (a1 - a0) : 0;
    const uint64_t ns  = init_tsc_to_ns(t1 - t0);

    if (out_act)        *out_act        = d;
    if (out_ns_per_acc) *out_ns_per_acc = (acc != 0 && ns != 0) ? (ns * 100ull / acc) : 0;
    return (acc != 0) ? (d * 100ull / acc) : 0;
}

void r3_conflict_probe(phyaddr_t base, uint64_t span)
{
    if (!s_telemetry_ok) {
        init_printk("rowhammer: r3: conflict skipped（telemetry 未打开，ACT 无从计量）");
        return;
    }
    // 守卫只要求"够跑密集段"：稀疏段能跑几个跑几个，循环里 break 掉，
    // **不要**因为最大那个 k 放不下就把整段探测跳过（第八跑的白丢就是这么来的）。
    if (span < (kDenseKMax + 1) * kActUnitBytes) {
        init_printk("rowhammer: r3: conflict skipped（工作集 %luMB 连密集段 %luKB 都不够）",
                    (unsigned long)(span / MB),
                    (unsigned long)(kDenseKMax * kActUnitBytes / 1024ull));
        return;
    }

    // ── 控制组：先证明"探测本身能复现已知结论" ──
    //   2 KB 内顺序走 32 条线（每条 clflush）→ 期望 act/访问 ≈ 0.031。
    //   若这里对不上，说明 clflush/窗口有问题，后面的 bank 数据一律不看。
    {
        uint64_t act = 0, acc = 0;
        (void)walk_unit(base, 200, &act, &acc);
        const uint64_t per_x100 = (acc != 0) ? (act * 100ull / acc) : 0;
        init_printk("rowhammer: r3: control 2KB×32line×200轮 act=%lu acc=%lu "
                    "act/acc=%lu.%03lu（期望≈0.031，对不上则本探测作废）",
                    (unsigned long)act, (unsigned long)acc,
                    (unsigned long)(per_x100 / 1000), (unsigned long)(per_x100 % 1000));
    }

    init_printk("rowhammer: r3: conflict 开始 间距=%luB×k 每点 %lu 对 k=0..%lu+稀疏",
                (unsigned long)kActUnitBytes, (unsigned long)kPairCount,
                (unsigned long)kDenseKMax);

    uint64_t hit_k[16] = { 0 };
    uint32_t hit_n     = 0;
    uint64_t k_done    = 0;      // 实际扫到的最远 k（汇总行要用它报真实范围）

    for (uint64_t k = 0; k <= kDenseKMax; ++k) {
        uint64_t ns_per = 0, act = 0;
        const uint64_t per_x100 =
            probe_point(base, base + k * kActUnitBytes, &ns_per, &act);

        // 每个点都打：这一轮的首要目的不是找尖峰，而是**看清整条 ns/acc 曲线**。
        // 只看尖峰的话，若全是 0 又不知道是"没冲突"还是"探测没生效"。
        {
            const uint64_t per_x1000 = (act * 1000ull) / (kPairCount * 2ull);
            init_printk("rowhammer: r3: pair k=%lu(+%luB) act=%lu act/acc=%lu.%03lu "
                        "ns/acc=%lu.%02lu%s",
                        (unsigned long)k, (unsigned long)(k * kActUnitBytes),
                        (unsigned long)act,
                        (unsigned long)(per_x1000 / 1000), (unsigned long)(per_x1000 % 1000),
                        (unsigned long)(ns_per / 100), (unsigned long)(ns_per % 100),
                        (per_x100 >= 50ull) ? "  ← 冲突（同 bank 不同 row）" : "");
        }
        if (per_x100 >= 50ull && hit_n < 16) hit_k[hit_n++] = k;
        k_done = k;
    }

    for (uint32_t i = 0; i < kSparseCount; ++i) {
        const uint64_t k = kSparseK[i];
        if ((k + 1) * kActUnitBytes > span) break;

        uint64_t ns_per = 0, act = 0;
        const uint64_t per_x100 =
            probe_point(base, base + k * kActUnitBytes, &ns_per, &act);

        {
            const uint64_t per_x1000 = (act * 1000ull) / (kPairCount * 2ull);
            init_printk("rowhammer: r3: pair k=%lu(+%luKB) act=%lu act/acc=%lu.%03lu "
                        "ns/acc=%lu.%02lu%s",
                        (unsigned long)k, (unsigned long)(k * kActUnitBytes / 1024ull),
                        (unsigned long)act,
                        (unsigned long)(per_x1000 / 1000), (unsigned long)(per_x1000 % 1000),
                        (unsigned long)(ns_per / 100), (unsigned long)(ns_per % 100),
                        (per_x100 >= 50ull) ? "  ← 冲突" : "");
        }
        if (per_x100 >= 50ull && hit_n < 16) hit_k[hit_n++] = k;
        k_done = k;
    }

    if (hit_n == 0) {
        init_printk("rowhammer: r3: conflict 汇总：2KB~%luKB（k≤%lu）内没有冲突点。"
                    "**不要**反推 bank 数 —— 下一步是把每点的 ns/acc 曲线画出来，"
                    "先确认 clflush 真的把访问压到了 DRAM 延迟量级",
                    (unsigned long)(k_done * kActUnitBytes / 1024ull),
                    (unsigned long)k_done);
    } else {
        init_printk("rowhammer: r3: conflict 汇总：命中 %u 个间距（k=0 若在列说明探测"
                    "本身有问题），前几个 k = %lu %lu %lu %lu %lu %lu %lu %lu",
                    (unsigned)hit_n,
                    (unsigned long)hit_k[0], (unsigned long)hit_k[1],
                    (unsigned long)hit_k[2], (unsigned long)hit_k[3],
                    (unsigned long)hit_k[4], (unsigned long)hit_k[5],
                    (unsigned long)hit_k[6], (unsigned long)hit_k[7]);
    }
}

// ════════════════════════════════════════════════════════════════
// 背景 ACT —— 单条 cache line 上自旋
//
// 上一版用「16 MB span 的扫描反正会进 L3」来当背景对照，**被第四跑证伪**：
// 那条扫描 7.81 ns/访问、act/acc=0.11，根本没进 L3（DRAM 延迟是 11.4 ns，
// L3 命中该在 1~3 ns）。既然它自己在打 DRAM，就测不出背景。
//
// 换成最笨也最硬的办法：在**一个栈上变量**上自旋 ~2 ms —— 该行第一次访问后
// 就常驻 L1，之后 DRAM 侧只剩两样东西在动：
//   ① iGPU 扫 FB（显示输出，2560×1600×4 @60Hz ≈ 983 MB/s）；
//   ② MC 自己的刷新（本机 2× 刷新率，tREFI ≈ 1.955 µs）。
// 这段窗口测到的 ACT/s 就是**背景**，从任何测量里扣掉它才谈得上"我们的访问"。
//
// 同时打 nonsr 增量：PWM_NON_SR_COUNT 统计非自刷新的 DCLK。若这 2 ms 里它
// 几乎不动，说明 MC 已经进自刷新（没请求 → 500 ns 空闲阈值一到就睡），
// 那这段 ACT 就不能代表"忙时背景"，读数作废 —— 不猜，直接标出来。
// ════════════════════════════════════════════════════════════════
void measure_bg_act(uint64_t fs)
{
    if (!s_telemetry_ok || s_mc0 == nullptr) return;
    if (fs == 0) return;

    const uint64_t target_ticks = (2000000ull * 1000000ull) / fs;   // ≈2 ms
    volatile uint64_t sink = 0;

    const uint64_t a0 = act_total();
    const uint64_t n0 = s_mc0->shared.pwm_non_sr_count;
    const uint64_t t0 = init_tsc_now();
    uint64_t t = t0;
    while (t - t0 < target_ticks) { sink = sink + 1; t = init_tsc_now(); }
    const uint64_t a1 = act_total();
    const uint64_t n1 = s_mc0->shared.pwm_non_sr_count;

    const uint64_t d   = (a1 >= a0) ? (a1 - a0) : 0;
    const uint64_t dn  = (n1 >= n0) ? (n1 - n0) : 0;
    const uint64_t ns  = init_tsc_to_ns(t - t0);
    const uint64_t hz  = (ns != 0) ? (d * 1000000000ull / ns) : 0;
    (void)sink;

    init_printk("rowhammer: r1: bg  spin=%luus act=%lu act/s=%lu.%luM nonsr=%lu%s",
                (unsigned long)(ns / 1000ull), (unsigned long)d,
                (unsigned long)(hz / 1000000ull),
                (unsigned long)((hz / 100000ull) % 10ull),
                (unsigned long)dn,
                (dn == 0) ? "（nonsr 不动 ⇒ 已进自刷新，本读数不可当忙时背景）" : "");
}

// ════════════════════════════════════════════════════════════════
// OPP 自测 —— 把"当前内存跑在什么频率"从假设变成测量（全程只读）
//
// 为什么必须测：2026-10-31 的两次 dump（Linux 侧 / init 侧）差 1.750 倍，
// 那不是固件改了配置，是两次取样落在不同内存 OPP 上。而 ACT 速率、tRRD/tFAW
// 上限、SREF 空闲阈值全都随频率走 —— 不记录 OPP 的测量没法跨启动比较。
//
// 两条互相独立的证据：
//   ① PWM_NON_SR_COUNT：非自刷新的 DCLK 计数。夹一段 TSC 已知窗口 → 直接反推
//      DCLK 频率。**不需要任何假设**（TSC 由 init_time 校准）。若 bit0=0 让这个
//      计数器不动，就如实报 frozen，不编数。
//   ② SC_GS_CFG.gear_mode：gear2 时 DRAM 时钟 = 2×DCLK，gear4 时相等 ——
//      tCK 周期要靠它换算，这也是一条读出来的事实而不是约定。
// ════════════════════════════════════════════════════════════════

// ps → 纳秒×100（无浮点）。
#define NS_X100(ticks, tick_ps) ((uint64_t)(ticks) * (tick_ps) / 10ull)

void report_opp(volatile MTL::mc::mc_block_t* mc0, const rate_t& r64, uint64_t fs)
{
    using namespace MTL::mc;

    // ① gear 模式（tCK 与 DCLK 的换算靠它）
    const uint64_t gs = mc0->channel[0].sc_gs_cfg.raw;
    const uint32_t gear = ((gs >> 31) & 1u) ? 4u : 2u;   // 0=Gear2, 1=Gear4

    // ② DCLK：借 d64 稳态轮的计数器增量实测（不能空闲自旋着测，见 dclk_from_rate）
    const uint64_t dclk_hz = dclk_from_rate(r64, fs);

    if (dclk_hz == 0) {
        // 拿不到就**什么都不换算**：宁可只有 raw，也不要在日志里留下
        // 一串看起来很正规、其实是 1e7 量级的假纳秒（2026-10-31 踩过）。
        init_printk("rowhammer: r1: opp   dclk=? gear=%lu "
                    "（dclk_delta=%lu ticks=%lu 不可用）—— 不做 ns 换算，只留 raw",
                    (unsigned long)gear, (unsigned long)r64.nonsr[kRateRounds - 1],
                    (unsigned long)r64.ticks[kRateRounds - 1]);
        return;
    }

    // tCK 频率 = gear × MC 时钟。
    //
    // ⚠ 2026-10-31 第三跑踩的坑（`init_log_f0bcee97b1267944`）：
    //   上一版写成 `gear2 ? 2×dclk : dclk`，也就是 gear4 用了因子 1 —— 于是
    //   tck 被算成 1432 ps（真值 358 ps），下游 ns 全线放大 4 倍：
    //   sref 打成 2006 ns（真值 502）、trcd 64.4 ns（真值 16.1）。
    //   自证就在同一份日志里：tcl=46，若 tCK=1432 ps 则 CL=65.9 ns —— DDR5
    //   不可能有这个 CL。下面的 CL 自检就是为这条坑留的看门狗。
    const uint64_t dram_hz = dclk_hz * (uint64_t)gear;   // gear ∈ {2,4}
    const uint64_t tck_ps  = 1000000000000ull / dram_hz;

    init_printk("rowhammer: r1: opp   dclk=%lu.%luMHz gear=%lu tck=%lu ps "
                "（实测，非假设）",
                (unsigned long)(dclk_hz / 1000000ull),
                (unsigned long)((dclk_hz / 100000ull) % 10ull),
                (unsigned long)gear, (unsigned long)tck_ps);

    // ⚠ CL 看门狗：tCK 换算一旦写错整数倍，这里当场炸。
    //   DDR5 的 CL 物理时间落在 10~30 ns（本机 5600 CL46 ⇒ 16.5 ns）。
    //   若算出 >40 ns 或 <5 ns，说明 tCK 差了个整数因子 —— 先怀疑 gear，
    //   不要拿这一屏的 ns 去推任何结论。
    const uint32_t tcl_chk = (mc0->channel[0].tc_cas.raw >> 16) & 0x7Fu;
    const uint64_t cl_ns_x100 = tcl_chk * tck_ps / 10ull;   // tCK 数 × ps → ns×100
    const bool cl_ok = (cl_ns_x100 >= 500ull && cl_ns_x100 <= 4000ull);
    init_printk("rowhammer: r1: opp   CL=%lu tCK = %lu.%02lu ns → %s",
                (unsigned long)tcl_chk,
                (unsigned long)(cl_ns_x100 / 100), (unsigned long)(cl_ns_x100 % 100),
                cl_ok ? "sane（tCK 换算可信）"
                      : "IMPLAUSIBLE（tCK 差整数倍，先查 gear_mode）");

    // ③ 时序字段换成物理时间（**按 tCK**；单位判据见上面 tc_cas 那行的 tcl）
    //    一行打完：每多一行就多 ~90 ms 画屏（见 draft §4.2）。
    const tc_act_t ta{ .raw = mc0->channel[0].tc_act.raw };
    const uint32_t sref = mc0->shared.pm_opp_sref_idle_timer.raw & 0xFFFFu;
    const uint32_t refm = mc0->channel[0].tc_refm.raw & 0x7FFu;

    const uint64_t v_sref = NS_X100(sref, tck_ps);
    const uint64_t v_tfaw = NS_X100(ta.tfaw, tck_ps);
    const uint64_t v_rrd  = NS_X100(ta.trrd_sg, tck_ps);
    const uint64_t v_rcd  = NS_X100(ta.trcd, tck_ps);
    const uint64_t v_rfm  = NS_X100(refm, tck_ps);
    init_printk("rowhammer: r1: opp   ns@tCK: sref=%lu.%02lu tfaw=%lu.%02lu "
                "rrd_sg=%lu.%02lu trcd=%lu.%02lu refm=%lu.%02lu",
                (unsigned long)(v_sref / 100), (unsigned long)(v_sref % 100),
                (unsigned long)(v_tfaw / 100), (unsigned long)(v_tfaw % 100),
                (unsigned long)(v_rrd  / 100), (unsigned long)(v_rrd  % 100),
                (unsigned long)(v_rcd  / 100), (unsigned long)(v_rcd  % 100),
                (unsigned long)(v_rfm  / 100), (unsigned long)(v_rfm  % 100));

    // ④ OPP 比值：与 2026-10-31 那份 3200 MT/s 快照比（sref 是同一物理量）
    const uint64_t ratio_x100 = (uint64_t)sref * 100ull / expect_reg::REF_SREF_3200;
    init_printk("rowhammer: r1: opp   sref/ref3200=%lu.%02lux "
                "（≈1.75 ⇒ 5600 MT/s；≈1.00 ⇒ 3200 MT/s）",
                (unsigned long)(ratio_x100 / 100), (unsigned long)(ratio_x100 % 100));
}

bool r1_rate_probe(mmu_partition& mmio)
{
    (void)mmio;   // R3 的 UC 方案已废（见 r3_conflict_probe 头注），暂不需要映射
    const uint64_t fs = init_tsc_fs_per_tick();     // 首次锚定在此完成（HPET 已起）
    if (fs != 0) {
        // 换算常量与 tick 同屏：宿主侧要重演就得知道 1 tick 是多少。
        // 全整数运算：-mgeneral-regs-only 下没有 XMM，不碰浮点。
        const uint64_t hz = 1000000000000000ull / fs;
        init_printk("rowhammer: r1: tsc fs/tick=%lu hz=%lu.%luMHz (换算常量，供宿主重演)",
                    (unsigned long)fs, (unsigned long)(hz / 1000000ull),
                    (unsigned long)((hz / 100000ull) % 10ull));
    } else {
        init_printk("rowhammer: r1: tsc fs/tick=0 —— 本环境 TSC 不可信，"
                    "只落原始 tick，不由本程序换算 ns");
    }

    const uint64_t l3 = bsp_l3_bytes();

    const ws_t w = ws_take(kRateWantBytes);
    if (w.pa == 0) {
        init_printk("rowhammer: r1: 工作集分配失败（128/64/32MB 全拿不到连续段）——"
                    " 速率测量无法进行");
        return false;
    }

    const int mark = page_allocator_v2::pages_set({w.pa, w.bytes},
                                                  page_state_t::init_tmp_property);
    init_printk("rowhammer: r1: ws pa=0x%lx bytes=%luMB pages=%lu align=2MB mark_rc=%d",
                (unsigned long)w.pa, (unsigned long)(w.bytes / MB),
                (unsigned long)(w.bytes >> 12), mark);

    bool ok = true;
    if (!ws_verify(w.pa, w.bytes)) ok = false;

    if (ok) {
        // 64B 步长：触碰 span 的全部行，必然突破 L3 —— 这是"DRAM 真实速率"那一栏。
        const rate_t r64 = run_stride(w.pa, w.bytes, 64, s_mc0);
        report_rate("d64", w.bytes, 64, r64, fs, l3);

        // 256B 步长（行锤要用的步长）在 32MB span 上：只触碰 8MB 行，很可能
        // 全在 L3 里。这一栏存在的意义就是把"缓存骗局"当场暴露出来。
        if (w.bytes > 32ull * MB) {
            const rate_t r256s = run_stride(w.pa, 32ull * MB, 256, s_mc0);
            report_rate("d256/32M", 32ull * MB, 256, r256s, fs, l3);
        }

        // 同一个步长在整段 span 上：触碰 span/4 行，128MB → 32MB > L3。
        const rate_t r256 = run_stride(w.pa, w.bytes, 256, s_mc0);
        report_rate("d256", w.bytes, 256, r256, fs, l3);
        report_act("d256", r256, fs);

        // ── 同参重跑：d256 / d256b 的重复性控制 ──
        //   【本意变了，必须说清楚】：这一组原本是为了量"画屏系数"（两次运行之间
        //   隔着三行 3.9 MB 全屏滚动）。窗口静默之后**画屏已经不在回路里**，
        //   那条对照自然失效 —— 于是它退回成一个更有用的东西：
        //     · run-to-run 抖动（同一次启动、同参、只差几十微秒的 printk）；
        //     · 静默之后 OPP 还会不会漂（两次的 dclk 字段直接可比）。
        //   至于"画屏到底花了多少"，上一份日志（屏幕开着）的 d256=11.80 ns
        //   与本份日志（静默）的 d256 一比就是答案 —— 跨启动对照，不需要场内 A/B。
        const rate_t r256b = run_stride(w.pa, w.bytes, 256, s_mc0);
        report_rate("d256b", w.bytes, 256, r256b, fs, l3);

        // ── 同参数的第二次扫：把「首扫开销」和「稳态」分开 ──
        //   第四跑实测：d256 首扫三轮 139880→112703→88612（-37%），而
        //   sweep 里同参数的第二次扫平坦在 74372/75078/75081。所以首扫的
        //   额外 ACT（页表遍历 / 首次触碰）不是稳态行为，必须分开口径。
        report_act("d256b", r256b, fs);

        // ── span 梯度：128MB → 32MB → 16MB ──
        //   ⚠ 上一版把这一组当"L3 常驻 → 纯背景"用，**被第四跑证伪**：
        //   16 MB span（只触碰 4 MB）仍然是 7.81 ns/访问、act/acc=0.11 ——
        //   根本没进 L3（DRAM 11.4 ns，L3 命中该是 1~3 ns）。所以它不能当
        //   背景对照，只能当**跨度梯度**的一个点：跨度越小，被缓存/row buffer
        //   吃掉的比例越高。真正的背景由 measure_bg_act 用单行自旋量。
        const rate_t r16 = run_stride(w.pa, 16ull * MB, 256, s_mc0);
        report_rate("d256/16M", 16ull * MB, 256, r16, fs, l3);
        report_act("d256/16M", r16, fs);

        // ── 背景 ACT（真正的那一个）──
        measure_bg_act(fs);

        // OPP 换算放在最后：它要借 d64 稳态轮的计数器增量（那一轮 MC 全程在忙）。
        if (s_mc0 != nullptr) report_opp(s_mc0, r64, fs);

        // ── R2 前哨：步长扫描（借 R1 的工作集，不额外分配）──
        //   放在最后是因为它要重扫同一段内存；放前面会让后面的 d64/d256
        //   起步时 L3 里已经躺着一部分 touched 集，污染"冷启动"口径。
        r2_stride_sweep(w.pa, w.bytes, l3, fs);

        // ── R3 开门：A→B→A 冲突探测（bank 指纹）──
        //   必须在 sweep 之后：它依赖"一次 ACT ≈ 2 KB"这个刚被量出来的常数。
        r3_conflict_probe(w.pa, w.bytes);
    }

    // 内存纪律：init 拿的必须还。翻回 free 之后 kernel 侧的 free_segs 才拿得回
    // 这段（scan_base 单调推进，init 自己不会再用它，还的是 kernel）。
    const int rel = page_allocator_v2::pages_set({w.pa, w.bytes}, page_state_t::free);
    init_printk("rowhammer: r1: ws released bytes=%luMB rc=%d%s",
                (unsigned long)(w.bytes / MB), rel, rel == 0 ? "" : " （未归还！）");

    return ok && (rel == 0);
}

}  // namespace

bool rowhammer_attack(mmu_partition& mmio)
{
    (void)mmio;   // R1 起消费；本笔只做签名交接，零行为改动

    // 进场这一行**故意上屏**：告诉操作者实验已开始、接下来屏幕会哑、
    // 结果会后落盘。之后整段静默（见 screen_quiet_t）。
    init_printk("rowhammer: ==== R1 start（实验窗口内屏幕静默；"
                "明细仍落 ring，随后写成 init_log 文件）====");
    screen_quiet_t quiet(!kRhScreenTrace);

    init_printk("rowhammer: ==== identity: firmware self-report "
                "(SMBIOS snapshot from init Phase 1a) ====");

    if (g_asset_registry == nullptr) {
        quiet.release();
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
        quiet.release();
        init_printk("rowhammer: attack: 身份不符 —— 不是目标机器，"
                    "本次启动不开展任何行锤实验");
        return false;
    }

    // ════════════════════════════════════════════════════════════
    // 业务逻辑入口 —— 只有验明正身才会走到这里
    // ════════════════════════════════════════════════════════════
    init_printk("rowhammer: attack: 验明正身通过");   // 窗口内：只进环，不上屏

    // ── R1：MC 观测底座（唯一写：telemetry.bit0）──
    //   ① 读 D0:F0 拿 MCHBAR 基址 → ② UC 映射 128 KB → ③ 寄存器身份闸门
    //   → ④ ACT 仪表状态。任何一步不成立都停在这里，不带着错误前提往下打。
    if (!r1_mc_probe(mmio)) {
        r1_mchbar_release(mmio);
        quiet.release();
        init_printk("rowhammer: attack: R1 底座未通过 —— "
                    "本次启动不开展任何行锤实验");
        return false;
    }

    // ── R1：可达访问速率上限 ──
    //   底座只证明"看得见"，这一步回答"打得到多快"。工作集拿不到就停：
    //   后续 R3/R5 全都建立在"能对 DRAM 施压"这个前提上。
    const bool rate_ok = r1_rate_probe(mmio);
    r1_mchbar_release(mmio);
    if (!rate_ok) {
        quiet.release();
        init_printk("rowhammer: attack: R1 速率测量未通过 —— "
                    "本次启动不开展任何行锤实验");
        return false;
    }

    // 出场：恢复屏幕，再报结果 —— 操作者据此确认实验跑完、可以正常关机。
    quiet.release();
    init_printk("rowhammer: attack: R1 底座 + 速率上限就绪（本回合到此为止；"
                "窗口内明细见同一份 init_log）");
    return true;
}
