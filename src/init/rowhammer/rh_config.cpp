/**
 * rh_config.cpp — 解析 /raw_hampper_reasearch.cfg（行锤实验参数）
 *
 * 设计边界
 * --------
 *   · 只认本文件登记的键；**不认识 boot_cfg 的任何东西**，也不 include 它。
 *     两套配置的寿命/语义完全不同：boot_cfg 是启动契约，这里是实验旋钮。
 *   · 零依赖：不用 libc（init 是 freestanding），不用 STL，不用堆。
 *   · 解析失败一律 fail-soft：单键非法只丢该键；整份读不到就全默认。
 *     **绝不 init_fatal** —— 参数坏了不该拖垮启动。
 *   · 每个键都 clamp 到物理上说得通的范围，并把钳位次数报出来：静默钳位会让
 *     日志显示一个"已生效"的值，而人以为自己配的是另一个数（踩过同类坑）。
 */
#include "init/rowhammer/rh_config.h"

#include "init/initramfs_lookup.h"
#include "init/util/printk.h"

namespace {

constexpr const char* kCfgPath = "/raw_hampper_reasearch.cfg";

/* 默认值（唯一来源；rowhammer_attack.cpp 只是把它们搬进工作变量） */
rh_cfg_t make_default()
{
    rh_cfg_t c{};
    c.net_mb                = 28672;
    c.measure_mb            = 128;
    c.slice_ms              = 120;
    c.campaign_ms           = 60000;
    c.probe_ms              = 20;
    c.variant               = RH_VARIANT_AUTO;
    c.act_per_pair_min_x100 = 150;
    c.r3_kmax               = 1024;
    c.r3_pairs              = 1500;
    c.r3_thresh_x1000       = 600;
    c.from_file             = 0;
    c.applied               = 0;
    c.clamped               = 0;
    c.unknown               = 0;
    return c;
}

bool is_space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r'; }

/* s[0..n) 与字面量相等（区分大小写；键名一律小写） */
bool key_is(const char* s, uint32_t n, const char* lit)
{
    uint32_t i = 0;
    for (; i < n; ++i) {
        if (lit[i] == '\0' || s[i] != lit[i]) return false;
    }
    return lit[i] == '\0';
}

/* 无符号十进制；允许前导空格已在调用方剥掉。任何非数字 → 失败（不猜） */
bool parse_u64(const char* s, uint32_t n, uint64_t* out)
{
    if (n == 0) return false;
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        const uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (v > (0xFFFFFFFFFFFFFFFFull - d) / 10ull) return false;   // 溢出就不认
        v = v * 10ull + d;
    }
    *out = v;
    return true;
}

bool variant_from(const char* s, uint32_t n, uint8_t* out)
{
    if (key_is(s, n, "auto"))    { *out = RH_VARIANT_AUTO;    return true; }
    if (key_is(s, n, "serial"))  { *out = RH_VARIANT_SERIAL;  return true; }
    if (key_is(s, n, "mlp8"))    { *out = RH_VARIANT_MLP8;    return true; }
    if (key_is(s, n, "mlp8opt")) { *out = RH_VARIANT_MLP8OPT; return true; }
    if (key_is(s, n, "cached"))  { *out = RH_VARIANT_CACHED;  return true; }
    return false;
}

/*
 * 取一个 u64 键：解析成功且落在 [lo, hi] 才认；越界则钳到边界并计一次 clamped。
 * 返回 true 表示"这条键被消费了"（哪怕钳过）。
 */
bool take_u64(const char* val, uint32_t vn, uint64_t lo, uint64_t hi,
              uint64_t* dst, rh_cfg_t* c)
{
    uint64_t v = 0;
    if (!parse_u64(val, vn, &v)) return false;
    if (v < lo) { v = lo; ++c->clamped; }
    else if (v > hi) { v = hi; ++c->clamped; }
    *dst = v;
    return true;
}

}  // namespace

rh_cfg_t g_rh_cfg = make_default();

const char* rh_variant_name(uint8_t v)
{
    switch (v) {
    case RH_VARIANT_SERIAL:  return "serial";
    case RH_VARIANT_MLP8:    return "mlp8";
    case RH_VARIANT_MLP8OPT: return "mlp8opt";
    case RH_VARIANT_CACHED:  return "cached";
    case RH_VARIANT_AUTO:    return "auto";
    default:                 return "?";
    }
}

// 原位借读（raw borrow）：只把解析结果写进 g_rh_cfg POD，行指针 p/end 随函数
// 结束失效；不留下指向 initramfs 窗口的指针，也不做整文件副本。
uint32_t rh_cfg_load(const initramfs_header_v1* ramfs_va)
{
    g_rh_cfg = make_default();
    if (ramfs_va == nullptr) return 0;

    uint64_t sz = 0;
    const uint64_t va = initramfs_lookup(ramfs_va, kCfgPath, &sz);
    if (va == 0 || sz == 0) {
        // 缺失是正常状态（老 initramfs / 只想跑默认参数），不报警。
        return 0;
    }

    const char* p   = reinterpret_cast<const char*>(va);
    const char* end = p + sz;

    while (p < end) {
        /* ── 取一行 ── */
        const char* ls = p;
        while (p < end && *p != '\n') ++p;
        const char* le = p;
        if (p < end) ++p;                      // 吃掉 '\n'

        /* ── 剥首尾空白 + 注释 ── */
        while (ls < le && is_space(*ls)) ++ls;
        if (ls == le || *ls == '#') continue;

        /* ── 找 '=' ── */
        const char* eq = ls;
        while (eq < le && *eq != '=') ++eq;
        if (eq == le) { ++g_rh_cfg.unknown; continue; }

        /* 键：去尾部空白 */
        const char* ke = eq;
        while (ke > ls && is_space(ke[-1])) --ke;
        const uint32_t kn = static_cast<uint32_t>(ke - ls);

        /* 值：去首部空白与行尾注释（"120   # 注释" 也要能用） */
        const char* vs = eq + 1;
        while (vs < le && is_space(*vs)) ++vs;
        const char* ve = vs;
        while (ve < le && *ve != '#') ++ve;
        while (ve > vs && is_space(ve[-1])) --ve;
        const uint32_t vn = static_cast<uint32_t>(ve - vs);

        /* ── 分派 ── */
        bool consumed = false;
        if (key_is(ls, kn, "net_mb"))
            consumed = take_u64(vs, vn, 32, 32768, &g_rh_cfg.net_mb, &g_rh_cfg);
        else if (key_is(ls, kn, "measure_mb"))
            consumed = take_u64(vs, vn, 1, 32768, &g_rh_cfg.measure_mb, &g_rh_cfg);
        else if (key_is(ls, kn, "slice_ms"))
            consumed = take_u64(vs, vn, 10, 600000, &g_rh_cfg.slice_ms, &g_rh_cfg);
        else if (key_is(ls, kn, "campaign_ms"))
            consumed = take_u64(vs, vn, 0, 3600000, &g_rh_cfg.campaign_ms, &g_rh_cfg);
        else if (key_is(ls, kn, "probe_ms"))
            consumed = take_u64(vs, vn, 1, 10000, &g_rh_cfg.probe_ms, &g_rh_cfg);
        else if (key_is(ls, kn, "act_per_pair_min_x100")) {
            // 字段是 uint16_t（存进 POD 省空间），解析统一走 uint64_t 再窄化；
            // 上限 1000 已 clamp，窄化不会截断。
            uint64_t tmp = g_rh_cfg.act_per_pair_min_x100;
            consumed = take_u64(vs, vn, 0, 1000, &tmp, &g_rh_cfg);
            if (consumed) g_rh_cfg.act_per_pair_min_x100 = static_cast<uint16_t>(tmp);
        }
        else if (key_is(ls, kn, "r3_kmax"))
            consumed = take_u64(vs, vn, 16, 65536, &g_rh_cfg.r3_kmax, &g_rh_cfg);
        else if (key_is(ls, kn, "r3_pairs"))
            consumed = take_u64(vs, vn, 32, 1000000, &g_rh_cfg.r3_pairs, &g_rh_cfg);
        else if (key_is(ls, kn, "r3_thresh_x1000"))
            consumed = take_u64(vs, vn, 0, 5000, &g_rh_cfg.r3_thresh_x1000, &g_rh_cfg);
        else if (key_is(ls, kn, "variant")) {
            if (variant_from(vs, vn, &g_rh_cfg.variant)) consumed = true;
        }

        if (consumed) ++g_rh_cfg.applied;
        else          ++g_rh_cfg.unknown;      // 键不认识 / 值非法：都只计数
    }

    g_rh_cfg.from_file = (g_rh_cfg.applied != 0) ? 1u : 0u;

    // 一行汇总：文件在不在、几条键生效、有没有被钳位。
    // 不逐键打印 —— 生效值的完整清单由 rowhammer 进场那一行负责。
    init_printk("rh_cfg: %s 生效=%u 钳位=%u 忽略=%u",
                g_rh_cfg.from_file ? kCfgPath : "（无文件，全默认）",
                (unsigned)g_rh_cfg.applied, (unsigned)g_rh_cfg.clamped,
                (unsigned)g_rh_cfg.unknown);
    return g_rh_cfg.applied;
}
